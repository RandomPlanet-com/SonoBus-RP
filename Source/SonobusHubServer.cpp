// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2026 Jason Buecker (Random Planet)
// SonoBus RP — Hub Server implementation

#include "SonobusHubServer.h"
#include "SonobusHubMixControl.h"
#include "SonobusHubLayout.h"   
#include "SonobusHubLoginLimit.h"
#include "SonobusHubSettings.h"
#include "SbTxHold.h"
#include "aoo/aoo_pcm.h"
#include "aoo/aoo_opus.h"
#include "oscpack/osc/OscReceivedElements.h"
#include "oscpack/osc/OscOutboundPacketStream.h"

#include <cstdint>
#include <algorithm>
#include <chrono>
#include <deque>   // Connection-log ring
#include <map>
#include <cmath>
#include <cstring>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <sstream>   // Local firewall inspection
#include "SonobusHubCompat.h"
#include "SonobusHubRename.h"
#if !defined(_WIN32)
#include <fcntl.h>    // Port check
#include <netdb.h>
#include <arpa/inet.h>
#include <poll.h>     // Recv thread poll set
#include <pthread.h>
#include <pwd.h>
#include <sys/resource.h>
#include <sys/socket.h>   // disconnectx
#endif
#include <cstdlib>
// One monotonic tick source for the whole hub.
//   macOS: mach_absolute_time ticks + mach timebase.
//   Linux: CLOCK_MONOTONIC nanoseconds, timebase 1/1, clock_nanosleep(TIMER_ABSTIME) for absolute waits.
#if defined(__APPLE__)
  #include <mach/mach_time.h>   // SCM_TIMESTAMP_MONOTONIC → ns
  struct hub_tb_t { uint32_t numer, denom; };
  static inline void hub_timebase(hub_tb_t* tb) { mach_timebase_info_data_t m; mach_timebase_info(&m); tb->numer = m.numer; tb->denom = m.denom; }
  static inline uint64_t hubNowTicks() { return mach_absolute_time(); }
  static inline void hubWaitUntilTicks(uint64_t t) { mach_wait_until(t); }
  static inline void hub_set_thread_name(const char* n) { pthread_setname_np(n); }
#elif defined(__linux__)
  #include <time.h>
  #include <sched.h>
  #include <pthread.h>
  struct hub_tb_t { uint32_t numer, denom; };
  static inline void hub_timebase(hub_tb_t* tb) { tb->numer = 1; tb->denom = 1; }
  static inline uint64_t hubNowTicks() { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec; }
  static inline void hubWaitUntilTicks(uint64_t t) { struct timespec ts; ts.tv_sec = (time_t)(t / 1000000000ULL); ts.tv_nsec = (long)(t % 1000000000ULL); while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {} }
  static inline void hub_set_thread_name(const char* n) { char b[16]; strncpy(b, n, 15); b[15] = 0; pthread_setname_np(pthread_self(), b); }
  // Linux stand-in for the Mach time-constraint policy: SCHED_FIFO (needs root or CAP_SYS_NICE; warns otherwise)
  static inline void hub_set_fifo(int prioFromMax, const char* who) {
      struct sched_param sp; sp.sched_priority = std::max(1, sched_get_priority_max(SCHED_FIFO) - prioFromMax);
      if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) std::cerr << "[HUB] WARNING: SCHED_FIFO failed for " << who << " (" << strerror(errno) << ") — run as root or grant CAP_SYS_NICE\n";
      else std::cout << "[HUB] " << who << " SCHED_FIFO prio " << sp.sched_priority << "\n";
  }
#elif defined(_WIN32)
  // Windows: the performance counter, scaled to nanoseconds by the timebase. Waits use a high-resolution timer for
  // the bulk and spin for the last stretch, because the timer alone is not exact enough for a sub-millisecond block.
  struct hub_tb_t { uint32_t numer, denom; };
  static inline uint64_t hub_qpc_freq() { static const uint64_t f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return (uint64_t) q.QuadPart; }(); return f; }
  static inline void hub_timebase(hub_tb_t* tb) {
      uint64_t a = 1000000000ULL, b = hub_qpc_freq();
      uint64_t x = a, y = b; while (y) { const uint64_t t = x % y; x = y; y = t; }
      tb->numer = (uint32_t) (a / x); tb->denom = (uint32_t) (b / x);
  }
  static inline uint64_t hubNowTicks() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (uint64_t) q.QuadPart; }
  // Tick switches, read once from the environment:
  //   SB_HUB_WIN_SPIN_US=<n>  spin for the last n microseconds before a deadline (default 400; each waiting
  //                           thread spends that share of every block on one core)
  //   SB_HUB_WIN_TICK=spin    the block tick never sleeps (one whole core; no multimedia task for that thread)
  //   SB_HUB_WIN_PIN=<cpu>    keep the block tick on one logical processor and the other real-time threads off it
  //   SB_HUB_WIN_PRIO=normal|high|realtime   process priority class (default high)
  //   SB_HUB_WIN_MMCSS=0      no multimedia scheduler task for the real-time threads (plain time-critical priority)
  //   SB_HUB_WIN_KTS=0        no receive timestamps from the stack (arrival times taken at the read)
  //   SB_HUB_WIN_RXFIRST=1    inside the multimedia class the receive thread outranks the block tick, and the tick
  //                           outranks the pacer, listener and send threads (default: all equal)
  //   SB_HUB_WIN_PACER_SPIN_US=<n>  the pacer's own final spin before a slot deadline (default: as SB_HUB_WIN_SPIN_US)
  //   SB_HUB_TICK_ADAPT=0|1|2 block tick: 0 always the fixed final spin; 1 (default) the fixed spin until this computer's
  //                           timer proves late, then the tick follows the system timer tick; 2 follows it from the start
  //   SB_HUB_WIN_TIMER=plain  test aid: the fixed-spin tick uses an ordinary waitable timer (a computer with a late timer)
  struct hub_win_opts_t { uint64_t spinTicks; uint64_t pacerSpinTicks; bool tickSpin; int pinCpu; int prio; bool mmcss; bool kts; bool rxFirst; int tickAdapt; bool plainTimer; };
  static inline const hub_win_opts_t& hub_win_opts() {
      static const hub_win_opts_t o = [] {
          hub_win_opts_t v; long us = 400; v.tickSpin = false; v.pinCpu = -1; v.prio = 1; v.mmcss = true; v.kts = true; v.rxFirst = false; v.tickAdapt = 1; v.plainTimer = false;
          if (const char* e = getenv("SB_HUB_TICK_ADAPT"); e && e[0]) v.tickAdapt = std::max(0, std::min(2, atoi(e)));
          if (const char* e = getenv("SB_HUB_WIN_TIMER"); e && !strcmp(e, "plain")) v.plainTimer = true;
          if (const char* e = getenv("SB_HUB_WIN_SPIN_US"); e && e[0]) us = std::max(0L, std::min(2000L, atol(e)));
          long pus = us;
          if (const char* e = getenv("SB_HUB_WIN_PACER_SPIN_US"); e && e[0]) pus = std::max(0L, std::min(2000L, atol(e)));
          if (const char* e = getenv("SB_HUB_WIN_RXFIRST"); e && e[0]) v.rxFirst = atoi(e) != 0;
          v.pacerSpinTicks = hub_qpc_freq() * (uint64_t) pus / 1000000ULL;
          if (const char* e = getenv("SB_HUB_WIN_TICK"); e && !strcmp(e, "spin")) v.tickSpin = true;
          if (const char* e = getenv("SB_HUB_WIN_PIN"); e && e[0]) v.pinCpu = std::max(0, std::min(63, atoi(e)));
          if (const char* e = getenv("SB_HUB_WIN_PRIO"); e && e[0]) v.prio = !strcmp(e, "normal") ? 0 : !strcmp(e, "realtime") ? 2 : 1;
          if (const char* e = getenv("SB_HUB_WIN_MMCSS"); e && e[0]) v.mmcss = atoi(e) != 0;
          if (const char* e = getenv("SB_HUB_WIN_KTS"); e && e[0]) v.kts = atoi(e) != 0;
          v.spinTicks = hub_qpc_freq() * (uint64_t) us / 1000000ULL;
          return v;
      }();
      return o;
  }
  // Receive timestamps from the stack (Windows 10 2004 and later), in performance-counter units. The SDK's
  // names are gated on a newer target version than this build uses, so the few constants are spelled out.
  struct hub_win_ts_cfg_t { ULONG flags; USHORT txBuffered; };
  static int hub_win_rx_ts_err = 0;   // last error of the enable, for the log line
  static inline bool hub_win_rx_ts_enable(int fd) {
      hub_win_ts_cfg_t cfg; cfg.flags = 0x1 /* RX */; cfg.txBuffered = 0;
      DWORD got = 0;
      const bool ok = ::WSAIoctl((SOCKET) fd, 0x980000EBul /* SIO_TIMESTAMPING */, &cfg, sizeof(cfg), nullptr, 0, &got, nullptr, nullptr) == 0;
      if (!ok) hub_win_rx_ts_err = ::WSAGetLastError();
      return ok;
  }
  static bool hub_win_rx_ts_on = false;   // set once at socket setup, read by the receive and stats threads
  static inline LPFN_WSARECVMSG hub_win_recvmsg_fn(int fd) {
      static LPFN_WSARECVMSG fn = [fd] {
          LPFN_WSARECVMSG f = nullptr; GUID g = WSAID_WSARECVMSG; DWORD got = 0;
          if (::WSAIoctl((SOCKET) fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof(g), &f, sizeof(f), &got, nullptr, nullptr) != 0) f = nullptr;
          return f;
      }();
      return fn;
  }
  static thread_local bool hub_tl_spin_only = false;
  static thread_local bool hub_tl_pacer = false;
  static thread_local bool hub_tl_tick = false;
  // Block tick wait. The default is a high-resolution timer for the bulk and a fixed final spin. On some
  // computers that timer wakes on the ordinary system timer tick instead, up to a millisecond late, and blocks start
  // late. The tick counts its late starts; when more than 1 % of blocks start late three seconds in a row, it changes
  // its way of waiting for the rest of the run: it asks for the finest system timer (0.5 ms), learns where the
  // timer ticks fall from its own wake-ups, and sleeps only up to the last tick that still leaves a guard before
  // the deadline; the rest is a spin. With no tick in reach it spins the whole block. The guard follows the measured
  // scatter of the wake-ups (99th percentile of the last 30 s, at most half a timer period). It never falls back to
  // spinning every block: a tick thread that never sleeps holds a processor and delays the hub's own receive path.
  // No lock is taken; the only added system call is the one timer request.
  struct hub_win_tick_pub_t {   // written by the tick thread once a second, read by the report thread
      std::atomic<uint32_t> guardUs{0}, errP99Us{0}, errMaxUs{0}, startLateMaxUs{0}, anchors{0}, misses{0};
      std::atomic<uint64_t> sleeps{0}, blocks{0}, spinTicks{0};
      std::atomic<int> mode{0};   // 0 fixed spin, 1 follows the timer tick
      std::atomic<uint32_t> periodUs{0}, switchLate{0}, switchBlocks{0};
      std::atomic<int> switched{0};   // 1 changed to the timer tick (not yet logged), 2 logged, -1 finer timer refused
  };
  static hub_win_tick_pub_t hub_win_tick_pub;
  typedef LONG (NTAPI *hub_nt_set_res_fn)(ULONG, BOOLEAN, PULONG);
  typedef LONG (NTAPI *hub_nt_query_res_fn)(PULONG, PULONG, PULONG);
  static hub_nt_set_res_fn hub_nt_set_res = nullptr;       // looked up at tick thread start, off the block path
  static hub_nt_query_res_fn hub_nt_query_res = nullptr;
  // Ask for the finest system timer; returns its period in performance-counter ticks (0 = unknown).
  static inline uint64_t hub_win_fine_timer() {
      ULONG lo = 0, hi = 0, cur = 0, got = 0;
      if (hub_nt_query_res) hub_nt_query_res(&lo, &hi, &cur);
      if (hub_nt_set_res && hi > 0 && hub_nt_set_res(hi, TRUE, &got) == 0) cur = got;
      return (uint64_t) cur * hub_qpc_freq() / 10000000ULL;
  }
  struct hub_win_tick_t {
      enum { kBins = 60, kRing = 30 };
      bool init = false, adapt = false, autoSwitch = false;
      uint64_t lateT = 0; int badSecs = 0;
      uint64_t f = 1, fixedT = 0, P = 0, halfP = 0, guardT = 0, guardMinT = 0, guardAddT = 0, binT = 1, secT = 0, maxAgeT = 0, minSleepT = 0;
      uint64_t anchor = 0; bool anchorOk = false;
      uint32_t noSleepBlocks = 0;
      uint64_t winEnd = 0, errMax = 0, lateMax = 0, spinAcc = 0;
      uint32_t hist[kBins + 1] = {}, winSleeps = 0, winErrN = 0, winMiss = 0, winLate = 0, winBlocks = 0, winAnchors = 0;
      uint64_t ring[kRing] = {}; int ringN = 0, ringIdx = 0;
      void setup() {
          f = hub_qpc_freq();
          fixedT = hub_win_opts().spinTicks; lateT = f * 300ULL / 1000000ULL;
          autoSwitch = hub_win_opts().tickAdapt == 1;
          if (hub_win_opts().tickAdapt == 2) { P = hub_win_fine_timer(); halfP = P / 2; adapt = P > 0; }
          guardMinT = f * 40ULL / 1000000ULL; guardAddT = f * 25ULL / 1000000ULL; guardT = f * 100ULL / 1000000ULL;
          binT = std::max<uint64_t>(1, f * 20ULL / 1000000ULL); secT = f; maxAgeT = f / 10; minSleepT = f * 20ULL / 1000000ULL;
          winEnd = hubNowTicks() + secT; init = true;
          hub_win_tick_pub.mode.store(adapt ? 1 : 0, std::memory_order_relaxed);
          hub_win_tick_pub.periodUs.store((uint32_t) (P * 1000000ULL / f), std::memory_order_relaxed);
          hub_win_tick_pub.guardUs.store((uint32_t) ((adapt ? guardT : fixedT) * 1000000ULL / f), std::memory_order_relaxed);
      }
      uint64_t p99T() const {   // upper edge of the bin holding the 99th percentile of this window
          const uint32_t want = (uint32_t) std::ceil((double) winErrN * 0.99); uint32_t acc = 0;
          for (int i = 0; i <= kBins; ++i) { acc += hist[i]; if (acc >= want) return (uint64_t) (i + 1) * binT; }
          return (uint64_t) (kBins + 1) * binT;
      }
      void closeWindow(uint64_t now) {
          auto toUs = [this](uint64_t t) { return (uint32_t) (t * 1000000ULL / f); };
          hub_win_tick_pub_t& pub = hub_win_tick_pub;
          if (autoSwitch && !adapt) {
              // Late starts in more than 1 % of the blocks, three seconds running: this computer's timer is late.
              badSecs = (winBlocks >= 500 && winLate * 100 >= winBlocks) ? badSecs + 1 : 0;
              if (badSecs >= 3) {
                  autoSwitch = false;
                  P = hub_win_fine_timer(); halfP = P / 2; adapt = P > 0;
                  pub.switchLate.store(winLate, std::memory_order_relaxed); pub.switchBlocks.store(winBlocks, std::memory_order_relaxed);
                  pub.periodUs.store(toUs(P), std::memory_order_relaxed);
                  pub.switched.store(adapt ? 1 : -1, std::memory_order_relaxed);
                  winErrN = 0; ringN = 0; ringIdx = 0;   // the figures so far belong to the other timer
              }
          }
          if (winErrN >= 32) {
              const uint64_t p99 = p99T();
              if (toUs(p99) > pub.errP99Us.load(std::memory_order_relaxed)) pub.errP99Us.store(toUs(p99), std::memory_order_relaxed);
              ring[ringIdx] = p99; ringIdx = (ringIdx + 1) % kRing; if (ringN < kRing) ++ringN;
              if (adapt) {
                  uint64_t need = 0; for (int i = 0; i < ringN; ++i) need = std::max(need, ring[i]);
                  guardT = std::max(guardMinT, std::min(halfP, need + guardAddT));
              }
          }
          if (adapt) {
              pub.mode.store(1, std::memory_order_relaxed);
              pub.guardUs.store(toUs(guardT), std::memory_order_relaxed);
          }
          if (toUs(errMax) > pub.errMaxUs.load(std::memory_order_relaxed)) pub.errMaxUs.store(toUs(errMax), std::memory_order_relaxed);
          if (toUs(lateMax) > pub.startLateMaxUs.load(std::memory_order_relaxed)) pub.startLateMaxUs.store(toUs(lateMax), std::memory_order_relaxed);
          pub.sleeps.fetch_add(winSleeps, std::memory_order_relaxed); pub.blocks.fetch_add(winBlocks, std::memory_order_relaxed);
          pub.spinTicks.fetch_add(spinAcc, std::memory_order_relaxed);
          pub.misses.fetch_add(winMiss, std::memory_order_relaxed); pub.anchors.fetch_add(winAnchors, std::memory_order_relaxed);
          memset(hist, 0, sizeof(hist)); winSleeps = 0; winErrN = 0; winMiss = 0; winLate = 0; winBlocks = 0; winAnchors = 0; errMax = 0; lateMax = 0; spinAcc = 0;
          winEnd = now + secT;
      }
      void noteErr(uint64_t err) {   // wake-up later than expected, by this much
          ++hist[std::min<uint64_t>(kBins, err / binT)]; ++winErrN; if (err > errMax) errMax = err;
      }
  };
  static inline bool hubTickSleep(HANDLE timer, uint64_t sleepT) {
      LARGE_INTEGER due; due.QuadPart = -(LONGLONG) std::max<uint64_t>(1, sleepT * 10000000ULL / hub_qpc_freq());
      if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) return false;
      WaitForSingleObject(timer, 50);
      return true;
  }
  static inline void hubTickWaitUntilTicks(uint64_t t) {
      // Both timers exist from the thread's first block. Following the timer tick uses the ordinary one: it wakes on
      // the system timer tick with the least scatter.
      static thread_local HANDLE hiTimer = CreateWaitableTimerExW(nullptr, nullptr, hub_win_opts().plainTimer ? 0 : 0x00000002 /* high resolution */, TIMER_ALL_ACCESS);
      static thread_local HANDLE tickTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
      static thread_local hub_win_tick_t st;
      if (!st.init) st.setup();
      uint64_t now = hubNowTicks();
      if (now >= st.winEnd) st.closeWindow(now);
      const HANDLE timer = st.adapt ? tickTimer : hiTimer;
      ++st.winBlocks;
      bool slept = false;
      if (!timer || now >= t) {
          // nothing to wait with, or already due
      } else if (!st.adapt) {
          // Fixed final spin: sleep while more than the spin is left.
          for (;;) {
              const uint64_t left = t - now;
              if (left <= st.fixedT) break;
              const uint64_t sleepT = left - st.fixedT;
              if (!hubTickSleep(timer, sleepT)) break;
              const uint64_t woke = hubNowTicks(); slept = true; ++st.winSleeps;
              st.noteErr(woke > now + sleepT ? woke - (now + sleepT) : 0);
              now = woke;
              if (now >= t) break;
          }
      } else {
          const uint64_t left = t - now;
          const bool fresh = st.anchorOk && now - st.anchor < st.maxAgeT;
          if (fresh) {
              // Sleep to the last timer tick that still leaves the guard before the deadline. A wake-up one tick
              // early is followed by a second sleep.
              for (int i = 0; i < 3 && t > st.anchor + st.guardT; ++i) {
                  const uint64_t k = (t - st.guardT - st.anchor) / st.P;
                  const uint64_t wake = st.anchor + k * st.P;
                  if (wake <= now + st.minSleepT) break;
                  const uint64_t dueAt = wake - st.halfP;   // any time inside the timer period before that tick
                  if (!hubTickSleep(timer, dueAt > now ? dueAt - now : 0)) break;
                  const uint64_t woke = hubNowTicks(); slept = true; ++st.winSleeps;
                  const bool early = woke + st.halfP < wake;
                  const uint64_t err = woke > wake ? woke - wake : 0;
                  if (!early) st.noteErr(err);
                  if (err > st.halfP) ++st.winMiss;   // a later tick than the one expected
                  st.anchor = woke; now = woke;
                  if (!early || now >= t) break;
              }
          } else if (left > st.P + st.guardT + st.guardAddT || (st.noSleepBlocks >= 300 && left > st.halfP)) {
              // Position of the timer tick unknown: sleep to the next one. Safe when a whole timer period fits; after
              // 0.2 s without any sleep it is also taken with half a period left (that block may start late).
              if (hubTickSleep(timer, 0)) {
                  const uint64_t woke = hubNowTicks(); slept = true; ++st.winSleeps; ++st.winAnchors;
                  st.anchor = woke; st.anchorOk = true; now = woke;
              }
          }
      }
      if (slept) st.noSleepBlocks = 0; else ++st.noSleepBlocks;
      const uint64_t spinFrom = now;
      while (now < t) { YieldProcessor(); now = hubNowTicks(); }
      st.spinAcc += now - spinFrom;
      if (now - t > st.lateMax) st.lateMax = now - t;
      if (now - t > st.lateT) ++st.winLate;
  }
  static inline void hubWaitUntilTicks(uint64_t t) {
      if (hub_tl_tick) { hubTickWaitUntilTicks(t); return; }
      static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* high resolution */, TIMER_ALL_ACCESS);
      const uint64_t spinTicks = hub_tl_pacer ? hub_win_opts().pacerSpinTicks : hub_win_opts().spinTicks;
      for (;;) {
          const uint64_t now = hubNowTicks();
          if (now >= t) return;
          const uint64_t left = t - now;
          if (timer && !hub_tl_spin_only && left > spinTicks) {
              LARGE_INTEGER due; due.QuadPart = -(LONGLONG) ((left - spinTicks) * 10000000ULL / hub_qpc_freq());
              if (due.QuadPart < 0 && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(timer, 50); continue; }
          }
          YieldProcessor();
      }
  }
  static inline void hub_set_thread_name(const char* n) {
      wchar_t w[64]; size_t i = 0; for (; n[i] && i < 63; ++i) w[i] = (wchar_t) (unsigned char) n[i]; w[i] = 0;
      SetThreadDescription(GetCurrentThread(), w);
  }
  // Windows stand-in for the real-time policies: the multimedia class scheduler's "Pro Audio" task plus the
  // highest ordinary thread priority.
  static inline void hub_set_fifo(int, const char* who) {
      const hub_win_opts_t& o = hub_win_opts();
      static const bool once = [&o] {
          timeBeginPeriod(1);
          const DWORD cls = o.prio == 2 ? REALTIME_PRIORITY_CLASS : o.prio == 1 ? HIGH_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
          const BOOL ok = SetPriorityClass(GetCurrentProcess(), cls);
          std::cout << "[HUB] process priority class: " << (o.prio == 2 ? "realtime" : o.prio == 1 ? "high" : "normal") << (ok ? "" : " (refused)")
                    << ", final spin " << (o.spinTicks * 1000000ULL / hub_qpc_freq()) << " us\n";
          return true;
      }();
      (void) once;
      const bool isTick = !strcmp(who, "audio thread");
      const bool isRecv = !strcmp(who, "recv thread");
      const bool spin = isTick && o.tickSpin;
      hub_tl_spin_only = spin;
      hub_tl_pacer = !strcmp(who, "pacer thread");
      if (isTick && !spin) {
          hub_tl_tick = true;
          if (HMODULE nt = GetModuleHandleW(L"ntdll.dll")) {
              hub_nt_set_res = (hub_nt_set_res_fn) (void*) GetProcAddress(nt, "NtSetTimerResolution");
              hub_nt_query_res = (hub_nt_query_res_fn) (void*) GetProcAddress(nt, "NtQueryTimerResolution");
          }
          ULONG lo = 0, hi = 0, cur = 0; if (hub_nt_query_res) hub_nt_query_res(&lo, &hi, &cur);
          std::cout << "[HUB-TICK] block tick: " << (o.tickAdapt == 0 ? "fixed final spin" : o.tickAdapt == 1 ? "fixed final spin, follows the system timer tick if this computer's timer proves late" : "follows the system timer tick")
                    << (o.plainTimer ? ", TEST: ordinary timer" : "") << "; system timer " << (cur / 10) << " us, finest " << (hi / 10) << " us\n";
      }
      DWORD idx = 0;
      // A thread that never sleeps would be throttled by the multimedia scheduler, so it stays outside it.
      const HANDLE h = (spin || !o.mmcss) ? nullptr : AvSetMmThreadCharacteristicsW(L"Pro Audio", &idx);
      // The receive thread does microseconds of work per datagram; it must not queue behind a thread that spins
      // towards a deadline, so it takes the top level and the tick the next one.
      const char* lvl = "";
      if (h && o.rxFirst) {
          const AVRT_PRIORITY pr = isRecv ? AVRT_PRIORITY_CRITICAL : isTick ? AVRT_PRIORITY_HIGH : AVRT_PRIORITY_NORMAL;
          if (AvSetMmThreadPriority(h, pr)) lvl = isRecv ? " (level critical)" : isTick ? " (level high)" : " (level normal)";
      }
      const BOOL ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
      bool pinned = false;
      if (o.pinCpu >= 0) {
          // The tick gets the processor to itself: the hub's other real-time threads stay off it.
          DWORD_PTR procMask = 0, sysMask = 0;
          const DWORD_PTR bit = (DWORD_PTR) 1 << o.pinCpu;
          if (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) && (procMask & bit) && (procMask & ~bit)) {
              if (isTick) pinned = SetThreadAffinityMask(GetCurrentThread(), bit) != 0;
              else SetThreadAffinityMask(GetCurrentThread(), procMask & ~bit);
          }
      }
      std::cout << "[HUB] " << who << " scheduling: " << (h ? "Pro Audio task" : "no multimedia task") << lvl << ", priority " << (ok ? "time critical" : "unchanged")
                << (spin ? ", never sleeps" : "") << (pinned ? ", pinned to cpu " + std::to_string(o.pinCpu) : std::string()) << "\n";
  }
#endif
// Flush-to-zero for the calling thread: a number too small to matter is taken as zero, so the audio math never
// drops into the processor's slow path for such numbers. The mode belongs to the thread, so each one sets it at its
// start. SB_FTZ=0 leaves the threads as they are.
#if defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
  #include <xmmintrin.h>
#elif defined(_M_ARM64)
  #include <float.h>
#endif
static int hub_tap_int(const char* name, int def);
// Test-probe lines ([HUB-CHIRP], [HUB-AUDIO], [HUB-RESAMP], [HUB-CLAY] forwards): off unless SB_HUB_PROBE_LOG=1
// (launch environment or the hub taps file) for a test run.
static bool hub_probe_log() { static const bool on = hub_tap_int("SB_HUB_PROBE_LOG", 0) != 0; return on; }
static bool hub_ftz_on() { static const bool on = hub_tap_int("SB_FTZ", 1) != 0; return on; }
static void hub_flush_denormals() {
    if (!hub_ftz_on()) return;
#if defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
    _mm_setcsr(_mm_getcsr() | 0x8040u);   // flush to zero + denormals are zero
#elif defined(__aarch64__)
    uint64_t fpcr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
    fpcr |= (1ull << 24);                 // FZ
    __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr));
#elif defined(_M_ARM64)
    _control87(_DN_FLUSH, _MCW_DN);
#endif
}
// Recvmsg with the kernel's monotonic receive timestamp (ns, 0 = none).
// Same semantics as recvfrom (flags 0, source address filled).
#if defined(_WIN32)
// Windows: the stack's receive timestamp when the socket has them (SO_TIMESTAMP control data on WSARecvMsg),
// else the time right after the read, which also holds the wait of the datagram in the socket buffer.
static ssize_t hubRecvKts(int fd, char* buf, size_t len, struct sockaddr* sa, socklen_t* salen, uint64_t* ktsNs) {
    hub_tb_t tb; hub_timebase(&tb);
    *ktsNs = 0;
    if (hub_win_rx_ts_on) {
        if (LPFN_WSARECVMSG fn = hub_win_recvmsg_fn(fd)) {
            WSABUF wb; wb.buf = buf; wb.len = (ULONG) len;
            alignas(8) char ctrl[64];
            WSAMSG msg; memset(&msg, 0, sizeof(msg));
            msg.name = sa; msg.namelen = (INT) *salen; msg.lpBuffers = &wb; msg.dwBufferCount = 1;
            msg.Control.buf = ctrl; msg.Control.len = sizeof(ctrl);
            DWORD got = 0;
            if (fn((SOCKET) fd, &msg, &got, nullptr, nullptr) != 0) return -1;
            *salen = (socklen_t) msg.namelen;
            for (WSACMSGHDR* c = WSA_CMSG_FIRSTHDR(&msg); c; c = WSA_CMSG_NXTHDR(&msg, c)) {
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == 0x300A /* SO_TIMESTAMP */ && c->cmsg_len >= WSA_CMSG_LEN(sizeof(UINT64))) {
                    UINT64 q; memcpy(&q, WSA_CMSG_DATA(c), sizeof(q));
                    *ktsNs = q * tb.numer / tb.denom;
                }
            }
            if (*ktsNs == 0) *ktsNs = hubNowTicks() * tb.numer / tb.denom;
            return (ssize_t) got;
        }
    }
    const int n = ::recvfrom((SOCKET) fd, buf, (int) len, 0, sa, salen);
    if (n >= 0) *ktsNs = hubNowTicks() * tb.numer / tb.denom;
    return n;
}
#else
static ssize_t hubRecvKts(int fd, char* buf, size_t len, struct sockaddr* sa, socklen_t* salen, uint64_t* ktsNs) {
    struct iovec iov; iov.iov_base = buf; iov.iov_len = len;
    alignas(8) char cbuf[64];
    struct msghdr mh; memset(&mh, 0, sizeof(mh));
    mh.msg_name = sa; mh.msg_namelen = *salen; mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    ssize_t n = ::recvmsg(fd, &mh, 0);
    *ktsNs = 0;
    if (n >= 0) {
        *salen = mh.msg_namelen;
        for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
#if defined(__APPLE__)
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP_MONOTONIC && c->cmsg_len >= CMSG_LEN(sizeof(uint64_t))) {
                uint64_t t; memcpy(&t, CMSG_DATA(c), sizeof(t));
                static mach_timebase_info_data_t tb = {0, 0};
                if (tb.denom == 0) mach_timebase_info(&tb);
                *ktsNs = t * tb.numer / tb.denom;
            }
#elif defined(__linux__)
            // Linux: SCM_TIMESTAMPNS is CLOCK_REALTIME; shift it onto CLOCK_MONOTONIC with an offset sampled once
            // so the value compares with hubNowTicks() (the jitter stats only use deltas anyway).
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS && c->cmsg_len >= CMSG_LEN(sizeof(struct timespec))) {
                struct timespec rt; memcpy(&rt, CMSG_DATA(c), sizeof(rt));
                static const int64_t off = []{ struct timespec m, r; clock_gettime(CLOCK_MONOTONIC, &m); clock_gettime(CLOCK_REALTIME, &r);
                    return ((int64_t) m.tv_sec * 1000000000LL + m.tv_nsec) - ((int64_t) r.tv_sec * 1000000000LL + r.tv_nsec); }();
                *ktsNs = (uint64_t)(((int64_t) rt.tv_sec * 1000000000LL + rt.tv_nsec) + off);
            }
#endif
        }
    }
    return n;
}
#endif
// Dissolve a connected UDP socket. macOS: connect(AF_UNSPEC) returns EAFNOSUPPORT for UDP, so
// disconnectx(2); Linux/BSD: connect() with an AF_UNSPEC address is the documented way.
static int hubDissolveUdp(int fd) {
#if defined(__APPLE__)
    return ::disconnectx(fd, SAE_ASSOCID_ANY, SAE_CONNID_ANY);
#else
    struct sockaddr sa; memset(&sa, 0, sizeof(sa)); sa.sa_family = AF_UNSPEC;
    return ::connect(fd, &sa, sizeof(sa));
#endif
}
static bool hubIdleMaskEnabled() {   // SB_IDLE_MASK=0 disables
    static const bool on = [] { const char* e = std::getenv("SB_IDLE_MASK"); return !(e && e[0] == '0'); }();
    return on;
}
#include <sys/stat.h>
#include <sys/types.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#if defined(__APPLE__)
  #include <mach/mach.h>
  #include <mach/mach_time.h>
  #include <mach/thread_act.h>
  #include <mach/thread_policy.h>
#elif defined(__linux__)
  #include <time.h>
#endif

#include <opus/opus_defines.h>
#include <cstdio>    // Printf formatting in drainRtLog
#include <cstdlib>

// AOO_HUB_DEBUG=1 in env enables verbose per-packet/per-tick diagnostic logs. Off by default: only
// high-signal events are logged (peer joined/left/wired, audio flow stats every 2 s, server signaling).
static const bool kHubDebug = []() {
    const char* v = std::getenv("AOO_HUB_DEBUG");
    return v && *v && v[0] != '0';
}();

// Each peer gets a unique AOO id, peerId * 2, shared by its sink and its source.
// SonoBus clients create each RemotePeer's oursink and oursource at the same id (ourId), and the
// peer handshake assumes the other end does too (peer->remoteSourceId = peer->remoteSinkId in
// SonobusPluginProcessor.cpp). With different ids, the peer's oursink->invite_source() lands on a
// non-existent source on the hub and inbound audio wiring is half-broken. Sharing is safe because
// AOO_TYPE_SOURCE and AOO_TYPE_SINK dispatch by type + id, so both can coexist at one id.
// CPU pause hint for the audio thread's short bounded barrier spin. Pure instruction: no syscall,
// no scheduler interaction (std::this_thread::yield() on macOS is a swtch_pri syscall per call).
static inline void hub_cpu_pause() {
#if defined(_MSC_VER)
    YieldProcessor();
#elif defined(__aarch64__) || defined(__arm64__)
    asm volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    asm volatile("" ::: "memory");
#endif
}

static int32_t aooIdForPeer(int32_t peerId) { return peerId * 2; }
static int32_t sinkIdForPeer(int32_t peerId)   { return aooIdForPeer(peerId); }
static int32_t sourceIdForPeer(int32_t peerId) { return aooIdForPeer(peerId); }

// OSC-bundle packing on the emitter.
// tlsPacerBundle is non-null only on the emitting thread, and only inside one listener's drain:
// the hub-pacer thread inside a listener's slot (set/cleared in pacerThread), or with --cut-through
// that listener's own hub-listen thread right after its block barrier (set/cleared in
// listenerProcessThread). Every other caller of hub_endpoint_send_impl sees nullptr and takes the
// one-sendto-per-message path.
static thread_local HubBundleBuilder* tlsPacerBundle = nullptr;

// Per-thread scratch for SonobusHubServer::listenerPumpFeeds (silence, mute-zero and gain-scaled
// input blocks). With --inline-listeners the pumping thread is the audio thread, so
// listenerScratchWarm() sizes these once, to their maximum (blockSize × HUB_MAX_CHANNELS_PER_PEER),
// before the RT loop; the grow-checks in listenerPumpFeeds are then never true. Zero/mute buffers
// are only ever read.
static thread_local std::vector<float>  tlsListenerZeroBuf;
static thread_local std::vector<float*> tlsListenerZeroPtrs;
static thread_local std::vector<float>  tlsListenerMuteBuf;
static thread_local std::vector<float*> tlsListenerMutePtrs;
static thread_local std::vector<float>  tlsListenerGainBuf;
static thread_local std::vector<float*> tlsListenerGainPtrs;
static void listenerScratchWarm(int blockSize) {
    const size_t n = (size_t)std::max(1, blockSize) * HUB_MAX_CHANNELS_PER_PEER;
    if (tlsListenerZeroBuf.size()  < n) tlsListenerZeroBuf.assign(n, 0.0f);
    if (tlsListenerMuteBuf.size()  < n) tlsListenerMuteBuf.assign(n, 0.0f);
    if (tlsListenerGainBuf.size()  < n) tlsListenerGainBuf.resize(n);
    if (tlsListenerZeroPtrs.size() < HUB_MAX_CHANNELS_PER_PEER) tlsListenerZeroPtrs.resize(HUB_MAX_CHANNELS_PER_PEER);
    if (tlsListenerMutePtrs.size() < HUB_MAX_CHANNELS_PER_PEER) tlsListenerMutePtrs.resize(HUB_MAX_CHANNELS_PER_PEER);
    if (tlsListenerGainPtrs.size() < HUB_MAX_CHANNELS_PER_PEER) tlsListenerGainPtrs.resize(HUB_MAX_CHANNELS_PER_PEER);
}

// Hub-wide send-failure counter for the [HUB-PACE] window (send_err=). Error path only; printed and
// reset by statsWriterThread. File-static because the send impls are free functions.
static std::atomic<uint64_t> gHubSendErrors{0};

// Byte counters count what is on the wire: UDP payload + IP and UDP headers (IPv4 28, IPv6 48), as the player does.
static inline int64_t hub_ip_udp_header_bytes(int family) { return family == AF_INET6 ? 48 : 28; }

// The one place every datagram to a peer leaves the hub (bare sends, bundle flushes, AOO replies).
// If the endpoint owns a connect()ed socket, send() on it: no per-datagram route/address lookup in
// the kernel. Otherwise sendto on the shared socket. A failed send() is not retried via sendto
// (same peer, same outcome, and it would double the syscalls of a dead peer).
// RT: one acquire load on the success path (fd and sockaddr come from the same immutable HubDest,
// see HubEndpoint::dest); the error path adds two relaxed RMWs and a relaxed store, with no log,
// lock or allocation, so ECONNREFUSED storms from a vanished peer cost only the failed syscall
// until peer-timeout removes the peer.
// Test aid (SbTxHold.h), off unless SB_TEST_TXHOLD is set in the environment or the hub's taps file.
static std::string hub_tap_str(const char* name, const char* def);
static int hub_tap_int(const char* name, int def);
static SbTxHold& hub_txhold() {
    static SbTxHold h;
    static const bool ready = (h.configure(hub_tap_str("SB_TEST_TXHOLD", "").c_str()), true);
    (void) ready;
    return h;
}
static inline int32_t hub_send_bare_now(HubEndpoint* ep, const char* data, int32_t size);
static inline int32_t hub_send_bare(HubEndpoint* ep, const char* data, int32_t size) {
    static const bool hold = hub_txhold().on();
    if (hold) {
        // A held datagram can outlive its peer: it carries the address and goes out on the shared socket.
        const HubDest* d = ep->dest.load(std::memory_order_acquire);
        const int fd = ep->socketFd;
        const struct sockaddr_storage addr = d->addr;
        const socklen_t len = d->addrlen;
        ep->sentBytes += size + hub_ip_udp_header_bytes(addr.ss_family);
        return (int32_t) hub_txhold().send(data, (int) size, [fd, addr, len](const char* p, int n) {
            return (int) ::sendto(fd, p, (size_t) n, 0, (const struct sockaddr*) &addr, len);
        });
    }
    return hub_send_bare_now(ep, data, size);
}
static inline int32_t hub_send_bare_now(HubEndpoint* ep, const char* data, int32_t size) {
    const HubDest* d = ep->dest.load(std::memory_order_acquire);
    ssize_t result = d->connFd >= 0
        ? ::send(d->connFd, data, (size_t)size, 0)
        : ::sendto(ep->socketFd, data, (size_t)size, 0,
                   (const struct sockaddr*)&d->addr, d->addrlen);
    if (result > 0) {
        ep->sentBytes += result + hub_ip_udp_header_bytes(d->addr.ss_family);
    } else if (result < 0) {
        ep->lastErrno.store(hub_sockerr(), std::memory_order_relaxed);
        ep->sendErrors.fetch_add(1, std::memory_order_relaxed);
        gHubSendErrors.fetch_add(1, std::memory_order_relaxed);
    }
    return (int32_t)result;
}

// Emit whatever the builder holds: 0 msgs -> nothing; 1 msg -> bare; ≥2 -> one "#bundle" datagram.
// Emitter thread only (pacer under --send-pace, the owning listener thread under --cut-through).
static void hub_bundle_flush(HubBundleBuilder* b) {
    if (b->count == 0) return;
    if (b->count == 1) {
        // single message: strip bundle header + its size prefix, send as-is
        const int off = HubBundleBuilder::kHeader + 4;
        hub_send_bare(b->ep, b->buf + off, b->used - off);
    } else {
        hub_send_bare(b->ep, b->buf, b->used);
        b->statBundles++;
        b->statMsgsInBundles += (uint64_t)b->count;
    }
    b->statDatagrams++;
    b->used = HubBundleBuilder::kHeader;
    b->count = 0;
}

// Stage one message. Never splits: if it cannot fit after a flush (larger
// than cap - header - 4, e.g. an oversized cap-vs-packetsize config), it
// goes out bare after flushing what was pending, so ordering is preserved.
static inline int32_t hub_bundle_append(HubBundleBuilder* b, const char* data, int32_t size) {
    b->statMsgs++;
    if (size + 4 > b->cap - HubBundleBuilder::kHeader) {
        hub_bundle_flush(b);
        b->statDatagrams++;
        return hub_send_bare(b->ep, data, size);
    }
    if (b->used + 4 + size > b->cap) {
        hub_bundle_flush(b);   // full: emit, then this message starts the next bundle
    }
    const uint32_t be = htonl((uint32_t)size);
    memcpy(b->buf + b->used, &be, 4);
    memcpy(b->buf + b->used + 4, data, (size_t)size);
    b->used += 4 + size;
    b->count++;
    return size;   // aoo::endpoint::send ignores the return; report "sent"
}

// Destination check for the packing fast path: the builder belongs to ONE
// listener and we pack only datagrams addressed to that listener. AOO hands
// us the sink's endpoint pointer (the listener's persistentEndpoint, whose
// sockaddr is the listener's address), so pointer identity is the fast
// answer; a different HubEndpoint object carrying the same sockaddr (the
// stack endpoints used on control paths) is compared byte-wise as a fallback.
static inline bool hub_bundle_same_dest(const HubBundleBuilder* b, const HubEndpoint* ep) {
    if (b->ep == ep) return true;
    const HubDest* bd = b->ep->dest.load(std::memory_order_acquire);
    const HubDest* ed = ep->dest.load(std::memory_order_acquire);
    return b->ep->socketFd == ep->socketFd
        && bd->addrlen == ed->addrlen
        && memcmp(&bd->addr, &ed->addr, (size_t)ed->addrlen) == 0;
}

static int32_t hub_endpoint_send_impl(void* user, const char* data, int32_t size) {
    auto* ep = static_cast<HubEndpoint*>(user);
    if (ep->socketFd < 0) return -1;
    // Inside a pacer slot, same destination: pack instead of sendto. Anything else (other destination,
    // other thread) is sent directly.
    if (HubBundleBuilder* b = tlsPacerBundle; b != nullptr && size > 0 && hub_bundle_same_dest(b, ep)) {
        return hub_bundle_append(b, data, size);
    }
    return hub_send_bare(ep, data, size);
}

// The control client's datagrams are not held by the test aid.
static int32_t hub_client_send_impl(void* user, const char* data, int32_t size, void* raddr) {
    auto* ep = static_cast<HubEndpoint*>(user);
    if (ep->socketFd < 0) return -1;
    const struct sockaddr* addr = (const struct sockaddr*)raddr;
    socklen_t len = (addr->sa_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    ssize_t result = ::sendto(ep->socketFd, data, (size_t)size, 0, addr, len);
    if (result > 0) ep->sentBytes += result + hub_ip_udp_header_bytes(addr->sa_family);
    return (int32_t)result;
}

SonobusHubServer::SonobusHubServer() {
    (void) hub_txhold();   // read the switch here, not on a send thread
    // The pacer's raw handle starts on the
    // initial (empty, gen 0) snapshot owned by mPeerSnapshot.
    mPacerSnapPtr.store(mPeerSnapshot.get(), std::memory_order_release);
}

SonobusHubServer::~SonobusHubServer() {
    // A destructor is noexcept — anything escaping here is
    // std::terminate → SIGABRT. stop() is a complete, idempotent teardown
    // (never-started / partially-started included, see there); the catch is a
    // last-line guard so a failed start() can never turn into a crash report.
    try {
        stop();
    } catch (const std::exception& e) {
        std::cerr << "[HUB] teardown exception ignored: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "[HUB] teardown exception ignored (non-std)\n";
    }
}

// Advertised-address resolution.
// A launch without a script points the hub's own AOO client at its built-in server over loopback
// (resolveServerEndpoint -> 127.0.0.1). The AOO library then derives both addresses it advertises
// in LOGIN from that loopback path: local = getsockname() of the TCP socket (client.cpp try_connect)
// = 127.0.0.1, public = the server's UDP reply of the observed source (server.cpp handle_udp_message)
// = 127.0.0.1:11000. The server's LAN classifier (server.cpp on_user_joined_group) then fails
// is_lan_address(local) and every player, LAN or WAN, is told to reach the hub at 127.0.0.1.
// So the hub derives both from what the machine knows: the LAN address from the interface inside
// the configured LAN subnet, the WAN address from one STUN binding request. Control path only
// (start(), before the signaling server exists); nothing on the audio thread.
#if !defined(_WIN32)
#include <ifaddrs.h>
#include <net/if.h>    // IFF_UP / IFF_LOOPBACK
#endif
#include <random>

namespace {

bool hub_host_is_loopback(const std::string& host) {
    return host == "localhost" || host == "::1" || host.rfind("127.", 0) == 0;
}

// Name and kind of the adapter that carries `ip`, for the start of the log, e.g.
// Ethernet "Ethernet 2" (Intel I225-V), 1000 Mbit/s. Empty when it cannot be told. Start-up only.
std::string hub_adapter_text(const std::string& ip) {
    struct in_addr want {};
    if (inet_pton(AF_INET, ip.c_str(), &want) != 1) return {};
#if defined(_WIN32)
    ULONG len = 16 * 1024;
    std::string buf;
    DWORD rc = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 3 && rc == ERROR_BUFFER_OVERFLOW; ++tries) {
        buf.resize(len);
        rc = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                    (IP_ADAPTER_ADDRESSES*) &buf[0], &len);
    }
    if (rc != NO_ERROR) return {};
    auto utf8 = [](const wchar_t* w) {
        std::string s;
        if (!w) return s;
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);   // counts the end mark
        if (n <= 1) return s;
        s.resize((size_t) n);
        ::WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
        s.resize((size_t) n - 1);
        return s;
    };
    for (auto* a = (IP_ADAPTER_ADDRESSES*) &buf[0]; a; a = a->Next) {
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            if (((const struct sockaddr_in*) u->Address.lpSockaddr)->sin_addr.s_addr != want.s_addr) continue;
            std::string t = a->IfType == IF_TYPE_IEEE80211 ? "Wi-Fi" : a->IfType == IF_TYPE_ETHERNET_CSMACD ? "Ethernet" : "Adapter";
            t += " \"" + utf8(a->FriendlyName) + "\" (" + utf8(a->Description) + ")";
            const unsigned long long bps = (unsigned long long) a->TransmitLinkSpeed;
            if (bps >= 1000000ULL && bps < 1000000000000ULL) t += ", " + std::to_string(bps / 1000000ULL) + " Mbit/s";
            return t;
        }
    }
    return {};
#else
    std::string name;
    struct ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return {};
    for (auto* ifa = list; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET || !ifa->ifa_name) continue;
        if (reinterpret_cast<const struct sockaddr_in*>(ifa->ifa_addr)->sin_addr.s_addr == want.s_addr) { name = ifa->ifa_name; break; }
    }
    freeifaddrs(list);
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos) return {};
  #if defined(__APPLE__)
    // networksetup pairs each port name ("Ethernet", "Wi-Fi") with its device ("en0").
    std::string ports, port;
    if (FILE* f = ::popen("/usr/sbin/networksetup -listallhardwareports 2>/dev/null", "r")) { char b[512]; while (fgets(b, sizeof(b), f)) ports += b; ::pclose(f); }
    std::istringstream in(ports);
    std::string line, last;
    while (std::getline(in, line)) {
        if (line.rfind("Hardware Port: ", 0) == 0) last = line.substr(15);
        else if (line == "Device: " + name) { port = last; break; }
    }
    if (port.empty()) return "Adapter " + name;
    const bool wifi = port.find("Wi-Fi") != std::string::npos || port.find("AirPort") != std::string::npos;
    const bool wired = port.find("Ethernet") != std::string::npos || port.find("LAN") != std::string::npos;
    return std::string(wifi ? "Wi-Fi" : wired ? "Ethernet" : "Adapter") + " \"" + port + "\" (" + name + ")";
  #else
    struct stat st;
    const std::string base = "/sys/class/net/" + name;
    std::string t = std::string(::stat((base + "/wireless").c_str(), &st) == 0 ? "Wi-Fi" : "Ethernet") + " " + name;
    if (FILE* f = fopen((base + "/speed").c_str(), "r")) {
        int mbit = 0;
        if (fscanf(f, "%d", &mbit) == 1 && mbit > 0) t += ", " + std::to_string(mbit) + " Mbit/s";
        fclose(f);
    }
    return t;
  #endif
#endif
}

// One RFC 5389 STUN Binding request from a throw-away UDP socket; returns the
// reflexive (public) IPv4 in `ip`. Bounded by timeoutMs per attempt.
bool hub_stun_public_ipv4(const char* host, int port, int timeoutMs, std::string& ip, std::string& err) {
    ip.clear(); err.clear();
    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo* res = nullptr;
    const std::string portStr = std::to_string(port);
    if (int rc = getaddrinfo(host, portStr.c_str(), &hints, &res); rc != 0 || !res) {
        err = std::string("resolve: ") + (rc != 0 ? gai_strerror(rc) : "no address");
        return false;
    }
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) { freeaddrinfo(res); err = std::string("socket: ") + strerror(hub_sockerr()); return false; }

    uint8_t req[20] = {0};
    req[0] = 0x00; req[1] = 0x01;                 // Binding Request
    req[2] = 0x00; req[3] = 0x00;                 // length 0
    req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4; req[7] = 0x42;   // magic cookie
    std::random_device rd;
    for (int i = 8; i < 20; ++i) req[i] = (uint8_t)rd();

    bool ok = false;
    if (::sendto(s, req, sizeof(req), 0, res->ai_addr, res->ai_addrlen) == (ssize_t)sizeof(req)) {
        struct pollfd pfd { s, POLLIN, 0 };
        if (::poll(&pfd, 1, timeoutMs) > 0 && (pfd.revents & POLLIN)) {
            uint8_t rsp[576];
            ssize_t n = ::recv(s, rsp, sizeof(rsp), 0);
            if (n >= 20 && rsp[0] == 0x01 && rsp[1] == 0x01 && memcmp(rsp + 4, req + 4, 16) == 0) {
                const size_t mlen = std::min<size_t>((size_t)n, 20 + ((size_t)rsp[2] << 8 | rsp[3]));
                std::string plain;
                for (size_t off = 20; off + 4 <= mlen;) {
                    const uint16_t type = (uint16_t)(rsp[off] << 8 | rsp[off + 1]);
                    const uint16_t alen = (uint16_t)(rsp[off + 2] << 8 | rsp[off + 3]);
                    const uint8_t* v = rsp + off + 4;
                    if (off + 4 + alen > mlen) break;
                    if ((type == 0x0020 || type == 0x0001) && alen >= 8 && v[1] == 0x01) {   // (XOR-)MAPPED-ADDRESS, IPv4
                        uint8_t a[4] = { v[4], v[5], v[6], v[7] };
                        if (type == 0x0020) for (int i = 0; i < 4; ++i) a[i] ^= req[4 + i];
                        char buf[INET_ADDRSTRLEN] = {0};
                        inet_ntop(AF_INET, a, buf, sizeof(buf));
                        if (type == 0x0020) { ip = buf; ok = true; break; }
                        plain = buf;
                    }
                    off += 4 + ((alen + 3u) & ~3u);
                }
                if (!ok && !plain.empty()) { ip = plain; ok = true; }
                if (!ok) err = "reply without a mapped address";
            } else {
                err = n < 0 ? std::string("recv: ") + strerror(hub_sockerr()) : "unexpected reply";
            }
        } else {
            err = "timeout";
        }
    } else {
        err = std::string("send: ") + strerror(hub_sockerr());
    }
    hub_close(s);
    freeaddrinfo(res);
    return ok;
}

} // namespace

static int64_t hub_steady_ms() {
    return (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
extern "C" void aoo_sb_set_hub_public(const char* ip, int port);
// While the public address is not known: how long after a start or a network change outside players are only sent
// away to try again (the player does so by itself). After that they are told why they cannot join.
static constexpr int64_t kPublicQuietMs = 120000;

// Fill mAdvertisedLanHost / mAdvertisedPublicHost(+Port) for this start().
// Only acts when the hub's own client reaches the signaling server over loopback; a script launch
// that dials the public IP (or an external server) keeps the library's NAT-observed values.
void SonobusHubServer::resolveAdvertisedAddresses(const std::string& aooServerHost) {
    { std::lock_guard<std::mutex> l(mPublicMutex); mAdvertisedPublicHost.clear(); mAdvertisedPublicPort = 0; mPublicIp.clear(); }
    mPublicUnknown.store(false);
    mPublicLookup.reset();
    mPublicByName = mPublicSaid = false;
    mPublicTries = 0;
    mPublicAskMs = 0;   // no server thread yet
    mPublicLanGen = mLanGen.load();
    mPublicNextMs = hub_steady_ms() + 5000;
    mPublicQuietUntilMs.store(hub_steady_ms() + kPublicQuietMs);
    if (!hub_host_is_loopback(aooServerHost)) {
        std::cout << "[HUB] Advertised addresses: signaling via " << aooServerHost
                  << " — using the server's observed public address and this connection's local address (no override)\n";
        return;
    }
    // The LAN address was chosen by lanRefresh() just before this call.
    const std::string lanHost = advertisedLanHost();
    if (lanHost.empty()) {
        std::cerr << "[HUB] WARNING: no IPv4 interface found for the LAN address — same-LAN players will be told 127.0.0.1\n";
    } else {
        std::cout << "[HUB] Advertised LAN address: " << lanHost << ":" << mLocalPort << "\n";
        if (const std::string adapter = hub_adapter_text(lanHost); !adapter.empty())
            std::cout << "[HUB] Network adapter: " + adapter + (adapter.rfind("Wi-Fi", 0) == 0 ? " - a hub belongs on a network cable" : "") + "\n";
    }
    if (!mPublicAddressHost.empty()) std::cout << "[HUB] Advertised public address: " << mPublicAddressHost << " (settings: public_address)\n";
    // Three rounds, a second apart: a network that is still coming up gets a few seconds. A resolver that does not
    // answer must not hold the stage up for the players on this network: the watch thread takes over (publicTick).
    publicLookup(3, true);
    for (int i = 0; i < 160 && !publicTake(true); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (mPublicLookup) publicFailed("no answer yet");
}

// An address players on other computers can use: not this computer's own, not unspecified, self-assigned or multicast.
static bool hub_public_usable(uint32_t ip) {
    return (ip >> 24) != 0 && (ip >> 24) != 127 && (ip >> 16) != 0xA9FE && (ip >> 28) < 0xE;
}

// Start a look for the address outside players are given: the public_address setting, else (withStun) what a STUN
// server sees. On a thread of its own that touches nothing of the hub, because a resolver can block for a long time.
void SonobusHubServer::publicLookup(int rounds, bool withStun) {
    auto job = std::make_shared<PublicLookup>();
    mPublicLookup = job;
    std::thread([job, rounds, withStun, name = mPublicAddressHost]() {
        static const struct { const char* host; int port; } kStun[] = {
            { "stun.l.google.com", 19302 }, { "stun.cloudflare.com", 3478 },
        };
        std::vector<std::string> ips;
        std::string via, why;
        bool byName = false;
        for (int round = 0; round < rounds && ips.empty(); ++round) {
            if (round > 0) std::this_thread::sleep_for(std::chrono::seconds(1));
            why.clear();
            if (!name.empty()) {
                struct addrinfo hints {}; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
                struct addrinfo* res = nullptr;
                const int rc = getaddrinfo(name.c_str(), nullptr, &hints, &res);
                why = rc != 0 ? gai_strerror(rc) : "no address";
                for (auto* r = rc == 0 ? res : nullptr; r; r = r->ai_next) {
                    char numeric[INET_ADDRSTRLEN] = {};
                    const struct in_addr ip = ((struct sockaddr_in*)r->ai_addr)->sin_addr;
                    if (!inet_ntop(AF_INET, &ip, numeric, sizeof(numeric))) continue;
                    if (hub_public_usable(ntohl(ip.s_addr))) ips.push_back(numeric);
                    else why = std::string("it points to ") + numeric + ", which no other computer can use";
                }
                if (rc == 0 && res) freeaddrinfo(res);
                byName = !ips.empty();
            }
            for (size_t k = 0; withStun && ips.empty() && k < sizeof(kStun) / sizeof(kStun[0]); ++k) {
                std::string ip, err;
                struct in_addr a {};
                if (hub_stun_public_ipv4(kStun[k].host, kStun[k].port, 800, ip, err) && inet_pton(AF_INET, ip.c_str(), &a) == 1
                    && hub_public_usable(ntohl(a.s_addr))) { ips.push_back(ip); via = std::string("STUN ") + kStun[k].host; }
                else if (name.empty()) why += (why.empty() ? "" : "; ") + std::string("STUN ") + kStun[k].host + ": " + err;
            }
        }
        std::lock_guard<std::mutex> l(job->m);
        job->ips = std::move(ips); job->via = std::move(via); job->why = std::move(why); job->byName = byName;
        job->done = true;
    }).detach();
}

// Take the result of a finished look; false while it still runs. start() first, then only the watch thread.
bool SonobusHubServer::publicTake(bool atStart) {
    if (!mPublicLookup) return true;
    std::vector<std::string> ips;
    std::string via, why;
    bool byName = false;
    {
        std::lock_guard<std::mutex> l(mPublicLookup->m);
        if (!mPublicLookup->done) return false;
        ips = mPublicLookup->ips; via = mPublicLookup->via; why = mPublicLookup->why; byName = mPublicLookup->byName;
    }
    mPublicLookup.reset();
    if (mPublicByName && !byName) return true;   // a later look at a name that failed: its last address stays
    if (ips.empty()) { publicFailed(why); mPublicFails.fetch_add(1); return true; }
    const std::string was = publicIp();
    // A name with several addresses keeps the one in use for as long as it is among them.
    const std::string ip = std::find(ips.begin(), ips.end(), was) != ips.end() ? was : ips.front();
    const bool named = !mPublicAddressHost.empty();
    const int port = named && mPublicAddressPort > 0 ? mPublicAddressPort : mLocalPort;   // the router's forward of the hub UDP port
    const bool nameFound = byName && !mPublicByName;
    mPublicByName = byName;
    {
        std::lock_guard<std::mutex> l(mPublicMutex);
        mPublicIp = ip;
        if (!named) { mAdvertisedPublicHost = ip; mAdvertisedPublicPort = port; }
    }
    mPublicUnknown.store(false);
    if (atStart) {
        if (!named) std::cout << "[HUB] Advertised public address: " << ip << ":" << port << " (" << via << ")\n";
    } else if (ip != was) {
        if (mRunLocalServer) aoo_sb_set_hub_public(ip.c_str(), port);
        refreshGatewayAndHint(false);
        mPortCheckRequested.store(true, std::memory_order_relaxed);
        std::cout << "[HUB-PUBLIC] public address found: " << ip << ":" << port << " (" << (byName ? mPublicAddressHost : via) << ")"
                  << (was.empty() ? "" : ", was " + was) << ". Players who join from now on are given it" << std::endl;
    } else if (nameFound) {
        std::cout << "[HUB-PUBLIC] public_address '" << mPublicAddressHost << "' is found now: " << ip << ", as before" << std::endl;
    }
    if (named && !byName && !mPublicSaid) {
        mPublicSaid = true;
        std::cerr << "[HUB-PUBLIC] WARNING: public_address '" << mPublicAddressHost << "' cannot be looked up (" << why << "). Players outside this "
                     "network are given " << ip << " (" << via << ") until it can; the hub keeps trying" << std::endl;
    }
    return true;
}

void SonobusHubServer::publicFailed(const std::string& why) {
    if (!publicIp().empty()) return;
    mPublicUnknown.store(true);
    if (mPublicSaid) return;
    mPublicSaid = true;
    std::cerr << "[HUB-PUBLIC] WARNING: public address unknown: "
              << (mPublicAddressHost.empty() ? std::string("no answer from outside") : "public_address '" + mPublicAddressHost + "' cannot be looked up")
              << " (" << why << "). Players outside this network cannot join until it is known; the hub keeps trying. "
                 "Check the internet connection" << (mPublicAddressHost.empty() ? ", or set 'Public address' in Settings (public_address)" : "") << std::endl;
}

// Watch thread, five times a second. While the address is not known: a look every 5 s for two minutes, then every
// 30 s, and at once when the network changes. A name that was found is looked up again every 5 minutes (its address can move).
void SonobusHubServer::publicTick() {
    if (!publicTake(false)) return;
    struct in_addr a {};
    const bool isName = !mPublicAddressHost.empty() && inet_pton(AF_INET, mPublicAddressHost.c_str(), &a) != 1;
    const bool open = isName ? !mPublicByName : mPublicUnknown.load();
    const int64_t now = hub_steady_ms();
    // A player from outside is here, so the network is up: look now, not at the next turn.
    if (mPublicAsked.exchange(false) && open && now - mPublicLastMs >= 1000) { lanRefresh("a player joined"); mPublicNextMs = now; }
    if (const int gen = mLanGen.load(); gen != mPublicLanGen) {
        mPublicLanGen = gen;
        if (open) { mPublicTries = 0; mPublicNextMs = now; mPublicQuietUntilMs.store(now + kPublicQuietMs); }
    }
    if ((!open && !isName) || now < mPublicNextMs) return;
    mPublicLastMs = now;
    mPublicNextMs = now + (!open ? 300000 : mPublicTries++ < 24 ? 5000 : 30000);
    publicLookup(1, mPublicUnknown.load());
}

// Port check.
// Does the router forward this hub's ports? A hub cannot test that from inside its own network, so it asks
// a hub outside (the helper, default the original project hub) to reach back. The request goes out from a
// throw-away UDP socket, so no NAT mapping exists on the real ports; the helper then
//   - sends /sb/fwprobe/ping from fresh sockets to <our public IP>:udp_port and :server_port (UDP),
//   - tries a TCP connect to <our public IP>:server_port,
//   - answers /sb/fwprobe/result (TCP outcome) from its hub socket to the request's source.
// We count the pings that arrive on the hub socket (recv thread) and on the signaling server's UDP socket
// (aoo server hook). Control path only. Runs at start; re-runs every 5 minutes until every port passes.
extern "C" uint32_t aoo_sb_fwprobe_server_hits();
extern "C" void aoo_sb_set_group_policy(const char* name, const char* pwd);   
extern "C" void aoo_sb_set_hub_member(const char* name, const char* pwd);

static bool hub_resolve_ipv4(const std::string& host, struct in_addr& out) {
    if (inet_pton(AF_INET, host.c_str(), &out) == 1) return true;
    struct addrinfo hints {}; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    out = ((struct sockaddr_in*)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}

// The required ports an outside probe found closed, e.g. "UDP 12999"; empty = none.
static std::string hub_closed_required_ports(bool tcpOk, bool udpOk, int serverPort) {
    if (tcpOk && udpOk) return {};
    return std::string(!tcpOk && !udpOk ? "TCP and UDP " : !tcpOk ? "TCP " : "UDP ") + std::to_string(serverPort);
}

// Follows "UDP <audio port> BLOCKED" when only the audio port is closed from outside.
static std::string hub_audio_port_blocked_note(int serverPort) {
    return ": most players still connect, but players behind strict routers may not hear or be heard. Forward it like " + std::to_string(serverPort) + ".";
}

// Local wall-clock time for log lines.
static std::string hub_clock_stamp() {
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    struct tm lt; localtime_r(&t, &lt);
    char stamp[32]; strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &lt);
    return stamp;
}

bool SonobusHubServer::portCheckViaHelper(std::string& text, int& state, bool& answered) {
    // 'answered' = the checker gave a verdict (pass/fail/self); false = unreachable / no reply,
    // so the caller can fall back to a connected WAN player instead of showing the no-answer text.
    answered = false;
    const auto colon = mPortCheckHelper.rfind(':');
    const std::string hHost = colon == std::string::npos ? mPortCheckHelper : mPortCheckHelper.substr(0, colon);
    const int hPort = colon == std::string::npos ? 11000 : std::atoi(mPortCheckHelper.c_str() + colon + 1);
    struct in_addr helperIp {};
    if (hHost.empty() || hPort <= 0 || !hub_resolve_ipv4(hHost, helperIp)) {
        text = "Port check: the port checker could not be resolved"; state = 2; return false;   // Never show the checker's address
    }
    // This hub IS the checker (same public IP): a self-probe would only test the router's hairpin.
    const std::string ourPublic = publicIp();
    struct in_addr ourIp {};
    if (!ourPublic.empty() && hub_resolve_ipv4(ourPublic, ourIp) && ourIp.s_addr == helperIp.s_addr) {
        text = "Port check: this hub is the port checker for others"; state = 3; answered = true; return true;   
    }
    std::random_device rd;
    const int64_t token = ((int64_t)rd() << 31) ^ (int64_t)rd() ^ 0x5b0b05;
    mPortCheckToken.store(token, std::memory_order_relaxed);
    const uint32_t a0 = mPortProbeAudioHits.load(std::memory_order_relaxed);
    const uint32_t s0 = aoo_sb_fwprobe_server_hits();

    int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { text = "Port check: no socket"; state = 2; return false; }
    struct timeval tv { 0, 250000 }; setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in hAddr {}; hAddr.sin_family = AF_INET; hAddr.sin_port = htons((uint16_t)hPort); hAddr.sin_addr = helperIp;
    char obuf[256];
    osc::OutboundPacketStream req(obuf, sizeof(obuf));
    req << osc::BeginMessage("/sb/fwprobe/req") << (osc::int64)token << (int32_t)mLocalPort << (int32_t)mLocalServerPort << osc::EndMessage;
    int tcpOk = -1;
    for (int attempt = 0; attempt < 3 && tcpOk < 0 && mRunning.load(); ++attempt) {
        ::sendto(sock, req.Data(), req.Size(), 0, (struct sockaddr*)&hAddr, sizeof(hAddr));
        for (int w = 0; w < 16 && tcpOk < 0 && mRunning.load(); ++w) {   // up to 4 s per attempt (the helper's TCP try is <= 2 s)
            char rbuf[512];
            ssize_t rn = ::recv(sock, rbuf, sizeof(rbuf), 0);
            if (rn <= 0) continue;
            try {
                osc::ReceivedPacket pk(rbuf, (osc::osc_bundle_element_size_t)rn);
                if (!pk.IsMessage()) continue;
                osc::ReceivedMessage m(pk);
                if (std::strcmp(m.AddressPattern(), "/sb/fwprobe/result") != 0) continue;
                auto it = m.ArgumentsBegin();
                if (it->AsInt64() != token) continue;
                ++it; tcpOk = it->AsInt32();
            } catch (...) {}
        }
    }
    hub_close(sock);
    if (mRunning.load()) std::this_thread::sleep_for(std::chrono::milliseconds(400));   // late pings
    const bool udpAudio = mPortProbeAudioHits.load(std::memory_order_relaxed) != a0;
    const bool udpServer = aoo_sb_fwprobe_server_hits() != s0;
    if (tcpOk < 0) {
        text = "Port check: no answer from the port checker - try again later";   // Never show the checker's address
        state = 2; return false;
    }
    answered = true;   // A verdict arrived (pass or fail)
    auto mark = [](bool ok) { return std::string(ok ? "OK" : "BLOCKED"); };
    text = "Port check: TCP " + std::to_string(mLocalServerPort) + " " + mark(tcpOk == 1)
         + "   UDP " + std::to_string(mLocalServerPort) + " " + mark(udpServer)
         + "   UDP " + std::to_string(mLocalPort) + " " + mark(udpAudio);
    // server_port (TCP+UDP) is required for outside players. udp_port is optional: players usually get in by
    // hole punching, but forwarding it helps players behind strict routers.
    const bool required = tcpOk == 1 && udpServer;
    mPortFailScratch = hub_closed_required_ports(tcpOk == 1, udpServer, mLocalServerPort);
    mPortOptScratch = udpAudio ? std::string() : "UDP " + std::to_string(mLocalPort);
    const std::string lanHost = advertisedLanHost();
    const std::string lan = lanHost.empty() ? std::string("this Mac") : lanHost;
    if (!required) text += "   - open TCP+UDP " + std::to_string(mLocalServerPort) + " in your router, forwarded to " + lan + ", or in your cloud firewall";
    else if (!udpAudio) text += hub_audio_port_blocked_note(mLocalServerPort);
    state = !required ? 2 : udpAudio ? 1 : 4;
    return required;   // stop once the required ports pass (re-check every 5 min only while they fail)
}

// ─── port check without the single-hub dependency ──────────────────────────────────────────────
// LOCAL tier: are the sockets bound and does the HOST firewall let the ports in? (ufw / iptables on Linux, the
// application firewall on macOS). This cannot see the router, so it is only half the answer.
static std::string hub_run_cmd(const char* cmd) {
    std::string out;
    if (FILE* f = ::popen(cmd, "r")) { char b[512]; while (fgets(b, sizeof(b), f)) out += b; ::pclose(f); }
    return out;
}
std::string SonobusHubServer::localPortCheckText() const {
    const int sp = mLocalServerPort, up = mLocalPort;
    std::string t = "Local: listening on TCP+UDP " + std::to_string(sp) + " and UDP " + std::to_string(up) + "; firewall: ";
#if defined(__APPLE__)
    const std::string fw = hub_run_cmd("/usr/libexec/ApplicationFirewall/socketfilterfw --getglobalstate 2>/dev/null");
    if (fw.find("disabled") != std::string::npos) t += "macOS firewall off";
    else if (fw.find("enabled") != std::string::npos) t += "macOS firewall ON (allow the hub when macOS asks)";
    else t += "not inspected";
#elif defined(_WIN32)
    t += sb_hub_gui::hub_rename::firewallText();
#else
    const std::string ufw = hub_run_cmd("ufw status 2>/dev/null");
    auto ufwAllows = [&](int port, const char* proto) {
        std::istringstream in(ufw); std::string line;
        const std::string p1 = std::to_string(port) + "/" + proto, p2 = std::to_string(port) + " ";
        while (std::getline(in, line))
            if (line.find("ALLOW") != std::string::npos && (line.rfind(p1, 0) == 0 || line.rfind(p2, 0) == 0)) return true;
        return false;
    };
    if (ufw.find("Status: active") != std::string::npos) {
        std::string blocked;
        if (!ufwAllows(sp, "tcp")) blocked += " " + std::to_string(sp) + "/tcp";
        if (!ufwAllows(sp, "udp")) blocked += " " + std::to_string(sp) + "/udp";
        if (!ufwAllows(up, "udp")) blocked += " " + std::to_string(up) + "/udp";
        t += blocked.empty() ? "ufw allows all three" : "ufw BLOCKS" + blocked + " (ufw allow <port>/<proto>)";
    } else if (ufw.find("Status: inactive") != std::string::npos) {
        t += "ufw inactive (open)";
    } else {
        const std::string ipt = hub_run_cmd("iptables -S INPUT 2>/dev/null");
        if (ipt.empty()) t += "none found (open)";
        else if (ipt.find("-P INPUT DROP") == std::string::npos && ipt.find("-j DROP") == std::string::npos && ipt.find("-j REJECT") == std::string::npos) t += "iptables accepts (open)";
        else {
            std::string blocked;
            auto allows = [&](int port, const char* proto) {
                return ipt.find(std::string("-p ") + proto) != std::string::npos && ipt.find("--dport " + std::to_string(port)) != std::string::npos && ipt.find("-j ACCEPT") != std::string::npos;
            };
            if (!allows(sp, "tcp")) blocked += " " + std::to_string(sp) + "/tcp";
            if (!allows(sp, "udp")) blocked += " " + std::to_string(sp) + "/udp";
            if (!allows(up, "udp")) blocked += " " + std::to_string(up) + "/udp";
            t += blocked.empty() ? "iptables allows all three" : "iptables may BLOCK" + blocked;
        }
    }
#endif
    return t;
}

// EXTERNAL tier, player-assisted: ask one connected WAN player to probe us from outside (fresh UDP sockets to our
// udp_port and server_port, a TCP connect to server_port) and answer /sb/fwprobe/result to the hub socket. The
// request goes out on the hub socket (the player's NAT only lets that endpoint back in). Clients that do not
// implement this never answer: after 5 s the caller tries the next player.
bool SonobusHubServer::portCheckViaPlayer(const std::string& user, const std::string& ip, int port, std::string& text, int& state, bool& answered) {
    answered = false;
    struct sockaddr_in to {}; to.sin_family = AF_INET; to.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip.c_str(), &to.sin_addr) != 1 || mSocket < 0) return false;
    std::random_device rd;
    const int64_t token = ((int64_t)rd() << 31) ^ (int64_t)rd() ^ 0x5b0b05;
    mPortProbeResultTcp.store(-1, std::memory_order_relaxed);
    mPortProbeResultToken.store(0, std::memory_order_relaxed);
    mPortCheckToken.store(token, std::memory_order_relaxed);
    const uint32_t a0 = mPortProbeAudioHits.load(std::memory_order_relaxed);
    const uint32_t s0 = aoo_sb_fwprobe_server_hits();
    char obuf[256];
    osc::OutboundPacketStream req(obuf, sizeof(obuf));
    req << osc::BeginMessage("/sb/fwprobe/req") << (osc::int64)token << (int32_t)mLocalPort << (int32_t)mLocalServerPort << osc::EndMessage;
    for (int attempt = 0; attempt < 2 && mRunning.load(); ++attempt) {
        ::sendto(mSocket, req.Data(), req.Size(), 0, (const struct sockaddr*)&to, sizeof(to));
        for (int w = 0; w < 25 && mRunning.load(); ++w) {   // 2.5 s per attempt (the player's TCP try is <= 2 s)
            if (mPortProbeResultToken.load(std::memory_order_acquire) == token) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (mPortProbeResultToken.load(std::memory_order_acquire) == token) break;
    }
    if (mPortProbeResultToken.load(std::memory_order_acquire) != token) return false;
    answered = true;
    if (mRunning.load()) std::this_thread::sleep_for(std::chrono::milliseconds(400));   // late pings
    const int tcpOk = mPortProbeResultTcp.load(std::memory_order_relaxed);
    const bool udpAudio = mPortProbeAudioHits.load(std::memory_order_relaxed) != a0;
    const bool udpServer = aoo_sb_fwprobe_server_hits() != s0;
    auto mark = [](bool ok) { return std::string(ok ? "OK" : "BLOCKED"); };
    // The time is published as epoch ms (portCheckVerifiedAtMs) and rendered in the VIEWER's local
    // time (browser / Mac GUI) — the cloud hub's clock is UTC.
    { std::lock_guard<std::mutex> lk(mPortCheckMutex);
      mPortCheckVerifiedAtMs = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
    const bool required = tcpOk == 1 && udpServer;
    text = "Port check: TCP " + std::to_string(mLocalServerPort) + " " + mark(tcpOk == 1)
         + "   UDP " + std::to_string(mLocalServerPort) + " " + mark(udpServer)
         + "   UDP " + std::to_string(mLocalPort) + " " + mark(udpAudio)
         + (required && !udpAudio ? hub_audio_port_blocked_note(mLocalServerPort) : std::string())
         + "   (verified from " + user + ")";
    mPortFailScratch = hub_closed_required_ports(tcpOk == 1, udpServer, mLocalServerPort);
    mPortOptScratch = udpAudio ? std::string() : "UDP " + std::to_string(mLocalPort);
    const std::string lanHost = advertisedLanHost();
    const std::string lan = lanHost.empty() ? std::string("this machine") : lanHost;
    if (!required) text += "   - open TCP+UDP " + std::to_string(mLocalServerPort) + " in your router, forwarded to " + lan + ", or in your cloud firewall";
    state = !required ? 2 : udpAudio ? 1 : 4;
    return required;
}

bool SonobusHubServer::portCheckOnce(std::string& text, int& state) {
    { const std::string l = localPortCheckText(); std::lock_guard<std::mutex> lk(mPortCheckMutex); mPortLocalText = l; }
    // The configured outside checker is asked first (it is always there and answers in seconds); a connected WAN
    // player is the fallback when the checker cannot be reached. Blank helper = player-only path. Players that do
    // not answer fall back to the checker when one exists.
    const bool haveHelper = !mPortCheckHelper.empty();
    std::string helperText; int helperState = 0; bool helperAnswered = false; bool helperOk = false;
    if (haveHelper) {
        helperOk = portCheckViaHelper(helperText, helperState, helperAnswered);
        if (helperAnswered) { text = helperText; state = helperState; return helperOk; }
        if (!mRunning.load()) return false;
    }
    const UiSnapshot snap = snapshotForUI();
    int wanPeers = 0;
    for (const auto& p : snap.peers) {
        if (p.isLan || p.userName == mHubUserName || p.ipAddr.empty() || p.port <= 0) continue;
        ++wanPeers;
        bool answered = false;
        const bool ok = portCheckViaPlayer(p.userName, p.ipAddr, p.port, text, state, answered);
        if (answered) return ok;
        if (!mRunning.load()) return false;
    }
    if (haveHelper) { text = helperText; state = helperState; return helperOk; }   // checker unreachable AND no player verdict: show the checker's no-answer text
    text = wanPeers == 0 ? "Port check: waiting for a player outside this network to connect (it will verify the ports)"
                         : "Port check: the connected players did not answer the probe (older client?) - waiting";
    state = 0;
    return false;
}

SonobusHubServer::PortReport SonobusHubServer::portCheckReport() const {
    std::lock_guard<std::mutex> lk(mPortCheckMutex);
    return mPortReport;
}

void SonobusHubServer::portCheckThreadMain() {
    const auto startedAt = std::chrono::steady_clock::now();
    // A file named CHECK in the data folder asks for a check now (the main hub's Check ports on a stage).
    const juce::File checkFile = sb_hub_gui::hub_settings::dataDir().getChildFile("CHECK");
    checkFile.deleteFile();
    for (int i = 0; i < 30 && mRunning.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));   // let the sockets settle
    while (mRunning.load()) {
        { std::lock_guard<std::mutex> lk(mPortCheckMutex); mPortCheckText = "Port check: running..."; mPortCheckState = 0; mPortCheckVerifiedAtMs = 0; }
        std::string text; int state = 0;
        mPortFailScratch.clear();
        mPortOptScratch.clear();
        const bool done = portCheckOnce(text, state);
        if (!mRunning.load()) break;   // cut short by a stop: no verdict
        // Blocked only on a verdict from outside. No answer from the checker is not a verdict.
        const std::string failed = state == 2 ? mPortFailScratch : std::string();
        { std::lock_guard<std::mutex> lk(mPortCheckMutex); mPortCheckText = text; mPortCheckState = state;
          mPortCheckDone = true; mPortCheckBlocked = !failed.empty(); mPortCheckFailed = failed;
          // For the stage directory. "Closed" only on a verdict from outside.
          const bool verdict = state == 1 || state == 4 || !failed.empty();
          mPortReport.checkedS = (int64_t) std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
          // The directory knows states 0 to 3: an audio port closed alone is "open" there, named in the closed list.
          mPortReport.state = state == 2 && failed.empty() ? 0 : state == 4 ? 1 : state;
          mPortReport.closed = failed;
          if (verdict && !mPortOptScratch.empty()) mPortReport.closed += (failed.empty() ? "" : ", ") + mPortOptScratch; }
        mPortCheckRuns.fetch_add(1, std::memory_order_relaxed);
        std::cout << "[HUB-PORTCHECK] " + text + "\n";
        // While the ports fail: again at about 30 s and 90 s after the start (a new stage is checked before its
        // ports are opened), then every 5 minutes.
        const int age = (int) std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - startedAt).count();
        const int waitS = age < 30 ? 30 - age : age < 90 ? 90 - age : 300;
        if (!failed.empty())
            std::cout << "[HUB-PORTCHECK] FAILED: " + failed + " is closed. Players outside this network cannot join, and a listed stage is "
                         "taken off the stage directory until the check passes. Checked again in " + std::to_string(waitS) + " s"
                         + (waitS < 300 ? " (at 30 s and 90 s after the start, then every 5 minutes).\n" : " (every 5 minutes).\n");
        // No answer from the checker is no verdict either way: the same schedule, so a hub that started while the
        // checker could not be reached is checked again soon.
        else if (!done)
            std::cout << "[HUB-PORTCHECK] no verdict yet. Checked again in " + std::to_string(waitS) + " s"
                         + (waitS < 300 ? " (at 30 s and 90 s after the start, then every 5 minutes).\n" : " (every 5 minutes).\n");
        // Stay alive: once the required ports pass we only re-run on request (web page button, window, CHECK
        // file); while they fail, after the wait above or on request.
        for (int i = 0; mRunning.load() && !mPortCheckRequested.exchange(false, std::memory_order_relaxed) && (done || i < waitS); ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (checkFile.existsAsFile()) { checkFile.deleteFile(); std::cout << "[HUB-PORTCHECK] CHECK file found, checking now\n"; break; }
        }
    }
}

// Helper side: another hub asks us to probe it back. One shared, rate-limited routine (one probe every 2 s,
// so we are no amplifier); no hub state is touched, so it is safe from the signaling server's thread too.
// replyFd is a dup() of the socket the request arrived on (the requester's NAT only lets that source back in).
static std::atomic<uint64_t> g_hubProbeLastServeMs{0};
static void hub_serve_port_probe(const struct sockaddr_in to, int64_t token, int udpPort, int serverPort, int replyFd) {
    if (udpPort <= 0 || udpPort > 65535 || serverPort <= 0 || serverPort > 65535) { hub_close(replyFd); return; }
    const uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    uint64_t last = g_hubProbeLastServeMs.load(std::memory_order_relaxed);
    if (now - last < 2000 || !g_hubProbeLastServeMs.compare_exchange_strong(last, now)) { hub_close(replyFd); return; }
    std::thread([to, token, udpPort, serverPort, replyFd]() {
        auto ping = [&](int port, const char* what) {
            int s = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (s < 0) return;
            struct sockaddr_in d = to; d.sin_port = htons((uint16_t)port);
            char b[128]; osc::OutboundPacketStream m(b, sizeof(b));
            m << osc::BeginMessage("/sb/fwprobe/ping") << (osc::int64)token << what << osc::EndMessage;
            for (int i = 0; i < 3; ++i) { ::sendto(s, m.Data(), m.Size(), 0, (struct sockaddr*)&d, sizeof(d)); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
            hub_close(s);
        };
        ping(udpPort, "udp-audio");
        ping(serverPort, "udp-server");
        int tcpOk = 0;
        int t = ::socket(AF_INET, SOCK_STREAM, 0);
        if (t >= 0) {
            hub_set_nonblock(t);
            struct sockaddr_in d = to; d.sin_port = htons((uint16_t)serverPort);
            int r = ::connect(t, (struct sockaddr*)&d, sizeof(d));
            if (r == 0) tcpOk = 1;
            else if (hub_connect_pending(hub_sockerr())) {
                struct pollfd pf { t, POLLOUT, 0 };
                if (::poll(&pf, 1, 2000) == 1) { int err = 0; socklen_t el = sizeof(err); getsockopt(t, SOL_SOCKET, SO_ERROR, &err, &el); tcpOk = err == 0 ? 1 : 0; }
            }
            hub_close(t);
        }
        char b[128]; osc::OutboundPacketStream m(b, sizeof(b));
        m << osc::BeginMessage("/sb/fwprobe/result") << (osc::int64)token << (int32_t)tcpOk << osc::EndMessage;
        for (int i = 0; i < 2; ++i) ::sendto(replyFd, m.Data(), m.Size(), 0, (const struct sockaddr*)&to, sizeof(to));
        hub_close(replyFd);
        char ip[INET_ADDRSTRLEN] = {}; inet_ntop(AF_INET, &to.sin_addr, ip, sizeof(ip));
        std::cout << "[HUB-PORTCHECK] checked " << ip << " for another hub (TCP " << serverPort << (tcpOk ? " OK" : " BLOCKED") << ")\n";
    }).detach();
}

// Entry 1: request on the hub's audio UDP socket (works on a LAN, or where udp_port is forwarded).
void SonobusHubServer::handlePortProbeRequest(const struct sockaddr_storage* src, int64_t token, int udpPort, int serverPort) {
    if (src->ss_family != AF_INET) return;
    const int replyFd = hub_dup(mSocket);   // own fd: safe even if the hub stops meanwhile
    if (replyFd < 0) return;
    hub_serve_port_probe(*(const struct sockaddr_in*)src, token, udpPort, serverPort, replyFd);
}

// Entry 2: request on the signaling server's UDP port (server_port is forwarded on every working hub; some routers forward only the signaling port, the hub's audio port is reached by hole punching). Called on the server thread.
extern "C" void aoo_sb_set_fwprobe_req_handler(void (*fn)(const char*, int, const struct sockaddr*, int, int));
extern "C" void aoo_sb_set_join_gate(int (*fn)(const char*, const char*, int, char*, int));
extern "C" void aoo_sb_set_same_player(int (*fn)(const char*, const char*));
extern "C" void aoo_sb_set_password_limit(int (*fn)(const char*, const char*, int));
extern "C" void aoo_sb_set_stage_max_players(int n);
extern "C" void aoo_sb_set_stage_max_channels(int n);
extern "C" void aoo_sb_set_lan_hint(const char* gatewayIp, const char* publicIp, const char* lanHost, int lanPort);
extern "C" void aoo_sb_set_hub_lan(const char* cidr, const char* hubLocalIp);
extern "C" void aoo_sb_kick_user(const char* name);

// The built-in server asks the hub before admitting a new member (stage full, recently removed).
static std::atomic<SonobusHubServer*> g_hubForJoinGate{nullptr};
static int hub_join_gate(const char* ip, const char* user, int others, char* why, int whylen) {
    SonobusHubServer* hub = g_hubForJoinGate.load(std::memory_order_acquire);
    if (!hub) return 1;
    if (hub->joinMustWait(ip ? ip : "")) return 2;
    const std::string r = hub->stageJoinRefusal(ip ? ip : "", user ? user : "", others);
    if (r.empty()) return 1;
    std::snprintf(why, (size_t)whylen, "%s", r.c_str());
    return 0;
}
// The built-in server asks before a login replaces a live session with the same name.
static int hub_same_player(const char* a, const char* b) {
    SonobusHubServer* hub = g_hubForJoinGate.load(std::memory_order_acquire);
    return hub && hub->samePlayerAddress(a ? a : "", b ? b : "") ? 1 : 0;
}
static std::string hub_default_gateway();
static std::string hub_plain_ip(std::string ip) {   // "::ffff:1.2.3.4" and "1.2.3.4" are the same player
    if (ip.rfind("::ffff:", 0) == 0) ip = ip.substr(7);
    return ip;
}
// Connection/security log (see SonobusHubServer::connLog)
extern "C" void aoo_sb_set_conn_event_handler(void (*fn)(const char*, const char*, const char*, const char*, const char*));
static void hub_conn_event_from_server(const char* kindIn, const char* addr, const char* user, const char* group, const char* detailIn) {
    const std::string kind = kindIn ? kindIn : "";
    std::string detail = detailIn ? detailIn : "";
    SonobusHubServer* hub = g_hubForJoinGate.load(std::memory_order_acquire);
    const bool joined = hub && hub->noteServerConnEvent(kind, addr ? addr : "", user ? user : "");
    // What happens to players on the stage is always logged. Of the rest, which anyone who reaches the port can
    // cause, a burst of each kind is, then one line every 10 s with the number left out. Server thread only.
    if (!joined && kind != "kicked") {
        struct Bucket { double left = 40.0; long long atMs = 0; int skipped = 0; };
        static std::map<std::string, Bucket> buckets;
        Bucket& b = buckets[kind];
        const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        b.left = (std::min)(40.0, b.left + (double) (nowMs - b.atMs) / 10000.0);
        b.atMs = nowMs;
        if (b.left < 1.0) { ++b.skipped; return; }
        b.left -= 1.0;
        if (b.skipped > 0) detail += (detail.empty() ? "(" : " (") + std::to_string(b.skipped) + " more like this not shown)";
        b.skipped = 0;
    }
    SonobusHubServer::connLog(kind.c_str(), addr ? addr : "", user ? user : "", group ? group : "", detail);
}
// Wrong stage passwords, counted like the web page's. Called on the connection server's thread only.
static HubLoginLimit g_stagePasswordLimit;
static int hub_password_limit(const char* ipText, const char* password, int what) {
    struct in_addr a {};
    const std::string ip = hub_plain_ip(ipText ? ipText : "");
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return 0;
    const uint32_t from = (uint32_t) a.s_addr;
    const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (what < 0) return g_stagePasswordLimit.blockedForMs(from, nowMs) > 0 ? 1 : 0;
    if (what > 0) { g_stagePasswordLimit.right(from); return 0; }
    int where = HubLoginLimit::locality(from);
    if (where == 2) return 0;
    SonobusHubServer* hub = g_hubForJoinGate.load(std::memory_order_acquire);
    if (where == 0 && hub && hub->isSitePublicAddress(ip)) where = 1;   // the hub's own network, through its router
    const int most = HubLoginLimit::maxWrong(where == 1);
    if (g_stagePasswordLimit.wrong(from, nowMs, std::hash<std::string>()(password ? password : ""), where == 1) >= most)
        hub_conn_event_from_server("password-limit", ip.c_str(), "", "", (std::to_string(most) + " different wrong stage passwords within 15 minutes: joining is refused for this address for 15 minutes").c_str());
    return 0;
}

// "1.2.3.4:5678" or "::ffff:1.2.3.4:5678" -> "1.2.3.4"
static std::string hub_ip_of_endpoint(const std::string& endpoint) {
    const size_t colon = endpoint.rfind(':');
    std::string ip = colon == std::string::npos ? endpoint : endpoint.substr(0, colon);
    if (ip.size() > 1 && ip.front() == '[' && ip.back() == ']') ip = ip.substr(1, ip.size() - 2);
    return hub_plain_ip(ip);
}

// Who is joined to the stage, and from which address, as the built-in server saw the connection (TCP, after the
// login and the stage password). Control path: one map under a leaf lock.
// True when the event is about a player on the stage.
bool SonobusHubServer::noteServerConnEvent(const std::string& kind, const std::string& addr, const std::string& user) {
    if (user.empty()) return false;
    std::lock_guard<std::mutex> l(mJoinedMutex);
    if (kind == "join") { if (mJoinedIp.size() > 4096) mJoinedIp.clear(); mJoinedIp[user] = hub_ip_of_endpoint(addr); return true; }
    if (kind == "leave" || kind == "disconnect" || kind == "kicked") return mJoinedIp.erase(user) > 0;
    return false;
}
bool SonobusHubServer::isSitePublicAddress(const std::string& ip) {
    std::lock_guard<std::mutex> hl(mHairpinMutex);
    return !mHairpinPublicIp.empty() && ip == mHairpinPublicIp;
}

// A packet that names a player may only stand for that player when the player is joined to the stage and the packet
// comes from the address the player joined from. The port may differ: routers change it. Empty = allowed.
std::string SonobusHubServer::namedPacketRefusal(const std::string& user, const std::string& srcIp) {
    const std::string src = hub_plain_ip(srcIp);
    std::string joined;
    {
        std::lock_guard<std::mutex> l(mJoinedMutex);
        const auto it = mJoinedIp.find(user);
        if (it == mJoinedIp.end()) return "names a player who is not joined to the stage";
        joined = it->second;
    }
    if (samePlayerAddress(joined, src)) return {};
    return "names a player who joined from another address";
}
bool SonobusHubServer::samePlayerAddress(const std::string& aIn, const std::string& bIn) {
    const std::string joined = hub_plain_ip(aIn), src = hub_plain_ip(bIn);
    if (joined == src) return true;
    // A player at the hub's own site may reach the connection port through the router while its audio goes straight
    // over the local network (or the other way round). One address is then the router's (or the site's public one)
    // and the other is on the hub's local network. Nobody outside the site can send from either. Two different
    // addresses on the local network are two different computers and do not match.
    std::string gw, pub;
    { std::lock_guard<std::mutex> hl(mHairpinMutex); gw = mHairpinGatewayIp; pub = mHairpinPublicIp; }
    auto viaRouter = [&](const std::string& ip) { return (!gw.empty() && ip == gw) || (!pub.empty() && ip == pub); };
    auto onLan = [&](const std::string& ip) {
        struct sockaddr_storage ss {};
        auto* a = reinterpret_cast<struct sockaddr_in*>(&ss);
        a->sin_family = AF_INET;
        return inet_pton(AF_INET, ip.c_str(), &a->sin_addr) == 1 && addrMatchesLanSubnet(ss);
    };
    return (viaRouter(joined) && onLan(src)) || (onLan(joined) && viaRouter(src));
}
static std::string hubSockaddrInToString(const struct sockaddr_in* a) {   // "192.0.2.11:5678" for the connection log
    char ip[INET_ADDRSTRLEN] = {}; if (a) inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    return std::string(ip) + ":" + std::to_string(a ? ntohs(a->sin_port) : 0);
}
namespace {
std::mutex g_connLogMutex;
std::deque<std::string> g_connLogRing;
std::map<std::string, long long> g_connLogLast;   // (kind|addr) -> last emit ms, for rate limiting
}
void SonobusHubServer::connLog(const char* kind, const std::string& addr, const std::string& user, const std::string& group, const std::string& detail, bool rateLimited) {
    const auto now = std::chrono::system_clock::now();
    const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    std::string line;
    {
        std::lock_guard<std::mutex> g(g_connLogMutex);
        if (rateLimited) {
            const std::string key = std::string(kind) + "|" + addr;
            auto it = g_connLogLast.find(key);
            if (it != g_connLogLast.end() && nowMs - it->second < 10000) return;
            g_connLogLast[key] = nowMs;
            if (g_connLogLast.size() > 4096) g_connLogLast.clear();
        }
        const std::time_t t = std::chrono::system_clock::to_time_t(now);
        struct tm lt; localtime_r(&t, &lt);
        char stamp[32]; strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &lt);
        line = std::string("[HUB-CONN] ") + stamp + " " + kind + " addr=" + addr;
        if (!user.empty()) line += " user='" + user + "'";
        if (!group.empty()) line += " group='" + group + "'";
        if (!detail.empty()) line += " " + detail;
        g_connLogRing.push_back(line);
        while (g_connLogRing.size() > 2000) g_connLogRing.pop_front();
    }
    std::cout << line << "\n";
}
std::vector<std::string> SonobusHubServer::connLogLines(int n) {
    std::lock_guard<std::mutex> g(g_connLogMutex);
    std::vector<std::string> out;
    const size_t take = n <= 0 ? g_connLogRing.size() : std::min<size_t>((size_t) n, g_connLogRing.size());
    out.assign(g_connLogRing.end() - (long) take, g_connLogRing.end());
    return out;
}

// ─── recent players + recent sessions ──────────────────────────────────────────────────
// One SessionRecord per group name the hub has served (≤ 50), each carrying the settings snapshot the hub ran with
// and the distinct players seen (by user name). Updated where starts, joins and removals are already logged and
// mirrored whole to hub_sessions.json (written on every change — rare events). The server has no JUCE, so the JSON is
// written and read with the small helpers below (a strict, nesting-aware scanner: a settings value may itself be
// called "group" or "first", so plain substring lookups are not safe here).
static std::string hub_json_esc(const std::string& in) {
    std::string o; o.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': o += "\\\""; break; case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break; case '\r': o += "\\r"; break; case '\t': o += "\\t"; break;
            default: if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; } else o += (char) c;
        }
    }
    return o;
}
static size_t hub_json_ws(const std::string& s, size_t p) { while (p < s.size() && (s[p] == ' ' || s[p] == '\n' || s[p] == '\r' || s[p] == '\t')) ++p; return p; }
// Index just past the JSON value starting at s[p] (string / number / literal / object / array). npos on malformed text.
static size_t hub_json_skip_value(const std::string& s, size_t p) {
    p = hub_json_ws(s, p);
    if (p >= s.size()) return std::string::npos;
    if (s[p] == '"') {
        for (++p; p < s.size(); ++p) { if (s[p] == '\\') ++p; else if (s[p] == '"') return p + 1; }
        return std::string::npos;
    }
    if (s[p] == '{' || s[p] == '[') {
        int depth = 0; bool inStr = false;
        for (; p < s.size(); ++p) {
            const char c = s[p];
            if (inStr) { if (c == '\\') ++p; else if (c == '"') inStr = false; continue; }
            if (c == '"') inStr = true; else if (c == '{' || c == '[') ++depth; else if ((c == '}' || c == ']') && --depth == 0) return p + 1;
        }
        return std::string::npos;
    }
    while (p < s.size() && s[p] != ',' && s[p] != '}' && s[p] != ']' && s[p] != ' ' && s[p] != '\n' && s[p] != '\r' && s[p] != '\t') ++p;
    return p;
}
// "abc" (JSON string text, quotes included) -> abc with escapes decoded; anything else is returned as-is (numbers, bools).
static std::string hub_json_unquote(const std::string& raw) {
    if (raw.size() < 2 || raw[0] != '"') return raw;
    std::string out; out.reserve(raw.size());
    for (size_t p = 1; p + 1 < raw.size(); ++p) {
        if (raw[p] == '\\' && p + 2 < raw.size()) {
            const char c = raw[p + 1];
            if (c == 'u' && p + 5 < raw.size()) { const long v = strtol(raw.substr(p + 2, 4).c_str(), nullptr, 16); out += v < 0x80 ? (char) v : '?'; p += 5; }
            else { out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c; ++p; }
        } else out += raw[p];
    }
    return out;
}
// Top-level members of one JSON object text: key -> raw value text (strings keep their quotes, nested objects/arrays
// come back whole so the caller can recurse).
static std::vector<std::pair<std::string, std::string>> hub_json_members(const std::string& obj) {
    std::vector<std::pair<std::string, std::string>> out;
    size_t p = hub_json_ws(obj, 0);
    if (p >= obj.size() || obj[p] != '{') return out;
    p = hub_json_ws(obj, p + 1);
    while (p < obj.size() && obj[p] != '}') {
        const size_t k0 = p, k1 = hub_json_skip_value(obj, p);
        if (k1 == std::string::npos || obj[k0] != '"') break;
        p = hub_json_ws(obj, k1);
        if (p >= obj.size() || obj[p] != ':') break;
        const size_t v0 = hub_json_ws(obj, p + 1), v1 = hub_json_skip_value(obj, v0);
        if (v1 == std::string::npos) break;
        out.emplace_back(hub_json_unquote(obj.substr(k0, k1 - k0)), obj.substr(v0, v1 - v0));
        p = hub_json_ws(obj, v1);
        if (p < obj.size() && obj[p] == ',') p = hub_json_ws(obj, p + 1);
    }
    return out;
}
// Top-level items of one JSON array text (raw value texts).
static std::vector<std::string> hub_json_items(const std::string& arr) {
    std::vector<std::string> out;
    size_t p = hub_json_ws(arr, 0);
    if (p >= arr.size() || arr[p] != '[') return out;
    p = hub_json_ws(arr, p + 1);
    while (p < arr.size() && arr[p] != ']') {
        const size_t v1 = hub_json_skip_value(arr, p);
        if (v1 == std::string::npos) break;
        out.push_back(arr.substr(p, v1 - p));
        p = hub_json_ws(arr, v1);
        if (p < arr.size() && arr[p] == ',') p = hub_json_ws(arr, p + 1);
    }
    return out;
}
static std::string hub_json_member(const std::vector<std::pair<std::string, std::string>>& m, const char* key) {
    for (const auto& kv : m) if (kv.first == key) return hub_json_unquote(kv.second);
    return "";
}
static int64_t hub_now_ms() {
    return (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
static void hub_player_to_json(std::ostream& o, const SonobusHubServer::RecentPlayer& r) {
    o << "{\"user\":\"" << hub_json_esc(r.user) << "\",\"ip\":\"" << hub_json_esc(r.ip) << "\",\"lan\":" << (r.lan ? "true" : "false")
      << ",\"first\":" << r.firstSeenMs << ",\"join\":" << r.lastJoinMs << ",\"left\":" << r.lastLeftMs << ",\"joins\":" << r.joins;
    if (!r.id.empty()) o << ",\"id\":\"" << hub_json_esc(r.id) << "\"";
    if (!r.appVersion.empty()) o << ",\"ver\":\"" << hub_json_esc(r.appVersion) << "\"";
    if (!r.appSystem.empty()) o << ",\"sys\":\"" << hub_json_esc(r.appSystem) << "\"";
    if (!r.appDaw.empty()) o << ",\"daw\":\"" << hub_json_esc(r.appDaw) << "\"";
    o << "}";
}
// A shown name: no control characters, at most 30 characters, no spaces at the ends.
static std::string hub_clean_name(const char* raw) {
    std::string t(raw != nullptr ? raw : "");
    for (auto& c : t) if ((unsigned char) c < 32 || c == 127) c = ' ';
    size_t i = 0;
    for (int chars = 0; i < t.size() && chars < 30; ++chars) { ++i; while (i < t.size() && ((unsigned char) t[i] & 0xC0) == 0x80) ++i; }
    t.resize(i);
    const size_t a = t.find_first_not_of(' ');
    if (a == std::string::npos) return {};
    return t.substr(a, t.find_last_not_of(' ') - a + 1);
}
static bool hub_same_name(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (std::tolower((unsigned char) a[i]) != std::tolower((unsigned char) b[i])) return false;
    return true;
}
// An install id is up to 32 lowercase hex digits; anything else in it is dropped.
static std::string hub_clean_id(const std::string& raw) {
    std::string id;
    for (const char c : raw) { if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) id.push_back(c); if (id.size() >= 32) break; }
    return id;
}
static SonobusHubServer::RecentPlayer hub_player_from_json(const std::string& obj) {
    const auto m = hub_json_members(obj);
    SonobusHubServer::RecentPlayer r;
    r.user = hub_json_member(m, "user"); r.ip = hub_json_member(m, "ip"); r.lan = hub_json_member(m, "lan") == "true";
    r.firstSeenMs = atoll(hub_json_member(m, "first").c_str()); r.lastJoinMs = atoll(hub_json_member(m, "join").c_str());
    r.lastLeftMs = atoll(hub_json_member(m, "left").c_str()); r.joins = atoi(hub_json_member(m, "joins").c_str());
    r.id = hub_clean_id(hub_json_member(m, "id"));
    r.appVersion = hub_json_member(m, "ver").substr(0, 60); r.appSystem = hub_json_member(m, "sys").substr(0, 24); r.appDaw = hub_json_member(m, "daw").substr(0, 40);
    return r;
}
static bool hub_bare_system(const std::string& os) { return os == "Mac" || os == "Windows" || os == "Linux" || os == "other"; }
SonobusHubServer::PlayerApp SonobusHubServer::playerApp(const std::string& ver, const std::string& os, const std::string& plug) {
    PlayerApp a; a.version = ver; a.system = os;
    if (!plug.empty() && a.version.size() > plug.size() && a.version.compare(a.version.size() - plug.size() - 1, std::string::npos, " " + plug) == 0)
        a.version.resize(a.version.size() - plug.size() - 1);   // a plugin appends "VST3 in <host>" to its version text
    const size_t in = plug.find(" in ");
    if (!plug.empty() && hub_bare_system(os)) a.system = os + " " + plug.substr(0, in);   // older plugins: "Mac" + "AU in Logic Pro"
    if (in != std::string::npos) a.daw = plug.substr(in + 4);
    return a;
}
std::string SonobusHubServer::playerAppText(const std::string& version, const std::string& system, const std::string& daw, bool full) {
    std::string v = version;
    if (!full) { const size_t p = v.find(" ("); if (p != std::string::npos) v.resize(p); if (version.find("-dev") != std::string::npos) v += " dev"; }
    std::string t;
    const std::string& vv = v;
    for (const std::string* s : { &vv, &system, &daw }) if (!s->empty()) { if (!t.empty()) t += " \xc2\xb7 "; t += *s; }
    return t;
}
static constexpr size_t kHubMaxSessions = 50;
static constexpr size_t kHubMaxSessionPlayers = 200;

// A player's address is kept for 30 days after the player was last seen, then forgotten. The name stays in the lists.
static constexpr int kHubForgetAddressDays = 30;
static int hub_forget_addresses(std::vector<SonobusHubServer::RecentPlayer>& h, int64_t now) {
    const int64_t cut = now - (int64_t) kHubForgetAddressDays * 24 * 3600 * 1000;
    int n = 0;
    for (auto& r : h) {
        const bool connected = r.lastLeftMs < r.lastJoinMs;
        if (!connected && !r.ip.empty() && std::max(r.lastJoinMs, r.lastLeftMs) < cut) { r.ip.clear(); ++n; }
    }
    return n;
}

// hub_sessions.json:
// {"_schema":1,"sessions":[{"group":"g","password":"p","first":ms,"last":ms,"settings":{"key":"text",...},
//                           "players":[{"user","ip","lan","first","join","left","joins"},...]}, ...]}
// Sessions oldest-used first (the current one last), players oldest first — the same order as in memory.
void SonobusHubServer::sessionsSaveLocked() const {
    if (mSessionsFile.empty()) return;
    std::ostringstream o; o << "{\"_schema\":1,\"sessions\":[\n";
    bool first = true;
    for (const auto& sdesc : mSessions) {
        o << (first ? "" : ",\n") << " {\"group\":\"" << hub_json_esc(sdesc.group) << "\",\"password\":\"" << hub_json_esc(sdesc.password) << "\""
          << ",\"first\":" << sdesc.firstUsedMs << ",\"last\":" << sdesc.lastUsedMs << ",\"settings\":{";
        bool f2 = true;
        for (const auto& kv : sdesc.settings) { o << (f2 ? "" : ",") << "\"" << hub_json_esc(kv.first) << "\":\"" << hub_json_esc(kv.second) << "\""; f2 = false; }
        o << "},\"players\":[";
        f2 = true;
        for (const auto& r : sdesc.players) { o << (f2 ? "" : ","); hub_player_to_json(o, r); f2 = false; }
        o << "]}";
        first = false;
    }
    o << "\n]}\n";
    const std::string tmp = mSessionsFile + ".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return;   // directory not there yet (hub_settings.json never saved) — in memory only until then
    f << o.str(); f.close();
    if (!f) { ::remove(tmp.c_str()); return; }
#if defined(_WIN32)
    // rename() does not replace an existing file on Windows
    if (!MoveFileExA(tmp.c_str(), mSessionsFile.c_str(), MOVEFILE_REPLACE_EXISTING)) ::remove(tmp.c_str());
#else
    ::rename(tmp.c_str(), mSessionsFile.c_str());
#endif
}
void SonobusHubServer::setSessionsFile(const std::string& path) {
    std::lock_guard<std::mutex> g(mRecentMutex);
    mSessionsFile = path;
    mSessions.clear();
    mSessionGroup.clear();
    if (path.empty()) return;
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::stringstream ss; ss << f.rdbuf();
    const std::string text = ss.str();
    std::string arr;
    for (const auto& kv : hub_json_members(text)) if (kv.first == "sessions") arr = kv.second;
    for (const auto& item : hub_json_items(arr)) {
        const auto m = hub_json_members(item);
        SessionRecord sdesc;
        sdesc.group = hub_json_member(m, "group"); sdesc.password = hub_json_member(m, "password");
        sdesc.firstUsedMs = atoll(hub_json_member(m, "first").c_str()); sdesc.lastUsedMs = atoll(hub_json_member(m, "last").c_str());
        for (const auto& kv : m) {
            if (kv.first == "settings") { for (const auto& skv : hub_json_members(kv.second)) sdesc.settings.emplace_back(skv.first, hub_json_unquote(skv.second)); }
            else if (kv.first == "players") { for (const auto& pj : hub_json_items(kv.second)) { auto r = hub_player_from_json(pj); if (!r.user.empty()) sdesc.players.push_back(std::move(r)); } }
        }
        // a hub that was killed mid-session never logged the leave: anything still "connected" in the file left when we did
        for (auto& r : sdesc.players) if (r.lastLeftMs < r.lastJoinMs) r.lastLeftMs = r.lastJoinMs;
        while (sdesc.players.size() > kHubMaxSessionPlayers) sdesc.players.erase(sdesc.players.begin());
        if (!sdesc.group.empty()) mSessions.push_back(std::move(sdesc));
    }
    while (mSessions.size() > kHubMaxSessions) mSessions.pop_front();
    std::cout << "[HUB-SESSION] " << mSessions.size() << " recent session(s) loaded from " << path << "\n";
    if (forgetOldAddressesLocked()) sessionsSaveLocked();
}
void SonobusHubServer::setSessionSettingsSnapshot(std::vector<std::pair<std::string, std::string>> kv) {
    std::lock_guard<std::mutex> g(mRecentMutex);
    mSessionSettings = std::move(kv);
}
// Addresses of players not seen for 30 days leave the stage lists and the previous players list. Returns true when
// a stage list changed (the caller saves it); the previous players file is written by its own thread.
bool SonobusHubServer::forgetOldAddressesLocked() {
    const int64_t now = hub_now_ms();
    int stages = 0;
    for (auto& sdesc : mSessions) stages += hub_forget_addresses(sdesc.players, now);
    const int previous = hub_forget_addresses(mHistory, now);
    if (previous > 0) mHistoryDirty.store(true, std::memory_order_relaxed);
    if (stages + previous > 0)
        std::cout << "[HUB-SESSION] forgot the address of " << (stages + previous) << " list entr" << (stages + previous == 1 ? "y" : "ies")
                  << " not seen for " << kHubForgetAddressDays << " days (the names stay)\n";
    return stages > 0;
}
SonobusHubServer::SessionRecord* SonobusHubServer::currentSessionLocked() {
    if (mSessionGroup.empty()) return nullptr;
    for (auto& sdesc : mSessions) if (sdesc.group == mSessionGroup) return &sdesc;
    return nullptr;
}
// start() -> the hub now serves `group`: open (or re-open) its record as the current session.
void SonobusHubServer::sessionBegin(const std::string& group, const std::string& password) {
    if (group.empty()) return;
    const int64_t now = hub_now_ms();
    std::lock_guard<std::mutex> g(mRecentMutex);
    mPlayersSinceStart.clear();
    SessionRecord rec;
    for (auto it = mSessions.begin(); it != mSessions.end(); ++it) if (it->group == group) { rec = std::move(*it); mSessions.erase(it); break; }
    if (rec.firstUsedMs == 0) rec.firstUsedMs = now;
    rec.group = group; rec.password = password; rec.lastUsedMs = now;
    if (!mSessionSettings.empty()) rec.settings = mSessionSettings;
    for (auto& r : rec.players) if (r.lastLeftMs < r.lastJoinMs) r.lastLeftMs = r.lastJoinMs;   // fresh start: nobody is connected yet
    mSessions.push_back(std::move(rec));
    while (mSessions.size() > kHubMaxSessions) mSessions.pop_front();
    mSessionGroup = group;
    std::cout << "[HUB-SESSION] session group='" << group << "' (" << (mSessions.back().firstUsedMs == now ? "new" : "seen before") << ", " << mSessions.back().players.size() << " players remembered, " << mSessions.size() << " sessions)\n";
    sessionsSaveLocked();
}
void SonobusHubServer::recentNoteJoin(const std::string& user, const std::string& ip, bool lan) {
    if (user.empty() || user == mHubUserName) return;
    const int64_t now = hub_now_ms();
    std::lock_guard<std::mutex> g(mRecentMutex);
    mPlayersSinceStart.insert(user);
    {   // previous players (all stages); written by the client thread
        RecentPlayer h;
        for (auto it = mHistory.begin(); it != mHistory.end(); ++it) if (it->user == user) { h = *it; mHistory.erase(it); break; }
        if (h.firstSeenMs == 0) h.firstSeenMs = now;
        h.user = user; h.ip = ip; h.lan = lan; h.lastJoinMs = now; ++h.joins;
        h.id.clear();   // this join's player reports its own
        mHistory.push_back(std::move(h));
        mHistoryDirty.store(true, std::memory_order_relaxed);
    }
    SessionRecord* cur = currentSessionLocked();
    if (!cur) return;
    RecentPlayer e;
    for (auto it = cur->players.begin(); it != cur->players.end(); ++it) if (it->user == user) { e = *it; cur->players.erase(it); break; }
    if (e.firstSeenMs == 0) e.firstSeenMs = now;
    e.user = user; e.ip = ip; e.lan = lan; e.lastJoinMs = now; ++e.joins;
    cur->players.push_back(std::move(e));
    while (cur->players.size() > kHubMaxSessionPlayers) cur->players.erase(cur->players.begin());
    sessionsSaveLocked();
}
void SonobusHubServer::recentNoteLeave(const std::string& user) {
    const int64_t now = hub_now_ms();
    std::lock_guard<std::mutex> g(mRecentMutex);
    for (auto& h : mHistory) if (h.user == user) { h.lastLeftMs = now; mHistoryDirty.store(true, std::memory_order_relaxed); break; }
    SessionRecord* cur = currentSessionLocked();
    if (!cur) return;
    for (auto& r : cur->players) if (r.user == user) { r.lastLeftMs = now; sessionsSaveLocked(); return; }
}
std::vector<SonobusHubServer::RecentPlayer> SonobusHubServer::recentPlayers(int max) const {
    std::lock_guard<std::mutex> g(mRecentMutex);
    std::vector<RecentPlayer> out;
    for (const auto& sdesc : mSessions) {
        if (sdesc.group != mSessionGroup) continue;
        for (auto it = sdesc.players.rbegin(); it != sdesc.players.rend() && (max <= 0 || (int) out.size() < max); ++it) out.push_back(*it);
        break;
    }
    return out;
}
int SonobusHubServer::playersSinceStart() const {
    std::lock_guard<std::mutex> g(mRecentMutex);
    return (int) mPlayersSinceStart.size();
}

// hub_players.json: {"_schema":1,"seeded":true,"players":[{"user","ip","lan","first","join","left","joins","id"},...]}, least recently
// joined first. At most 1000 names (the least recently seen go first) and, when set, only the last N days.
static constexpr size_t kHubMaxHistory = 1000;
static int64_t hub_last_seen(const SonobusHubServer::RecentPlayer& r) { return std::max(r.lastJoinMs, r.lastLeftMs); }
static void hub_history_prune(std::vector<SonobusHubServer::RecentPlayer>& h, int64_t now, int forgetDays) {
    const int64_t cut = forgetDays > 0 ? now - (int64_t) forgetDays * 24 * 3600 * 1000 : INT64_MIN;
    h.erase(std::remove_if(h.begin(), h.end(), [cut](const SonobusHubServer::RecentPlayer& r) {
        const bool connected = r.lastLeftMs < r.lastJoinMs;
        return r.user.empty() || (!connected && hub_last_seen(r) < cut); }), h.end());
    if (h.size() > kHubMaxHistory) {   // the least recently seen go first
        std::stable_sort(h.begin(), h.end(), [](const SonobusHubServer::RecentPlayer& a, const SonobusHubServer::RecentPlayer& b) { return hub_last_seen(a) < hub_last_seen(b); });
        h.erase(h.begin(), h.begin() + (std::ptrdiff_t) (h.size() - kHubMaxHistory));
    }
}
void SonobusHubServer::historySaveLocked() {
    hub_history_prune(mHistory, hub_now_ms(), mHistoryForgetDays.load(std::memory_order_relaxed));
    if (mHistoryFile.empty()) return;
    std::ostringstream o; o << "{\"_schema\":1," << (mHistorySeeded ? "\"seeded\":true," : "") << "\"players\":[\n";
    bool first = true;
    for (const auto& r : mHistory) { o << (first ? " " : ",\n "); hub_player_to_json(o, r); first = false; }
    o << "\n]}\n";
    const std::string tmp = mHistoryFile + ".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return;   // no data folder yet: in memory until the settings are saved once
    f << o.str(); f.close();
    if (!f) { ::remove(tmp.c_str()); return; }
#if defined(_WIN32)
    if (!MoveFileExA(tmp.c_str(), mHistoryFile.c_str(), MOVEFILE_REPLACE_EXISTING)) ::remove(tmp.c_str());
#else
    ::rename(tmp.c_str(), mHistoryFile.c_str());
#endif
}
void SonobusHubServer::setPlayerHistoryFile(const std::string& path) {
    std::lock_guard<std::mutex> g(mRecentMutex);
    mHistoryFile = path;
    mHistory.clear();
    if (path.empty()) return;
    std::ifstream f(path, std::ios::binary);
    bool seeded = false;
    if (f) {
        std::stringstream ss; ss << f.rdbuf();
        std::string arr;
        for (const auto& kv : hub_json_members(ss.str())) {
            if (kv.first == "players") arr = kv.second;
            else if (kv.first == "seeded") seeded = kv.second == "true";
        }
        for (const auto& item : hub_json_items(arr)) {
            auto r = hub_player_from_json(item);
            if (r.user.empty()) continue;
            if (r.lastLeftMs < r.lastJoinMs) r.lastLeftMs = r.lastJoinMs;   // nobody is connected before the hub starts
            bool dup = false;
            for (auto& e : mHistory) if (e.user == r.user) { e = r; dup = true; break; }
            if (!dup) mHistory.push_back(std::move(r));
        }
    }
    mHistorySeeded = seeded;   // the mark stays in the file at the next save
    if (!seeded) {
        // Once per data folder: names from the recent sessions join the list (that file is only read). One entry per
        // name: the most recent one, with the earliest first join and the joins added up; names already listed stay.
        std::vector<RecentPlayer> fromSessions;
        for (const auto& sdesc : mSessions) {
            for (const auto& r : sdesc.players) {
                if (r.user.empty() || r.user == mHubUserName) continue;
                bool dup = false;
                for (auto& e : fromSessions) {
                    if (e.user != r.user) continue;
                    dup = true;
                    const int64_t firstMs = (e.firstSeenMs > 0 && r.firstSeenMs > 0) ? std::min(e.firstSeenMs, r.firstSeenMs) : std::max(e.firstSeenMs, r.firstSeenMs);
                    const int joins = e.joins + r.joins;
                    if (hub_last_seen(r) > hub_last_seen(e)) e = r;
                    e.firstSeenMs = firstMs; e.joins = joins;
                    break;
                }
                if (!dup) fromSessions.push_back(r);
            }
        }
        int added = 0;
        for (auto& r : fromSessions) {
            bool listed = false;
            for (const auto& e : mHistory) if (e.user == r.user) { listed = true; break; }
            if (listed) continue;
            if (r.lastLeftMs < r.lastJoinMs) r.lastLeftMs = r.lastJoinMs;
            mHistory.push_back(std::move(r)); ++added;
        }
        std::stable_sort(mHistory.begin(), mHistory.end(), [](const RecentPlayer& a, const RecentPlayer& b) { return hub_last_seen(a) < hub_last_seen(b); });
        mHistorySeeded = true;
        mHistoryDirty.store(true, std::memory_order_relaxed);   // written with the mark at the next save
        std::cout << "[HUB-SESSION] " << added << " previous player(s) taken from the recent sessions\n";
    }
    hub_history_prune(mHistory, hub_now_ms(), mHistoryForgetDays.load(std::memory_order_relaxed));
    std::cout << "[HUB-SESSION] " << mHistory.size() << " previous player(s) loaded from " << path << "\n";
}
std::vector<SonobusHubServer::RecentPlayer> SonobusHubServer::previousPlayers(int max) const {
    std::vector<RecentPlayer> out;
    {
        std::lock_guard<std::mutex> g(mRecentMutex);
        out = mHistory;
    }
    hub_history_prune(out, hub_now_ms(), mHistoryForgetDays.load(std::memory_order_relaxed));
    // connected first (most recent join first), then by when they left
    auto key = [](const RecentPlayer& r) { return r.lastLeftMs < r.lastJoinMs ? INT64_MAX / 2 + r.lastJoinMs : r.lastLeftMs; };
    std::stable_sort(out.begin(), out.end(), [&key](const RecentPlayer& a, const RecentPlayer& b) { return key(a) > key(b); });
    if (max > 0 && (int) out.size() > max) out.resize((size_t) max);
    return out;
}
void SonobusHubServer::setPreviousPlayersForgetDays(int days) {
    days = std::max(0, std::min(days, 36500));
    if (mHistoryForgetDays.exchange(days, std::memory_order_relaxed) != days) mHistoryDirty.store(true, std::memory_order_relaxed);
}
// The names and install ids that removals in force keep out.
static bool hub_removal_holds(const SonobusHubServer::RemovedPlayer& b, const std::string& user, const std::string& id) {
    if (!b.user.empty() && b.user == user) return true;
    if (!b.id.empty() && b.id == id) return true;
    return std::find(b.aka.begin(), b.aka.end(), user) != b.aka.end();
}
std::vector<SonobusHubServer::PreviousRow> SonobusHubServer::previousRows() const {
    const auto removed = removedPlayers();   // newest first
    const auto list = previousPlayers(0);
    std::vector<PreviousRow> out;
    out.reserve(list.size() + removed.size());
    std::vector<bool> used(list.size(), false);
    for (const auto& b : removed) {
        PreviousRow own; own.removed = true; own.removal = b;   // the removed name itself; shown even when it has left the list
        own.player.user = b.user; own.player.ip = b.ip; own.player.id = b.id;
        std::vector<PreviousRow> others;   // the same install under other names
        for (size_t i = 0; i < list.size(); ++i) {
            if (used[i] || !hub_removal_holds(b, list[i].user, list[i].id)) continue;
            used[i] = true;
            if (list[i].user == b.user) { own.player = list[i]; continue; }
            PreviousRow row; row.player = list[i]; row.removed = true; row.removal = b;
            others.push_back(std::move(row));
        }
        out.push_back(std::move(own));
        for (auto& r : others) out.push_back(std::move(r));
    }
    for (size_t i = 0; i < list.size(); ++i) if (!used[i]) { PreviousRow row; row.player = list[i]; out.push_back(std::move(row)); }
    std::map<std::string, std::vector<const std::string*>> namesOf;   // other names of the same install
    for (const auto& o : list) if (!o.id.empty()) namesOf[o.id].push_back(&o.user);
    for (auto& row : out) {
        if (row.player.id.empty()) continue;
        const auto it = namesOf.find(row.player.id);
        if (it == namesOf.end() || it->second.size() < 2) continue;
        for (const std::string* n : it->second) if (*n != row.player.user) row.alsoSeenAs += (row.alsoSeenAs.empty() ? "" : ", ") + *n;
    }
    return out;
}
bool SonobusHubServer::forgetPreviousPlayer(const std::string& user, std::string& err) {
    const auto removed = removedPlayers();
    std::lock_guard<std::mutex> g(mRecentMutex);
    for (auto it = mHistory.begin(); it != mHistory.end(); ++it) {
        if (it->user != user) continue;
        if (it->lastLeftMs < it->lastJoinMs) { err = "that player is connected now"; return false; }
        for (const auto& b : removed) if (hub_removal_holds(b, it->user, it->id)) { err = "that player is removed: allow back first"; return false; }
        mHistory.erase(it);
        std::cout << "[HUB-SESSION] forgot previous player '" << user << "'\n";
        historySaveLocked();
        return true;
    }
    err = "no such player"; return false;
}
int SonobusHubServer::clearPreviousPlayers() {
    const auto removed = removedPlayers();
    std::lock_guard<std::mutex> g(mRecentMutex);
    const size_t before = mHistory.size();
    mHistory.erase(std::remove_if(mHistory.begin(), mHistory.end(), [&removed](const RecentPlayer& r) {
        if (r.lastLeftMs < r.lastJoinMs) return false;
        for (const auto& b : removed) if (hub_removal_holds(b, r.user, r.id)) return false;   // removed players stay listed
        return true; }), mHistory.end());
    const int gone = (int) (before - mHistory.size());
    std::cout << "[HUB-SESSION] previous players cleared (" << gone << " forgotten, " << mHistory.size() << " connected or removed kept)\n";
    historySaveLocked();
    return gone;
}
std::vector<SonobusHubServer::SessionRecord> SonobusHubServer::sessions() const {
    std::lock_guard<std::mutex> g(mRecentMutex);
    std::vector<SessionRecord> out(mSessions.rbegin(), mSessions.rend());   // newest (last used) first
    return out;
}
int SonobusHubServer::sendGroupMessage(const std::string& text) {
    if (text.empty() || text.size() > 1000) return 0;
    char buf[2048];
    osc::OutboundPacketStream msg(buf, sizeof(buf));
    const std::string group = snapshotForUI().groupName;
    try {
        msg << osc::BeginMessage(SB_HXMSG_DOMAIN SB_HXMSG_CHAT) << group.c_str() << "Hub" << "" << "" << text.c_str() << osc::EndMessage;
    } catch (const osc::Exception&) { return 0; }
    std::vector<std::shared_ptr<HubPeer>> snap;
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        for (auto& p : mPeers) if (p) snap.push_back(p);
    }
    int sent = 0;
    for (auto& p : snap) {
        if (!p->active || p->addrlen <= 0) continue;
        ::sendto(mSocket, msg.Data(), msg.Size(), 0, (const struct sockaddr*)&p->addr, p->addrlen);
        ++sent;
    }
    std::cout << "[HUB-CHAT] hub message to " << sent << " peer(s)\n";
    return sent;
}
bool SonobusHubServer::removeSessionPlayer(const std::string& group, const std::string& user, std::string& err) {
    std::lock_guard<std::mutex> g(mRecentMutex);
    for (auto& sdesc : mSessions) {
        if (sdesc.group != group) continue;
        for (auto it = sdesc.players.begin(); it != sdesc.players.end(); ++it) {
            if (it->user != user) continue;
            if (it->lastLeftMs < it->lastJoinMs) { err = "that player is connected now"; return false; }
            sdesc.players.erase(it);
            std::cout << "[HUB-SESSION] removed player '" << user << "' from group='" << group << "'\n";
            sessionsSaveLocked();
            return true;
        }
        err = "no such player"; return false;
    }
    err = "no such session"; return false;
}
bool SonobusHubServer::removeSession(const std::string& group, std::string& err) {
    std::lock_guard<std::mutex> g(mRecentMutex);
    if (group == mSessionGroup) { err = "that is the session the hub is serving now"; return false; }
    for (auto it = mSessions.begin(); it != mSessions.end(); ++it) {
        if (it->group != group) continue;
        mSessions.erase(it);
        std::cout << "[HUB-SESSION] removed session group='" << group << "' (" << mSessions.size() << " sessions left)\n";
        sessionsSaveLocked();
        return true;
    }
    err = "no such session"; return false;
}
bool SonobusHubServer::sessionFor(const std::string& group, SessionRecord& out) const {
    std::lock_guard<std::mutex> g(mRecentMutex);
    for (const auto& sdesc : mSessions) if (sdesc.group == group) { out = sdesc; return true; }
    return false;
}

static void hub_fwprobe_req_from_server(const char* buf, int len, const struct sockaddr* from, int /*fromlen*/, int replyfd) {
    if (from->sa_family != AF_INET) return;
    try {
        osc::ReceivedPacket pk(buf, (osc::osc_bundle_element_size_t)len);
        if (!pk.IsMessage()) return;
        osc::ReceivedMessage m(pk);
        if (std::strcmp(m.AddressPattern(), "/sb/fwprobe/req") != 0) return;
        auto it = m.ArgumentsBegin();
        const int64_t token = it->AsInt64(); ++it;
        const int32_t up = it->AsInt32(); ++it;
        const int32_t sp = it->AsInt32();
        const int fd = hub_dup(replyfd);
        if (fd < 0) return;
        hub_serve_port_probe(*(const struct sockaddr_in*)from, token, up, sp, fd);
    } catch (...) {}
}

bool SonobusHubServer::start(const std::string& aooServerHost, int aooServerPort,
                             const std::string& username, const std::string& groupName,
                             const std::string& groupPassword,
                             int localUdpPort, int sampleRate, int blockSize, int channels) {
    if (mRunning.load()) {
        std::cerr << "[HUB] Already running\n";
        return false;
    }
    mStartError.clear();

    // Open on the control path.
    if (!mDumpPeerName.empty() && mDumpSecs > 0) {
        std::string path = sb_hub_gui::hub_settings::dataDir().getChildFile("dump_peer.f32").getFullPathName().toStdString();
        mDumpFile = fopen(path.c_str(), "wb");
        if (mDumpFile) {
            setvbuf(mDumpFile, nullptr, _IOFBF, 4 * 1024 * 1024);
            mDumpFramesLeft.store(mDumpSecs * sampleRate, std::memory_order_relaxed);
            std::cout << "[HUB-DUMP] dumping '" << mDumpPeerName << "' to " << path
                      << " (" << mDumpSecs << "s)\n";
        }
    }

    mSampleRate = sampleRate;
    mBlockSize = blockSize;
    mChannels = channels;
    // Mute, solo and gain changes of a feed are ramped: a full-scale change takes kHubGainRampMs.
    // SB_HUB_GAIN_RAMP=0 = the change is a step between two blocks.
    mGainRampStep = (hub_tap_int("SB_HUB_GAIN_RAMP", 1) == 1)
        ? 1.0f / (float) std::max(1, (int) std::lround(kHubGainRampMs * 0.001 * (double) sampleRate)) : 0.0f;
    mGroupName = groupName;
    mGroupPassword = groupPassword;   // For Copy Group Link
    mHubUserName = username;
    mHubStartedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // A new start is a new run for the stage directory: its totals begin at zero.
    mDirStartedAt = std::chrono::steady_clock::now();
    for (auto* a : { &mRetiredBytesIn, &mRetiredBytesOut, &mRetiredLost, &mRetiredConceal, &mRetiredPlayerMs, &mRetiredReportMs }) a->store(0, std::memory_order_relaxed);
    mPeakPeers.store(0, std::memory_order_relaxed);
    { std::lock_guard<std::mutex> dl(mDirStatsMutex); mDirStats = DirectoryStats(); }

    mMixBuffer.resize(mBlockSize * mChannels, 0.0f);

    // The local AOO signaling
    // server is started AFTER the hub UDP socket is bound — see below.

    // Create UDP socket
    mSocket = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (mSocket < 0) {
        std::cerr << "[HUB] Failed to create UDP socket\n";
        mStartError = "The system gave the hub no UDP socket.";
        return false;
    }

    // The per-listener sockets bind to this socket's port (clients must keep seeing the hub's known
    // port as the source). On BSD/macOS every socket sharing a port must carry SO_REUSEPORT (and
    // SO_REUSEADDR), including the first one, so set them here, before bind, only when the mode is on.
    // SO_REUSEPORT also lets a second hub process bind the port while a previous instance is shutting
    // down. That instance keeps its per-peer connect()ed sockets open, so (1) our connect() for the same
    // 4-tuple fails EADDRINUSE (XNU rejects a duplicate connected UDP 4-tuple; openConnectedSendSocket
    // falls back to the shared socket) and (2) the kernel keeps steering that peer's inbound datagrams
    // into the old process's socket, which nobody reads. So probe the port without SO_REUSEPORT (fails
    // EADDRINUSE while any socket of a previous instance holds it), wait up to 30 s for it to be
    // released, then fail start() loudly instead of co-binding.
    if (mConnectedSockets && localUdpPort != 0) {
        struct sockaddr_in probeAddr;
        memset(&probeAddr, 0, sizeof(probeAddr));
        probeAddr.sin_family = AF_INET;
        probeAddr.sin_addr.s_addr = INADDR_ANY;
        probeAddr.sin_port = htons(localUdpPort);
        bool held = false;
        for (int attempt = 0; attempt < 120; ++attempt) {   // 120 x 250 ms = 30 s
            const int probe = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (probe < 0) break;   // cannot probe: fall through to the normal bind
            const int rc = ::bind(probe, (struct sockaddr*)&probeAddr, sizeof(probeAddr));
            const int err = hub_sockerr();
            hub_close(probe);
            if (rc == 0) { held = false; break; }
            if (err != EADDRINUSE) break;   // anything else: let the real bind below report it
            if (!held) {
                std::cerr << "[HUB-SOCK] UDP port " << localUdpPort
                          << " is still held by a previous hub instance (or its connected sockets)"
                          << " — waiting for it to be released before binding\n";
            }
            held = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (held) {
            std::cerr << "[HUB-SOCK] UDP port " << localUdpPort
                      << " still held after 30 s — refusing to start a second hub on it"
                      << " (quit the previous instance first)\n";
            mStartError = "UDP port " + std::to_string(localUdpPort) + " (audio) is still held by another hub.";
            hub_close(mSocket);
            mSocket = -1;
            return false;
        }
    }

    if (mConnectedSockets) {
        int one = 1;
        if (::setsockopt(mSocket, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0
            || ::setsockopt(mSocket, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0) {
            std::cerr << "[HUB] warning: SO_REUSEADDR/SO_REUSEPORT failed (" << strerror(hub_sockerr())
                      << ") — connected send sockets disabled, using the shared socket\n";
            mConnectedSockets = false;
        }
    }

    // DSCP EF + macOS VOICE service type
    // on every hub datagram (feeds to WAN listeners cross the hub site uplink).
    if (mDscpEnabled) {
        int tos_ef = 0xB8;
        if (::setsockopt(mSocket, IPPROTO_IP, IP_TOS, &tos_ef, sizeof(tos_ef)) != 0)
            std::cerr << "[HUB] warning: could not set DSCP EF on UDP socket\n";
#ifdef SO_NET_SERVICE_TYPE
        int st = NET_SERVICE_TYPE_VO;
        ::setsockopt(mSocket, SOL_SOCKET, SO_NET_SERVICE_TYPE, &st, sizeof(st));
#endif
    }

    // Raise the UDP recv buffer well past the macOS default (~786 KB) so transient recv-thread stalls
    // and scheduler hiccups under heavy peer load do not drop audio packets.
    {
        int kts = 1;   // Kernel receive timestamps for [HUB-KJIT]
#if defined(SO_TIMESTAMP_MONOTONIC)
        if (::setsockopt(mSocket, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &kts, sizeof(kts)) < 0)
            std::cerr << "[HUB] Warning: SO_TIMESTAMP_MONOTONIC failed: " << strerror(hub_sockerr()) << "\n";
#elif defined(SO_TIMESTAMPNS)
        if (::setsockopt(mSocket, SOL_SOCKET, SO_TIMESTAMPNS, &kts, sizeof(kts)) < 0)
            std::cerr << "[HUB] Warning: SO_TIMESTAMPNS failed: " << strerror(hub_sockerr()) << "\n";
#endif
    }
    {
        int rcvbuf = 4 * 1024 * 1024;  // 4 MB
        if (::setsockopt(mSocket, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) < 0) {
            std::cerr << "[HUB] Warning: SO_RCVBUF setsockopt failed: " << strerror(hub_sockerr()) << "\n";
        } else {
            int actual = 0;
            socklen_t aLen = sizeof(actual);
            
#ifdef SO_NOSIGPIPE
    { int nsp = 1; ::setsockopt(mSocket, SOL_SOCKET, SO_NOSIGPIPE, &nsp, sizeof(nsp)); }
#endif
   // See openConnectedSendSocket
            if (::getsockopt(mSocket, SOL_SOCKET, SO_RCVBUF, &actual, &aLen) == 0) {
                std::cout << "[HUB] UDP recv buffer set to " << actual << " bytes\n";
            }
        }
    }

    struct sockaddr_in bindAddr;
    memset(&bindAddr, 0, sizeof(bindAddr));
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.s_addr = INADDR_ANY;
    bindAddr.sin_port = htons(localUdpPort);

    if (::bind(mSocket, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) < 0) {
        std::cerr << "[HUB] Failed to bind UDP socket on port " << localUdpPort << "\n";
        mStartError = "UDP port " + std::to_string(localUdpPort) + " (audio) is in use by another program.";
        hub_close(mSocket);
        mSocket = -1;
        return false;
    }

    // Get assigned port
    struct sockaddr_in actualAddr;
    socklen_t addrLen = sizeof(actualAddr);
    ::getsockname(mSocket, (struct sockaddr*)&actualAddr, &addrLen);
    mLocalPort = ntohs(actualAddr.sin_port);
    std::cout << "[HUB] UDP socket bound on port " << mLocalPort << "\n";
#if defined(_WIN32)
    hub_win_rx_ts_on = hub_win_opts().kts && hub_win_rx_ts_enable(mSocket) && hub_win_recvmsg_fn(mSocket) != nullptr;
    std::cout << "[HUB] receive timestamps: " << (hub_win_rx_ts_on ? "from the stack" : "taken at the read");
    if (!hub_win_rx_ts_on && hub_win_opts().kts) std::cout << " (SIO_TIMESTAMPING error " << hub_win_rx_ts_err << (hub_win_recvmsg_fn(mSocket) ? "" : ", no WSARecvMsg") << ")";
    std::cout << "\n";
#endif

    // Set socket non-blocking for recv thread
    hub_set_nonblock(mSocket);
    hub_udp_setup(mSocket);

    // The LAN: the physical interface that carries the default route (never a VPN or virtual one), unless
    // --lan-subnet was given. At login the hub can start before the network is up: wait up to 30 s for a physical
    // interface, then go on either way. lanWatchThreadMain keeps looking for as long as the hub runs.
    {
        { std::lock_guard<std::mutex> l(mLanMutex); mLanKnown = false; mLanLoopbackSignaling = hub_host_is_loopback(aooServerHost); }
        mLanLive.store(false);
        lanRefresh("start");
        auto physical = [this]() { std::lock_guard<std::mutex> l(mLanMutex); return mLan.found; };
        for (int tries = 0; tries < 30 && !physical(); ++tries) {
            if (tries == 0) std::cout << "[HUB-LAN] waiting for the network (up to 30 s)\n";
            std::this_thread::sleep_for(std::chrono::seconds(1));
            lanRefresh("start");
        }
        mLanStartGen = mLanGen.load();
    }
    // Decide what to advertise BEFORE the
    // signaling server exists (no client can reconnect during the STUN wait).
    resolveAdvertisedAddresses(aooServerHost);

    // Start the local AOO signaling server if requested.
    // This must follow the UDP bind. A server already accepting reconnects during the port probe above
    // (up to 30 s) would make each client fire its one-shot /sb/hxfeedreq at a hub port not bound yet,
    // and those listeners would stay deaf. Binding first means clients cannot reconnect until this
    // process owns the port: their reconnect timer retries 1 s later, and the first feedreq they send
    // lands on a socket we are reading.
    std::string hubMemberPwd;   // new at every start; the hub's own client logs in with it
    if (mRunLocalServer) {
        int32_t err = 0;
        {
            std::random_device rd;
            for (int i = 0; i < 4; ++i) hubMemberPwd += std::to_string(rd()) + "-";
            aoo_sb_set_hub_member(username.c_str(), hubMemberPwd.c_str());
        }
        // The built-in server serves only this hub's group, with this hub's password,
        // from before the first player can connect (see aoo server get_group).
        aoo_sb_set_group_policy(groupName.c_str(), groupPassword.c_str());
        std::cout << "[HUB] Group policy: only '" << groupName << "' on this server, "
                  << (groupPassword.empty() ? "no password" : "password required") << "\n";
        // A port still held by the copy that is just quitting (a restart) is free again within a few seconds
        for (int attempt = 0; attempt < 10; ++attempt) {
            err = 0;
            mAooServer.reset(aoo::net::iserver::create(mLocalServerPort, &err));
            if (mAooServer && err == 0) break;
            mAooServer.reset();
            if (err != 48 && err != 98 && err != 10048) break;   // EADDRINUSE on Mac, Linux, Windows
            if (attempt == 0) std::cout << "[HUB] port " << mLocalServerPort << " is busy, trying again for up to 5 s\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if (!mAooServer || err != 0) {
            std::cerr << "[HUB] Failed to create local AOO server on port " << mLocalServerPort << " (err=" << err << ")\n";
            mStartError = (err == 48 || err == 98 || err == 10048)
                ? "Port " + std::to_string(mLocalServerPort) + " is already in use on this computer (connection, TCP and UDP), so the hub could not start."
                : "Port " + std::to_string(mLocalServerPort) + " could not be opened (error " + std::to_string(err) + "), so the hub could not start.";
            std::cerr << "[HUB] " << mStartError << "\n";
            mAooServer.reset();
            hub_close(mSocket);
            mSocket = -1;
            return false;
        }
        if (const std::string cidr = [this]() { std::lock_guard<std::mutex> l(mLanMutex); return mLanSubnetCidr; }(); !cidr.empty()) {
            if (mAooServer->set_lan_subnet(cidr.c_str()) != 1) {
                std::cerr << "[HUB] WARNING: failed to apply LAN subnet " << cidr << " — continuing without classification.\n";
            }
        }
        // The join check is in place before the first join: players who reconnect at once after a restart
        // must meet the removals and the stage limit too
        g_hubForJoinGate.store(this, std::memory_order_release);
        aoo_sb_set_join_gate(&hub_join_gate); aoo_sb_set_same_player(&hub_same_player);
        g_stagePasswordLimit.clear();   // the server's thread is not running yet
        aoo_sb_set_password_limit(&hub_password_limit);
        aoo_sb_set_stage_max_players(stageSettings().maxPlayers);
        aoo_sb_set_stage_max_channels(stageSettings().maxChannels);
        // So is the record of who joined from where: a player can join before the hub's own member does
        { std::lock_guard<std::mutex> l(mJoinedMutex); mJoinedIp.clear(); }
        aoo_sb_set_conn_event_handler(&hub_conn_event_from_server);
        mServerThread = std::make_unique<std::thread>([this]() {
            std::cout << "[HUB] Local AOO signaling server running on port " << mLocalServerPort << "\n";
            mAooServer->run();
            std::cout << "[HUB] Local AOO signaling server stopped.\n";
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    // Create AOO client endpoint for the send callback
    auto* clientEndpoint = new HubEndpoint();
    clientEndpoint->socketFd = mSocket;
    mClientEndpoint = clientEndpoint;

    mClient.reset(aoo::net::iclient::create(
        (void*)clientEndpoint,
        [](void* user, const char* data, int32_t size, void* addr) -> int32_t {
            return hub_client_send_impl(user, data, size, addr);
        },
        mLocalPort
    ));

    if (!mClient) {
        std::cerr << "[HUB] Failed to create AOO client\n";
        mStartError = "The hub's own connection could not be set up.";
        hub_close(mSocket);
        mSocket = -1;
        delete clientEndpoint;
        mClientEndpoint = nullptr;
        return false;
    }

    // public_address may be a domain (the group link shows it as typed), but what goes on the wire must be numeric:
    // players parse the advertised address with inet_addr(). Not known yet = no override; outside players are kept
    // out until it is (stageJoinRefusal), and the server never hands out this computer's own 127.0.0.1.
    if (const std::string ip = publicIp(); !ip.empty()) {
        const bool named = !mPublicAddressHost.empty();
        mClient->set_self_public_address(ip.c_str(), named ? mPublicAddressPort : mLocalPort);
        if (named)
            std::cout << "[HUB] Advertising public address override: "
                      << ip << (ip != mPublicAddressHost ? " (" + mPublicAddressHost + ")" : std::string())
                      << ":" << (mPublicAddressPort > 0 ? std::to_string(mPublicAddressPort) : std::string("(auto)"))
                      << " (override AOO server's NAT-observed source)\n";
    }
    if (const std::string lanHost = advertisedLanHost(); !lanHost.empty())
        mClient->set_self_local_address(lanHost.c_str(), mLocalPort);   // Loopback signaling -> LAN address in LOGIN


    mRunning = true;

    // Start client run thread (blocking TCP signaling with AOO server)
    mClientRunThread = std::make_unique<std::thread>([this]() {
        std::cout << "[HUB] Client TCP thread started.\n";
        if (mClient) mClient->run();
        std::cout << "[HUB] Client TCP thread stopped.\n";
    });

    (void) hub_ftz_on();   // read the switch here, before the threads that use it
    // Start network receive thread
    mRecvThread = std::make_unique<std::thread>([this]() { networkRecvThread(); });

    // Start send thread
    mSendThread = std::make_unique<std::thread>([this]() { sendThread(); });

    // Resolve the send mode once, here, before any emitter thread exists. Cut-through and pacing are
    // mutually exclusive owners of HubPeer::outBundle; cut-through wins and the pacer thread is not
    // started (it would only hold a 60%-of-period time-constraint claim for nothing).
    // Resolve --inline-listeners first: it can demote cut-through to paced. P = block period @48k; the
    // audio thread's computation claim is P/2; governor budget = 60% of P/2; per-listener work is
    // 10-50 µs, one bundled sendto about 25 µs. With 6 listeners:
    //   @128  budget 800 µs: inline work and cut-through both fit.
    //   @64   budget 400 µs: the typical case fits; the worst case is left to the runtime governor.
    //   @32   budget 200 µs: cut-through is dropped and send mode is forced to paced (the pacer thread
    //         carries the sendto's); inline work alone is arbitrated by the governor.
    // Static gate: typical inline+cut-through estimate 6×(30+25) µs vs budget.
    const bool inlineReq = mInlineListenersReq.load(std::memory_order_relaxed);
    if (inlineReq) {
        const uint64_t blockNsStart = (uint64_t)(1000.0 * mBlockSize / std::max(1, mSampleRate) * 1e6);
        const uint64_t budgetNs = (blockNsStart / 2) * 60ULL / 100ULL;
        const uint64_t estCutThroughNs = 6ULL * (30000ULL + 25000ULL);
        if (mCutThrough.load(std::memory_order_relaxed) && estCutThroughNs > budgetNs) {
            std::cout << "[HUB] --inline-listeners + --cut-through: estimated 6 x (30+25) us = "
                      << (estCutThroughNs / 1000) << " us exceeds 60% of P/2 = " << (budgetNs / 1000)
                      << " us at blocksize " << mBlockSize
                      << " -> cut-through dropped, send mode forced to paced.\n";
            mCutThrough.store(false, std::memory_order_relaxed);
            mSendPacing.store(true, std::memory_order_relaxed);
        }
        mInlineActive.store(true, std::memory_order_release);
    }
    const bool cutThrough = mCutThrough.load(std::memory_order_relaxed);
    if (cutThrough && mSendPacing.load(std::memory_order_relaxed)) {
        std::cout << "[HUB] --cut-through overrides --send-pace (pacer not started).\n";
        mSendPacing.store(false, std::memory_order_relaxed);
    }
    // Paced fan-out emission thread. Started unconditionally (the idle condvar wait costs nothing when
    // --send-pace is off); emission is gated per block by mSendPacing, except under --cut-through, where
    // the listener threads are the emitters.
    if (!cutThrough)
        mPacerThread = std::make_unique<std::thread>([this]() { pacerThread(); });
    // One-line banner so a log tail shows the
    // wire mode. Bundling happens on the emitter: pacer (--send-pace) or
    // listener thread (--cut-through).
    std::cout << "[HUB] DSCP marking: " << (mDscpEnabled ? "EF (voice)" : "off") << "\n";
    // Send-socket mode banner (--connected-sockets).
    std::cout << "[HUB] Send sockets: " << (mConnectedSockets ? "connected per listener" : "shared") << "\n";
    std::cout << "[HUB] Redundancy: LAN " << mRedundancyLan << " / WAN " << mRedundancyWan << " copies per block\n";
    // Send-mode banner (paced / cut-through / legacy inline).
    if (cutThrough)
        std::cout << "[HUB] Send mode: cut-through\n";
    else if (mSendPacing.load(std::memory_order_relaxed))
        std::cout << "[HUB] Send mode: paced (dither "
                  << (mPaceDither.load(std::memory_order_relaxed) ? "on" : "off") << ")\n";
    else
        std::cout << "[HUB] Send mode: inline (unpaced, unbundled)\n";
    // Listener execution mode banner.
    if (inlineReq)
        std::cout << "[HUB] Listener mode: inline (audio thread pumps every listener; no listener RT threads;"
                  << " governor budget 60% of P/2, window " << kInlineWindowBlocks << " blocks)\n";
    else
        std::cout << "[HUB] Listener mode: threaded (one RT thread per listener, fork-join barrier)\n";
    const bool bundleActive = cutThrough || mSendPacing.load(std::memory_order_relaxed);
    std::cout << "[HUB] Bundle packing: " << (mBundleEnabled.load(std::memory_order_relaxed) ? "ON" : "OFF")
              << " (mtu cap " << mBundleMtu << " bytes"
              << (bundleActive ? "" : "; inactive without --send-pace / --cut-through")
              << ")\n";


    // Connect to AOO server
    std::cout << "[HUB] Connecting to AOO server " << aooServerHost << ":" << aooServerPort << " as '" << username << "'\n";
    mClient->connect(aooServerHost.c_str(), aooServerPort, username.c_str(), hubMemberPwd.c_str());

    // Wait for connection
    for (int i = 0; i < 100 && !mConnected.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        if (mClient->events_available()) {
            mClient->handle_events(
                [](void* user, const aoo_event** events, int32_t n) -> int32_t {
                    auto* self = static_cast<SonobusHubServer*>(user);
                    for (int32_t i = 0; i < n; ++i) {
                        if (events[i]->type == AOONET_CLIENT_CONNECT_EVENT) {
                            auto* e = (aoonet_client_event*)events[i];
                            if (e->result > 0) {
                                self->mConnected = true;
                                std::cout << "[HUB] Connected to AOO server\n";
                            } else {
                                std::cerr << "[HUB] Connection failed: " << (e->errormsg ? e->errormsg : "unknown") << "\n";
                            }
                        }
                    }
                    return 1;
                }, this);
        }
    }

    if (!mConnected.load()) {
        std::cerr << "[HUB] Timed out connecting to AOO server\n";
        mStartError = "The hub could not reach the connection server at " + aooServerHost + ":" + std::to_string(aooServerPort) + ".";
        stop();
        return false;
    }

    // Join group
    std::cout << "[HUB] Joining group '" << groupName << "'\n";
    mClient->group_join(groupName.c_str(), groupPassword.c_str());

    // Wait for group join. Players already on the stage can be announced before the answer or with it: their events
    // are kept for the client event thread.
    mEarlyPeerEvents.clear();
    for (int i = 0; i < 50 && !mGroupJoined.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (mClient->events_available()) {
            mClient->handle_events(
                [](void* user, const aoo_event** events, int32_t n) -> int32_t {
                    auto* self = static_cast<SonobusHubServer*>(user);
                    for (int32_t i = 0; i < n; ++i) {
                        if (events[i]->type == AOONET_CLIENT_GROUP_JOIN_EVENT) {
                            auto* e = (aoonet_client_group_event*)events[i];
                            if (e->result > 0) {
                                self->mGroupJoined = true;
                                std::cout << "[HUB] Joined group '" << e->name << "'\n";
                            } else {
                                std::cerr << "[HUB] Failed to join group: " << (e->errormsg ? e->errormsg : "unknown") << "\n";
                            }
                        } else if (events[i]->type == AOONET_CLIENT_PEER_JOIN_EVENT || events[i]->type == AOONET_CLIENT_PEER_LEAVE_EVENT) {
                            auto* e = (aoonet_client_peer_event*)events[i];
                            if (e->result <= 0) continue;
                            EarlyPeerEvent k; k.joined = e->type == AOONET_CLIENT_PEER_JOIN_EVENT; k.user = e->user; k.group = e->group;
                            if (e->address && e->length > 0) memcpy(&k.addr, e->address, std::min<size_t>((size_t)e->length, sizeof(k.addr)));
                            self->mEarlyPeerEvents.push_back(std::move(k));
                        }
                    }
                    return 1;
                }, this);
        }
    }

    if (!mGroupJoined.load()) {
        std::cerr << "[HUB] Timed out joining group\n";
        mStartError = "The hub could not open its stage on the connection server.";
        stop();
        return false;
    }

    sessionBegin(mGroupName, mGroupPassword);   // Recent sessions — the hub now serves this group

    // Start audio processing thread
    mAudioThread = std::make_unique<std::thread>([this]() { audioProcessThread(); });

    // Stats writer. Off the audio thread, flushes the per-block timing histogram to stats.csv in the
    // hub data folder every 5 s. Reads the mStats atomics, with no synchronization with the audio thread.
    mStatsThread = std::make_unique<std::thread>([this]() { statsWriterThread(); });
    mPortCheckThread = std::make_unique<std::thread>([this]() { portCheckThreadMain(); });   
    if (mRunLocalServer) aoo_sb_set_fwprobe_req_handler(&hub_fwprobe_req_from_server);   // answer other hubs' port checks on server_port
    refreshGatewayAndHint(true);
    // From here on a LAN change reaches the connection server and the hints.
    mLanLive.store(true);
    mLanWatchThread = std::make_unique<std::thread>([this]() { lanWatchThreadMain(); });
    g_hubForJoinGate.store(this, std::memory_order_release);
    aoo_sb_set_join_gate(&hub_join_gate); aoo_sb_set_same_player(&hub_same_player);
    aoo_sb_set_stage_max_players(stageSettings().maxPlayers);
    aoo_sb_set_stage_max_channels(stageSettings().maxChannels);

    // Last: it takes in the players who were on the stage before the hub, and they need everything above
    mClientEventThread = std::make_unique<std::thread>([this]() { clientRunThread(); });

    std::cout << "[HUB] Hub server running. Waiting for peers...\n";
    mStarted.store(true);
    return true;
}

void SonobusHubServer::stop() {
    // Teardown must also work after a failed start(). start() creates mServerThread (the local AOO
    // signaling server, blocking in mAooServer->run()) before it binds the hub UDP socket and sets
    // mRunning much later, so a failed start() leaves that thread joinable with mRunning false, and
    // destroying a joinable std::thread calls std::terminate. The running branch is conditional and the
    // resource teardown below always runs; every step is guarded on the resource existing, so a second
    // call (explicit stop() followed by the destructor) is a clean no-op.
    const bool wasRunning = mRunning.exchange(false);
    mStarted.store(false);

    if (wasRunning) {
    std::cout << "[HUB] Stopping hub server...\n";

    if (mClient) {
        if (mGroupJoined.load()) {
            mClient->group_leave(mGroupName.c_str());
        }
        mClient->disconnect();
        mClient->quit();
    }

    if (mAudioThread && mAudioThread->joinable()) mAudioThread->join();
    if (mStatsThread && mStatsThread->joinable()) mStatsThread->join();
    if (mPortCheckThread && mPortCheckThread->joinable()) mPortCheckThread->join();   
    mLanLive.store(false);
    if (mLanWatchThread && mLanWatchThread->joinable()) mLanWatchThread->join();
    aoo_sb_set_fwprobe_req_handler(nullptr);
    aoo_sb_set_conn_event_handler(nullptr);
    { aoo_sb_set_join_gate(nullptr); aoo_sb_set_same_player(nullptr); aoo_sb_set_password_limit(nullptr); }
    { SonobusHubServer* self = this; g_hubForJoinGate.compare_exchange_strong(self, nullptr); }
    if (mSendThread && mSendThread->joinable()) mSendThread->join();
    // Wake + join the pacer (its wait predicate checks mRunning).
    mPacerCv.notify_all();
    if (mPacerThread && mPacerThread->joinable()) mPacerThread->join();
    if (mRecvThread && mRecvThread->joinable()) mRecvThread->join();
    if (mClientEventThread && mClientEventThread->joinable()) mClientEventThread->join();
    if (mClientRunThread && mClientRunThread->joinable()) mClientRunThread->join();

    {
        // Swap the peers out under the lock, then
        // stop+join each listener thread OUTSIDE it before dropping the refs
        // (same ownership-cycle break as removePeer; joining under the
        // exclusive lock could deadlock with a freshly-started listener
        // thread's self-lookup, which takes mPeerMutex shared). The audio
        // thread is already joined above, so its snapshot no longer changes;
        // ~HubPeer runs when the last ref drops, with its join a no-op.
        std::vector<std::shared_ptr<HubPeer>> peers;
        {
            std::lock_guard<std::shared_mutex> lock(mPeerMutex);  // exclusive: mutates mPeers
            peers.swap(mPeers);
            rebuildPeerSnapshotLocked();  // Publish the empty list
        }
        for (auto& p : peers) {
            if (p) p->stopAndJoinListenerThread();
        }
    }
    // Every snapshot reader (audio, pacer,
    // recv) is joined above, so nothing can be using a retired snapshot.
    // Force-drain here, on this control thread, so the removed peers'
    // ~HubPeer run now rather than at hub destruction.
    drainRetiredSnapshots(true);
    {   // previous players: whoever was still here left now
        const int64_t now = hub_now_ms();
        std::lock_guard<std::mutex> g(mRecentMutex);
        for (auto& h : mHistory) if (h.lastLeftMs < h.lastJoinMs) h.lastLeftMs = now;
        historySaveLocked();
    }
    }   // wasRunning

    // From here down runs for a never-started server too.
    // Nothing below the `mRunning = true` line of start() exists in that
    // case (no reader threads, no peers), so this is plain resource release.
    { SonobusHubServer* self = this; if (g_hubForJoinGate.compare_exchange_strong(self, nullptr)) { aoo_sb_set_join_gate(nullptr); aoo_sb_set_same_player(nullptr); aoo_sb_set_password_limit(nullptr); aoo_sb_set_conn_event_handler(nullptr); } }   // a failed start set it
    mClient.reset();   // no run thread ever started for it if !wasRunning

    if (mAooServer) mAooServer->quit();   // unblocks mAooServer->run() in mServerThread
    if (mServerThread) {
        // Never leave a joinable std::thread for ~unique_ptr (= std::terminate).
        // The thread exists only together with mAooServer, whose quit() above
        // makes run() return, so this join is bounded.
        if (mServerThread->joinable()) mServerThread->join();
        mServerThread.reset();
    }
    mAooServer.reset();

    if (mSocket >= 0) {
        hub_close(mSocket);
        mSocket = -1;
    }

    if (mClientEndpoint) {
        delete static_cast<HubEndpoint*>(mClientEndpoint);
        mClientEndpoint = nullptr;
    }

    mConnected = false;
    mGroupJoined = false;
    if (wasRunning) std::cout << "[HUB] Hub server stopped.\n";
}

int SonobusHubServer::getNumConnectedPeers() const {
    // Not locking since this is informational only
    int count = 0;
    for (auto& p : mPeers) {
        if (p && p->active) ++count;
    }
    return count;
}

// GUI snapshot: copies peer state under mPeerMutex briefly. Runs on the JUCE message thread via
// SonobusHubMainWindow's 5Hz timer. Contended only against networkRecvThread and the add/remove
// paths, which hold this mutex briefly; the audio thread holds the lock only across its own
// snapshot/flatten block. Doing the work here keeps the audio thread untouched by UI polling.
static int hub_tap_int(const char* name, int def);   // defined below (hub_taps.conf reader)

SonobusHubServer::UiSnapshot SonobusHubServer::snapshotForUI() const {
    UiSnapshot s;
    s.sampleRate = mSampleRate;
    s.blockSize = mBlockSize;
    s.channels = mChannels;
    s.useOpus = mUseOpus;
    s.opusBitrate = mOpusBitrate;
    s.groupName = mGroupName;
    s.groupPassword = mGroupPassword;   
    s.publicAddressHost = mPublicAddressHost;
    s.publicAddressPort = mPublicAddressPort;
    { std::lock_guard<std::mutex> l(mLanMutex); s.advertisedLanHost = mAdvertisedLanHost; s.lanSubnet = mLanShown; }
    { std::lock_guard<std::mutex> l(mPublicMutex); s.advertisedPublicHost = mAdvertisedPublicHost; s.advertisedPublicPort = mAdvertisedPublicPort; }
    s.localUdpPort = mLocalPort;
    s.aooServerPort = mLocalServerPort;
    s.hubStartedAtMs = mHubStartedAtMs;

    // Bandwidth-in is the cumulative counter
    // updated by networkRecvThread. Bytes-out is aggregated below from each
    // peer's HubEndpoint::sentBytes (the static send impl writes directly
    // there; doing the aggregate read here avoids any audio-path counter
    // touches).
    s.bytesInTotal = mBytesInTotal.load(std::memory_order_relaxed);
    s.holdMode = mHoldMode.load(std::memory_order_relaxed);   
    { std::lock_guard<std::mutex> lk(mPortCheckMutex); s.portCheckText = mPortCheckText; s.portCheckState = mPortCheckState; s.portLocalText = mPortLocalText; s.portCheckVerifiedAtMs = mPortCheckVerifiedAtMs;
      s.portCheckBlocked = mPortCheckBlocked; s.portCheckFailed = mPortCheckFailed; }
    s.publicAddressUnknown = mPublicUnknown.load();

    // CPU sample: process user+sys time over at least 0.9 s, so callers on several threads (window, web page,
    // internals) all read the same steady figure instead of a burst over a few milliseconds.
    {
        std::lock_guard<std::mutex> cl(mCpuMutex);
        struct rusage ru{};
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            uint64_t userUs = (uint64_t)ru.ru_utime.tv_sec * 1000000ULL + ru.ru_utime.tv_usec;
            uint64_t sysUs  = (uint64_t)ru.ru_stime.tv_sec * 1000000ULL + ru.ru_stime.tv_usec;
            int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (mLastCpuSampleMs == 0 || nowMs - mLastCpuSampleMs >= 900) {   // too soon: keep the last figure
                if (mLastCpuSampleMs > 0) {
                    const int64_t dtMs = nowMs - mLastCpuSampleMs;
                    const uint64_t dCpuUs = (userUs + sysUs) - (mLastCpuUserUs + mLastCpuSysUs);
                    mLastCpuPct = (float)((double)dCpuUs / 1000.0 / (double)dtMs * 100.0);   // % of one core
                }
                mLastCpuSampleMs = nowMs;
                mLastCpuUserUs = userUs;
                mLastCpuSysUs = sysUs;
            }
        }
    }
    s.hubCpuPct = mLastCpuPct;
    {
        std::lock_guard<std::mutex> sl(mStageMutex);
        s.stageMaxPlayers = mStage.maxPlayers;
        s.stageMaxChannels = mStage.maxChannels;
        s.stageListingState = mStage.list ? mStageListingState : 0;
        s.stageListingText = mStage.list ? mStageListingText : std::string();
    }

    // Pull peer shared_ptrs out under the lock, then format/copy after release
    // to keep the critical section short. (mPeerMutex is const-accessible
    // via mutable not needed — the lock_guard mutates a member declared
    // non-mutable; we drop the const for the lock by const_cast since the
    // semantics are observer-only.)
    std::vector<std::shared_ptr<HubPeer>> peers;
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        peers.reserve(mPeers.size());
        for (auto& p : mPeers) if (p) peers.push_back(p);
    }

    // Build id → userName index for resolving feed sender names.
    std::unordered_map<int32_t, std::string> idToName;
    idToName.reserve(peers.size());
    for (auto& p : peers) idToName[p->id] = p->userName;

    s.peers.reserve(peers.size());
    for (auto& p : peers) {
        UiPeerSnapshot up;
        up.id = p->id;
        up.userName = p->userName;
        up.recvChannels = p->uiRecvChannels.load(std::memory_order_relaxed);   // Atomic mirror

        char ipBuf[INET6_ADDRSTRLEN] = {};
        const auto* sa = (const struct sockaddr*)&p->addr;
        if (sa->sa_family == AF_INET) {
            auto* sin = (const struct sockaddr_in*)sa;
            inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf));
            up.port = ntohs(sin->sin_port);
        } else if (sa->sa_family == AF_INET6) {
            auto* sin6 = (const struct sockaddr_in6*)sa;
            inet_ntop(AF_INET6, &sin6->sin6_addr, ipBuf, sizeof(ipBuf));
            up.port = ntohs(sin6->sin6_port);
        }
        up.ipAddr = ipBuf;

        up.lastBlocks = p->lastBlocks.load(std::memory_order_relaxed);
        up.lastBlocksNonZero = p->lastBlocksNonZero.load(std::memory_order_relaxed);
        up.smoothedRttMs = p->smoothedRttMs.load(std::memory_order_relaxed);
        up.smoothedRttUpMs = p->smoothedRttUpMs.load(std::memory_order_relaxed);
        up.joinedAtMs = p->joinedAtMs;

        // Peak jitter buffer fill since the last GUI sample. sendThread (1 ms cadence) atomic-maxes the live
        // ratio into this field; we read and reset it here. An instantaneous reading would sit near 0%
        // because the audio thread drains the queue every block; the peak shows headroom over the window.
        float peak = p->jitterBufferPeakFillPct.exchange(0.0f, std::memory_order_relaxed);
        if (peak > 0.0f) up.jitterBufferFillPct = peak;

        // Per-peer network jitter quantiles (recv-thread
        // arrival stats). compute() copies the ring under the peer's own
        // stats lock — never contends with the audio thread.
        {
            // Caller-owned rate window, so this 1 Hz GUI sampler does not reset the stats thread's pps window.
            auto q = p->jstats.compute(p->jstats.uiWin);
            up.jitP50Ms = q.p50; up.jitP95Ms = q.p95; up.jitP99Ms = q.p99;
            up.jitMaxMs = q.maxMs; up.pktRate = q.pps; up.gapPct = q.gapPct;
            {   // Hold in force: the adaptive LAN sink's live depth, or the WAN hold
                const int32_t lb = p->lanDepthBlocks.load(std::memory_order_relaxed);
                up.sinkBufMs = (p->isLan && lb > 0) ? (float) (lb * 1000.0 * (double) mBlockSize / (double) std::max(1, mSampleRate)) : (float) p->abufCurrentMs;
            }
            up.holdAtCeiling = p->holdAtCeiling.load(std::memory_order_relaxed);   
            up.clientRecvBufMs = p->clientRecvBufMs.load(std::memory_order_relaxed);
            up.clientRxUnderruns10s = p->clientRxUnderruns10s.load(std::memory_order_relaxed);   
            up.isRecording = p->isRecording.load(std::memory_order_relaxed) != 0;                   
            up.isSendMuted = p->isSendMuted.load(std::memory_order_relaxed) != 0;                   
            { std::lock_guard<std::mutex> vl(p->verLock); up.clientVersion = p->clientVersion; up.clientOs = p->clientOs; up.clientInstrument = p->clientInstrument; up.clientPlugin = p->clientPlugin; up.shownName = p->shownName; }
            up.clientDevBuf = p->clientDevBuf.load(std::memory_order_relaxed);
            up.clientDevSr = p->clientDevSr.load(std::memory_order_relaxed);
            up.clientIfaceMs = p->clientIfaceMs.load(std::memory_order_relaxed);
            up.clientRxPops10s = p->clientRxPops10s.load(std::memory_order_relaxed);
            up.clientXruns10s = p->clientXruns10s.load(std::memory_order_relaxed);
            up.clientLatFeedAgeS = p->clientLatFeedAgeS.load(std::memory_order_relaxed);
            up.clientRecvBufMode = p->clientRecvBufMode.load(std::memory_order_relaxed);   
            { std::lock_guard<std::mutex> nl(p->clayNamesLock); up.channelNames = p->channelNames; }   
            up.clientRxUnderrunsTotal = p->clientRxUnderrunsTotal.load(std::memory_order_relaxed);   
            up.clientRxPopsTotal = p->clientRxPopsTotal.load(std::memory_order_relaxed);
            up.isLan = p->isLan;
        }

        // Bytes-out: per-peer HubEndpoint::sentBytes is updated by the static
        // send impl. Sum into hub-level aggregate.
        if (p->persistentEndpoint) {
            auto* ep = reinterpret_cast<HubEndpoint*>(p->persistentEndpoint);
            s.bytesOutTotal += (uint64_t)ep->sentBytes;
            up.bytesOut = (uint64_t)ep->sentBytes;   // Per-player Down
        }
        up.bytesIn = p->bytesIn.load(std::memory_order_relaxed);
        up.lostBlocks = p->blkLostTotal.load(std::memory_order_relaxed);   // Drops column

        // Feed allocations: hold outFeedsLock briefly per peer.
        {
            std::lock_guard<std::mutex> flock(p->outFeedsLock);
            up.outFeeds.reserve(p->outFeeds.size());
            for (auto& kv : p->outFeeds) {
                if (!kv.second) continue;
                UiFeedSnapshot uf;
                uf.senderId = kv.first;
                auto it = idToName.find(kv.first);
                uf.senderUserName = (it != idToName.end()) ? it->second : std::string("?");
                uf.channels = kv.second->channels;
                up.outFeeds.push_back(std::move(uf));
            }
        }

        s.peers.push_back(std::move(up));
    }

    // The per-player latency broadcast (/sb/ping + /sb/hxlat) lives in latencyBroadcastTick
    // (statsWriterThread): it must not depend on anyone polling this snapshot.
    return s;
}

// The welcome message goes out this long after a join, when the player's chat is ready for it.
static constexpr int64_t kWelcomeDelayMs = 2000;
static int64_t hub_welcome_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// "/sb/hxnamestate s:userName s:shownName i:announce": the name a player is shown under from now on. Its join
// name stays the key in every other message. Players that do not know the message ignore it.
void SonobusHubServer::sendShownName(const std::string& user, const std::string& shown, bool announce,
                                     const std::vector<std::shared_ptr<HubPeer>>& to) {
    if (mSocket < 0) return;
    char buf[512];
    try {
        osc::OutboundPacketStream m(buf, sizeof(buf));
        m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxnamestate") << user.c_str() << shown.c_str() << (int32_t) (announce ? 1 : 0) << osc::EndMessage;
        for (auto& l : to)
            if (l && l->active && l->addrlen > 0) ::sendto(mSocket, m.Data(), m.Size(), 0, (const struct sockaddr*)&l->addr, l->addrlen);
    } catch (const osc::Exception&) {}
}

// A player changes the name it is shown under without leaving the stage. A name another player uses is turned
// down and the player is told what it keeps. Control path only: a few datagrams from the receive thread.
void SonobusHubServer::applyShownName(const std::shared_ptr<HubPeer>& who, const std::string& want) {
    const bool first = !who->nameHeard.exchange(true, std::memory_order_relaxed);   // the report right after a join is not news
    const std::string target = (want == who->userName) ? std::string() : want;
    std::string before;
    { std::lock_guard<std::mutex> vl(who->verLock); before = who->shownName; }
    if (target == before) return;
    const std::string shownBefore = before.empty() ? who->userName : before;
    const std::string shownNow = target.empty() ? who->userName : target;
    std::vector<std::shared_ptr<HubPeer>> snap;
    { std::shared_lock<std::shared_mutex> lock(mPeerMutex); for (auto& p : mPeers) if (p && p->active) snap.push_back(p); }
    bool taken = hub_same_name(shownNow, "Hub") || hub_same_name(shownNow, mHubUserName);
    for (auto& p : snap) {
        if (taken) break;
        if (p.get() == who.get()) continue;
        std::string other;
        { std::lock_guard<std::mutex> vl(p->verLock); other = p->shownName; }
        taken = hub_same_name(shownNow, p->userName) || (!other.empty() && hub_same_name(shownNow, other));
    }
    if (taken) {
        bool tell = false;
        { std::lock_guard<std::mutex> vl(who->verLock); tell = who->refusedName != shownNow; who->refusedName = shownNow; }
        if (tell) {
            std::cout << "[HUB-NAME] '" << who->userName << "' asked for '" << shownNow << "': in use, stays '" << shownBefore << "'\n";
            sendShownName(who->userName, shownBefore, false, { who });
        }
        return;
    }
    { std::lock_guard<std::mutex> vl(who->verLock); who->shownName = target; who->refusedName.clear(); }
    {   // joining again under the new name finds the same colour at once
        const int c = who->colorIndex.load(std::memory_order_relaxed);
        if (c >= 0) { std::lock_guard<std::mutex> cl(mColorMemoryMutex); mColorByKey["name:" + shownNow] = c; }
    }
    mStageGen.fetch_add(1, std::memory_order_relaxed);   // the listing shows it: check in again
    std::cout << "[HUB-NAME] '" << who->userName << "' is now '" << shownNow << "' (was '" << shownBefore << "')\n";
    for (int k = 0; k < 2; ++k) sendShownName(who->userName, shownNow, !first, snap);   // twice: one lost datagram must not hide it
}

// The stage's welcome message, once to each player about 2 s after the join, as a chat line from "Hub" with the
// tag "welcome". Control path only: the stats thread, one datagram on the hub socket.
void SonobusHubServer::welcomeTick(const std::vector<std::shared_ptr<HubPeer>>& peers) {
    if (mSocket < 0) return;
    const int64_t nowMs = hub_welcome_now_ms();
    for (auto& p : peers) {
        const int64_t due = p->welcomeDueMs.load(std::memory_order_relaxed);
        if (due == 0 || nowMs < due) continue;
        if (!p->active || p->addrlen <= 0) continue;   // waits for the player's address
        p->welcomeDueMs.store(0, std::memory_order_relaxed);
        for (auto& q : peers) {   // names changed on the stage before this player came
            if (!q || q.get() == p.get() || !q->active) continue;
            std::string shown;
            { std::lock_guard<std::mutex> vl(q->verLock); shown = q->shownName; }
            if (!shown.empty()) sendShownName(q->userName, shown, false, { p });
        }
        std::string text;
        { std::lock_guard<std::mutex> l(mStageMutex); text = mStage.welcome; }
        if (text.empty()) continue;
        char buf[4096];
        osc::OutboundPacketStream msg(buf, sizeof(buf));
        try {
            msg << osc::BeginMessage(SB_HXMSG_DOMAIN SB_HXMSG_CHAT) << mGroupName.c_str() << "Hub" << "" << "welcome" << text.c_str() << osc::EndMessage;
        } catch (const osc::Exception&) { continue; }
        ::sendto(mSocket, msg.Data(), msg.Size(), 0, (const struct sockaddr*)&p->addr, p->addrlen);
        p->welcomeSentMs.store(nowMs, std::memory_order_relaxed);
        std::cout << "[HUB-CHAT] welcome sent to '" << p->userName << "' (" << text.size() << " bytes)\n";
    }
}

// Called from statsWriterThread every 200 ms (10-s cadence inside), independent of any viewer: clients
// blank their latency display after 35 s without /sb/hxlat, so this must not depend on a snapshot poll.
void SonobusHubServer::latencyBroadcastTick() {
    std::vector<std::shared_ptr<HubPeer>> peers;
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        peers.reserve(mPeers.size());
        for (auto& p : mPeers) if (p) peers.push_back(p);
    }
    welcomeTick(peers);
    // Broadcast each player's to/from-hub latency to every other hosted client, at the SB_HUB_LAT_BCAST_S
    // interval, so relayed rows can show "->hub X | hub-> Y ms" instead of "via hub". Control path only
    // (small datagrams on the hub UDP socket, same as [HUB-HELLO]); nothing here touches the audio thread.
    //   toHub   = sink-ping RTT/2 (their uplink one-way) + our inbound sink buffer for them
    //   fromHub = source-ping RTT/2 (hub->them one-way)
    {
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        // Interval is a hub tap: SB_HUB_LAT_BCAST_S, default 10 s, 0 = off. Display-only, control path.
        static const int latBcastS = hub_tap_int("SB_HUB_LAT_BCAST_S", 10);   // display-only
        if (latBcastS > 0 && nowMs - mLastLatBroadcastMs >= (int64_t) latBcastS * 1000 && mSocket >= 0) {
            mLastLatBroadcastMs = nowMs; ++mLatBroadcastCount;
            // Hub-originated stock /sb/ping to every player (answered with /sb/pngack, handled
            // in handleSonobusControlMessage) — the per-player RTT source that survives rejoins.
            for (auto& q : peers) {
                if (!q || q->addrlen == 0) continue;
                char pbuf[128];
                try {
                    osc::OutboundPacketStream pm(pbuf, sizeof(pbuf));
                    pm << osc::BeginMessage(SB_HXMSG_DOMAIN "/ping") << osc::TimeTag(aoo_osctime_get()) << osc::EndMessage;
                    ::sendto(mSocket, pm.Data(), pm.Size(), 0, (const struct sockaddr*)&q->addr, q->addrlen);
                } catch (const osc::Exception&) {}
            }
            for (auto& q : peers) {
                if (!q) continue;
                const float rttUp = q->smoothedRttUpMs.load(std::memory_order_relaxed);
                const float rttDn = q->smoothedRttMs.load(std::memory_order_relaxed);
                float toHub = 0.0f, fromHub = 0.0f;
                const int32_t lanBlocks = q->lanDepthBlocks.load(std::memory_order_relaxed);
                const double holdMs = (q->isLan && lanBlocks > 0) ? lanBlocks * 1000.0 * (double) mBlockSize / (double) std::max(1, mSampleRate) : q->abufCurrentMs;
                const bool have = computeHubLatency(rttUp, rttDn, holdMs, toHub, fromHub, q->clientRecvBufMs.load(std::memory_order_relaxed));
                const int32_t uplinkLost = (int32_t) q->blkLostTotal.load(std::memory_order_relaxed);
                // 30-s audit line so the per-player legs can be checked from hub.log
                if (mLatBroadcastCount % 15 == 0)   // every 15th broadcast
                    std::cout << "[HUB-LAT] peer='" << q->userName << "' rttUp=" << rttUp << " rttDown=" << rttDn
                              << " buf=" << holdMs << " -> toHub=" << toHub << " fromHub=" << fromHub << (have ? "" : " (no data)") << "\n";
                // The player's OWN receive health as it reported it (see /sb/hxbuf) — every 3rd pass.
                if (mLatBroadcastCount % 3 == 0 && q->clientRxUnderruns10s.load(std::memory_order_relaxed) >= 0)
                    std::cout << "[HUB-RX] peer='" << q->userName << "' underruns10s=" << q->clientRxUnderruns10s.load(std::memory_order_relaxed)
                              << " pops10s=" << q->clientRxPops10s.load(std::memory_order_relaxed)
                              << " xruns10s=" << q->clientXruns10s.load(std::memory_order_relaxed)
                              << " totals=" << q->clientRxUnderrunsTotal.load(std::memory_order_relaxed) << "/" << q->clientRxPopsTotal.load(std::memory_order_relaxed)
                              << " latfeed_age_s=" << q->clientLatFeedAgeS.load(std::memory_order_relaxed)   // -1 = old client / never
                              << " (player-side)\n";
                if (!have) continue;   // no ping data yet
                char lbuf[512];
                try {
                    osc::OutboundPacketStream omsg(lbuf, sizeof(lbuf));
                    const float rttForDisplay = rttDn > 0.0f ? rttDn : rttUp;
                    {   // This player's uplink rate (kbit/s, wire bytes into the hub) since the last broadcast
                        const uint32_t nowMsU = (uint32_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                        const uint64_t bi = q->bytesIn.load(std::memory_order_relaxed);
                        if (q->latSnapMs != 0 && nowMsU > q->latSnapMs) q->latUpKbps = (float)((double)(bi - q->latBytesInSnap) * 8.0 / (double)(nowMsU - q->latSnapMs));
                        q->latBytesInSnap = bi; q->latSnapMs = nowMsU;
                    }
                    if (q->colorIndex.load(std::memory_order_relaxed) < 0) {   // a player that sends no report: by its name
                        unsigned used = 0;
                        for (auto& o : peers) if (o && o.get() != q.get() && o->active) { const int c = o->colorIndex.load(std::memory_order_relaxed); if (c >= 0 && c < 10) used |= 1u << c; }
                        q->colorIndex.store(colorPick(std::string(), q->userName, used), std::memory_order_relaxed);
                        std::cout << "[HUB-COLOR] '" << q->userName << "' -> " << q->colorIndex.load(std::memory_order_relaxed) << " (no report: by name)\n";
                    }
                    std::string inst, shown;   // That player's instrument and changed name, as it reported them (/sb/hxver)
                    { std::lock_guard<std::mutex> vl(q->verLock); inst = q->clientInstrument; shown = q->shownName; }
                    omsg << osc::BeginMessage(SB_HXFULLMSG_LAT)
                         << q->userName.c_str() << toHub << fromHub << uplinkLost   // + blocks the hub lost on THEIR uplink (per player, same for every viewer)
                         << rttForDisplay                                             // Raw round trip, so a player's own header can show the SAME model as everyone's rows
                         << (int32_t) q->isRecording.load(std::memory_order_relaxed) // That player is recording (older clients ignore it)
                         << q->latUpKbps                                              // Their uplink rate, kbit/s (older clients ignore it)
                         << (int32_t) q->isSendMuted.load(std::memory_order_relaxed) // That player muted its send (older clients ignore it)
                         << q->clientIfaceMs.load(std::memory_order_relaxed)         // Their audio interface in + out, ms, -1 = not known (older clients ignore it)
                         << inst.c_str()                                              // Their instrument, empty = none (older clients ignore it)
                         << shown.c_str()                                             // Their changed name, empty = as joined (older clients ignore it)
                         << (int32_t) q->colorIndex.load(std::memory_order_relaxed)  // Their chat colour on this stage, -1 = none (older clients ignore it)
                         << osc::EndMessage;
                    for (auto& l : peers) {
                        if (!l || l->addrlen == 0) continue;   // A player gets its OWN entry too (header "you")
                        ::sendto(mSocket, omsg.Data(), omsg.Size(), 0,
                                 (const struct sockaddr*)&l->addr, l->addrlen);
                    }
                } catch (const osc::Exception& e) {
                    std::cerr << "[HUB-LAT] build failed: " << e.what() << "\n";
                }
            }
        }
    }
}

// IPv4 CIDR match for per-peer sink-buffer sizing.
// Handshake-time only (called from addPeer under mPeerMutex). IPv6 and parse
// failures classify as NOT-LAN — the safe direction (peer keeps the fat
// WAN-safe buffer).

// Adaptive WAN sinks on the hub: SB_HUB_ADAPT_WAN=1 (env, or a line in the hub's taps file
// SB_TAPS_FILE, hub_taps.conf) puts every WAN peer's inbound sink under the aoo adaptive-depth
// policy (sink.cpp adapt_*: measured arrival jitter + glitch-budget headroom, grow = PLC refill,
// shrink = one splice) instead of the fixed --sink-buffer (12 ms). Tuning via the SB_AOO_ADAPT_*
// taps in the same file. LAN sinks untouched. Read once per process; never on the audio thread.
// Generic hub tap reader: env first, then the hub's taps file (SB_TAPS_FILE).
// Read once per key by the callers (function statics); never on the audio thread's hot path.
static std::string hub_tap_str(const char* name, const char* def){
    if (const char* e = std::getenv(name); e && e[0]) return std::string(e);
    if (const char* tf = std::getenv("SB_TAPS_FILE"); tf && tf[0]){
        if (FILE* f = std::fopen(tf, "r")){
            char line[256]; const size_t n = std::strlen(name); std::string out(def);
            while (std::fgets(line, sizeof(line), f)){
                if (!std::strncmp(line, name, n) && line[n] == '='){ out = line + n + 1; while (!out.empty() && (out.back()=='\n' || out.back()=='\r')) out.pop_back(); break; }
            }
            std::fclose(f); return out;
        }
    }
    return std::string(def);
}
static int hub_tap_int(const char* name, int def){ const std::string v = hub_tap_str(name, ""); return v.empty() ? def : std::atoi(v.c_str()); }

// Tap SB_HUB_HOLD_FLOOR_SETTING: 1 = WAN players start at the setting and it is their floor.
static bool hub_hold_floor_setting(){
    static int cached = -1;
    if (cached < 0) cached = (hub_tap_int("SB_HUB_HOLD_FLOOR_SETTING", 0) == 1) ? 1 : 0;
    return cached == 1;
}
// SB_HUB_LOOPBACK_FIX (default 1): a player on the hub machine itself (127.0.0.0/8) is a LAN player; the signaling
// server gives such a pair loopback addresses, so its address no longer falls inside the LAN subnet. Handshake only.
static bool hub_loopback_fix(){
    static const bool v = hub_tap_int("SB_HUB_LOOPBACK_FIX", 1) != 0;
    return v;
}
static bool hub_addr_is_loopback(const struct sockaddr_storage& addr){
    if (addr.ss_family != AF_INET) return false;
    const auto* sin = reinterpret_cast<const struct sockaddr_in*>(&addr);
    return (ntohl(sin->sin_addr.s_addr) >> 24) == 127;
}
static int hub_adapt_wan_enabled(){
    static int cached = -1;
    if (cached < 0){
        cached = 0;
        if (const char* e = std::getenv("SB_HUB_ADAPT_WAN"); e && e[0]) cached = std::atoi(e) > 0 ? 1 : 0;
        else if (const char* tf = std::getenv("SB_TAPS_FILE"); tf && tf[0]){
            if (FILE* f = std::fopen(tf, "r")){
                char line[256];
                while (std::fgets(line, sizeof(line), f)){
                    if (!std::strncmp(line, "SB_HUB_ADAPT_WAN=", 17)){ cached = std::atoi(line + 17) > 0 ? 1 : 0; break; }
                }
                std::fclose(f);
            }
        }
        std::cout << "[HUB] adaptive WAN sinks: " << (cached ? "ON" : "off") << "\n";
    }
    return cached;
}

// Test switches for the WAN hold and the receive thread (env or hub taps file). Unset = the defaults.
static double hub_tap_double(const char* name, double def){ const std::string v = hub_tap_str(name, ""); return v.empty() ? def : std::atof(v.c_str()); }
// SB_HUB_HOLD_FLOOR_MS: lowest hold a WAN player can get (ms).
static double hub_hold_floor_ms(double def){
    static const double v = std::min(40.0, std::max(1.0, hub_tap_double("SB_HUB_HOLD_FLOOR_MS", def)));
    return v;
}
// SB_HUB_HOLD_MARGIN_MS: safety margin added to the measured arrival gap (ms, on top of one block).
static double hub_hold_margin_ms(){
    static const double v = std::min(10.0, std::max(0.0, hub_tap_double("SB_HUB_HOLD_MARGIN_MS", 1.0)));
    return v;
}
// The WAN hold is set in whole blocks, so it is rounded up once. SB_HUB_HOLD_BLOCKS=0 sets it in whole milliseconds.
static bool hub_hold_blocks(){
    static const bool v = (hub_tap_int("SB_HUB_HOLD_BLOCKS", 1) == 1) && !hub_adapt_wan_enabled();
    return v;
}
// SB_HUB_HOLD_FINE=1: the hold target reads the arrival gaps in 0.25-ms steps instead of whole milliseconds.
static bool hub_hold_fine(){
    static const bool v = (hub_tap_int("SB_HUB_HOLD_FINE", 0) == 1);
    return v;
}
// SB_HOLD_LATENESS=1: the hold is sized from late events against the stream's own schedule (measured in the sink),
// not from the gaps between arrivals.
static bool hub_hold_lateness(){
    static const bool v = (hub_tap_int("SB_HOLD_LATENESS", 0) == 1);
    return v;
}
static bool hub_hold_lateness_log(){   // 1 or 2: the sink measures, the 10-s pass logs what it saw
    static const bool v = (hub_tap_int("SB_HOLD_LATENESS", 0) >= 1);
    return v;
}
// After a join the hold grows at the first dry spells, keeps growing for cause until the commit, and quick
// jump and commit come at fixed times after the join. SB_HOLD_EARLY_REACT=0 turns this off.
static bool hub_hold_early(){
    static const bool v = (hub_tap_int("SB_HOLD_EARLY_REACT", 1) == 1);
    return v;
}
// SB_HOLD_ALLOW_PER_MIN=<n>: late events a minute the hold does not cover. Unset = the rules in force.
static bool hub_hold_allow_set(){
    static const bool v = hub_tap_double("SB_HOLD_ALLOW_PER_MIN", -1.0) >= 0.0;
    return v;
}
static double hub_hold_allow(double def){
    static const double v = hub_tap_double("SB_HOLD_ALLOW_PER_MIN", -1.0);
    return v >= 0.0 ? v : def;
}
// SB_HUB_HOLD_FOLLOW=1: the hold also grows when the measured target stays a block or more above it for 30 s.
static bool hub_hold_follow(){
    static const bool v = (hub_tap_int("SB_HUB_HOLD_FOLLOW", 0) == 1);
    return v;
}
// A step down that is taken back within ten minutes doubles the calm time the next one needs.
// SB_HOLD_FLAP_GUARD=0 turns this off.
static bool hub_hold_flap_guard(){
    static const bool v = (hub_tap_int("SB_HOLD_FLAP_GUARD", 1) == 1);
    return v;
}
// One-step return of the hold after a stall. SB_HUB_HOLD_FAST_DECAY=0 keeps only the slow steps.
static bool hub_hold_fast_decay(){
    static const bool v = (hub_tap_int("SB_HUB_HOLD_FAST_DECAY", 1) == 1);
    return v;
}
static int32_t hub_hold_to_blocks(double ms, double blockMs){ return std::max<int32_t>(2, (int32_t) std::ceil(ms / blockMs - 1e-6)); }
// The hold comes down only when the last minute had no more gaps above the lower level than the allowance, counting
// the stalls longer than the ceiling too. SB_HUB_HOLD_DECAY_GATE=0 leaves those stalls out.
static bool hub_hold_decay_gate(){
    static const bool v = (hub_tap_int("SB_HUB_HOLD_DECAY_GATE", 1) == 1);
    return v;
}
// SB_HUB_RX_RT=1: the receive thread asks for real-time scheduling (macOS).
static bool hub_rx_rt(){
    static const bool v = hub_tap_int("SB_HUB_RX_RT", 0) == 1;
    return v;
}

// LAN sinks under the adaptive LAN profile (zero tolerance). Default ON; SB_HUB_ADAPT_LAN=0 (env or hub taps file) = fixed hold.
static int hub_adapt_lan_enabled(){
    static int cached = -1;
    if (cached < 0){ cached = hub_tap_int("SB_HUB_ADAPT_LAN", 1) > 0 ? 1 : 0; std::cout << "[HUB] adaptive LAN sinks (zero tolerance): " << (cached ? "ON" : "off") << "\n"; }
    return cached;
}

static int hub_asrc_enabled(){
    // ASRC defaults off. The linear-interpolation dynamic resampler, applied to every stream against
    // the hub's software clock, is smooth on sines but adds continuous high-frequency grit on music.
    // Without it, clock drift costs a rare buffer correction instead. SB_HUB_ASRC_ON=1 enables it.
    static const int on = [](){ const char* e = getenv("SB_HUB_ASRC_ON");
                                return (e && e[0]=='1') ? 1 : 0; }();
    return on;
}

// LAN or WAN for one address: inside --lan-subnet when given, else inside a subnet of any physical interface.
bool SonobusHubServer::addrMatchesLanSubnet(const struct sockaddr_storage& addr) const {
    if (addr.ss_family != AF_INET) return false;
    const uint32_t ip = ntohl(reinterpret_cast<const struct sockaddr_in*>(&addr)->sin_addr.s_addr);
    std::lock_guard<std::mutex> l(mLanMutex);
    return hublan::isLanAddr(ip, mLan, mLanOverride ? &mLanOverrideNet : nullptr);
}

void SonobusHubServer::setLanSubnet(const std::string& cidr) {
    std::lock_guard<std::mutex> l(mLanMutex);
    mLanOverride = hublan::parseCidr(cidr, mLanOverrideNet);
    if (mLanOverride) { mLanOverrideNet.ifname = "--lan-subnet"; mLanSubnetCidr = mLanOverrideNet.cidr(); }
    else if (!cidr.empty()) std::cerr << "[HUB-LAN] WARNING: --lan-subnet '" << cidr << "' is not a subnet like 192.168.1.0/24; finding the LAN myself\n";
}

// Look at the machine's interfaces and take the LAN from them. Control path: start(), the watch thread, a join.
// True when the subnet, the attached subnets or the advertised address changed.
bool SonobusHubServer::lanRefresh(const char* why) {
    std::lock_guard<std::mutex> one(mLanRefreshMutex);   // one look at a time, so a change is pushed in order
    const hublan::Os os = hublan::hostOs();
    const std::vector<hublan::Iface> ifs = hublan::enumerate();
    const hublan::Choice c = hublan::choose(ifs, hublan::defaultRouteAddr(), os);
    mLanLastLookMs.store((int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    std::string host, shown, was, wasHost, also;
    bool first = false, found = false, forced = false;
    {
        std::lock_guard<std::mutex> l(mLanMutex);
        const hublan::Net* ov = mLanOverride ? &mLanOverrideNet : nullptr;
        host = mLanLoopbackSignaling ? hublan::advertisedHost(c, ov, ifs, os) : std::string();
        first = !mLanKnown;
        // With --lan-subnet only the advertised address can change.
        if (!first && host == mAdvertisedLanHost && (ov || c == mLan)) { mLan = c; return false; }
        was = mLanShown; wasHost = mAdvertisedLanHost;
        mLan = c;
        mLanPassedOver = hublan::passedOver(ifs, c, os);
        for (auto& n : mLanPassedOver) also += (also.empty() ? "" : ", ") + n.ifname + " " + hublan::ipText(n.addr);
        mLanKnown = true;
        mAdvertisedLanHost = host;
        if (!ov) mLanSubnetCidr = c.found ? c.primary.cidr() : std::string();
        mLanShown = shown = hublan::shownText(c, ov);
        found = c.found; forced = ov != nullptr;
        mLanSettled.store(forced || c.viaDefaultRoute);
        mLanGen.fetch_add(1);
    }
    std::ostringstream o;
    o << "[HUB-LAN] " << (first ? "" : "CHANGED: ") << "LAN subnet " << shown;
    if (!forced && found && !c.viaDefaultRoute) o << " [not the default route]";
    if (!forced && !found) o << " - no physical network interface, every player is WAN until one appears";
    o << "; hub LAN address " << (host.empty() ? std::string(mLanLoopbackSignaling ? "none" : "from the connection") : host);
    if (!also.empty()) o << "; not used (virtual): " << also;
    if (!first) o << "; was " << (was.empty() ? "unknown" : was) << (wasHost.empty() ? "" : ", " + wasHost);
    o << " (" << why << ")";
    std::cout << o.str() << std::endl;
    if (!first && mLanLive.load()) {
        lanPush();
        lanReportPeers();
    }
    return true;
}

// The connection server and the hints take the current LAN. Control path.
void SonobusHubServer::lanPush() {
    std::string cidr, host;
    { std::lock_guard<std::mutex> l(mLanMutex); cidr = mLanSubnetCidr; host = mAdvertisedLanHost; }
    if (mRunLocalServer) aoo_sb_set_hub_lan(cidr.c_str(), host.c_str());
    refreshGatewayAndHint(false);
}

// A connected player keeps the class it joined with. Changing a running player between the LAN and the WAN
// receive buffer rebuilds its queues, which cuts its audio, so the new class is taken at its next join.
void SonobusHubServer::lanReportPeers() {
    std::vector<hublan::PeerClass> peers;
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        for (auto& p : mPeers) {
            if (!p || !p->active || p->addr.ss_family != AF_INET) continue;
            peers.push_back({ p->userName, ntohl(reinterpret_cast<const struct sockaddr_in*>(&p->addr)->sin_addr.s_addr), p->isLan });
        }
    }
    std::vector<size_t> changed;
    std::vector<hublan::Net> virt;
    {
        std::lock_guard<std::mutex> l(mLanMutex);
        changed = hublan::classChanges(peers, mLan, mLanOverride ? &mLanOverrideNet : nullptr, hub_loopback_fix());
        if (mLan.found && !mLanOverride) virt = mLanPassedOver;
    }
    for (size_t k : changed)
        std::cout << "[HUB-LAN] '" << peers[k].name << "' (" << hublan::ipText(peers[k].ip) << ") joined as " << (peers[k].isLan ? "LAN" : "WAN")
                  << " and is " << (peers[k].isLan ? "WAN" : "LAN") << " now: it keeps its receive buffer until it joins again (no cut in its audio)" << std::endl;
    // A player that came in over a VPN or tunnel address of this machine stays on that path.
    for (auto& kv : hublan::viaVirtual(peers, virt))
        std::cout << "[HUB-LAN] '" << peers[kv.first].name << "' (" << hublan::ipText(peers[kv.first].ip) << ") is connected through "
                  << virt[kv.second].ifname << " (virtual), not the LAN: it stays on that path until it joins again" << std::endl;
}

// A join from an address that is not on a known LAN: look once more before it is classified, so a network that
// came up a moment ago counts. Client event thread, before the peer lock, at most once a second.
void SonobusHubServer::lanLookBeforeJoin(const void* sockaddr) {
    if (!sockaddr || ((const struct sockaddr*) sockaddr)->sa_family != AF_INET) return;
    struct sockaddr_storage ss {};
    memcpy(&ss, sockaddr, sizeof(struct sockaddr_in));
    if (addrMatchesLanSubnet(ss) || hub_addr_is_loopback(ss)) return;
    const int64_t now = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - mLanLastLookMs.load() < 1000) return;
    lanRefresh("a player joined");
}

// For as long as the hub runs: every 2 s until a physical default-route interface is in use (for two minutes
// at most), every 10 s after that (an address change, a cable moved). Two cheap system calls per look; nothing on the audio path.
void SonobusHubServer::lanWatchThreadMain() {
    hub_set_thread_name("hub-lan-watch");
    if (mLanGen.load() != mLanStartGen) {   // changed while the hub was starting: the values start() used are old
        std::lock_guard<std::mutex> one(mLanRefreshMutex);
        lanPush();
        lanReportPeers();
    }
    auto last = std::chrono::steady_clock::now();
    int quickLooks = 0;   // looks at the 2 s pace since the LAN was last settled
    while (mRunning.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        publicTick();
        const bool quick = !mLanSettled.load() && quickLooks < 60;   // two minutes, then the slow pace either way
        if (std::chrono::steady_clock::now() - last < std::chrono::seconds(quick ? 2 : 10)) continue;
        last = std::chrono::steady_clock::now();
        lanRefresh("network check");
        quickLooks = mLanSettled.load() ? 0 : std::min(quickLooks + 1, 60);
    }
}

// The default gateway and the "you are at the hub's site" hint. At start and after a LAN change.
void SonobusHubServer::refreshGatewayAndHint(bool atStart) {
    // the shared-address rule of the join check (SB_HUB_TEST_GATEWAY: test aid, run-scoped)
    const std::string testGw = hub_tap_str("SB_HUB_TEST_GATEWAY", "");
    const std::string gw = testGw.empty() ? hub_default_gateway() : testGw;
    const std::string lanHost = advertisedLanHost();
    bool gwChanged = false;
    { std::lock_guard<std::mutex> l(mStageMutex); gwChanged = mGatewayIp != gw; mGatewayIp = gw; }
    {
        const std::string pub = publicIp();
        std::lock_guard<std::mutex> hl(mHairpinMutex);
        mHairpinGatewayIp = gw;
        mHairpinPublicIp = pub;
        // A player at this site asks before it connects (stage ping) and is told the local address: no trip through the router
        if (mRunLocalServer && (atStart ? !lanHost.empty() : true)) {
            aoo_sb_set_lan_hint(gw.c_str(), pub.c_str(), lanHost.c_str(), mLocalServerPort);
            if (!lanHost.empty())
                std::cout << "[HUB-HAIRPIN] players arriving from " << (gw.empty() ? std::string("-") : gw) << " or " << (pub.empty() ? std::string("-") : pub)
                          << " are told " << lanHost << ":" << mLocalServerPort << " before they connect\n";
        }
    }
    if (atStart || gwChanged)
        std::cout << "[HUB-REMOVED] default gateway " << (gw.empty() ? std::string("not found") : gw) << (testGw.empty() ? "" : " (SB_HUB_TEST_GATEWAY)")
                  << ": a removal's address is not used for players who arrive from it\n";
}

// Build one peer's connected send socket. Control path only (addPeer, exclusive mPeerMutex held):
// allocates a descriptor, logs one line. Mirrors the shared socket's options: same local address/port
// (SO_REUSEADDR + SO_REUSEPORT, bound via getsockname of mSocket so the client keeps seeing the hub's
// known port as the source), the 4 MB SO_RCVBUF (this socket receives everything that peer sends: the
// kernel steers all of X's datagrams to the socket connected to X), DSCP EF + NET_SERVICE_TYPE_VO when
// --dscp is on, O_NONBLOCK. connect() on UDP is local state only (no packet), so it is equally fine for
// NAT'd WAN peers. Any failure returns -1 and that peer keeps the shared sendto path.
// Also called from rebindPeerEndpointLocked (same lock, same thread class) with `prev` = the
// destination being replaced, for the log line only.
int SonobusHubServer::openConnectedSendSocket(const struct sockaddr_storage& peerAddr,
                                              socklen_t peerAddrLen,
                                              const std::string& userName,
                                              const HubDest* prev,
                                              int* errOut) {
    if (errOut) *errOut = 0;
    if (mSocket < 0) return -1;
    if (peerAddr.ss_family != AF_INET || peerAddrLen < (socklen_t)sizeof(struct sockaddr_in)) return -1;
    auto fail = [&](const char* what, int fd) {
        const int e = hub_sockerr();   // before close() can clobber it
        if (errOut) *errOut = e;
        std::cerr << "[HUB-SOCK] '" << userName << "': " << what << " failed (errno " << e << " " << strerror(e)
                  << ") — this peer uses the shared socket\n";
        if (fd >= 0) hub_close(fd);
        return -1;
    };
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return fail("socket", -1);
    int one = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0
        || ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0)
        return fail("SO_REUSEADDR/SO_REUSEPORT", fd);
    if (mDscpEnabled) {
        int tos_ef = 0xB8;
        if (::setsockopt(fd, IPPROTO_IP, IP_TOS, &tos_ef, sizeof(tos_ef)) != 0)
            std::cerr << "[HUB-SOCK] '" << userName << "': warning: could not set DSCP EF\n";
#ifdef SO_NET_SERVICE_TYPE
        int st = NET_SERVICE_TYPE_VO;
        ::setsockopt(fd, SOL_SOCKET, SO_NET_SERVICE_TYPE, &st, sizeof(st));
#endif
    }
    {
        int kts = 1;   // Kernel receive timestamps for [HUB-KJIT]
#if defined(SO_TIMESTAMP_MONOTONIC)
        ::setsockopt(fd, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &kts, sizeof(kts));
#elif defined(SO_TIMESTAMPNS)
        ::setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &kts, sizeof(kts));
#elif defined(_WIN32)
        (void) kts; if (hub_win_rx_ts_on) hub_win_rx_ts_enable(fd);
#endif
    }
    {
        int rcvbuf = 4 * 1024 * 1024;  // same as mSocket: this socket carries the peer's inbound audio
        if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) < 0)
            std::cerr << "[HUB-SOCK] '" << userName << "': warning: SO_RCVBUF failed: " << strerror(hub_sockerr()) << "\n";
    }
    struct sockaddr_storage local;
    socklen_t localLen = sizeof(local);
    if (::getsockname(mSocket, (struct sockaddr*)&local, &localLen) != 0) return fail("getsockname", fd);
    if (::bind(fd, (struct sockaddr*)&local, localLen) != 0) return fail("bind", fd);
    // A send on a socket the kernel has killed under us (SOF_DEFUNCT / SS_CANTSENDMORE, not a vanished
    // peer, which is ECONNREFUSED/EHOSTUNREACH via ICMP) must return EPIPE, not raise SIGPIPE.
    // healEpipeSockets() replaces such a socket.
    
#ifdef SO_NOSIGPIPE
    { int nsp = 1; ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nsp, sizeof(nsp)); }
#endif

    if (::connect(fd, (const struct sockaddr*)&peerAddr, sizeof(struct sockaddr_in)) != 0) return fail("connect", fd);
    if (hub_set_nonblock(fd) < 0) return fail("O_NONBLOCK", fd);
    hub_udp_setup(fd);

    char ipStr[INET_ADDRSTRLEN] = {};
    const auto* sin = reinterpret_cast<const struct sockaddr_in*>(&peerAddr);
    inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr));
    if (prev) {
        char wasStr[INET_ADDRSTRLEN] = {};
        int wasPort = 0;
        if (prev->addr.ss_family == AF_INET) {
            const auto* was = reinterpret_cast<const struct sockaddr_in*>(&prev->addr);
            inet_ntop(AF_INET, &was->sin_addr, wasStr, sizeof(wasStr));
            wasPort = ntohs(was->sin_port);
        }
        std::cout << "[HUB-SOCK] re-connected send socket fd=" << fd << " for '" << userName
                  << "' -> " << ipStr << ":" << ntohs(sin->sin_port)
                  << " (was " << wasStr << ":" << wasPort << ", old fd=" << prev->connFd << ")\n";
    } else {
        std::cout << "[HUB-SOCK] connected send socket fd=" << fd << " for '" << userName
                  << "' -> " << ipStr << ":" << ntohs(sin->sin_port)
                  << " (bound :" << mLocalPort << ")\n";
    }
    return fd;
}

// A peer's source address moved (NAT rebind on WAN, client re-connect from a new ephemeral port,
// Wi-Fi to Ethernet). The caller has already written peer->addr/addrlen; this makes the peer's
// persistentEndpoint, the target of every feed datagram and AOO reply, follow it.
// Discipline (see HubEndpoint lifetime rule + PeerSnapshot ownership rule):
//   1. build the new HubDest fully (sockaddr + socket()/connect() when the
//      old destination had a connected fd: a 1:1 replacement, so the
//      connected-socket count the recv thread's poll set is sized for never
//      grows; a failed connect() falls back to sendto on the new sockaddr);
//   2. release-store it into ep->dest, the one atomic swap readers see;
//   3. retire the old HubDest with the current snapshot gen k into
//      mRetiredDests; the caller's rebuildPeerSnapshotLocked() bumps to k+1
//      and drainRetiredSnapshots() closes + frees it once every reader has
//      acked past k (and the peer's outFeedsLock has been taken once).
// Never closes anything itself; never called with a send in flight on this
// thread. Control path only: exclusive mPeerMutex, allocates, logs.
// `mode` defaults to IfAddrChanged; ForceReopen / ForceShared take the same swap path for a socket
// the kernel killed under us (healEpipeSockets): same address, new HubDest, old one retired for the
// drain to close. The recv thread's poll set follows at the caller's rebuild, so the dead fd stops
// being polled too.
void SonobusHubServer::rebindPeerEndpointLocked(const std::shared_ptr<HubPeer>& peer, const char* why,
                                                RebindMode mode, int* errOut) {
    if (errOut) *errOut = 0;
    if (!peer || !peer->persistentEndpoint || peer->addrlen <= 0) return;
    auto* ep = reinterpret_cast<HubEndpoint*>(peer->persistentEndpoint);
    HubDest* old = ep->dest.load(std::memory_order_relaxed);   // we are the only writer (exclusive lock)
    if (mode == RebindMode::IfAddrChanged
        && old->addrlen == peer->addrlen
        && memcmp(&old->addr, &peer->addr, (size_t)peer->addrlen) == 0) {
        return;   // same destination: nothing to swap, no socket churn
    }

    auto* nd = new HubDest();
    memcpy(&nd->addr, &peer->addr, sizeof(peer->addr));
    nd->addrlen = peer->addrlen;
    nd->connFd = -1;
    // IfAddrChanged keeps what the peer had (connected stays connected, shared
    // stays shared); ForceReopen always tries a fresh connect()ed socket (the
    // peer is on the shared socket after an EPIPE fallback, old->connFd < 0).
    if (mConnectedSockets && (mode == RebindMode::ForceReopen
                              || (mode == RebindMode::IfAddrChanged && old->connFd >= 0))) {
        nd->connFd = openConnectedSendSocket(nd->addr, nd->addrlen, peer->userName, old, errOut);
    }
    if (mode == RebindMode::ForceReopen && nd->connFd < 0 && old->connFd < 0) {
        delete nd;   // shared -> shared: nothing to swap; the caller logs the errno
        return;
    }
    if (nd->connFd < 0 && mode == RebindMode::IfAddrChanged) {   // forced modes: the caller logs
        char newStr[INET6_ADDRSTRLEN] = {}, wasStr[INET6_ADDRSTRLEN] = {};
        int newPort = 0, wasPort = 0;
        if (nd->addr.ss_family == AF_INET) {
            const auto* sa = reinterpret_cast<const struct sockaddr_in*>(&nd->addr);
            inet_ntop(AF_INET, &sa->sin_addr, newStr, sizeof(newStr)); newPort = ntohs(sa->sin_port);
        }
        if (old->addr.ss_family == AF_INET) {
            const auto* sa = reinterpret_cast<const struct sockaddr_in*>(&old->addr);
            inet_ntop(AF_INET, &sa->sin_addr, wasStr, sizeof(wasStr)); wasPort = ntohs(sa->sin_port);
        }
        std::cout << "[HUB-SOCK] re-targeted send endpoint for '" << peer->userName
                  << "' -> " << newStr << ":" << newPort
                  << " (was " << wasStr << ":" << wasPort << ", shared socket) [" << why << "]\n";
    }

    // The swap. Release pairs with the acquire in hub_send_bare /
    // hub_bundle_same_dest / the recv thread's poll-set rebuild.
    ep->dest.store(nd, std::memory_order_release);

    // Retire the old destination under the gen the caller is about to bump.
    RetiredDest rd;
    rd.gen  = mPeerListGen.load(std::memory_order_relaxed);
    rd.dest = old;
    rd.heap = (old != &ep->dest0);
    rd.peer = peer;
    // The drain decrements after ::close.
    if (old->connFd >= 0) ep->connFdsPendingClose.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> rl(mRetiredSnapMutex);
        mRetiredDests.push_back(std::move(rd));
    }
}

// Self-heal for connected send sockets the kernel has killed under us. On Darwin a send() on a UDP
// socket returns EPIPE from exactly one place, sosendcheck(), for exactly two states: SOF_DEFUNCT
// (sodefunct(), e.g. an NECP verdict such as a Local Network privacy re-evaluation) or SS_CANTSENDMORE
// (shutdown()). Neither is transient and neither is about the peer: the socket is dead for the rest of
// its life while the same 4-tuple through a fresh socket (or sendto on the shared socket) works. That
// is the opposite of ECONNREFUSED / EHOSTUNREACH (ICMP echo of a vanished peer, cleared by the read,
// handled by peer-timeout), which this function ignores. A defunct socket is also sodisconnect()ed:
// the peer's inbound audio then falls through to the shared socket (still attributed by byAddr4), and
// the dead fd reads EOF forever; the recv thread flags that as EPIPE too.
//
// Two phases, because an immediate re-connect of the same 4-tuple fails: the dead fd is only retired
// at the swap and stays hashed until the drain's ack rule closes it, so connect() collides, and the
// peer must not wait for that.
//   1. EPIPE seen  -> ForceShared now (the peer keeps working on sendto),
//      reopenPending + a >= kConnReopenDelayMs holdoff.
//   2. later scans -> once every retired connected fd of the peer is closed
//      (connFdsPendingClose == 0) and the holdoff passed: ForceReopen (fresh
//      socket + connect()). Success: connected again. Failure: retry only on
//      collision-class errnos, spaced >= kConnReopenDelayMs, kConnReopenMax
//      attempts in total per peer; a policy errno (EPERM/EACCES/EHOSTUNREACH/
//      ENETUNREACH/EADDRNOTAVAIL) or an exhausted budget = shared for good.
//      A re-opened socket that dies again re-enters phase 1 (same budget).
// statsWriterThread only (~1 s): a shared-lock scan of the per-peer atomics (no allocation, no log
// when healthy); only when there is work, one exclusive section that swaps destinations via
// rebindPeerEndpointLocked and rebuilds the snapshot, the same path as an address change, so the same
// drain rule closes the dead fd after every reader has acked past the swap.
// RT threads keep their one acquire load per send; nothing here runs on them.
void SonobusHubServer::healEpipeSockets() {
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    struct Work { std::shared_ptr<HubPeer> peer; HubDest* dest; bool reopen; };
    std::vector<Work> work;
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        for (auto& p : mPeers) {
            if (!p || !p->persistentEndpoint) continue;
            auto* ep = reinterpret_cast<HubEndpoint*>(p->persistentEndpoint);
            HubDest* d = ep->dest.load(std::memory_order_acquire);
            if (d->connFd >= 0) {
                if (ep->lastErrno.load(std::memory_order_relaxed) != EPIPE) continue;
                if (ep->connHealSettle) {
                    // First scan after a swap: an emitter (or the recv thread's
                    // EOF flag) that was still on the OLD fd at the swap may
                    // have stored its EPIPE after we cleared it. Clear once
                    // more and skip; a dead NEW socket fails every send, so it
                    // is caught on the next scan.
                    ep->connHealSettle = false;
                    ep->lastErrno.store(0, std::memory_order_relaxed);
                    continue;
                }
                work.push_back({p, d, false});
            } else if (ep->reopenPending
                       && nowMs >= ep->reopenNotBeforeMs
                       && ep->connFdsPendingClose.load(std::memory_order_acquire) == 0) {
                work.push_back({p, d, true});
            }
        }
    }
    if (work.empty()) return;

    std::lock_guard<std::shared_mutex> lock(mPeerMutex);   // exclusive: swap + rebuild (same as addPeer / removal)
    bool swapped = false;
    for (auto& w : work) {
        bool listed = false;
        for (auto& p : mPeers) { if (p == w.peer) { listed = true; break; } }
        if (!listed) continue;   // removed between the scan and now
        auto* ep = reinterpret_cast<HubEndpoint*>(w.peer->persistentEndpoint);
        if (!ep) continue;
        HubDest* cur = ep->dest.load(std::memory_order_relaxed);
        if (cur != w.dest) continue;   // re-pointed since the scan (addr change / dedupe): re-evaluate next scan
        const std::string& name = w.peer->userName;

        if (!w.reopen) {
            // Phase 1: off the dead socket immediately.
            if (cur->connFd < 0) continue;
            const int deadFd = cur->connFd;
            ep->lastErrno.store(0, std::memory_order_relaxed);
            ep->connHealSettle = true;
            rebindPeerEndpointLocked(w.peer, "EPIPE self-heal", RebindMode::ForceShared);
            ++mSockSharedFallbacks;
            ep->reopenPending = (ep->connReopens < kConnReopenMax);
            ep->reopenNotBeforeMs = nowMs + kConnReopenDelayMs;
            std::cout << "[HUB-SOCK] EPIPE on fd=" << deadFd << " for '" << name
                      << "' -> falling back to shared socket";
            if (ep->reopenPending)
                std::cout << "; re-open in >= " << (kConnReopenDelayMs / 1000) << " s once fd=" << deadFd
                          << " is closed (attempts used " << ep->connReopens << "/" << kConnReopenMax << ")";
            else
                std::cout << "; re-open budget exhausted (" << kConnReopenMax << "/" << kConnReopenMax
                          << "), shared for good";
            std::cout << " (hub re-opens=" << mSockEpipeReopens << " fallbacks=" << mSockSharedFallbacks << ")\n";
            swapped = true;
            continue;
        }

        // Phase 2: the dead fd is closed and the holdoff passed — fresh connect().
        if (cur->connFd >= 0) { ep->reopenPending = false; continue; }   // connected again by another path
        ++ep->connReopens;
        int err = 0;
        rebindPeerEndpointLocked(w.peer, "EPIPE self-heal re-open", RebindMode::ForceReopen, &err);
        const int newFd = ep->dest.load(std::memory_order_relaxed)->connFd;
        if (newFd >= 0) {
            ++mSockEpipeReopens;
            ep->reopenPending = false;
            ep->lastErrno.store(0, std::memory_order_relaxed);
            ep->connHealSettle = true;
            std::cout << "[HUB-SOCK] '" << name << "' -> re-opened connected socket fd=" << newFd
                      << " (attempt " << ep->connReopens << "/" << kConnReopenMax
                      << "; hub re-opens=" << mSockEpipeReopens << " fallbacks=" << mSockSharedFallbacks << ")\n";
            swapped = true;
            continue;
        }
        // No swap happened (shared -> shared is a no-op in rebindPeerEndpointLocked).
        const bool policyErr = (err == EPERM || err == EACCES || err == EHOSTUNREACH
                                || err == ENETUNREACH || err == EADDRNOTAVAIL);
        const bool retry = !policyErr && ep->connReopens < kConnReopenMax;
        std::cout << "[HUB-SOCK] '" << name << "' re-open attempt " << ep->connReopens << "/" << kConnReopenMax
                  << " failed (errno " << err << " " << strerror(err) << ")";
        if (retry) {
            ep->reopenNotBeforeMs = nowMs + kConnReopenDelayMs;
            std::cout << " -> retrying in >= " << (kConnReopenDelayMs / 1000) << " s\n";
        } else {
            ep->reopenPending = false;
            std::cout << " -> staying on the shared socket for good"
                      << (policyErr ? " (policy-class errno)" : " (budget exhausted)") << "\n";
        }
    }
    if (swapped) rebuildPeerSnapshotLocked();   // REQUIRED after a rebind: readers + the recv poll set move to the new dest
}

HubPeer* SonobusHubServer::addPeer(int32_t peerId, const std::string& userName, void* sockaddr) {
    std::unique_lock<std::shared_mutex> lock(mPeerMutex);  // exclusive: mutates mPeers + mPendingFeedReqs (dropped to SHARED after the gen bump, see below)

    // Dedupe by name. With the feedreq self-heal path,
    // an emergency addPeer can race with the normal AOONET_CLIENT_PEER_JOIN_EVENT
    // path; both arrive at addPeer with the same userName but different peerIds.
    // Without dedupe we end up with two HubPeer entries for the same client,
    // which corrupts feed routing. Prefer the existing entry; just update its
    // address from the new sockaddr (the most recent source is most likely
    // current).
    for (auto& existing : mPeers) {
        if (existing && existing->userName == userName) {
            if (sockaddr) {
                const struct sockaddr* sa = (const struct sockaddr*)sockaddr;
                if (sa->sa_family == AF_INET) {
                    memcpy(&existing->addr, sa, sizeof(struct sockaddr_in));
                    existing->addrlen = sizeof(struct sockaddr_in);
                } else if (sa->sa_family == AF_INET6) {
                    memcpy(&existing->addr, sa, sizeof(struct sockaddr_in6));
                    existing->addrlen = sizeof(struct sockaddr_in6);
                }
            }
            existing->active = true;
            existing->nameHeard.store(false, std::memory_order_relaxed);
            {   // a join of a player whose record stayed: welcome again, unless one just went out
                const int64_t nowMs = hub_welcome_now_ms();
                const int64_t sent = existing->welcomeSentMs.load(std::memory_order_relaxed);
                if (existing->welcomeDueMs.load(std::memory_order_relaxed) == 0 && (sent == 0 || nowMs - sent > 10000))
                    existing->welcomeDueMs.store(nowMs + kWelcomeDelayMs, std::memory_order_relaxed);
            }
            rebindPeerEndpointLocked(existing, "addPeer dedupe");   // Endpoint (feeds + connected fd) follows
            rebuildPeerSnapshotLocked();  // Addr may have changed — REQUIRED right after the rebind
            std::cout << "[HUB] addPeer dedupe: '" << userName
                      << "' already present (id=" << existing->id
                      << "), refreshed addr\n";
            return existing.get();
        }
    }

    auto peer = std::make_shared<HubPeer>();
    peer->id = peerId;
    peer->userName = userName;
    peer->welcomeDueMs.store(hub_welcome_now_ms() + kWelcomeDelayMs, std::memory_order_relaxed);
    mStageMembersGen.fetch_add(1, std::memory_order_relaxed);
    peer->recvChannels = mChannels;
    peer->uiRecvChannels.store(mChannels, std::memory_order_relaxed);
    peer->sendChannels = mChannels;
    peer->recvBuffer.resize(mBlockSize * mChannels, 0.0f);

    // Copy address
    char peerAddrStr[INET6_ADDRSTRLEN] = {};
    int peerPort = 0;
    if (sockaddr) {
        const struct sockaddr* sa = (const struct sockaddr*)sockaddr;
        if (sa->sa_family == AF_INET) {
            memcpy(&peer->addr, sa, sizeof(struct sockaddr_in));
            peer->addrlen = sizeof(struct sockaddr_in);
            auto* sin = (const struct sockaddr_in*)sa;
            inet_ntop(AF_INET, &sin->sin_addr, peerAddrStr, sizeof(peerAddrStr));
            peerPort = ntohs(sin->sin_port);
        } else if (sa->sa_family == AF_INET6) {
            memcpy(&peer->addr, sa, sizeof(struct sockaddr_in6));
            peer->addrlen = sizeof(struct sockaddr_in6);
            auto* sin6 = (const struct sockaddr_in6*)sa;
            inet_ntop(AF_INET6, &sin6->sin6_addr, peerAddrStr, sizeof(peerAddrStr));
            peerPort = ntohs(sin6->sin6_port);
        }
    }
    // Classify LAN vs WAN once, at handshake, against the networks as they are now (lanLookBeforeJoin).
    // The hub machine's own player (loopback) is LAN.
    peer->isLan = addrMatchesLanSubnet(peer->addr) || (hub_loopback_fix() && hub_addr_is_loopback(peer->addr));
    connLog("peer-audio", std::string(peerAddrStr) + ":" + std::to_string(peerPort), userName, mGroupName, peer->isLan ? "LAN" : "WAN");   
    recentNoteJoin(userName, peerAddrStr, peer->isLan);   // Recent-players list
    peer->hairpinVia = hairpinViaFor(userName, peerAddrStr);
    if (!peer->hairpinVia.empty()) {
        peer->hairpinLanHost = advertisedLanHost();
        peer->hairpinHintsLeft.store(2, std::memory_order_relaxed);   // the local address goes to the player unseen, on its next reports
        std::cout << "[HUB-HAIRPIN] '" << userName << "' arrives through the router (" << peer->hairpinVia << "); local address "
                  << peer->hairpinLanHost << ":" << mLocalServerPort << "\n";
    }
    std::cout << "[HUB] Peer '" << userName << "' address: " << peerAddrStr << ":" << peerPort
              << (peer->isLan ? " [LAN" : " [WAN")
              << ", sinkBuf " << ((peer->isLan || hub_hold_floor_setting()) ? sinkBufferMsFor(peer.get()) : hub_hold_floor_ms(kHoldFloorMs)) << "ms, evlog s=" << sinkIdForPeer(peerId) << "]\n";   // Maps hub_sinkev.log entries to this player

    int32_t sinkId = sinkIdForPeer(peerId);
    int32_t sourceId = sourceIdForPeer(peerId);

    // Create sink (receives audio FROM this peer).
    // Initial channel count is HUB_DEFAULT_CHANNELS; the real value comes from
    // AOO_SOURCE_FORMAT_EVENT once the sender announces its format. Sink will
    // be re-setup'd (under peer->sinkLock) when that event fires.
    peer->recvChannels = HUB_DEFAULT_CHANNELS;
    peer->uiRecvChannels.store(HUB_DEFAULT_CHANNELS, std::memory_order_relaxed);
    peer->sink.reset(aoo::isink::create(sinkId));
    peer->sink->setup(mSampleRate, mBlockSize, peer->recvChannels);
    {   // No resend requests from the hub's inbound sinks — at a 1.33/12 ms hold a
        // resent block can never arrive in time, and the requests pile on exactly during loss.
        int32_t noresend = 0;
        peer->sink->set_option(aoo_opt_resend_limit, &noresend, sizeof(int32_t));
    }
    // Per-peer LAN/WAN sizing, applied here before audio flows.
    {
        double initialMs = sinkBufferMsFor(peer.get());
        // WAN players START AT THE LOWEST hold and are scaled up only if measured necessary.
        if (!peer->isLan && !hub_hold_floor_setting()) initialMs = hub_hold_floor_ms(kHoldFloorMs);
        peer->abufCurrentMs = initialMs;
        // WAN players get their own hold committed by the stats thread after kHoldStartMeasureS of
        // measurement. LAN players: fixed.
        peer->abufCommitted = peer->isLan;
        peer->holdMeasureUntilMs = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() + (int64_t)(kHoldStartMeasureS * 1000.0);
        // WAN peers under the adaptive sink (the ms below becomes the
        // first/only rebuild; later ms sets are ignored by the sink once adaptive).
        if (!peer->isLan && hub_adapt_wan_enabled()){
            int32_t one = 1;
            peer->sink->set_option(aoo_opt_adapt, &one, sizeof(int32_t));
            std::cout << "[HUB-ADAPT] peer='" << userName << "' WAN sink adaptive (fixed " << initialMs << " ms bypassed)\n";
        }
        // LAN inbound sinks under the aoo LAN profile (2) = zero tolerance in sink.cpp (hold = worst gap +
        // 1 block, grow-only, no decay). The fixed --sink-buffer-lan (2 blocks) is a hold with no margin, so
        // each arrival stall at that depth becomes a silence hole forwarded to everyone.
        // SB_HUB_ADAPT_LAN=0 restores the fixed hold.
        if (peer->isLan && hub_adapt_lan_enabled()){
            int32_t two = 2;
            peer->sink->set_option(aoo_opt_adapt, &two, sizeof(int32_t));
            std::cout << "[HUB-ADAPT] peer='" << userName << "' LAN sink adaptive, zero tolerance (starts at " << initialMs << " ms)\n";
        }
        if (!peer->isLan && hub_hold_blocks()){
            // The hold moves between the floor and the ceiling: tell the sink the ceiling so every change is in place.
            const double blockMsC = 1000.0 * (double)mBlockSize / (double)std::max(1, mSampleRate);
            int32_t mx = hub_hold_to_blocks(kHoldCeilMs, blockMsC);
            peer->sink->set_option(aoo_opt_iso_max_blocks, &mx, sizeof(int32_t));
        }
        peer->sink->set_buffersize((int32_t)initialMs);
        if (!peer->isLan && hub_hold_blocks()){
            const double blockMs = 1000.0 * (double)mBlockSize / (double)std::max(1, mSampleRate);
            int32_t nb = hub_hold_to_blocks(initialMs, blockMs);
            peer->sink->set_option(aoo_opt_iso_blocks, &nb, sizeof(int32_t));
            peer->abufCurrentMs = nb * blockMs;
        }
    }
    // ASRC re-clocks the sender's audio onto the hub's clock at the sink. With every peer running on its
    // own crystal (or worse, the system clock when no hardware interface is attached), per-pair drift
    // accumulates over minutes and is heard as warble. Enabling at the sink localizes the drift
    // compensation to one place (hub) instead of N² listener-side relationships. Cost: ~21µs added
    // latency per sink + some CPU for the ASRC computation.
    peer->sink->set_dynamic_resampling(hub_asrc_enabled());

    int32_t flags = AOO_PROTOCOL_FLAG_COMPACT_DATA | (hubIdleMaskEnabled() ? AOO_PROTOCOL_FLAG_IDLE_MASK : 0);   // We decode idle-masked blocks
    peer->sink->set_option(aoo_opt_protocol_flags, &flags, sizeof(int32_t));

    // No per-peer outbound source is allocated here. Listener clients request feeds via /sb/hxfeedreq;
    // the hub allocates per-(listener, sender) sources on demand. See handleSonobusControlMessage and
    // allocateOrUpdateFeed.

    // Create a persistent endpoint owned by the peer. AOO identifies sinks/sources
    // by endpoint pointer, so every add_sink / set_sinkoption for this peer must
    // use this same pointer.
    auto* ep = new HubEndpoint();
    ep->socketFd = mSocket;
    memcpy(&ep->dest0.addr, &peer->addr, sizeof(peer->addr));   // Initial destination, inline
    ep->dest0.addrlen = peer->addrlen;
    peer->persistentEndpoint = ep;
    // The listener's bundle builder is bound
    // to its persistent endpoint here, once — the pacer never allocates.
    peer->outBundle.init(ep, mBundleMtu);
    // Give the peer its own
    // connect()ed send socket NOW — handshake path, under exclusive
    // mPeerMutex, before the peer is pushed to mPeers / published in a
    // snapshot, so connFd is final before any reader can see the peer (the
    // invite below is already the first send through it). Every outbound
    // datagram to this peer (feeds, invites, pings, format) benefits, not
    // only the listener feeds. IPv4 only; anything else keeps sendto.
    // Bounded to HUB_MAX_PEERS holders: the recv thread's preallocated poll
    // set must cover EVERY connected socket, because the kernel steers ALL
    // of peer X's inbound datagrams to the socket connected to X — a socket
    // we did not poll would silently swallow that peer's audio.
    if (mConnectedSockets && (int)mPeers.size() < HUB_MAX_PEERS) {
        // Plain write into dest0: the peer is not yet reachable by anyone,
        // and its publication (mPeers push + snapshot, under this lock)
        // orders it for every reader.
        ep->dest0.connFd = openConnectedSendSocket(peer->addr, peer->addrlen, userName);
    }

    // Invite the peer's source (upstream from peer to hub). Client convention
    // is that its outbound oursource is at the same id as the hub's outbound
    // sink for this peer — kSbClientOurId=1 (the SonoBus first-remote-peer
    // convention). We invite source #1 so the peer's audio starts flowing
    // toward our sink immediately on AOO handshake.
    {
        const int32_t kSbClientOurId = 1;
        peer->sink->invite_source(ep, kSbClientOurId,
            (aoo_replyfn)hub_endpoint_send_impl);
    }

    peer->active = true;
    {   // A name this hub has seen before has its colour at once; otherwise the player's first report settles it (its
        // install id decides), so nobody is shown in one colour first and another a moment later.
        int idx = -1;
        { std::lock_guard<std::mutex> cl(mColorMemoryMutex); const auto it = mColorByKey.find("name:" + peer->userName); if (it != mColorByKey.end()) idx = it->second; }
        peer->colorIndex.store(idx, std::memory_order_relaxed);
        peer->colorFinal.store(false, std::memory_order_relaxed);
        if (idx >= 0) std::cout << "[HUB-COLOR] '" << peer->userName << "' -> " << idx << " (name seen before)\n";
        if (mSocket >= 0) for (auto& p : mPeers) {
            if (!p || !p->active) continue;
            if (p->colorIndex.load(std::memory_order_relaxed) >= 0) sendColorNote(*peer, *p);   // includes its own
            if (p.get() != peer.get() && idx >= 0) sendColorNote(*p, *peer);
        }
    }
    peer->joinedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // Pre-allocate the per-peer decoded buffer +
    // pointer table so the audio thread never allocates during sink loop.
    peer->decodedBlock.assign((size_t)mBlockSize * HUB_MAX_CHANNELS_PER_PEER, 0.0f);
    peer->decodedPtrs.resize(HUB_MAX_CHANNELS_PER_PEER);
    for (int slot = 0; slot < 2; ++slot) {   // double buffer (see decodedBlockSlots)
        peer->decodedBlockSlots[slot].assign((size_t)mBlockSize * HUB_MAX_CHANNELS_PER_PEER, 0.0f);
        peer->decodedPtrSlots[slot].resize(HUB_MAX_CHANNELS_PER_PEER);
        for (int ch = 0; ch < HUB_MAX_CHANNELS_PER_PEER; ++ch)
            peer->decodedPtrSlots[slot][ch] = peer->decodedBlockSlots[slot].data() + (size_t)ch * mBlockSize;
    }
    for (int ch = 0; ch < HUB_MAX_CHANNELS_PER_PEER; ++ch) {
        peer->decodedPtrs[ch] = peer->decodedBlock.data() + (size_t)ch * mBlockSize;
    }
    peer->decodedChannels = peer->recvChannels;

    // Launch this peer's per-listener feed-pump
    // thread. Joined by ~HubPeer when the shared_ptr drops. Must happen
    // BEFORE the peer is pushed to mPeers — the listener thread looks
    // itself up in mPeers on entry, but the audio thread also looks up
    // peers from mPeers for the fan-out signal. Order matters: do the
    // push_back below FIRST, then start the thread (so it can find itself).
    // (Pushed below; thread started after.)


    HubPeer* ret = peer.get();
    mPeers.push_back(peer);
    notePeakPlayers((int) mPeers.size());
    rebuildPeerSnapshotLocked();  // Publish new membership
    // The gen bump above makes the audio and recv threads take mPeerMutex SHARED on their next block.
    // Everything below (listener-thread spawn, HELLO sendto + cout, replaying stashed feed requests) must
    // not run under this EXCLUSIVE lock, or every listener's audio thread stalls at each join. Take this
    // sender's stashed requests out under the exclusive lock, then drop to SHARED.
    std::vector<PendingFeedReq> stashedForMe;
    for (auto it = mPendingFeedReqs.begin(); it != mPendingFeedReqs.end();) {
        if (it->senderName == userName) { stashedForMe.push_back(*it); it = mPendingFeedReqs.erase(it); }
        else ++it;
    }
    lock.unlock();
    std::shared_lock<std::shared_mutex> slock(mPeerMutex);

    // Start the per-listener thread now. The thread receives its own shared_ptr directly (no self-lookup
    // under mPeerMutex, see listenerProcessThread). listenerAlive is set before the thread exists and
    // before this peer can appear in an audio-thread snapshot (we hold mPeerMutex exclusive), so the audio
    // thread's alive-check under listenerMutex is well-defined from the first block.
    // Under --inline-listeners no thread is started: the audio thread pumps this listener itself.
    // listenerAlive stays false, so the threaded Step-2 path (used again only after
    // inlineListenersFallback(), which starts the missing threads under this same exclusive mPeerMutex
    // before clearing mInlineActive) never counts a thread that does not exist.
    if (!mInlineActive.load(std::memory_order_acquire)) {
        ret->listenerThreadShouldStop.store(false, std::memory_order_release);
        ret->listenerAlive.store(true, std::memory_order_release);
        ret->listenerThread = std::make_unique<std::thread>(
            [this, sp = std::move(peer)]() mutable { listenerProcessThread(std::move(sp)); });
    }

    // Tell this freshly-joined peer about us. If their AOO PEER_JOIN handler missed our peer entry, this
    // lets them force-add the hub peer into their remote list and start sending audio. Fires once per
    // peer-join. No steady-state cost: this addPeer codepath only runs at handshake.
    if (ret->addrlen > 0) {
        char hbuf[256];
        try {
            osc::OutboundPacketStream omsg(hbuf, sizeof(hbuf));
            // Args 3+4 = the address players should share, so a group link does not go via go.sonobus.net with
            // the copier's LAN path: the public host (settings override, else STUN) + the AOO server port.
            // Older clients read the first two args only.
            const std::string linkHost = !mPublicAddressHost.empty() ? mPublicAddressHost : getAdvertisedPublicHost();
            omsg << osc::BeginMessage(SB_HXFULLMSG_HUBHELLO)
                 << mHubUserName.c_str()
                 << (int32_t)mLocalPort
                 << linkHost.c_str()
                 << (int32_t)(mRunLocalServer ? mLocalServerPort : 0)
                 // Args 5+6 = the hub block size + sample rate,
                 // so a player can grey out device buffer sizes below the hub block ("hub minimum").
                 << (int32_t)mBlockSize
                 << (int32_t)mSampleRate
                 << osc::EndMessage;
            ::sendto(mSocket, omsg.Data(), omsg.Size(), 0,
                     (const struct sockaddr*)&ret->addr, ret->addrlen);
            std::cout << "[HUB-HELLO] sent to '" << userName
                      << "' (audioPort=" << mLocalPort
                      << ", hubUser=" << mHubUserName << ")\n";
        } catch (const osc::Exception& e) {
            std::cerr << "[HUB-HELLO] build failed: " << e.what() << "\n";
        }
    }

    // Drain pending feedreqs whose sender == this peer.
    // Pre-conditions: lock held (we're inside addPeer's mPeerMutex scope).
    // Replays remove from mPendingFeedReqs in-place.
    for (auto& req : stashedForMe) {   // Under the SHARED lock (allocateOrUpdateFeed needs peers stable, not exclusive)
        HubPeer* listener = nullptr;
        for (auto& p : mPeers) {
            if (p && p->id == req.listenerPeerId) { listener = p.get(); break; }
        }
        if (listener) {
            std::cout << "[HUB-FEED] replaying stashed feedreq listener='"
                      << listener->userName << "' sender='" << userName
                      << "' ourId=" << req.clientOurId << "\n";
            allocateOrUpdateFeed(listener, ret, req.clientOurId);
        }
    }
    return ret;
}

static int64_t hub_dir_steady_ms() {
    return (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A leaving player's totals move to the retired sums: its bytes, and what the stats thread has not counted yet of
// its lost blocks, concealment reports and time. Exclusive mPeerMutex held; control thread.
void SonobusHubServer::retirePeerTotalsLocked(HubPeer& p) {
    mRetiredBytesIn.fetch_add(p.bytesIn.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (p.persistentEndpoint)
        mRetiredBytesOut.fetch_add((uint64_t) std::max<int64_t>(0, reinterpret_cast<HubEndpoint*>(p.persistentEndpoint)->sentBytes), std::memory_order_relaxed);
    mRetiredLost.fetch_add((uint32_t) (p.blkLostTotal.load(std::memory_order_relaxed) - p.dirLostSnap), std::memory_order_relaxed);
    const uint32_t conceal = p.clientRxUnderrunsTotal.load(std::memory_order_relaxed) + p.clientRxPopsTotal.load(std::memory_order_relaxed);
    mRetiredConceal.fetch_add((uint32_t) (conceal - p.dirConcealSnap), std::memory_order_relaxed);
    int64_t ms = 0;
    if (p.dirSeenMs > 0) ms = hub_dir_steady_ms() - p.dirSeenMs;
    else if (p.joinedAtMs > 0)
        ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() - p.joinedAtMs;
    ms = std::min<int64_t>(std::max<int64_t>(0, ms), 15000);   // at most one stats pass is open
    mRetiredPlayerMs.fetch_add((uint64_t) ms, std::memory_order_relaxed);
    if (p.clientRxUnderruns10s.load(std::memory_order_relaxed) >= 0) mRetiredReportMs.fetch_add((uint64_t) ms, std::memory_order_relaxed);
}

SonobusHubServer::DirectoryStats SonobusHubServer::directoryStats() const {
    DirectoryStats d;
    { std::lock_guard<std::mutex> l(mDirStatsMutex); d = mDirStats; }
    d.run = mHubStartedAtMs / 1000;
    d.upSeconds = (int64_t) std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - mDirStartedAt).count();
    return d;
}

void SonobusHubServer::removePeer(int32_t peerId) {
    // Retain the removed peers past the erase so we
    // can stop+join their listener threads AFTER releasing mPeerMutex (the
    // listener thread takes mPeerMutex shared at startup to find itself —
    // joining while holding it exclusively could deadlock on a remove-
    // right-after-add race). See HubPeer::stopAndJoinListenerThread.
    std::vector<std::shared_ptr<HubPeer>> removed;
    std::vector<std::unique_ptr<HubOutFeed>> graveyard;   // (stale feed slots)
    {
        std::lock_guard<std::shared_mutex> lock(mPeerMutex);  // exclusive: mutates mPeers

        // Collect the departing peer(s) before remove_if: it move-assigns the survivors down over the matched
        // slot, leaving moved-from (null) shared_ptrs in [it, end), so a later walk of that range finds nothing.
        for (auto& p : mPeers) if (p && p->id == peerId) removed.push_back(p);
        auto it = std::remove_if(mPeers.begin(), mPeers.end(),
                                 [peerId](const std::shared_ptr<HubPeer>& p) {
                                     return p && p->id == peerId;
                                 });

        if (it != mPeers.end()) {
            for (auto i = removed.begin(); i != removed.end(); ++i) {
                if (!*i) continue;
                std::cout << "[HUB] Removed peer '" << (*i)->userName << "' (id=" << (*i)->id << ")\n";
                mStageMembersGen.fetch_add(1, std::memory_order_relaxed);
                notePeakPlayers((int) mPeers.size());   // the count before this leave
                retirePeerTotalsLocked(**i);
                connLog("peer-removed", "", (*i)->userName, mGroupName, "");   
                recentNoteLeave((*i)->userName);   // Recent-players list

                // Purge any buffered invites that match this leaving peer's
                // address. Otherwise stale invites accumulate across reconnect
                // cycles (clients get fresh ephemeral UDP ports each time, so
                // old buffer entries can never match a future peer).
                std::lock_guard<std::mutex> il(mPendingInvitesMutex);
                const auto* pa = (const struct sockaddr_in*)&(*i)->addr;
                auto pi_it = mPendingInvites.begin();
                while (pi_it != mPendingInvites.end()) {
                    const auto* ea = (const struct sockaddr_in*)&pi_it->addr;
                    if (pa->sin_family == AF_INET && ea->sin_family == AF_INET
                        && pa->sin_addr.s_addr == ea->sin_addr.s_addr) {
                        pi_it = mPendingInvites.erase(pi_it);
                    } else {
                        ++pi_it;
                    }
                }
            }
            // AOO teardown (uninvite_all / source->stop / delete persistentEndpoint) runs in ~HubPeer when the
            // last shared_ptr drops; the audio thread's snapshot may briefly hold the last reference, and teardown
            // defers to its next snapshot rebuild.
            //
            // The connect()ed send socket cannot wait for that. A client keeps its UDP socket across
            // disconnect/connect, so it can rejoin from the same port, and XNU would steer its handshake pings
            // into the dead fd (SO_REUSEPORT: a connected socket wins the 4-tuple over the shared listener).
            // Whoever still holds the HubPeer, dissolve the association now (connect(AF_UNSPEC)): the fd stays
            // open for any in-flight send() (which fails harmlessly with EDESTADDRREQ/ENOTCONN for a peer that is
            // gone) but no longer captures inbound datagrams, so the rejoin handshake reaches the shared socket.
            for (auto& rp : removed) {
                if (!rp || !rp->persistentEndpoint) continue;
                auto* ep = reinterpret_cast<HubEndpoint*>(rp->persistentEndpoint);
                HubDest* d = ep->dest.load(std::memory_order_acquire);
                if (d && d->connFd >= 0) {
                    // macOS: connect(AF_UNSPEC) returns EAFNOSUPPORT for UDP; disconnectx(2) is the XNU way.
                    const int rc = hubDissolveUdp(d->connFd);   // Portable (disconnectx on macOS, connect(AF_UNSPEC) on Linux)
                    std::cout << "[HUB-SOCK] dissolved send socket fd=" << d->connFd << " for departed '"
                              << rp->userName << "' (rc=" << rc << (rc != 0 ? std::string(" ") + strerror(hub_sockerr()) : std::string(""))
                              << ") so a rejoin from the same port is not steered into it\n";
                }
            }
            // ... and the peer's RETIRED (rebound-away) destinations, which are still connect()ed to
            // earlier ports of the same client until the drain closes them.
            {
                std::lock_guard<std::mutex> rl(mRetiredSnapMutex);
                for (auto& rd : mRetiredDests) {
                    bool mine = false;
                    for (auto& rp : removed) if (rd.peer && rp && rd.peer.get() == rp.get()) mine = true;
                    if (mine && rd.dest && rd.dest->connFd >= 0) {
                        const int rc = hubDissolveUdp(rd.dest->connFd);
                        std::cout << "[HUB-SOCK] dissolved retired send socket fd=" << rd.dest->connFd
                                  << " for departed '" << rd.peer->userName << "' (rc=" << rc << ")\n";
                    }
                }
            }
            mPeers.erase(it, mPeers.end());
            rebuildPeerSnapshotLocked();
            // Unlink every remaining listener's outFeeds[peerId] now, while we still hold the exclusive lock.
            // A ghost slot keyed by a dead sender id would let a rejoin (new id, same names, same deterministic
            // hubSourceId) give the listener two sources aimed at one sink id. Destruction is deferred to
            // `graveyard` below, outside every lock.
            graveyard = unlinkFeedsForDepartedPeerLocked(peerId);
        }
    }
    // Outside the lock: end the ownership cycle. The listener thread holds a strong self ref, and only
    // this explicit stop lets the refcount reach zero; otherwise each removed peer leaks one RT thread.
    for (auto& p : removed) {
        p->stopAndJoinListenerThread();
    }
    // AOO teardown of the unlinked feeds
    // here — no lock held, control thread. Nothing can reach them any more
    // (every reader walks outFeeds under outFeedsLock, and they left the map
    // under it), so stop()/remove_all()/free never contend with the pacer,
    // listener or audio threads.
    retireFeeds(graveyard, peerId);
    // Control-path GC pass, outside every
    // lock. Frees whatever retired snapshots all readers have already moved
    // past; anything still in use waits for the stats thread's next 200 ms
    // pass. `removed` drops right after — if that is the last ref, ~HubPeer
    // runs here on this control thread, never on the pacer.
    drainRetiredSnapshots(false);
}

// Unlink outFeeds[departedId] from every
// peer still in mPeers and drop pending feedreqs that named the departed peer
// as listener. Caller holds mPeerMutex EXCLUSIVE; this takes each remaining
// peer's outFeedsLock in turn (mPeerMutex -> outFeedsLock, the established
// order — never the reverse). The lock hold per listener is a map find +
// node move-out: no AOO call, no free. Returned feeds are unreachable
// (every reader walks outFeeds under outFeedsLock) and are destroyed by
// retireFeeds() after the caller has released every lock.
std::vector<std::unique_ptr<HubOutFeed>>
SonobusHubServer::unlinkFeedsForDepartedPeerLocked(int32_t departedId) {
    std::vector<std::unique_ptr<HubOutFeed>> unlinked;
    for (auto& other : mPeers) {
        if (!other) continue;
        std::lock_guard<std::mutex> ofl(other->outFeedsLock);
        auto it = other->outFeeds.find(departedId);
        if (it == other->outFeeds.end()) continue;
        if (it->second) unlinked.push_back(std::move(it->second));
        other->outFeeds.erase(it);
    }
    auto pit = mPendingFeedReqs.begin();
    while (pit != mPendingFeedReqs.end()) {
        if (pit->listenerPeerId == departedId) pit = mPendingFeedReqs.erase(pit);
        else ++pit;
    }
    return unlinked;
}

// AOO teardown + free of feeds already
// unlinked from their maps. Control threads only, NO lock held by the caller.
void SonobusHubServer::retireFeeds(std::vector<std::unique_ptr<HubOutFeed>>& feeds,
                                   int32_t departedId) {
    if (feeds.empty()) return;
    for (auto& f : feeds) {
        if (f && f->source) {
            f->source->stop();
            f->source->remove_all();
        }
    }
    std::cout << "[HUB] stale-feed GC: removed " << feeds.size()
              << " outFeed entries pointing at departed sender id=" << departedId << "\n";
    feeds.clear();   // ~HubOutFeed → ~aoo::source, here, outside every lock
}

// Rebuild + publish the immutable peer snapshot.
// Caller MUST hold mPeerMutex exclusively (every mPeers / HubPeer::addr
// writer already does). Allocates — that is fine: every caller is a control
// path (handshake, leave, self-heal, shutdown), never an RT thread. The gen
// bump is a release store so a reader that observes the new gen (acquire)
// and then takes mPeerMutex shared sees this snapshot pointer.
void SonobusHubServer::rebuildPeerSnapshotLocked() {
    auto snap = std::make_shared<PeerSnapshot>();
    snap->gen = mPeerListGen.load(std::memory_order_relaxed) + 1;   // the gen published below
    snap->peers.reserve(mPeers.size());
    snap->pacerPeers.reserve(mPeers.size());
    for (auto& p : mPeers) {
        if (!p) continue;
        const int idx = (int)snap->peers.size();
        snap->peers.push_back(p);
        const auto* pa = (const struct sockaddr_in*)&p->addr;
        if (pa->sin_family == AF_INET) {
            snap->byAddr4.emplace(addrKey4(pa), idx);   // emplace: first match wins
        }
        // Pacer view = active peers, mPeers order
        if (p->active) snap->pacerPeers.push_back(p.get());
    }
    // Publish the pacer pointer BEFORE the gen
    // bump (pacer does gen load → ptr load, so a new gen always finds the
    // new pointer); retire the previous snapshot AFTER the bump, under
    // mRetiredSnapMutex — that mutex then orders the bump before any
    // drain's ack read, which is the Dekker pairing the pacer's claim /
    // re-sync relies on (see pacerThread). The retired snapshot keeps
    // owning its peers until drainRetiredSnapshots() frees it off-RT.
    std::shared_ptr<const PeerSnapshot> retired = std::move(mPeerSnapshot);
    mPeerSnapshot = std::move(snap);
    mPacerSnapPtr.store(mPeerSnapshot.get(), std::memory_order_release);
    mPeerListGen.fetch_add(1, std::memory_order_seq_cst);
    if (retired) {
        std::lock_guard<std::mutex> rl(mRetiredSnapMutex);
        mRetiredSnaps.push_back(std::move(retired));
    }
}

// Free retired snapshots whose gen EVERY
// reader has moved past (see the PeerSnapshot ownership rule in the header).
// force=true (stop(): all reader threads already joined) frees everything.
// The destructors run AFTER mRetiredSnapMutex is released, on the CALLING
// thread — statsWriterThread, a peer-removal control path, or stop().
// Never call from an RT thread; never call while holding mPeerMutex.
// The same pass frees retired
// peer DESTINATIONS (mRetiredDests) under the same ack rule, then — outside
// mRetiredSnapMutex — takes and releases the owning peer's outFeedsLock once
// (the cut-through listener thread emits under that lock without acking a
// gen; a control path taking outFeedsLock briefly is the established
// pattern, see unlinkFeedsForDepartedPeerLocked) before close()ing the old
// connected fd and deleting the HubDest. Lock order here: mRetiredSnapMutex
// alone, then outFeedsLock alone — never nested, never under mPeerMutex.
void SonobusHubServer::drainRetiredSnapshots(bool force) {
    std::vector<std::shared_ptr<const PeerSnapshot>> freeable;
    std::vector<RetiredDest> freeableDests;
    {
        std::lock_guard<std::mutex> rl(mRetiredSnapMutex);
        if (mRetiredSnaps.empty() && mRetiredDests.empty()) return;
        // seq_cst: pairs with the readers' seq_cst claim stores (pacer), so
        // a reader busy with gen k is either seen here as busy, or has
        // itself seen the newer mPeerListGen and re-synced away from k.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const uint64_t pacerAck = mPacerSnapAck.load(std::memory_order_seq_cst);
        const uint64_t audioAck = mAudioSnapAck.load(std::memory_order_seq_cst);
        const uint64_t recvAck  = mRecvSnapAck.load(std::memory_order_seq_cst);
        for (auto it = mRetiredSnaps.begin(); it != mRetiredSnaps.end();) {
            const uint64_t k = (*it)->gen;
            // kSnapAckNone (= max) means "holds nothing" → always past k.
            if (force || (pacerAck > k && audioAck > k && recvAck > k)) {
                freeable.push_back(std::move(*it));
                it = mRetiredSnaps.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = mRetiredDests.begin(); it != mRetiredDests.end();) {
            const uint64_t k = it->gen;
            if (force || (pacerAck > k && audioAck > k && recvAck > k)) {
                freeableDests.push_back(std::move(*it));
                it = mRetiredDests.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& rd : freeableDests) {
        if (rd.peer) {
            // Every emitter of this peer's feeds holds peer->outFeedsLock
            // across its send (listener thread / inline audio / pacer slot);
            // once we have held it, no emitter can still be inside a send
            // that loaded the old pointer, and its next acquire of the
            // mutex sees the swap. Held for zero work.
            std::lock_guard<std::mutex> ofl(rd.peer->outFeedsLock);
        }
        if (rd.dest) {
            if (rd.dest->connFd >= 0) {
                std::cout << "[HUB-SOCK] closed retired send socket fd=" << rd.dest->connFd
                          << " for '" << (rd.peer ? rd.peer->userName : std::string("?")) << "'\n";
                hub_close(rd.dest->connFd);
                rd.dest->connFd = -1;
                // The 4-tuple is free
                // again (pcb detached) — healEpipeSockets may re-connect now.
                // rd.peer pins the HubPeer, which owns the endpoint.
                if (rd.peer && rd.peer->persistentEndpoint)
                    reinterpret_cast<HubEndpoint*>(rd.peer->persistentEndpoint)
                        ->connFdsPendingClose.fetch_sub(1, std::memory_order_release);
            }
            if (rd.heap) delete rd.dest;   // dest0 stays inside its HubEndpoint
        }
    }
    // `freeable` / `freeableDests` destruct here: ~PeerSnapshot → drops its
    // peer refs → possibly ~HubPeer — on this non-RT thread, outside every lock.
}

void SonobusHubServer::handleSonobusControlMessage(const char* msg, int32_t n,
                                                   const struct sockaddr_storage* srcAddr,
                                                   socklen_t /*srcAddrLen*/) {
    // OSC pattern check: must start with "/sb/" and then a known hx* tail.
    if (n < SB_HXMSG_DOMAIN_LEN + SB_HXMSG_MUTE_LEN
        || std::memcmp(msg, SB_HXMSG_DOMAIN, SB_HXMSG_DOMAIN_LEN) != 0) {
        return;
    }
    const char* tail = msg + SB_HXMSG_DOMAIN_LEN;
    // Port-forward self-test messages (see PORT CHECK).
    if (n >= SB_HXMSG_DOMAIN_LEN + 9 && std::memcmp(tail, "/fwprobe/", 9) == 0) {
        try {
            osc::ReceivedPacket pk(msg, (osc::osc_bundle_element_size_t)n);
            if (!pk.IsMessage()) return;
            osc::ReceivedMessage m(pk);
            auto it = m.ArgumentsBegin();
            if (std::strcmp(m.AddressPattern(), "/sb/fwprobe/req") == 0) {
                const int64_t token = it->AsInt64(); ++it;
                const int32_t up = it->AsInt32(); ++it;
                const int32_t sp = it->AsInt32();
                handlePortProbeRequest(srcAddr, token, up, sp);
            } else if (std::strcmp(m.AddressPattern(), "/sb/fwprobe/ping") == 0) {
                if (it->AsInt64() == mPortCheckToken.load(std::memory_order_relaxed))
                    mPortProbeAudioHits.fetch_add(1, std::memory_order_relaxed);
            } else if (std::strcmp(m.AddressPattern(), "/sb/fwprobe/result") == 0) {
                // A connected player answered our probe request (reply comes to the hub socket)
                const int64_t token = it->AsInt64(); ++it;
                if (token == mPortCheckToken.load(std::memory_order_relaxed)) {
                    mPortProbeResultTcp.store(it->AsInt32(), std::memory_order_relaxed);
                    mPortProbeResultToken.store(token, std::memory_order_release);
                }
            }
        } catch (...) {}
        return;
    }
    bool isMute    = std::memcmp(tail, SB_HXMSG_MUTE, SB_HXMSG_MUTE_LEN) == 0;
    bool isGain    = !isMute && std::memcmp(tail, SB_HXMSG_GAIN, SB_HXMSG_GAIN_LEN) == 0;
    bool isSolo    = !isMute && !isGain
        && (n >= SB_HXMSG_DOMAIN_LEN + SB_HXMSG_SOLO_LEN)
        && std::memcmp(tail, SB_HXMSG_SOLO, SB_HXMSG_SOLO_LEN) == 0;
    bool isFeedreq = !isMute && !isGain && !isSolo
        && (n >= SB_HXMSG_DOMAIN_LEN + SB_HXMSG_FEEDREQ_LEN)
        && std::memcmp(tail, SB_HXMSG_FEEDREQ, SB_HXMSG_FEEDREQ_LEN) == 0;
    bool isClayinfo = !isMute && !isGain && !isSolo && !isFeedreq
        && (n >= SB_HXMSG_DOMAIN_LEN + SB_HXMSG_CLAYINFO_LEN)
        && std::memcmp(tail, SB_HXMSG_CLAYINFO, SB_HXMSG_CLAYINFO_LEN) == 0;
    // Recognize /sb/chat.
    bool isChat = !isMute && !isGain && !isSolo && !isFeedreq && !isClayinfo
        && (n >= SB_HXMSG_DOMAIN_LEN + SB_HXMSG_CHAT_LEN)
        && std::memcmp(tail, SB_HXMSG_CHAT, SB_HXMSG_CHAT_LEN) == 0;
    // /sb/pngack = reply to the hub's own /sb/ping (see latencyBroadcastTick). AOO source pings can stop
    // attaching after a listener rejoins, so the hub measures each player's RTT itself with the stock
    // SonoBus ping, which every client already answers. Args: t:origtime t:theirtime. Stored in
    // smoothedRttMs (used for both legs when the sink-side ping is absent). Control path only.
    bool isPngack = !isMute && !isGain && !isSolo && !isFeedreq && !isClayinfo && !isChat
        && (n >= SB_HXMSG_DOMAIN_LEN + 7) && std::memcmp(tail, "/pngack", 7) == 0;
    // /sb/hxbuf f:ms — a player reporting its own receive buffer so the hub can add it to
    // that player's "from hub" leg for everyone else's display. Control path only.
    const bool isHxbuf = !isMute && !isGain && !isSolo && !isFeedreq && !isClayinfo && !isChat && !isPngack
        && (n >= SB_HXMSG_DOMAIN_LEN + 6) && std::memcmp(tail, "/hxbuf", 6) == 0;
    // Recording indicator. A player reports start/stop (/sb/hxrec i:rec; /sb/hxbuf re-asserts it every
    // 10 s); everyone learns it from the periodic /sb/hxlat line (+ i:rec). Control path only.
    auto sbApplyRec = [this](const std::shared_ptr<HubPeer>& who, int32_t rec) {
        const int now = rec != 0 ? 1 : 0;
        if (who->isRecording.exchange(now, std::memory_order_relaxed) == now) return;
        std::cout << "[HUB-REC] '" << who->userName << "' " << (now ? "started" : "stopped") << " recording\n";
        // Tell every player right away (the 10-s /sb/hxlat line would take up to 10 s).
        char rbuf[256];
        try {
            osc::OutboundPacketStream m(rbuf, sizeof(rbuf));
            m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxrecstate") << who->userName.c_str() << (int32_t) now << osc::EndMessage;
            std::vector<std::shared_ptr<HubPeer>> snap;
            { std::shared_lock<std::shared_mutex> lock(mPeerMutex); for (auto& p : mPeers) if (p && p->active && p->addrlen > 0) snap.push_back(p); }
            for (int k = 0; k < 2; ++k)   // twice: a lone lost datagram must not hide a recording
                for (auto& l : snap) ::sendto(mSocket, m.Data(), m.Size(), 0, (const struct sockaddr*)&l->addr, l->addrlen);
        } catch (const osc::Exception&) {}
    };
    if (n >= SB_HXMSG_DOMAIN_LEN + 6 && std::memcmp(tail, "/hxrec", 6) == 0) {
        if (srcAddr->ss_family != AF_INET) return;
        const auto* sa_in = (const struct sockaddr_in*)srcAddr;
        std::shared_ptr<HubPeer> who;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) {
                if (!p || !p->active) continue;
                const auto* pa = (const struct sockaddr_in*)&p->addr;
                if (pa->sin_family == AF_INET && pa->sin_addr.s_addr == sa_in->sin_addr.s_addr && pa->sin_port == sa_in->sin_port) { who = p; break; }
            }
        }
        if (!who) return;
        try {
            osc::ReceivedPacket pkt(msg, n);
            osc::ReceivedMessage rm(pkt);
            sbApplyRec(who, rm.ArgumentsBegin()->AsInt32());
        } catch (const osc::Exception&) {}
        return;
    }
    // Send-mute indicator across the hub. A player reports its own send mute (/sb/hxsendmute i:muted;
    // /sb/hxbuf arg 10 re-asserts it every 10 s); everyone learns it at once (/sb/hxsendmutestate) and from the /sb/hxlat line.
    // NOT /sb/hxmute — that name is the hub-mix mute control (SB_HXMSG_MUTE). Control path only.
    auto sbApplySendMute = [this](const std::shared_ptr<HubPeer>& who, int32_t muted) {
        const int now = muted != 0 ? 1 : 0;
        if (who->isSendMuted.exchange(now, std::memory_order_relaxed) == now) return;
        std::cout << "[HUB-MUTE] '" << who->userName << "' " << (now ? "muted" : "unmuted") << " its send\n";
        char mbuf[256];
        try {
            osc::OutboundPacketStream m(mbuf, sizeof(mbuf));
            m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxsendmutestate") << who->userName.c_str() << (int32_t) now << osc::EndMessage;
            std::vector<std::shared_ptr<HubPeer>> snap;
            { std::shared_lock<std::shared_mutex> lock(mPeerMutex); for (auto& p : mPeers) if (p && p->active && p->addrlen > 0) snap.push_back(p); }
            for (int k = 0; k < 2; ++k)
                for (auto& l : snap) ::sendto(mSocket, m.Data(), m.Size(), 0, (const struct sockaddr*)&l->addr, l->addrlen);
        } catch (const osc::Exception&) {}
    };
    if (n >= SB_HXMSG_DOMAIN_LEN + 11 && std::memcmp(tail, "/hxsendmute", 11) == 0 && !(n >= SB_HXMSG_DOMAIN_LEN + 16 && std::memcmp(tail, "/hxsendmutestate", 16) == 0)) {
        if (srcAddr->ss_family != AF_INET) return;
        const auto* sa_in = (const struct sockaddr_in*)srcAddr;
        std::shared_ptr<HubPeer> who;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) {
                if (!p || !p->active) continue;
                const auto* pa = (const struct sockaddr_in*)&p->addr;
                if (pa->sin_family == AF_INET && pa->sin_addr.s_addr == sa_in->sin_addr.s_addr && pa->sin_port == sa_in->sin_port) { who = p; break; }
            }
        }
        if (!who) return;
        try {
            osc::ReceivedPacket pkt(msg, n);
            osc::ReceivedMessage rm(pkt);
            sbApplySendMute(who, rm.ArgumentsBegin()->AsInt32());
        } catch (const osc::Exception&) {}
        return;
    }
    // A player reports its version, system and instrument (/sb/hxver s:version s:os [s:instrument] [s:plugin]
    // [s:install id], re-sent with its 10-s report). Control path only.
    if (n >= SB_HXMSG_DOMAIN_LEN + 6 && std::memcmp(tail, "/hxver", 6) == 0) {
        if (srcAddr->ss_family != AF_INET) return;
        const auto* sa_in = (const struct sockaddr_in*)srcAddr;
        std::shared_ptr<HubPeer> who;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) {
                if (!p || !p->active) continue;
                const auto* pa = (const struct sockaddr_in*)&p->addr;
                if (pa->sin_family == AF_INET && pa->sin_addr.s_addr == sa_in->sin_addr.s_addr && pa->sin_port == sa_in->sin_port) { who = p; break; }
            }
        }
        if (!who) return;
        try {
            osc::ReceivedPacket pkt(msg, n);
            osc::ReceivedMessage rm(pkt);
            auto it = rm.ArgumentsBegin();
            std::string ver = (it != rm.ArgumentsEnd()) ? std::string((it++)->AsString()) : std::string();
            std::string os  = (it != rm.ArgumentsEnd()) ? std::string((it++)->AsString()) : std::string();
            std::string inst = (it != rm.ArgumentsEnd() && it->IsString()) ? std::string((it++)->AsString()) : std::string();
            std::string plug = (it != rm.ArgumentsEnd() && it->IsString()) ? std::string((it++)->AsString()) : std::string();
            const std::string pid = (it != rm.ArgumentsEnd() && it->IsString()) ? hub_clean_id((it++)->AsString()) : std::string();
            const bool haveName = it != rm.ArgumentsEnd() && it->IsString();   // sixth: the name to show, empty = as joined
            const std::string wantName = haveName ? hub_clean_name(it->AsString()) : std::string();
            if (ver.size() > 60) ver.resize(60);
            if (os.size() > 16) os.resize(16);
            if (inst.size() > 24) inst.resize(24);
            if (plug.size() > 40) plug.resize(40);
            auto clean = [](std::string& t, bool keepAmp){ for (auto& c : t) if ((unsigned char) c < 32 || c == '"' || c == '\\' || c == '<' || c == '>' || (c == '&' && !keepAmp)) c = ' '; };
            clean(ver, false); clean(os, false); clean(inst, true); clean(plug, false);   // "Keys & Vocals": the pages escape what they show
            bool changed = false, instChanged = false, idChanged = false, plugChanged = false;
            { std::lock_guard<std::mutex> vl(who->verLock); changed = (who->clientVersion != ver || who->clientOs != os); who->clientVersion = ver; who->clientOs = os;
              plugChanged = who->clientPlugin != plug;
              instChanged = who->clientInstrument != inst; who->clientInstrument = inst; who->clientPlugin = plug;
              idChanged = !pid.empty() && who->clientId != pid; if (idChanged) who->clientId = pid; }
            if (!who->colorFinal.exchange(true, std::memory_order_relaxed)) {   // first report of this join: the colour is settled
                std::vector<std::shared_ptr<HubPeer>> present;
                { std::shared_lock<std::shared_mutex> pl(mPeerMutex); for (auto& p : mPeers) if (p && p->active) present.push_back(p); }
                unsigned used = 0;
                for (auto& p : present) if (p.get() != who.get()) { const int c = p->colorIndex.load(std::memory_order_relaxed); if (c >= 0 && c < 10) used |= 1u << c; }
                const int want = colorPick(pid, who->userName, used);
                if (want != who->colorIndex.load(std::memory_order_relaxed)) {
                    who->colorIndex.store(want, std::memory_order_relaxed);
                    std::cout << "[HUB-COLOR] '" << who->userName << "' -> " << want << (pid.empty() ? " (by name)" : " (by install id)") << "\n";
                    if (mSocket >= 0) for (auto& p : present) sendColorNote(*p, *who);
                }
            }
            const bool firstReport = !who->appNoted.exchange(true, std::memory_order_relaxed);
            if (firstReport || idChanged || changed || plugChanged) {
                // Once per join, and when the id or the app changes: the client thread checks a new id against the
                // removals and keeps the app in the previous players list.
                PlayerIdNote note {}; note.user = who->userName; note.id = pid; note.checkId = idChanged; note.app = playerApp(ver, os, plug);
                std::memcpy(&note.addr, srcAddr, sizeof(struct sockaddr_in)); note.addrlen = (socklen_t) sizeof(struct sockaddr_in);
                { std::lock_guard<std::mutex> il(mIdNoteMutex); mIdNotes.push_back(std::move(note)); }
                mIdNotesPending.store(true, std::memory_order_release);
            }
            if (instChanged) mStageGen.fetch_add(1, std::memory_order_relaxed);   // the listing shows it: check in again
            if (changed) std::cout << "[HUB-VER] '" << who->userName << "' runs " << ver << " on " << os << "\n";
            if (haveName) applyShownName(who, wantName);
        } catch (const osc::Exception&) {}
        // The report shows the player is listening on this address: the local-address hint rides on it (a few per join).
        if (!who->hairpinVia.empty() && who->hairpinHintsLeft.load(std::memory_order_relaxed) > 0) {
            who->hairpinHintsLeft.fetch_sub(1, std::memory_order_relaxed);
            sendLanHint((const struct sockaddr*) srcAddr, (socklen_t) sizeof(struct sockaddr_in), who->hairpinLanHost);
        }
        return;
    }
    if (isHxbuf) {
        if (srcAddr->ss_family != AF_INET) return;
        const auto* sa_in = (const struct sockaddr_in*)srcAddr;
        std::shared_ptr<HubPeer> who;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) {
                if (!p || !p->active) continue;
                const auto* pa = (const struct sockaddr_in*)&p->addr;
                if (pa->sin_family == AF_INET && pa->sin_addr.s_addr == sa_in->sin_addr.s_addr && pa->sin_port == sa_in->sin_port) { who = p; break; }
            }
        }
        if (!who) return;
        try {
            osc::ReceivedPacket pkt(msg, n);
            osc::ReceivedMessage rm(pkt);
            auto it = rm.ArgumentsBegin();
            const float ms = (it++)->AsFloat();
            if (ms >= 0.0f && ms < 1000.0f) who->clientRecvBufMs.store(ms, std::memory_order_relaxed);
            if (rm.ArgumentCount() >= 4) {   // Receive health (underruns, pops, xruns in the last 10 s)
                const int32_t u = (it++)->AsInt32(), pp = (it++)->AsInt32(), x = (it++)->AsInt32();
                if (u >= 0 && pp >= 0 && x >= 0 && u < 100000 && pp < 100000 && x < 100000) {
                    who->clientRxUnderruns10s.store(u, std::memory_order_relaxed);
                    who->clientRxPops10s.store(pp, std::memory_order_relaxed);
                    who->clientXruns10s.store(x, std::memory_order_relaxed);
                    who->clientRxUnderrunsTotal.fetch_add((uint32_t) u, std::memory_order_relaxed);
                    who->clientRxPopsTotal.fetch_add((uint32_t) pp, std::memory_order_relaxed);
                }
            }
            if (rm.ArgumentCount() >= 5) sbApplyRec(who, (it++)->AsInt32());   // Recording, re-asserted every 10 s
            if (rm.ArgumentCount() >= 7) {   // Audio buffer + sample rate in force on the player
                const int32_t b = (it++)->AsInt32(), r = (it++)->AsInt32();
                if (b > 0 && b <= 8192) who->clientDevBuf.store(b, std::memory_order_relaxed);
                if (r > 0 && r <= 768000) who->clientDevSr.store(r, std::memory_order_relaxed);
            }
            if (rm.ArgumentCount() >= 8) {   // Seconds since the player last applied our /sb/hxlat (-1 never)
                const int32_t a = (it++)->AsInt32();
                if (a >= -1 && a < 100000000) who->clientLatFeedAgeS.store(a, std::memory_order_relaxed);
            }
            if (rm.ArgumentCount() >= 9) {   // The player's receive-buffer mode (0 Manual, 1 Auto)
                const int32_t m = (it++)->AsInt32();
                if (m >= 0 && m <= 1) who->clientRecvBufMode.store(m, std::memory_order_relaxed);
            }
            if (rm.ArgumentCount() >= 10) {  // Send mute re-asserted every 10 s (late joiners / lost datagrams converge)
                const int32_t sm = (it++)->AsInt32();
                if (sm >= 0 && sm <= 1) sbApplySendMute(who, sm);
            }
            if (rm.ArgumentCount() >= 11) {  // Capability bits from the player (bit0 = decodes idle-masked blocks). The stream-flag
                // path below only fires on the player's OWN uplink format, which a send-muted player never sends, so that
                // player would get every sender's channels unmasked. Same enable as that path, same per-peer lock only.
                const int32_t caps = (it++)->AsInt32();
                if ((caps & 1) && hubIdleMaskEnabled() && !who->capIdleMask.exchange(true)) {
                    std::cout << "[HUB-CAP] peer='" << who->userName << "' decodes idle-masked blocks (from health report): enabling on its feeds\n";
                    std::lock_guard<std::mutex> fl(who->outFeedsLock);
                    int32_t wf = AOO_PROTOCOL_FLAG_COMPACT_DATA | AOO_PROTOCOL_FLAG_IDLE_MASK;
                    for (auto& kv : who->outFeeds)
                        if (kv.second && kv.second->source)
                            kv.second->source->set_sinkoption(who->persistentEndpoint, kv.second->clientOurId, aoo_opt_protocol_flags, &wf, sizeof(wf));
                }
            }
            if (rm.ArgumentCount() >= 12 && it != rm.ArgumentsEnd() && it->IsFloat()) {   // The player's audio interface latency, in + out (ms)
                const float im = (it++)->AsFloat();
                if (im >= 0.0f && im < 1000.0f) who->clientIfaceMs.store(im, std::memory_order_relaxed);
            }
        } catch (const osc::Exception&) {}
        return;
    }
    if (isPngack) {
        if (srcAddr->ss_family != AF_INET) return;
        const auto* sa_in = (const struct sockaddr_in*)srcAddr;
        std::shared_ptr<HubPeer> who;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) {
                if (!p || !p->active) continue;
                const auto* pa = (const struct sockaddr_in*)&p->addr;
                if (pa->sin_family == AF_INET && pa->sin_addr.s_addr == sa_in->sin_addr.s_addr && pa->sin_port == sa_in->sin_port) { who = p; break; }
            }
        }
        if (!who) return;
        try {
            osc::ReceivedPacket pkt(msg, n);
            osc::ReceivedMessage rm(pkt);
            auto it = rm.ArgumentsBegin();
            const uint64_t tt1 = (it++)->AsTimeTag();
            (void)(it++)->AsTimeTag();
            const uint64_t tt3 = aoo_osctime_get();
            const double rttMs = aoo_osctime_duration(tt1, tt3) * 1000.0;
            if (rttMs >= 0.0 && rttMs < 5000.0) {
                // Median of the last 5 replies (outlier-proof); see HubPeer::rttRing.
                who->smoothedRttMs.store(HubPeer::medianPush(who->rttAckRing, who->rttAckRingIdx, (float) rttMs), std::memory_order_relaxed);   // recv-thread ring
            }
        } catch (const osc::Exception&) {}
        return;
    }
    if (!isMute && !isGain && !isSolo && !isFeedreq && !isClayinfo && !isChat) {
        return;
    }

    // /sb/clayinfo passthrough: stock SB sender broadcasts per-channel labels
    // via this OSC message to each direct P2P peer. In hub-relay we receive
    // it from the sender and forward a rewritten copy to every listener of
    // that sender, with sourceid replaced by the listener's local relayed-
    // peer ourId. Stock SB's existing handler (SonobusPluginProcessor.cpp:
    // 9704 SONOBUS_MSGTYPE_LAYOUTINFO) then finds the peer via
    // findRemotePeer(hubEndpoint, sourceid) and applies the layout.
    if (isClayinfo) {
        if (srcAddr->ss_family != AF_INET) return;
        const auto* sa_in = (const struct sockaddr_in*)srcAddr;

        std::shared_ptr<HubPeer> sender;
        std::vector<std::shared_ptr<HubPeer>> snap;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) if (p) snap.push_back(p);
            for (auto& p : snap) {
                if (!p || !p->active) continue;
                const auto* pa = (const struct sockaddr_in*)&p->addr;
                if (pa->sin_family == AF_INET
                    && pa->sin_addr.s_addr == sa_in->sin_addr.s_addr
                    && pa->sin_port == sa_in->sin_port) { sender = p; break; }
            }
        }
        if (!sender) {
            if (hub_probe_log()) std::cerr << "[HUB-CLAY] /sb/clayinfo from unknown sender (addr not matched)\n";
            // (not on the connection log: a joining player's first /sb/clayinfo normally lands a moment before its audio
            //  handshake registers the address — a benign join-order race, not an odd sender)
            return;
        }

        const void* blob = nullptr;
        osc::osc_bundle_element_size_t blobSize = 0;
        try {
            osc::ReceivedPacket pkt(msg, n);
            osc::ReceivedMessage rm(pkt);
            auto it = rm.ArgumentsBegin();
            (it++)->AsInt32();  // discard original sourceid (sender's view)
            (it++)->AsBlob(blob, blobSize);
        } catch (const osc::Exception& e) {
            std::cerr << "[HUB-CLAY] parse failed: " << e.what() << "\n";
            return;
        }
        if (!blob || blobSize <= 0) return;
        if (!hubLayoutIsSane((const char*)blob, (size_t)blobSize)) {   // never passed on: players index audio buffers with it
            static std::atomic<int> badLayouts{0};
            if (badLayouts.fetch_add(1) < 5) std::cout << "[HUB-CLAY] dropped a channel layout with out-of-range values from '" << sender->userName << "'\n";
            return;
        }

        // Cache so newly-joining listeners get the layout immediately when
        // their feed is allocated (otherwise they'd miss layouts broadcast
        // before they connected).
        sender->clayinfoBlob.assign((const char*)blob, (const char*)blob + (size_t)blobSize);
        {   // Per-channel names for the hub page / GUI hover list
            auto names = hubParseChannelNames((const char*)blob, (size_t)blobSize);
            std::lock_guard<std::mutex> nl(sender->clayNamesLock);
            sender->channelNames = std::move(names);
        }

        int forwarded = 0;
        for (auto& listener : snap) {
            if (!listener || listener->id == sender->id || !listener->active) continue;
            int32_t listenerOurIdForSender = -1;
            {
                std::lock_guard<std::mutex> flock(listener->outFeedsLock);
                auto it = listener->outFeeds.find(sender->id);
                if (it == listener->outFeeds.end() || !it->second) continue;
                listenerOurIdForSender = it->second->clientOurId;
            }
            // A 28-input layout is ~2.9 KB, so size the forward buffer to the client's receive limit
            // (AOO_MAXPACKETSIZE 4096); a smaller one throws "out of buffer memory" and listeners show blank labels.
            char outbuf[AOO_MAXPACKETSIZE];
            try {
                osc::OutboundPacketStream outmsg(outbuf, sizeof(outbuf));
                outmsg << osc::BeginMessage(SB_HXFULLMSG_CLAYINFO)
                       << listenerOurIdForSender
                       << osc::Blob(blob, (int)blobSize)
                       << osc::EndMessage;
                if (listener->addrlen > 0) {
                    ::sendto(mSocket, outmsg.Data(), outmsg.Size(), 0,
                             (const struct sockaddr*)&listener->addr,
                             listener->addrlen);
                    ++forwarded;
                }
            } catch (const osc::Exception& e) {
                std::cerr << "[HUB-CLAY] forward build failed: " << e.what() << "\n";
            }
        }
        if (hub_probe_log()) std::cout << "[HUB-CLAY] forwarded sender='" << sender->userName
                  << "' layout to " << forwarded << " listener(s) blobSize="
                  << (int)blobSize << "\n";
        return;
    }

    // /sb/chat relay. Hosted clients only have the hub endpoint, so every chat message lands here.
    // Wire format (stock SB, SonobusPluginProcessor sendChatEvent):
    //   /sb/chat s:group s:from s:targets s:tags s:message
    // The payload is self-describing (receivers attribute by the 'from' field, never by UDP source
    // address), so we relay the original bytes verbatim to every other active peer, honoring the
    // "|"-separated 'targets' user-name list (empty = everyone). Runs on the network recv thread: same
    // snapshot-under-shared-lock discipline as the clayinfo relay above, no new locks inside the per-peer
    // loop, no heap churn beyond the peer snapshot.
    if (isChat) {
        if (srcAddr->ss_family != AF_INET) return;
        // Chat is user-typed and rare — no throttling needed, but bound the
        // relayed size (client packets are <= AOO_MAXPACKETSIZE anyway).
        if (n > 4096) {
            std::cerr << "[HUB-CHAT] dropping oversized /sb/chat ("
                      << n << " bytes)\n";
            return;
        }
        const auto* sa_in = (const struct sockaddr_in*)srcAddr;

        std::shared_ptr<HubPeer> sender;
        std::vector<std::shared_ptr<HubPeer>> snap;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) if (p) snap.push_back(p);
            for (auto& p : snap) {
                if (!p || !p->active) continue;
                const auto* pa = (const struct sockaddr_in*)&p->addr;
                if (pa->sin_family == AF_INET
                    && pa->sin_addr.s_addr == sa_in->sin_addr.s_addr
                    && pa->sin_port == sa_in->sin_port) { sender = p; break; }
            }
        }
        if (!sender) {
            std::cerr << "[HUB-CHAT] /sb/chat from unknown sender (addr not matched)\n";
            connLog("udp-unknown", hubSockaddrInToString(sa_in), "", "", "/sb/chat from an address that is not a peer", true);   
            return;
        }

        // Parse only what routing needs (from = display name for the log,
        // targets = recipient filter); the relayed bytes stay untouched.
        std::string from, targets;
        try {
            osc::ReceivedPacket pkt(msg, n);
            osc::ReceivedMessage rm(pkt);
            auto it = rm.ArgumentsBegin();
            (it++)->AsString();          // group
            from = (it++)->AsString();
            targets = (it++)->AsString();
        } catch (const osc::Exception& e) {
            std::cerr << "[HUB-CHAT] parse failed: " << e.what() << "\n";
            return;
        }

        // Players show a chat line under its 'from' name, so a player may only sign with a name that is its own:
        // the name it joined with or the name it is shown under now. "Hub" is the host's name and never a player's.
        {
            std::string shown;
            { std::lock_guard<std::mutex> vl(sender->verLock); shown = sender->shownName; }
            const bool own = from == sender->userName || (!shown.empty() && from == shown);
            if (!own || hub_same_name(from, "Hub")) {
                connLog("chat-refused", hubSockaddrInToString(sa_in), sender->userName, "",
                        "chat signed '" + from + "', which is not this player's name: not passed on", true);
                return;
            }
        }

        int forwarded = 0;
        for (auto& listener : snap) {
            if (!listener || listener->id == sender->id || !listener->active) continue;
            if (listener->addrlen <= 0) continue;
            if (!targets.empty()) {
                // "|"-separated exact user names (client uses
                // StringArray::fromTokens(targets, "|", "")).
                bool match = false;
                size_t pos = 0;
                for (;;) {
                    size_t bar = targets.find('|', pos);
                    size_t end = (bar == std::string::npos) ? targets.size() : bar;
                    if (targets.compare(pos, end - pos, listener->userName) == 0) {
                        match = true; break;
                    }
                    if (bar == std::string::npos) break;
                    pos = bar + 1;
                }
                if (!match) continue;
            }
            ::sendto(mSocket, msg, n, 0,
                     (const struct sockaddr*)&listener->addr,
                     listener->addrlen);
            ++forwarded;
        }
        std::cout << "[HUB-CHAT] relayed chat from '" << from << "' (peer '"
                  << sender->userName << "') to " << forwarded
                  << " peer(s), " << n << " bytes\n";
        return;
    }

    // Parse the OSC message body.
    std::string senderName;
    std::string listenerNameFromMsg;  // Optional 3rd feedreq arg
    bool muted = false;
    float gain = 1.0f;
    bool soloed = false;
    int32_t clientOurId = 0;  // for isFeedreq
    try {
        osc::ReceivedPacket pkt(msg, n);
        osc::ReceivedMessage rm(pkt);
        auto it = rm.ArgumentsBegin();
        senderName = (it++)->AsString();
        if (isMute) {
            muted = (it++)->AsInt32() != 0;
        } else if (isGain) {
            gain = (it++)->AsFloat();
        } else if (isSolo) {
            soloed = (it++)->AsInt32() != 0;
        } else { // isFeedreq
            clientOurId = (it++)->AsInt32();
            // Optional listener name for self-heal. Older
            // clients omit this; treat absence as empty string and skip heal.
            if (it != rm.ArgumentsEnd()) {
                try { listenerNameFromMsg = (it++)->AsString(); } catch (...) {}
            }
        }
    } catch (const osc::Exception& e) {
        std::cerr << "[HUB-CTRL] failed to parse "
                  << (isMute ? SB_HXFULLMSG_MUTE
                       : isGain ? SB_HXFULLMSG_GAIN
                       : isSolo ? SB_HXFULLMSG_SOLO
                       : SB_HXFULLMSG_FEEDREQ)
                  << ": " << e.what() << "\n";
        return;
    }

    // Resolve listener (sender of THIS UDP packet) by source address.
    if (srcAddr->ss_family != AF_INET) return;
    const auto* sa = (const struct sockaddr_in*)srcAddr;

    std::unique_lock<std::shared_mutex> lock(mPeerMutex);

    HubPeer* listener = nullptr;
    for (auto& p : mPeers) {
        if (!p || !p->active) continue;
        const auto* pa = (const struct sockaddr_in*)&p->addr;
        if (pa->sin_family == AF_INET
            && pa->sin_addr.s_addr == sa->sin_addr.s_addr
            && pa->sin_port == sa->sin_port) {
            listener = p.get();
            break;
        }
    }

    // Self-heal pass: if address-based lookup missed but the OSC payload carries the listener's userName
    // (feedreq 3rd arg), recover via name. Two heal paths:
    //   (a) name in mPeers but addr drifted: just update p->addr
    //   (b) name not in mPeers at all: emergency addPeer (covers AOO PEER_JOIN events that get lost
    //       across rapid hub bounces)
    if (!listener && isFeedreq && !listenerNameFromMsg.empty()) {
        // Both heal paths act for the player the packet names, so only that player may use them.
        char srcIp[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &sa->sin_addr, srcIp, sizeof(srcIp));
        const std::string why = namedPacketRefusal(listenerNameFromMsg, srcIp);
        if (!why.empty()) {
            connLog("udp-refused", std::string(srcIp) + ":" + std::to_string(ntohs(sa->sin_port)), listenerNameFromMsg, "",
                    "feed request " + why + ": not acted on", true);
            return;
        }
    }
    if (!listener && isFeedreq && !listenerNameFromMsg.empty()) {
        for (auto& p : mPeers) {
            if (p && p->userName == listenerNameFromMsg) {
                char srcIp[INET_ADDRSTRLEN] = {};
                inet_ntop(AF_INET, &sa->sin_addr, srcIp, sizeof(srcIp));
                std::cerr << "[HUB-CTRL] self-heal: addr drift for peer '"
                          << listenerNameFromMsg << "' → " << srcIp
                          << ":" << ntohs(sa->sin_port) << "\n";
                memcpy(&p->addr, srcAddr, sizeof(struct sockaddr_in));
                p->addrlen = sizeof(struct sockaddr_in);
                p->active = true;
                rebindPeerEndpointLocked(p, "feedreq self-heal");   // Endpoint (feeds + connected fd) follows
                rebuildPeerSnapshotLocked();  // Addr changed → re-key byAddr4 — REQUIRED right after the rebind
                listener = p.get();
                break;
            }
        }
    }
    if (!listener && isFeedreq && !listenerNameFromMsg.empty()) {
        // Path (b): name not present at all. Emergency addPeer. addPeer takes
        // mPeerMutex itself so we must release ours first.
        std::string healName = std::move(listenerNameFromMsg);
        std::string healSenderName = senderName;
        int32_t healOurId = clientOurId;
        int32_t newId = mNextPeerId++;
        lock.unlock();
        char srcIp[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &sa->sin_addr, srcIp, sizeof(srcIp));
        std::cerr << "[HUB-CTRL] emergency addPeer for unknown listener '"
                  << healName << "' (id=" << newId << ") from " << srcIp
                  << ":" << ntohs(sa->sin_port) << "\n";
        addPeer(newId, healName, const_cast<struct sockaddr_storage*>(srcAddr));
        // Re-acquire lock + look up the newly-added peer + sender, then run
        // the same feed-alloc path the normal flow would have taken.
        lock.lock();
        HubPeer* healedListener = nullptr;
        HubPeer* healedSender = nullptr;
        for (auto& p : mPeers) {
            if (!p) continue;
            if (p->id == newId) healedListener = p.get();
            if (p->userName == healSenderName) healedSender = p.get();
        }
        if (healedListener) {
            if (healedSender) {
                allocateOrUpdateFeed(healedListener, healedSender, healOurId);
            } else {
                // Stash for replay when sender eventually
                // joins (via PEER_JOIN or another self-heal).
                std::cout << "[HUB-FEED] stashing pending feedreq listener='"
                          << healedListener->userName << "' sender='" << healSenderName
                          << "' ourId=" << healOurId << "\n";
                mPendingFeedReqs.push_back({healedListener->id, healSenderName, healOurId});
            }
        }
        return;
    }
    if (!listener) {
        // Unrecoverable: non-feedreq op, or a feedreq without a listener name. Log and drop with enough
        // context for diagnosis.
        char srcIp[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &sa->sin_addr, srcIp, sizeof(srcIp));
        std::cerr << "[HUB-CTRL] "
                  << (isMute ? "mute" : isGain ? "gain" : isSolo ? "solo" : "feedreq")
                  << " from unknown peer (src=" << srcIp << ":" << ntohs(sa->sin_port)
                  << ", listenerNameFromMsg='" << listenerNameFromMsg << "')\n";
        connLog("udp-unknown", std::string(srcIp) + ":" + std::to_string(ntohs(sa->sin_port)), listenerNameFromMsg, "", std::string(isMute ? "mute" : isGain ? "gain" : isSolo ? "solo" : "feedreq") + " control message from an address that is not a peer", true);   
        return;
    }

    // Resolve sender by userName (the peer being controlled / requested).
    HubPeer* sender = nullptr;
    for (auto& p : mPeers) {
        if (p && p->active && p->userName == senderName) { sender = p.get(); break; }
    }
    if (!sender) {
        if (isFeedreq) {
            // Stash for replay when the sender eventually joins (via normal AOO PEER_JOIN or another peer's
            // emergency self-heal addPeer). Clients have limited retry budgets (5 tiers over 4 s), so a missed
            // retry would leave the listener permanently muted for that sender. Stashing makes recovery
            // deterministic regardless of arrival order.
            std::cout << "[HUB-FEED] stashing pending feedreq listener='"
                      << listener->userName << "' sender='" << senderName
                      << "' ourId=" << clientOurId << "\n";
            mPendingFeedReqs.push_back({listener->id, senderName, clientOurId});
            return;
        }
        // Mute/gain/solo: allow the override anyway — sender might join later.
        std::cerr << "[HUB-CTRL] override for not-yet-present sender '"
                  << senderName << "' from listener '" << listener->userName << "'\n";
    }

    if (isFeedreq) {
        // Feed requests arrive within ms of a join, right after addPeer bumped the peer-list gen, when the
        // audio thread needs mPeerMutex SHARED, so this handler must not hold it EXCLUSIVE across the aoo
        // source build. Peers cannot be removed under a shared lock, so the two raw pointers stay valid;
        // drop to shared for the allocation.
        lock.unlock();
        std::shared_lock<std::shared_mutex> slock(mPeerMutex);
        allocateOrUpdateFeed(listener, sender, clientOurId);
        return;
    }

    auto& ovr = listener->mixOverrides[senderName];
    if (isMute) {
        ovr.muted = muted;
        std::cout << "[HUB-CTRL] '" << listener->userName << "' set mute("
                  << senderName << ") = " << (muted ? "ON" : "off") << "\n";
    } else if (isGain) {
        ovr.gain = gain;
        std::cout << "[HUB-CTRL] '" << listener->userName << "' set gain("
                  << senderName << ") = " << gain << "\n";
    } else { // isSolo
        ovr.soloed = soloed;
        std::cout << "[HUB-CTRL] '" << listener->userName << "' set solo("
                  << senderName << ") = " << (soloed ? "ON" : "off") << "\n";
    }
    // This is the only writer of any mixOverrides map. Bump the mix generation while still holding
    // mPeerMutex exclusive so the audio thread, which re-reads the gen under its shared lock before
    // flattening, can never observe the new gen with a half-applied map.
    mMixGen.fetch_add(1, std::memory_order_release);
}

// Configure an AOO source's wire format. Used for per-(listener × sender) outbound feeds: the channel
// count comes from the sender's negotiated recvChannels, not from the hub-global mChannels.
void SonobusHubServer::setupSourceFormatFor(aoo::isource* source, int channels) {
    aoo_format_storage f;

    if (mUseOpus) {
        aoo_format_opus* fmt = (aoo_format_opus*)&f;
        fmt->header.codec = AOO_CODEC_OPUS;
        fmt->header.blocksize = mBlockSize;
        fmt->header.samplerate = mSampleRate;
        fmt->header.nchannels = channels;
        fmt->bitrate = mOpusBitrate * channels;
        fmt->complexity = mOpusComplexity;
        fmt->signal_type = OPUS_SIGNAL_MUSIC;
        fmt->application_type = OPUS_APPLICATION_RESTRICTED_LOWDELAY;
    } else {
        aoo_format_pcm* fmt = (aoo_format_pcm*)&f;
        fmt->header.codec = AOO_CODEC_PCM;
        fmt->header.blocksize = mBlockSize;
        fmt->header.samplerate = mSampleRate;
        fmt->header.nchannels = channels;
        fmt->bitdepth = AOO_PCM_INT16;
    }

    source->set_format(f.header);
}

// Allocate (or reconfigure) listener->outFeeds[sender->id] for a /sb/hxfeedreq request. Caller holds
// mPeerMutex. Returns the feed pointer (owned by listener->outFeeds; not transferring ownership).
HubOutFeed* SonobusHubServer::allocateOrUpdateFeed(HubPeer* listener, HubPeer* sender,
                                                   int32_t clientOurId) {
    if (!listener || !sender || !listener->persistentEndpoint) return nullptr;

    int32_t channels = std::max(1, std::min((int)sender->recvChannels,
                                            HUB_MAX_CHANNELS_PER_PEER));

    // Belt-and-braces against a ghost
    // slot. hubSourceId is deterministic per (listener, sender) NAME pair
    // while the map is keyed by sender ID. If some OTHER key already carries
    // this source id, it is a leftover from a previous incarnation of this
    // sender that no removal path unlinked — leaving it would put TWO hub
    // sources on the listener's one sink id, and a lost/late /sb/hxfeedreq
    // could bind the dead one. Unlink under the lock (find + node move-out);
    // `evicted` is declared BEFORE mlock so its AOO stop/remove_all/free run
    // AFTER outFeedsLock is released, at function exit.
    struct EvictedFeeds {
        std::vector<std::unique_ptr<HubOutFeed>> feeds;
        ~EvictedFeeds() {
            for (auto& f : feeds) {
                if (f && f->source) { f->source->stop(); f->source->remove_all(); }
            }
        }
    } evicted;

    // Build the candidate feed before taking outFeedsLock. The audio thread pumps this listener under
    // that lock every block, and aoo source create/setup/start allocates and sets up sinks, so holding
    // the lock across it would stall every existing listener at each join. The lock covers only the map
    // scan and a pointer move; the cout/clayinfo I/O below runs after it is released. If the slot turns
    // out to exist already, the prebuilt feed is torn down after the lock (UnusedFeed dtor, declared
    // before it).
    struct UnusedFeed {
        std::unique_ptr<HubOutFeed> f;
        ~UnusedFeed() { if (f && f->source) { f->source->stop(); f->source->remove_all(); } }
    } unused;
    std::unique_ptr<HubOutFeed> prebuilt = std::make_unique<HubOutFeed>();
    {
        auto& feed = prebuilt;
        // Deterministic source id derived from usernames so the listener can
        // independently compute the same id and pre-invite us. The invite
        // forces AOO source to send format immediately; without it, audio
        // playback at the listener can stall up to ~10s waiting for the
        // first format announce to arrive without acknowledgement.
        feed->hubSourceId = feedSourceIdFor(listener->userName, sender->userName);
        feed->clientOurId = clientOurId;
        feed->channels    = channels;
        feed->source.reset(aoo::isource::create(feed->hubSourceId));
        {   // Mask idle channels toward listeners that can decode them
            int32_t im = hubIdleMaskEnabled() ? 1 : 0;
            feed->source->set_option(aoo_opt_idle_mask, &im, sizeof(int32_t));
        }
        feed->source->setup(mSampleRate, mBlockSize, channels);
        // Mark this as a synthetic-clock source. Feed sources are process()ed with the hub's synthetic
        // monotonic block timestamps (base + n*period, see audioProcessThread), so a timer error on them
        // means the pump slipped, not lost audio. With the flag, aoo::source resyncs its DLL instead of
        // scheduling dropped_ empties that would trash real queued blocks. Hub feed sources only; clients
        // never set this (default 0). The flag is a member atomic, so it survives later re-setup() calls
        // (channel-change paths) without re-assertion.
        {
            int32_t syntheticClock = 1;
            feed->source->set_option(aoo_opt_synthetic_clock,
                                     &syntheticClock, sizeof(int32_t));
        }
        feed->source->set_buffersize((int32_t)HUB_SOURCE_BUFFERTIME_MS);
        // PCM INT16 at blocksize 128 / 2ch is 512 data bytes (+8B rate = 520B in the compact form); with the
        // AOO_DATA_HEADERSIZE=80 header budget, a 600B packetsize sits right at the 512/520B fragmentation
        // cliff, where one extra option byte tips a single-frame block into two frames (two datagrams,
        // reassembly, added latency). 700 clears the cliff with margin and stays far under
        // AOO_MAXPACKETSIZE (4096) and path MTU.
        feed->source->set_packetsize(700);
        // Per-listener redundancy. On wired LAN, loss is near zero and AOO resend (limit 5 / 10 ms) recovers
        // in-buffer at 1 ms RTT, so LAN=1 halves hub sendto and client pps. WAN keeps 2.
        feed->source->set_redundancy(listener->isLan ? mRedundancyLan : mRedundancyWan);
        // Enable ASRC on
        // the OUTBOUND feed source too, so audio leaves the hub re-clocked
        // to the listener client's sampling cadence. Pairs with sink-side
        // ASRC (addPeer) to make the entire sender→hub→listener path drift-
        // tolerant. ~21µs latency cost per source.
        feed->source->set_dynamic_resampling(hub_asrc_enabled());
        setupSourceFormatFor(feed->source.get(), channels);

        // Userformat passthrough: if the sender has a cached userformat blob (per-channel labels + layout),
        // set it on this feed source so listeners get the same labels stock SB applies to direct P2P peers
        // via applyLayoutFormatToPeer on AOO_SOURCE_FORMAT_EVENT.
        if (!sender->userformatBlob.empty()) {
            feed->source->set_option(aoo_opt_userformat,
                                     sender->userformatBlob.data(),
                                     (int32_t)sender->userformatBlob.size());
        }

        int32_t wireFlags = AOO_PROTOCOL_FLAG_COMPACT_DATA | ((hubIdleMaskEnabled() && listener->capIdleMask.load()) ? AOO_PROTOCOL_FLAG_IDLE_MASK : 0);   
        feed->source->add_sink(listener->persistentEndpoint, clientOurId,
                               (aoo_replyfn)hub_endpoint_send_impl);
        feed->source->set_sinkoption(listener->persistentEndpoint, clientOurId,
                                     aoo_opt_protocol_flags, &wireFlags, sizeof(int32_t));
        feed->source->start();

    }

    std::unique_lock<std::mutex> mlock(listener->outFeedsLock);

    // The sender may have changed its channel count since it was read above. A change is written first and then walks
    // the feeds under this lock, so a count that is right here stays right. Until it is, set the candidate up again,
    // off the lock.
    for (int tries = 0; tries < 8; ++tries) {
        const int32_t now = std::max(1, std::min((int)sender->recvChannels, HUB_MAX_CHANNELS_PER_PEER));
        if (now == channels) break;
        mlock.unlock();
        channels = now;
        prebuilt->source->setup(mSampleRate, mBlockSize, channels);
        prebuilt->source->set_buffersize((int32_t)HUB_SOURCE_BUFFERTIME_MS);
        prebuilt->source->set_dynamic_resampling(hub_asrc_enabled());   // re-assert post-setup, see addPeer note
        setupSourceFormatFor(prebuilt->source.get(), channels);
        prebuilt->channels = channels;
        mlock.lock();
    }

    {
        const int32_t wantId = feedSourceIdFor(listener->userName, sender->userName);
        for (auto it = listener->outFeeds.begin(); it != listener->outFeeds.end();) {
            if (it->first != sender->id && it->second && it->second->hubSourceId == wantId) {
                std::cout << "[HUB-FEED] evicted stale feed listener='" << listener->userName
                          << "' sender='" << sender->userName
                          << "' sourceId=" << wantId
                          << " staleSenderId=" << it->first
                          << " liveSenderId=" << sender->id << "\n";
                evicted.feeds.push_back(std::move(it->second));
                it = listener->outFeeds.erase(it);
            } else {
                ++it;
            }
        }
    }

    auto& slot = listener->outFeeds[sender->id];

    if (!slot) {
        // First-time allocation for this (listener, sender) pair (built above, off the lock).
        slot = std::move(prebuilt);
        HubOutFeed* result = slot.get();
        const int32_t newSourceId = result->hubSourceId;
        mlock.unlock();   // The I/O below runs off the audio thread's lock

        std::cout << "[HUB-FEED] allocated feed for listener='" << listener->userName
                  << "' sender='" << sender->userName
                  << "' sourceId=" << newSourceId
                  << " clientOurId=" << clientOurId
                  << " ch=" << channels
                  << " (listener evlog s=" << clientOurId << ":" << newSourceId << ")\n";   // Names the stream in the player's own log

        // /sb/clayinfo replay: if sender has a cached layout blob, push it to
        // this brand-new listener right now so they get channel labels even
        // if the sender's last layout broadcast happened before they joined.
        if (!sender->clayinfoBlob.empty() && listener->addrlen > 0) {
            char outbuf[AOO_MAXPACKETSIZE];   // Sized like the forward path (a 28-input layout is ~2.9 KB)
            try {
                osc::OutboundPacketStream outmsg(outbuf, sizeof(outbuf));
                outmsg << osc::BeginMessage(SB_HXFULLMSG_CLAYINFO)
                       << clientOurId
                       << osc::Blob(sender->clayinfoBlob.data(),
                                    (int)sender->clayinfoBlob.size())
                       << osc::EndMessage;
                ::sendto(mSocket, outmsg.Data(), outmsg.Size(), 0,
                         (const struct sockaddr*)&listener->addr,
                         listener->addrlen);
                if (hub_probe_log()) std::cout << "[HUB-CLAY] replayed cached layout to new listener='"
                          << listener->userName << "' sender='" << sender->userName
                          << "' blobSize=" << sender->clayinfoBlob.size() << "\n";
            } catch (const osc::Exception& e) {
                std::cerr << "[HUB-CLAY] replay build failed: " << e.what() << "\n";
            }
        }
        return result;
    }
    unused.f = std::move(prebuilt);   // Slot existed; tear the candidate down after the lock

    // Existing feed — either same ourId (re-request, no-op) or different
    // (re-bind to new ourId, e.g., client renumbered).
    if (slot->clientOurId == clientOurId && slot->channels == channels) {
        return slot.get();  // nothing to do
    }

    std::lock_guard<std::mutex> flock(slot->lock);

    if (slot->clientOurId != clientOurId && slot->source) {
        // Drop old sink, add new sink at the new ourId.
        slot->source->remove_sink(listener->persistentEndpoint, slot->clientOurId);
        int32_t wireFlags = AOO_PROTOCOL_FLAG_COMPACT_DATA | ((hubIdleMaskEnabled() && listener->capIdleMask.load()) ? AOO_PROTOCOL_FLAG_IDLE_MASK : 0);   
        slot->source->add_sink(listener->persistentEndpoint, clientOurId,
                               (aoo_replyfn)hub_endpoint_send_impl);
        slot->source->set_sinkoption(listener->persistentEndpoint, clientOurId,
                                     aoo_opt_protocol_flags, &wireFlags, sizeof(int32_t));
        std::cout << "[HUB-FEED] re-bound feed listener='" << listener->userName
                  << "' sender='" << sender->userName << "' "
                  << slot->clientOurId << " -> " << clientOurId
                  << " (listener evlog s=" << clientOurId << ":" << slot->hubSourceId << ")\n";
        slot->clientOurId = clientOurId;
    }

    if (slot->channels != channels && slot->source) {
        // Sender's channel count changed; reconfigure the source.
        slot->source->setup(mSampleRate, mBlockSize, channels);
        slot->source->set_buffersize((int32_t)HUB_SOURCE_BUFFERTIME_MS);
        slot->source->set_dynamic_resampling(hub_asrc_enabled());  // re-assert post-setup, see addPeer note
        setupSourceFormatFor(slot->source.get(), channels);
        std::cout << "[HUB-FEED] reconfigured feed listener='" << listener->userName
                  << "' sender='" << sender->userName << "' "
                  << slot->channels << "ch -> " << channels << "ch\n";
        slot->channels = channels;
    }

    return slot.get();
}

// Delegates to the shared inline in SonobusHubMixControl.h so both hub and
// listener client compute the same id from the same (listener, sender) pair.
int32_t SonobusHubServer::feedSourceIdFor(const std::string& listenerName,
                                          const std::string& senderName) {
    return sb_feedSourceIdFor(listenerName, senderName);
}

// Static C trampoline so AOO can call back into a member function with a peer id.
int32_t SonobusHubServer::hub_sink_event_handler(void* user, const aoo_event** events, int32_t n) {
    auto* ctx = static_cast<PeerSinkEventCtx*>(user);
    if (!ctx || !ctx->hub) return 0;

    for (int32_t i = 0; i < n; ++i) {
        if (!events[i]) continue;

        // Capture inbound (peer->hub) RTT from sink-side pings. Pairs with smoothedRttMs (outbound
        // source-side ping) for to/from latency display in the GUI peer table. Off the audio thread
        // (sendThread polls events). Relaxed atomic store.
        if (events[i]->type == AOO_PING_EVENT) {
            auto* e = (const aoo_ping_event*)events[i];
            double rttMs = aoo_osctime_duration(e->tt1, e->tt3) * 1000.0;
            if (!(rttMs >= 0.0 && rttMs < 5000.0)) continue;
            HubPeer* peerForRtt = ctx->peer;   // no locks in handlers (see the deadlock note in the header)
            if (!peerForRtt) continue;
            // Median of the last 5 samples instead of an EMA (one late reply must not inflate the display).
            peerForRtt->smoothedRttUpMs.store(HubPeer::medianPush(peerForRtt->rttUpRing, peerForRtt->rttUpRingIdx, (float) rttMs), std::memory_order_relaxed);
            continue;
        }

        // Count block events per peer.
        if (events[i]->type == AOO_BLOCK_LOST_EVENT
            || events[i]->type == AOO_BLOCK_REORDERED_EVENT
            || events[i]->type == AOO_BLOCK_RESENT_EVENT
            || events[i]->type == AOO_BLOCK_GAP_EVENT) {
            auto* be = (const aoo_block_lost_event*)events[i];
            HubPeer* lp = ctx->peer;   // no locks in handlers (see the deadlock note in the header)
            if (lp) {
                uint32_t cnt = (uint32_t)std::max(1, be->count);
                switch (events[i]->type) {
                case AOO_BLOCK_LOST_EVENT:      lp->blkLost.fetch_add(cnt, std::memory_order_relaxed); lp->blkLostTotal.fetch_add(cnt, std::memory_order_relaxed); break;
                case AOO_BLOCK_REORDERED_EVENT: lp->blkReordered.fetch_add(cnt, std::memory_order_relaxed); break;
                case AOO_BLOCK_RESENT_EVENT:    lp->blkResent.fetch_add(cnt, std::memory_order_relaxed); break;
                case AOO_BLOCK_GAP_EVENT:       lp->blkGap.fetch_add(cnt, std::memory_order_relaxed); break;
                }
            }
            continue;
        }

        if (events[i]->type != AOO_SOURCE_FORMAT_EVENT) continue;
        auto* e = (const aoo_source_event*)events[i];

        // Peer passed directly: the caller's snapshot shared_ptr keeps it alive across handle_events, even
        // against removePeer.
        HubPeer* peerPtr = ctx->peer;
        if (!peerPtr || !peerPtr->sink) continue;
        peerPtr->fmtEvents.fetch_add(1, std::memory_order_relaxed);

        // Pull the new format from the sink. Returns >0 on success.
        aoo_format_storage f{};
        if (peerPtr->sink->get_source_format(e->endpoint, e->id, f) <= 0) {
            std::cerr << "[HUB-FMT] peer='" << peerPtr->userName
                      << "' AOO_SOURCE_FORMAT_EVENT but get_source_format failed\n";
            continue;
        }

        {   // Capability detection from the player's own stream — a build that masks
            // its sends can decode masked feeds. Hub-driven, so it does not depend on invite/format-request ordering.
            int32_t pf = 0;
            if (hubIdleMaskEnabled() && peerPtr->sink->get_sourceoption(e->endpoint, e->id, aoo_opt_protocol_flags, &pf, sizeof(pf)) > 0
                && (pf & AOO_PROTOCOL_FLAG_IDLE_MASK) && !peerPtr->capIdleMask.exchange(true)) {
                std::cout << "[HUB-CAP] peer='" << peerPtr->userName << "' decodes idle-masked blocks (stream flags 0x" << std::hex << pf << std::dec << "): enabling on its feeds\n";
                std::lock_guard<std::mutex> fl(peerPtr->outFeedsLock);   // per-peer lock only (never mPeerMutex here)
                int32_t wf = AOO_PROTOCOL_FLAG_COMPACT_DATA | AOO_PROTOCOL_FLAG_IDLE_MASK;
                for (auto& kv : peerPtr->outFeeds)
                    if (kv.second && kv.second->source)
                        kv.second->source->set_sinkoption(peerPtr->persistentEndpoint, kv.second->clientOurId, aoo_opt_protocol_flags, &wf, sizeof(wf));
            }
        }
        int32_t newCh = f.header.nchannels;
        if (newCh < 1) newCh = 1;
        {   // The stage's channel limit: a stream over it is not set up. This thread only flags it; the client thread
            // tells the player and closes their connection.
            const int cap = ctx->hub->mStageMaxChannels.load(std::memory_order_relaxed);
            if (cap > 0 && newCh > cap) {
                if (peerPtr->overLimitChannels.exchange(newCh, std::memory_order_relaxed) != newCh)
                    std::cout << "[HUB-FMT] peer='" << peerPtr->userName << "' sends " << newCh
                              << " channels, stage limit " << cap << ": disconnecting the player\n";
                ctx->hub->mChannelLimitPending.store(true, std::memory_order_release);
                continue;
            }
        }
        if (newCh > HUB_MAX_CHANNELS_PER_PEER) {
            std::cerr << "[HUB-FMT] peer='" << peerPtr->userName << "' source format declares "
                      << newCh << " channels, capping at " << HUB_MAX_CHANNELS_PER_PEER << "\n";
            newCh = HUB_MAX_CHANNELS_PER_PEER;
        }

        if (newCh == peerPtr->recvChannels) {
            // Sender's channel count unchanged on the SINK side, but we still
            // need to check every listener's feed for this sender — a listener
            // may have allocated a feed at a stale channel count (e.g., during
            // a race where /sb/hxfeedreq arrived before sender's format event
            // updated recvChannels). Walk and rebuild any wrong-ch feeds.
            std::cout << "[HUB-FMT] peer='" << peerPtr->userName << "' format event nch="
                      << newCh << " sr=" << f.header.samplerate
                      << " bs=" << f.header.blocksize
                      << " codec='" << f.header.codec << "'"
                      << " (unchanged channel count, sweeping listener feeds)\n";
            ctx->hub->rebuildListenerFeedsForSender(peerPtr, newCh, "sweep-rebuilt");
            continue;
        }

        int32_t oldCh = peerPtr->recvChannels;
        // Excludes the audio thread's sink->process for the brief moment we
        // re-setup. Audio thread takes peer->sinkLock around sink->process,
        // so the two operations serialize cleanly.
        {
            std::lock_guard<std::mutex> wlock(peerPtr->sinkLock);
            peerPtr->recvChannels = newCh;
            peerPtr->uiRecvChannels.store(newCh, std::memory_order_relaxed);   // UI mirror
            peerPtr->sink->setup(ctx->hub->mSampleRate, ctx->hub->mBlockSize, newCh);
            // Preserve the peer's current (possibly adaptive)
            // buffer across format-driven sink re-setup.
            peerPtr->sink->set_buffersize((int32_t)(peerPtr->abufCurrentMs > 0
                ? peerPtr->abufCurrentMs : ctx->hub->sinkBufferMsFor(peerPtr)));
            peerPtr->sink->set_dynamic_resampling(hub_asrc_enabled());  // re-assert post-setup, see addPeer note
        }
        std::cout << "[HUB-FMT] peer='" << peerPtr->userName
                  << "' sink reconfigured " << oldCh << "ch -> " << newCh
                  << "ch (sr=" << f.header.samplerate << " bs=" << f.header.blocksize
                  << " codec='" << f.header.codec << "')\n";

        // A changed count must rebuild the per-(listener × sender) feed sources as well as the hub's sink, or
        // every listener keeps receiving the count the feed was allocated at until the sender rejoins. Rebuild
        // feeds before the userformat push below so the final /format the listener sees carries new nch and
        // new labels together.
        ctx->hub->rebuildListenerFeedsForSender(peerPtr, newCh, "rebuilt");

        // Userformat passthrough: cache the sender's userformat blob so any
        // listener feed for this sender can carry it through to the listener
        // client (channel labels, layout). Best-effort.
        char ubuf[1024];
        int32_t ulen = peerPtr->sink->get_sourceoption(e->endpoint, e->id,
                                                       aoo_opt_userformat,
                                                       ubuf, sizeof(ubuf));
        if (ulen > 0 && ulen <= (int32_t)sizeof(ubuf)) {
            if (!hubLayoutIsSane(ubuf, (size_t) ulen)) continue;   // out-of-range layout: not kept, not passed on
            // Unchanged blob -> nothing to push (each push re-sends /format to every listener)
            if (peerPtr->userformatBlob.size() == (size_t) ulen
                && std::equal(peerPtr->userformatBlob.begin(), peerPtr->userformatBlob.end(), ubuf)) {
                continue;
            }
            peerPtr->userformatBlob.assign(ubuf, ubuf + ulen);
            std::cout << "[HUB-FMT] peer='" << peerPtr->userName
                      << "' cached userformat blob size=" << ulen << "\n";
            // Push the new userformat into every listener's feed source for
            // this sender. Walk all other peers, look up their outFeeds[me].
            std::vector<std::shared_ptr<HubPeer>> snap;
            {
                std::shared_lock<std::shared_mutex> plock(ctx->hub->mPeerMutex);
                for (auto& p : ctx->hub->mPeers) if (p) snap.push_back(p);
            }
            for (auto& listener : snap) {
                if (!listener || listener->id == peerPtr->id) continue;
                std::lock_guard<std::mutex> flock(listener->outFeedsLock);
                auto it = listener->outFeeds.find(peerPtr->id);
                if (it == listener->outFeeds.end() || !it->second || !it->second->source) continue;
                std::lock_guard<std::mutex> flock2(it->second->lock);
                it->second->source->set_option(aoo_opt_userformat,
                                               peerPtr->userformatBlob.data(),
                                               (int32_t)peerPtr->userformatBlob.size());
            }
        }
    }
    return 1;
}

// Re-setup every listener's per-(L,S) feed source for `sender` at `newCh` channels. Called only from
// the sink format-event handler (sendThread, 1 ms cadence), never from the audio, listener or pacer
// threads. Lock order: mPeerMutex(shared) for the peer snapshot, released, then listener->outFeedsLock
// (map lookup), then feed->lock (serializes with that listener thread's feed->source->process for the
// single block it collides with). No lock or allocation lands on any RT path; the RT side reads
// feed->channels under feed->lock. Never nests outFeedsLock -> mPeerMutex (deadlock).
//
// AOO mechanics this relies on (deps/aoo/lib/src/source.cpp): source::setup() and set_format() keep
// the sink list, re-salt and mark format_changed, so the listener's sink gets a fresh /format with the
// new nchannels, its handle_format() reconfigures the decoder and fires AOO_SOURCE_FORMAT_EVENT, and
// the client (SonobusPluginProcessor.cpp AOO_SOURCE_FORMAT_EVENT case) re-setups its oursink and
// channel groups, same as stock P2P.
void SonobusHubServer::rebuildListenerFeedsForSender(HubPeer* sender, int32_t newCh,
                                                     const char* tag) {
    if (!sender) return;
    std::vector<std::shared_ptr<HubPeer>> snap;
    snap.reserve(HUB_MAX_PEERS);
    {
        std::shared_lock<std::shared_mutex> plock(mPeerMutex);
        for (auto& p : mPeers) if (p) snap.push_back(p);
    }
    int rebuilt = 0;
    for (auto& listener : snap) {
        if (!listener || listener->id == sender->id) continue;
        std::lock_guard<std::mutex> flock(listener->outFeedsLock);
        auto it = listener->outFeeds.find(sender->id);
        if (it == listener->outFeeds.end() || !it->second || !it->second->source) continue;
        HubOutFeed* feed = it->second.get();
        std::lock_guard<std::mutex> flock2(feed->lock);
        if (feed->channels == newCh) continue;
        int32_t prevCh = feed->channels;
        feed->source->setup(mSampleRate, mBlockSize, newCh);
        feed->source->set_buffersize((int32_t)HUB_SOURCE_BUFFERTIME_MS);
        feed->source->set_dynamic_resampling(hub_asrc_enabled());  // re-assert post-setup, see addPeer note
        setupSourceFormatFor(feed->source.get(), newCh);
        feed->channels = newCh;
        ++rebuilt;
        std::cout << "[HUB-FEED] " << tag << " feed listener='" << listener->userName
                  << "' sender='" << sender->userName << "' "
                  << prevCh << "ch -> " << newCh << "ch\n";
    }
    if (rebuilt > 0) {
        std::cout << "[HUB-FMT] peer='" << sender->userName << "' " << rebuilt
                  << " listener feed(s) now at " << newCh << "ch\n";
    }
}

// Polls every peer's sink for AOO events. Called from sendThread on its
// existing 1ms cadence. Each handle_events() call dispatches synchronously
// into hub_sink_event_handler, so by the time this returns all pending
// format-change events have been applied.
void SonobusHubServer::pollPeerSinkEvents() {
    // Snapshot peers under mPeerMutex briefly; handle_events runs without
    // holding mPeerMutex so format reconfiguration can take the per-peer
    // sinkLock without nested-lock surprises.
    std::vector<std::shared_ptr<HubPeer>> snap;
    snap.reserve(HUB_MAX_PEERS);
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        for (auto& p : mPeers) {
            if (p && p->sink) snap.push_back(p);
        }
    }
    for (auto& peer : snap) {
        if (!peer->sink) continue;
        if (peer->sink->events_available() > 0) {
            PeerSinkEventCtx ctx{this, peer.get()};
            peer->sink->handle_events(hub_sink_event_handler, &ctx);
        }
        // Sample jitter buffer fill at 1ms cadence
        // and store peak-since-last-GUI-read in an atomic per peer. The GUI
        // reads + resets this on each snapshot. Catches transient peaks the
        // 5Hz GUI sampling would otherwise miss.
        if (peer->persistentEndpoint) {
            constexpr int32_t kSbClientOurId = 1;
            float ratio = 0.0f;
            int32_t sz = (int32_t)sizeof(ratio);
            if (peer->sink->get_sourceoption(peer->persistentEndpoint, kSbClientOurId,
                                             aoo_opt_buffer_fill_ratio, &ratio, sz) > 0) {
                float pct = ratio * 100.0f;
                float cur = peer->jitterBufferPeakFillPct.load(std::memory_order_relaxed);
                while (pct > cur && !peer->jitterBufferPeakFillPct.compare_exchange_weak(
                                            cur, pct, std::memory_order_relaxed)) {}
            }
            if (peer->isLan) {   // The LAN sink sets its own depth: keep the live figure for the latency display
                int32_t db = 0; int32_t dsz = (int32_t) sizeof(db);
                if (peer->sink->get_sourceoption(peer->persistentEndpoint, kSbClientOurId, aoo_opt_depth_blocks, &db, dsz) > 0 && db > 0)
                    peer->lanDepthBlocks.store(db, std::memory_order_relaxed);
            }
            // Peak resampler backlog (ms), the last unmeasured queue in the sink pipeline.
            float rsamp = 0.0f; int32_t rsz = (int32_t)sizeof(rsamp);
            if (peer->sink->get_sourceoption(peer->persistentEndpoint, kSbClientOurId,
                                             aoo_opt_resampler_backlog, &rsamp, rsz) > 0) {
                float rms2 = rsamp * 1000.0f / (float)std::max(1, mSampleRate);
                float cur2 = peer->resamplerPeakMs.load(std::memory_order_relaxed);
                while (rms2 > cur2 && !peer->resamplerPeakMs.compare_exchange_weak(
                                            cur2, rms2, std::memory_order_relaxed)) {}
            }
        }
    }
}

// Per-feed source events. Each outbound feed is an aoo::isource the hub uses
// to push one sender's audio to one listener. The listener's local sink pings
// our source on every cycle; AOO surfaces that round-trip as AOO_PING_EVENT
// on the source (with tt3 populated — see deps/aoo/lib/aoo/aoo.h:236-242).
// We use it for the listener's smoothedRttMs displayed in the GUI.
//
// Latency note: off the audio thread entirely. Called from sendThread (1ms
// cadence). Writes to peer->smoothedRttMs (relaxed atomic, read only by JUCE
// timer on the message thread). No new lock on audio path.
int32_t SonobusHubServer::hub_source_event_handler(void* user, const aoo_event** events, int32_t n) {
    auto* ctx = static_cast<FeedSourceEventCtx*>(user);
    if (!ctx || !ctx->hub) return 0;

    for (int32_t i = 0; i < n; ++i) {
        if (!events[i]) continue;
        if (events[i]->type != AOO_PING_EVENT) continue;
        auto* e = (const aoo_ping_event*)events[i];

        double rttMs = aoo_osctime_duration(e->tt1, e->tt3) * 1000.0;
        if (!(rttMs >= 0.0 && rttMs < 5000.0)) continue;  // sanity-clamp out NaN/garbage

        // Listener passed directly; NO locks here (see the deadlock note in the header).
        HubPeer* listener = ctx->listener;
        if (!listener) continue;

        // Median of the last 5 samples, not an EMA: this path is the main writer of smoothedRttMs, and one
        // reply delayed by a player stall must not inflate the displayed RTT for several seconds.
        listener->smoothedRttMs.store(HubPeer::medianPush(listener->rttRing, listener->rttRingIdx, (float) rttMs), std::memory_order_relaxed);
    }
    return 1;
}

void SonobusHubServer::pollPeerSourceEvents() {
    // Snapshot listeners under mPeerMutex; release lock before
    // feed->source->handle_events (which dispatches synchronously into
    // hub_source_event_handler — that re-acquires mPeerMutex only briefly
    // to look up the listener peer for the RTT EMA store).
    std::vector<std::shared_ptr<HubPeer>> snap;
    snap.reserve(HUB_MAX_PEERS);
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        for (auto& p : mPeers) {
            if (p) snap.push_back(p);
        }
    }
    for (auto& listener : snap) {
        if (!listener) continue;
        std::lock_guard<std::mutex> mlock(listener->outFeedsLock);
        for (auto& kv : listener->outFeeds) {
            auto& feed = kv.second;
            if (!feed || !feed->source) continue;
            if (feed->source->events_available() <= 0) continue;
            FeedSourceEventCtx ctx{this, listener.get()};
            feed->source->handle_events(hub_source_event_handler, &ctx);
        }
    }
}

// Audio processing: runs at a fixed interval matching the block size.
// For each block:
//   1) Process all sinks (receive audio from each peer)
//   2) For each peer, compute mix-minus-self (sum of all OTHER peers' audio)
//   3) Feed each peer's source with their personalized mix
void SonobusHubServer::audioProcessThread() {
    hub_flush_denormals();
    const double blockDurationMs = 1000.0 * mBlockSize / mSampleRate;
    const uint64_t blockNs = (uint64_t)(blockDurationMs * 1e6);

    hub_tb_t tb;
    hub_timebase(&tb);
    auto nsToMachTicks = [&tb](uint64_t ns) -> uint32_t {
        return (uint32_t)((ns * (uint64_t)tb.denom) / (uint64_t)tb.numer);
    };
#if defined(__APPLE__)
    // Real-time scheduling via Mach THREAD_TIME_CONSTRAINT_POLICY.
    // Same primitive CoreAudio uses for its render thread; far stronger guarantee
    // than QOS_CLASS_USER_INTERACTIVE, which is just a scheduler hint.
    {
        thread_time_constraint_policy_data_t policy;
        policy.period      = nsToMachTicks(blockNs);
        policy.computation = nsToMachTicks(blockNs / 2);   // expected work per block
        policy.constraint  = nsToMachTicks(blockNs);       // hard deadline = full period
        policy.preemptible = 0;
        kern_return_t kr = thread_policy_set(
            pthread_mach_thread_np(pthread_self()),
            THREAD_TIME_CONSTRAINT_POLICY,
            (thread_policy_t)&policy,
            THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        if (kr != KERN_SUCCESS) {
            std::cerr << "[HUB] WARNING: thread_policy_set TIME_CONSTRAINT failed (kr="
                      << kr << "), falling back to QOS_USER_INTERACTIVE\n";
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        } else {
            std::cout << "[HUB] audio thread set to TIME_CONSTRAINT realtime (period="
                      << blockNs << "ns)\n";
        }
    }
#elif defined(__linux__) || defined(_WIN32)
    hub_set_fifo(1, "audio thread");
#endif
    // Hub clock lock (SB_HUB_CLOCK_LOCK, SB_HUB_CLOCK_REF=<sender name>).
    // The mix loop runs on mach time while every client consumes on its audio crystal, so a rate offset
    // accumulates in client buffers and the depth governor splices it out as audible blips. Discipline the
    // block period to the reference sender's device clock: every 2-s stats tick, compare the sender's data
    // sequence number (aoo_opt_newest_seq, a lock-free atomic read through the hub's own sink) with blocks
    // produced over the baseline (SB_HUB_CLOCK_BASE_S), integrate the ppm error (gain per step
    // SB_HUB_CLOCK_GAIN_PCT), clamp +/-SB_HUB_CLOCK_MAX_PPM. Inbound packet counts are no use as the
    // reference: they track the hub's own production.
    // The deadline is kept in fractional ticks (double accumulator, rounded only at the wait), since
    // truncating the block period to whole mach ticks is itself a 62.5 ppm error (32/48000 s at 24 MHz is
    // 16000 ticks, 15999 after truncating blockNs), and so the clock lock can trim the period continuously.
    // Test aid, off unless set: SB_TEST_HUB_CLOCK_PPM runs this hub's block clock that many ppm fast, to give
    // every player a known clock difference to correct. Use with SB_HUB_CLOCK_LOCK=0.
    static const double testClockPpm = hub_tap_double("SB_TEST_HUB_CLOCK_PPM", 0.0);
    const double blockTicksF0 = ((double)mBlockSize / (double)std::max(1, mSampleRate)) * 1e9
                                * (double)tb.denom / (double)tb.numer * (1.0 - testClockPpm * 1e-6);
    if (testClockPpm != 0.0) std::cout << "[HUB-CLOCK] TEST: block clock runs " << testClockPpm << " ppm fast\n";
    double blockTicksF = blockTicksF0;
    double deadlineF = 0.0;
    const uint64_t blockTicksNominal = (uint64_t) llround(blockTicksF0);
    uint64_t blockTicks = blockTicksNominal;
    std::cout << "[HUB-CLOCK] block period " << blockTicksF0 << " mach ticks (nominal int " << blockTicksNominal
              << ", old truncated " << nsToMachTicks(blockNs) << ")\n";
    // The clock lock (fast arrival regression + 180-s count trim) is on by code default, so it does not
    // depend on a per-host tap.
    static const int clockLockOn   = hub_tap_int("SB_HUB_CLOCK_LOCK", 1);
    static const int clockMaxPpm   = hub_tap_int("SB_HUB_CLOCK_MAX_PPM", 300);
    static const int clockGainPct  = hub_tap_int("SB_HUB_CLOCK_GAIN_PCT", 60);
    static const int clockBaseSteps = std::max(5, hub_tap_int("SB_HUB_CLOCK_BASE_S", 180) / 2);   // stats ticks (2 s) per baseline
    static const std::string clockRef = hub_tap_str("SB_HUB_CLOCK_REF", "");
    double   clockAdjPpm = 0.0;          // integrated correction applied to the block period (+ = slower)
    uint64_t clockBaseRx = 0, clockBaseProduced = 0; int clockBaseTicks = 0; uint64_t clockProduced = 0;
    // Fast lock: SB_HUB_CLOCK_FAST=1 (default) applies the recv thread's arrival-regression period
    // (20-s windows) — first window 100 %, then SB_HUB_CLOCK_FAST_GAIN_PCT (60). The 180-s count lock stays as a
    // slow trim (its err reads ~0 once the fast lock has landed).
    static const int clockFastOn      = hub_tap_int("SB_HUB_CLOCK_FAST", 1);
    static const int clockFastGainPct = hub_tap_int("SB_HUB_CLOCK_FAST_GAIN_PCT", 60);
    uint32_t clockFastGenSeen = 0; int clockFastApplied = 0; double clockFastPrevPer = 0.0;
    std::chrono::steady_clock::time_point clockBaseWall{};
    std::cout << "[HUB-CLOCK] lock " << (clockLockOn ? "ON" : "off") << " ref='" << clockRef << "' max_ppm=" << clockMaxPpm << " gain=" << clockGainPct << "%\n";
    // Catch-up resync tolerance as wall time, not blocks, so it means the same at every blocksize:
    // ordinary scheduler hiccups must not trigger the full deadline resync + synthetic-clock re-anchor
    // (a production gap). Converted to mach ticks once here, outside the RT loop.
    const uint64_t catchupSlipTicks =
        12000000ULL * (uint64_t)tb.denom / (uint64_t)tb.numer;

    // Per-peer decoded audio buffers live on each HubPeer (peer->decodedBlock), not on this thread's stack,
    // so per-listener threads (HubPeer::listenerThread) can read other peers' decoded blocks during
    // fan-out. peer->decodedBlock is allocated in addPeer().

    std::cout << "[HUB] Audio thread started (sr=" << mSampleRate
              << " bs=" << mBlockSize << " ch=" << mChannels
              << " period=" << blockDurationMs << "ms)\n";

    // Per-peer audio flow counters, logged every 2 seconds. Indexed by the
    // audio thread's current snapshot slot (mCurrentSnap[i]).
    std::vector<uint64_t> peerRxBlocks(HUB_MAX_PEERS, 0);
    // Chirp-transit detector. Timestamps the mach time when each peer's decoded audio goes loud after
    // >=700 ms of quiet (suits a 0.5 s chirp / 2 s period probe). Lets offline analysis split a measured
    // RTT into per-leg transit times through the hub. Audio-thread cost: reuses the existing per-block
    // peak scan + one compare + rare relaxed store.
    std::vector<uint64_t> peerLastLoudTicks(HUB_MAX_PEERS, 0);
    std::vector<uint64_t> peerChirpPrinted(HUB_MAX_PEERS, 0);
    std::vector<uint64_t> peerRxNonZeroBlocks(HUB_MAX_PEERS, 0);
    auto lastStatsTime = std::chrono::steady_clock::now();

    // Audio-thread-owned snapshot buffers, sized once. Stored as members (mCurrentSnap / mCurrentCoefs /
    // mCurrentListenerSolo) so per-listener threads can read them while we wait at the fork-join barrier.
    // Safe because we only mutate these between blocks (writes during Phase A, reads during Step 2
    // fan-out, never both simultaneously per peer).
    mCurrentSnap.assign(HUB_MAX_PEERS, nullptr);
    mCurrentCoefs.assign(HUB_MAX_PEERS * HUB_MAX_PEERS, HubMixOverride{});
    mCurrentListenerSolo.assign(HUB_MAX_PEERS, 0);
    mCurrentNumPeers = 0;
    for (int i = 0; i < HUB_MAX_PEERS; ++i) mCurrentIds[i] = kNoPeerId;
    // Last-seen generations. ~0 forces the first
    // block to build the snapshot + coefficient matrix.
    uint64_t audioPeerGen = ~0ULL;
    uint64_t audioMixGen  = ~0ULL;
    // Barrier pause-spin bound (mach ticks). 20µs
    // covers the fastest fan-outs without ever polling the scheduler; past
    // it we park on mBarrierCv and the last listener wakes us.
    const uint64_t barrierSpinTicks = 20000ULL * (uint64_t)tb.denom / (uint64_t)tb.numer;
    mBarrierPending.store(0, std::memory_order_relaxed);
    // --inline-listeners governor state. Budget
    // = 60% of this thread's P/2 computation claim (blockNs/2). Window stats
    // are plain locals (audio thread only); published to atomics once per
    // window for the stats thread's [HUB-INLINE] line. Scratch is pre-sized
    // here, outside the loop, so inline pumping never allocates.
    const uint64_t inlineBudgetNs = (blockNs / 2) * 60ULL / 100ULL;
    uint64_t inlineWinMaxTicks = 0;
    int      inlineWinPeersMax = 0;
    uint32_t inlineWinBlocks   = 0;
    int      inlineOverWindows = 0;
    mInlineMeasBudgetNs.store(inlineBudgetNs, std::memory_order_relaxed);
    if (mInlineActive.load(std::memory_order_relaxed)) listenerScratchWarm(mBlockSize);

    // Pace using kernel-level absolute-deadline waits.
    // macOS: mach_wait_until — same primitive CoreAudio uses; sub-100µs jitter.
    // Linux: clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME) — same approach.
    uint64_t nextDeadlineMach = hubNowTicks() + blockTicks;   // Same code on macOS and Linux (hub ticks)
    deadlineF = (double) nextDeadlineMach;

    // Synthetic monotonic feed clock. The outbound feeds are driven by our fixed-cadence pump, so their
    // timeline is one block period per block: t = base + blockIndex * blockPeriod. Raw aoo_osctime_get()
    // here would feed every wall-clock or scheduler hiccup into all feed sources' DLL timers, and a
    // hiccup over ~43 ms would make them emit empty "dropped" blocks that disrupt every listener's sink.
    //   - aoo osctime is NTP 32.32 fixed-point packed in a uint64 (see
    //     deps/aoo/lib/src/time.hpp): integer seconds in the high 32 bits,
    //     1/2^32-sec fraction in the low 32. Adding two such uint64s IS
    //     fixed-point addition (fraction carry propagates into seconds), so
    //     base + n*period needs no helper from the aoo lib.
    //   - blockPeriod in 2^-32 s units = (blockSize << 32) / sampleRate.
    //     Rounding error ≤1 unit/block ≈ 6e-5 ppm.
    //   - Base is wall time captured once here at audio-pump start, so the
    //     synthetic timeline stays anchored near real NTP time; it is
    //     re-anchored on the catch-up resync below (the hub's only
    //     "audio restart" analog: it has no CoreAudio device, the pump IS
    //     the audio callback, and this function restarts with the thread).
    // Real aoo_osctime_get() stays in place for sink->process() (inbound timing genuinely reflects
    // arrival wall time) and all protocol paths.
    uint64_t feedBaseOscTime = aoo_osctime_get();
    uint64_t feedBlockIndex = 0;
    const uint64_t feedBlockPeriodOsc =
        ((uint64_t)mBlockSize << 32) / (uint64_t)std::max(1, mSampleRate);

    // Per-block timing via mach_absolute_time.
    // CAS-loop max updaters keep multiple atomic stores per block lock-free.
    auto updateMax = [](std::atomic<uint64_t>& m, uint64_t v) {
        uint64_t cur = m.load(std::memory_order_relaxed);
        while (v > cur && !m.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
    };
    auto ticksToNs = [&tb](uint64_t ticks) -> uint64_t {
        return ticks * (uint64_t)tb.numer / (uint64_t)tb.denom;
    };

    uint64_t prevBlockStartTicks = 0;   // Block-timing instrument
    while (mRunning.load()) {
        uint64_t t = aoo_osctime_get();
        uint64_t blockStartTicks = hubNowTicks();
        if (prevBlockStartTicks) {   // Worst gap + late starts, relaxed atomics only
            const uint64_t gapNs = ticksToNs(blockStartTicks - prevBlockStartTicks);
            updateMax(mAudioGapNsMax, gapNs);
            if (gapNs > blockNs + blockNs / 2) mAudioLateBlocks.fetch_add(1, std::memory_order_relaxed);
        }
        prevBlockStartTicks = blockStartTicks;

        // ----- Phase A: snapshot peers + per-listener mix coefficients.
        // Hold mPeerMutex JUST long enough to copy shared_ptrs and flatten the
        // listener×sender override map. Per-listener threads run lock-free
        // against these snapshots; recv thread can dispatch incoming UDP in
        // parallel. mCurrent* members are read by per-listener threads during
        // fan-out — safe because audio thread blocks at the fork-join barrier
        // before overwriting them on the next block.
        uint64_t phaseATicks = hubNowTicks();
        // The snapshot copy and the N² flatten are expensive per block (N shared_ptr copies, N² string-keyed
        // hash lookups, rwlock contention with the recv thread's per-packet shared_lock), so they are gated
        // on two generation counters: mPeerListGen (membership / addr, via rebuildPeerSnapshotLocked) and
        // mMixGen (any mixOverrides write). Steady state = two acquire loads + two compares; the lock and the
        // rebuild only run when something actually changed.
        //
        // Equivalence with a per-block rebuild: the only inputs are (a) mPeers membership/order, published via
        // rebuildPeerSnapshotLocked -> mPeerListGen, and (b) each listener's mixOverrides, whose sole writer
        // bumps mMixGen under the same exclusive lock. Both gens are re-read under the shared lock, so a
        // writer cannot slip a change in between our gen read and our copy. Safe to rewrite here: we are past
        // the previous block's barrier, so no listener thread is reading.
        {
            const uint64_t pg = mPeerListGen.load(std::memory_order_acquire);
            const uint64_t mg = mMixGen.load(std::memory_order_acquire);
            if (pg != audioPeerGen || mg != audioMixGen) {
                std::shared_lock<std::shared_mutex> lock(mPeerMutex);
                audioPeerGen = mPeerListGen.load(std::memory_order_relaxed);  // under lock: exact
                audioMixGen  = mMixGen.load(std::memory_order_relaxed);
                const auto& snapPeers = mPeerSnapshot->peers;
                mCurrentNumPeers = std::min((int)snapPeers.size(), HUB_MAX_PEERS);
                for (int i = 0; i < mCurrentNumPeers; ++i) {
                    mCurrentSnap[i] = snapPeers[i];  // shared_ptr copy keeps peer alive past removePeer
                    mCurrentIds[i] = mCurrentSnap[i] ? mCurrentSnap[i]->id : kNoPeerId;
                }
                // Reset any trailing slots from a prior larger block so stale
                // shared_ptrs don't linger and pin destroyed peers in memory.
                for (int i = mCurrentNumPeers; i < HUB_MAX_PEERS; ++i) {
                    mCurrentSnap[i].reset();
                    mCurrentIds[i] = kNoPeerId;
                }
                // Flatten mixOverrides → mCurrentCoefs. Defaults (1.0 gain, no
                // mute/solo) preserve mix-minus-self when there's no override.
                for (int i = 0; i < mCurrentNumPeers; ++i) {
                    bool anySolo = false;
                    const auto& listener = mCurrentSnap[i];
                    for (int j = 0; j < mCurrentNumPeers; ++j) {
                        HubMixOverride& slot = mCurrentCoefs[i * HUB_MAX_PEERS + j];
                        slot = HubMixOverride{};
                        if (j == i || !listener || !mCurrentSnap[j]) continue;
                        auto it = listener->mixOverrides.find(mCurrentSnap[j]->userName);
                        if (it != listener->mixOverrides.end()) {
                            slot = it->second;
                            if (slot.soloed) anySolo = true;
                        }
                    }
                    mCurrentListenerSolo[i] = anySolo ? 1u : 0u;
                }
                // Acknowledge the gen now in
                // use. Ordered AFTER the mCurrentSnap rewrite above, so the
                // refs just dropped were never the last ones (the retired
                // snapshot still pins them until this ack is past its gen).
                // One release store on this rare (membership/mix change) path.
                mAudioSnapAck.store(audioPeerGen, std::memory_order_release);
            }
        }
        // ----- mPeerMutex not held. Below is lock-free against the snapshot.
        // Publish the SYNTHETIC feed timestamp for
        // this block (see comment at feedBaseOscTime above). Written before
        // the listener-thread fan-out is triggered — same publication rule as
        // the other mCurrent* members. Cost: one mul + add + store.
        mFeedOscTime = feedBaseOscTime + feedBlockIndex * feedBlockPeriodOsc;
        ++feedBlockIndex;
        const int numPeers = mCurrentNumPeers;
        uint64_t phaseAEndTicks = hubNowTicks();

        // Step 1: Receive audio from all peers. Takes a shared lock on each
        // peer's sinkLock so a concurrent sink->setup() (from the format-event
        // handler in sendThread) is serialized after this block's process.
        // Writes decoded samples to peer->decodedBlock so the per-listener
        // threads can read them during Step 2 fan-out.
        uint64_t sinkLoopStartTicks = hubNowTicks();
        uint64_t perPeerSinkMaxTicks = 0;
        for (int i = 0; i < numPeers; ++i) {
            auto& peer = mCurrentSnap[i];
            if (!peer || !peer->active || !peer->sink) continue;

            // Never block here: the stats thread holds sinkLock across set_buffersize, and waiting would cost
            // every listener a drain on each hold resize. If this peer's sink is busy, skip its block this tick
            // (listeners re-read the last block of this peer only) and count it; everyone else's block goes out
            // on time.
            std::unique_lock<std::mutex> rlock(peer->sinkLock, std::try_to_lock);
            if (!rlock.owns_lock()) { mAudioSinkSkips.fetch_add(1, std::memory_order_relaxed); continue; }
            const int peerCh = std::max(1,
                                        std::min((int)peer->recvChannels,
                                                 HUB_MAX_CHANNELS_PER_PEER));

            // Defensive: ensure decodedBlock + decodedPtrs are sized. addPeer
            // pre-allocates these; we only re-allocate if HUB_MAX_CHANNELS_PER_PEER
            // changes (won't happen at runtime). No allocation in steady state.
            if ((int)peer->decodedBlock.size() < mBlockSize * HUB_MAX_CHANNELS_PER_PEER) {
                peer->decodedBlock.assign(mBlockSize * HUB_MAX_CHANNELS_PER_PEER, 0.0f);
            }
            if ((int)peer->decodedPtrs.size() < HUB_MAX_CHANNELS_PER_PEER) {
                peer->decodedPtrs.resize(HUB_MAX_CHANNELS_PER_PEER);
                for (int ch = 0; ch < HUB_MAX_CHANNELS_PER_PEER; ++ch) {
                    peer->decodedPtrs[ch] = peer->decodedBlock.data() + ch * mBlockSize;
                }
            }

            // Decode into the NON-published
            // slot, publish after the block is complete. Readers (per-listener
            // feed threads) only ever see finished blocks.
            uint32_t seqNow = peer->decodedSeq.load(std::memory_order_relaxed);
            int wslot = (int)((seqNow + 1) & 1);
            auto& wblock = peer->decodedBlockSlots[wslot];
            auto& wptrs  = peer->decodedPtrSlots[wslot];
            if ((int)wblock.size() < mBlockSize * HUB_MAX_CHANNELS_PER_PEER) {
                wblock.assign((size_t)mBlockSize * HUB_MAX_CHANNELS_PER_PEER, 0.0f);
                wptrs.resize(HUB_MAX_CHANNELS_PER_PEER);
                for (int ch = 0; ch < HUB_MAX_CHANNELS_PER_PEER; ++ch)
                    wptrs[ch] = wblock.data() + (size_t)ch * mBlockSize;
            }
            std::fill(wblock.begin(),
                      wblock.begin() + (size_t)mBlockSize * (size_t)peerCh,
                      0.0f);

            uint64_t sinkCallStart = hubNowTicks();
            peer->sink->process(wptrs.data(), mBlockSize, t);
            uint64_t sinkCallDur = hubNowTicks() - sinkCallStart;
            if (sinkCallDur > perPeerSinkMaxTicks) perPeerSinkMaxTicks = sinkCallDur;
            // Publish channel count for this block — per-listener readers use
            // this to know how many channels of valid audio are in decodedBlock.
            peer->decodedChannels = peerCh;
            peer->decodedSeq.store(seqNow + 1, std::memory_order_release);  // publish completed block

            // Capture this peer's decoded
            // audio. Active only during an explicit --dump-peer window.
            if (mDumpFile && mDumpFramesLeft.load(std::memory_order_relaxed) > 0
                && peer->userName == mDumpPeerName) {
                float tmp[2 * 1024];
                int n = std::min(mBlockSize, 1024);
                for (int f2 = 0; f2 < n; ++f2) {
                    tmp[2*f2]   = wptrs[0][f2];
                    tmp[2*f2+1] = (peerCh > 1 ? wptrs[1][f2] : wptrs[0][f2]);
                }
                fwrite(tmp, sizeof(float), (size_t)n * 2, mDumpFile);
                mDumpFramesLeft.fetch_sub(n, std::memory_order_relaxed);
            }

            // Track audio flow: count blocks and check for non-silent audio
            // across ALL the peer's actual channels (drummer's 8 mics, etc.).
            peerRxBlocks[i]++;
            float peak = 0.0f;
            for (int ch = 0; ch < peerCh; ++ch) {
                for (int s = 0; s < mBlockSize; ++s) {
                    float v = std::fabs(wptrs[ch][s]);
                    if (v > peak) peak = v;
                }
            }
            if (peak > 0.0001f) {
                peerRxNonZeroBlocks[i]++;
            }
            // Chirp onset (see decl above). 700ms quiet gap.
            if (peak > 0.05f) {
                const uint64_t quietGapTicks =
                    700000000ULL * (uint64_t)tb.denom / (uint64_t)tb.numer;
                if (peerLastLoudTicks[i] == 0
                    || blockStartTicks - peerLastLoudTicks[i] > quietGapTicks) {
                    peer->chirpOnsetTicks.store(blockStartTicks, std::memory_order_relaxed);
                }
                peerLastLoudTicks[i] = blockStartTicks;
            }
        }

        uint64_t sinkLoopEndTicks = hubNowTicks();

        // Step 2 (per-listener fan-out): trigger each active listener's dedicated thread to pump its outFeeds
        // in parallel, then wait at the fork-join barrier until all have signaled done. Wall-clock cost of
        // this step is O(max-per-listener), not O(sum-of-all-listeners), which breaks the N²-feed
        // serialization.
        uint64_t feedPumpStartTicks = hubNowTicks();

        uint64_t perFeedSourceMaxTicks = 0;
        // --inline-listeners: do every listener's Step-2 work right here, sequentially, instead of signalling
        // N listener RT threads and waiting at the barrier. Lock discipline is identical to
        // listenerProcessThread: outFeedsLock held across pump (+ cut-through emit); feed->lock per feed
        // inside. Saved per block: N cv notifies, N RT wakes, the barrier spin/park, N fetch_subs.
        // RT: no allocation (scratch pre-sized by listenerScratchWarm), no I/O except the sendto's cut-through
        // would otherwise issue from a listener thread, 2 mach_absolute_time reads + 1 relaxed store per
        // listener, a handful of relaxed atomics per window.
        if (mInlineActive.load(std::memory_order_acquire)) {
            const bool cutThroughNow = mCutThrough.load(std::memory_order_relaxed);
            const bool inlineSendNow = !cutThroughNow && !mSendPacing.load(std::memory_order_relaxed);
            uint64_t worstListenerTicks = 0;
            int pumped = 0;
            for (int i = 0; i < numPeers; ++i) {
                auto& listener = mCurrentSnap[i];
                if (!listener || !listener->active) continue;
                const uint64_t l0 = hubNowTicks();
                uint64_t feedMax = 0;
                {
                    std::lock_guard<std::mutex> mlock(listener->outFeedsLock);
                    feedMax = listenerPumpFeeds(listener.get(), i, inlineSendNow);
                    if (cutThroughNow) listenerCutThroughEmit(listener.get());
                }
                const uint64_t ld = hubNowTicks() - l0;
                if (ld > worstListenerTicks) worstListenerTicks = ld;
                if (feedMax > perFeedSourceMaxTicks) perFeedSourceMaxTicks = feedMax;
                listener->listenerSourceMaxTicks.store(feedMax, std::memory_order_relaxed);
                ++pumped;
            }
            // Governor: report-only measurement; the DECISION (start threads,
            // flip the mode) is taken off-RT by the stats thread.
            if (pumped > 0) {
                if (worstListenerTicks > inlineWinMaxTicks) inlineWinMaxTicks = worstListenerTicks;
                if (pumped > inlineWinPeersMax) inlineWinPeersMax = pumped;
                if (++inlineWinBlocks >= kInlineWindowBlocks) {
                    const uint64_t perListenerNs = ticksToNs(inlineWinMaxTicks);
                    const uint64_t projectedNs   = perListenerNs * (uint64_t)inlineWinPeersMax;
                    mInlineMeasPerListenerMaxNs.store(perListenerNs, std::memory_order_relaxed);
                    mInlineMeasProjectedNs.store(projectedNs, std::memory_order_relaxed);
                    mInlineMeasPeersMax.store(inlineWinPeersMax, std::memory_order_relaxed);
                    mInlineMeasWindows.fetch_add(1, std::memory_order_relaxed);
                    if (projectedNs > inlineBudgetNs) {
                        // two consecutive over-budget windows → refuse the mode
                        if (++inlineOverWindows >= 2)
                            mInlineFallbackReq.store(true, std::memory_order_release);
                    } else {
                        inlineOverWindows = 0;
                    }
                    inlineWinMaxTicks = 0; inlineWinPeersMax = 0; inlineWinBlocks = 0;
                }
            }
        } else {
            // Snapshot which listener threads we're signaling (so we don't try
            // to wait on a listener whose thread was torn down between signal
            // and barrier).
            int triggered[HUB_MAX_PEERS];
            int triggeredCount = 0;
            for (int i = 0; i < numPeers; ++i) {
                auto& listener = mCurrentSnap[i];
                // listenerAlive, not the listenerThread unique_ptr, whose reset() from the removal path would race
                // this read. Cheap relaxed pre-filter here; the authoritative check is under listenerMutex below.
                if (!listener || !listener->active
                    || !listener->listenerAlive.load(std::memory_order_relaxed)) continue;
                // Reset per-block stat counter on the listener side.
                listener->listenerSourceMaxTicks.store(0, std::memory_order_relaxed);
                bool signaled = false;
                {
                    std::lock_guard<std::mutex> lk(listener->listenerMutex);
                    // The listener clears listenerAlive under THIS mutex on its
                    // way out and acknowledges any go it consumed, so: either we
                    // see alive==true and count it (it WILL ack — its exit path
                    // checks goGen != lastSeen under the mutex), or we see false
                    // and never count it. No third state → the barrier count is
                    // exact and cannot hang.
                    if (listener->listenerAlive.load(std::memory_order_relaxed)) {
                        // Count BEFORE the go. Ordered w.r.t. the listener's
                        // fetch_sub by this mutex's unlock→lock handoff, so
                        // relaxed is sufficient here.
                        mBarrierPending.fetch_add(1, std::memory_order_relaxed);
                        ++listener->listenerGoGen;
                        signaled = true;
                    }
                }
                if (signaled) {
                    listener->listenerCv.notify_one();
                    triggered[triggeredCount++] = i;
                }
            }

            // Barrier: one shared countdown (mBarrierPending). Bounded pause-spin (pure `yield` instruction, no
            // syscall) for ≤ barrierSpinTicks (~20µs), which catches the fastest fan-outs, then park on mBarrierCv;
            // the listener whose fetch_sub hits zero notifies. Cost per block: at most one cv wait + one wake. No
            // std::this_thread::yield() polling: on this preemptible=0 time-constraint thread each call is a
            // swtch_pri syscall that burns the pump's own RT budget.
            // Memory ordering: each listener's fetch_sub(acq_rel) is sequenced after all its fan-out work
            // (feed->source->process/send, listenerSourceMaxTicks store); our acquire load that observes 0 is the
            // tail of that release sequence (RMWs chain it across listeners), so everything every listener did
            // happens-before our next-block writes to mCurrent* and our listenerSourceMaxTicks reads below. The
            // cv path adds a mutex handoff on top: strictly stronger, never weaker.
            if (triggeredCount > 0) {
                const uint64_t spinUntil = hubNowTicks() + barrierSpinTicks;
                while (mBarrierPending.load(std::memory_order_acquire) != 0) {
                    if (hubNowTicks() >= spinUntil) {
                        std::unique_lock<std::mutex> lk(mBarrierMutex);
                        mBarrierCv.wait(lk, [this]() {
                            return mBarrierPending.load(std::memory_order_acquire) == 0;
                        });
                        break;
                    }
                    hub_cpu_pause();
                }
            }
            for (int idx = 0; idx < triggeredCount; ++idx) {
                auto& listener = mCurrentSnap[triggered[idx]];
                if (!listener) continue;
                uint64_t lmax = listener->listenerSourceMaxTicks.load(std::memory_order_relaxed);
                if (lmax > perFeedSourceMaxTicks) perFeedSourceMaxTicks = lmax;
            }

        }
        uint64_t feedPumpEndTicks = hubNowTicks();

        // Every feed has queued this block's
        // packets (barrier passed) — hand emission to the pacer. One mutex'd
        // increment + notify per block; the wait/stagger happens entirely on
        // the pacer thread, never here.
        if (mSendPacing.load(std::memory_order_relaxed)) {
            { std::lock_guard<std::mutex> lk(mPacerMutex); ++mPacerGen; }
            mPacerCv.notify_one();
        }

        // Per-block stats update. All atomics, no mutex, no I/O; the stats writer thread reads and flushes on
        // its own cadence. Keep this section deliberately cheap.
        {
            uint64_t blockTimeNs    = ticksToNs(feedPumpEndTicks - blockStartTicks);
            uint64_t snapNs         = ticksToNs(phaseAEndTicks   - phaseATicks);
            uint64_t sinkLoopNs     = ticksToNs(sinkLoopEndTicks - sinkLoopStartTicks);
            uint64_t feedPumpNs     = ticksToNs(feedPumpEndTicks - feedPumpStartTicks);
            uint64_t perPeerSinkNs  = ticksToNs(perPeerSinkMaxTicks);
            uint64_t perFeedSrcNs   = ticksToNs(perFeedSourceMaxTicks);

            mStats.totalBlocks.fetch_add(1, std::memory_order_relaxed);
            if (blockTimeNs > blockNs) {  // blockNs = deadline budget from top of function
                mStats.deadlineMisses.fetch_add(1, std::memory_order_relaxed);
            }
            updateMax(mStats.blockNsMax,         blockTimeNs);
            updateMax(mAudioWorkNsMax,           blockTimeNs);   // Windowed copy for [HUB-TIMING]
            updateMax(mStats.snapNsMax,          snapNs);
            updateMax(mStats.sinkLoopNsMax,      sinkLoopNs);
            updateMax(mStats.feedPumpNsMax,      feedPumpNs);
            updateMax(mStats.perPeerSinkNsMax,   perPeerSinkNs);
            updateMax(mStats.perFeedSourceNsMax, perFeedSrcNs);

            // Bucket width derived from the block period: period/256 (min 4µs) keeps the 256 buckets spanning
            // about one block period at any blocksize; cap stays 255. Two integer divides on an already
            // instrumented stats line, no RT impact. The percentile reconstruction in statsWriterThread uses the
            // same formula (kept in lockstep).
            const uint64_t bucketUs = std::max<uint64_t>(4ULL, blockNs / 1000ULL / 256ULL);
            uint64_t blockUs = blockTimeNs / 1000ULL;
            uint32_t bucket  = (uint32_t)std::min<uint64_t>(blockUs / bucketUs, 255ULL);
            mStats.hist[bucket].fetch_add(1, std::memory_order_relaxed);
        }

        // Periodically log per-peer audio flow stats. Outside any lock.
        auto nowStats = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(nowStats - lastStatsTime).count() >= 2) {
            // Fast lock: mark the reference peer for the recv thread and apply any newly published window
            if (clockLockOn && clockFastOn) {
                for (int i = 0; i < numPeers; ++i) {
                    auto& pr = mCurrentSnap[i];
                    if (!pr) continue;
                    const bool isRef = pr->active && pr->userName == clockRef;
                    if (pr->isClockRef.load(std::memory_order_relaxed) != isRef) pr->isClockRef.store(isRef, std::memory_order_relaxed);
                    if (!isRef) continue;
                    const uint32_t gen = pr->arrGen.load(std::memory_order_acquire);
                    if (gen != clockFastGenSeen){
                        clockFastGenSeen = gen;
                        const double per = pr->arrPeriodTicks.load(std::memory_order_relaxed);
                        if (per > 0.0 && std::fabs(per / blockTicksF0 - 1.0) < 500e-6){   // sane: within ±500 ppm of nominal
                            // Robustness: (1) the first application waits for two consecutive windows within 15 ppm of each
                            // other, to skip the join transient; (2) once locked (>=3 steps) a single window may move the period
                            // by at most ±10 ppm, so one clump-skewed window cannot jump it.
                            const double errPpmFast = (per / blockTicksF - 1.0) * 1e6;   // + = sender's period longer than ours → lengthen ours
                            bool apply = true; double gain = (clockFastApplied >= 5 ? clockFastGainPct / 200.0 : clockFastGainPct / 100.0);   // Half gain once locked, to limit window-to-window wobble
                            if (clockFastApplied == 0){
                                if (clockFastPrevPer > 0.0 && std::fabs(per / clockFastPrevPer - 1.0) < 15e-6) gain = 1.0; else apply = false;
                                clockFastPrevPer = per;
                            }
                            double step = apply ? (per - blockTicksF) * gain : 0.0;
                            if (clockFastApplied >= 3){ const double lim = blockTicksF0 * 10e-6; step = std::max(-lim, std::min(lim, step)); }
                            if (!apply) continue;
                            blockTicksF += step;
                            blockTicks = (uint64_t) llround(blockTicksF);
                            clockAdjPpm = (1.0 - blockTicksF / blockTicksF0) * 1e6;      // legacy accounting: blockTicksF = F0 * (1 - adj*1e-6)
                            clockFastApplied++;
                            rtLogPush(RtLogTag::ClockFast, clockFastApplied, clockRef.c_str(), 0, errPpmFast, (blockTicksF / blockTicksF0 - 1.0) * 1e6, per, 0.0);
                        }
                    }
                }
            }
            // Clock-lock step (see blockTicks above). 10 stats ticks = 20-s baseline.
            if (clockLockOn) {
                uint64_t rx = 0; bool found = false;
                for (int i = 0; i < numPeers; ++i) {
                    auto& pr = mCurrentSnap[i];
                    if (pr && pr->active && pr->userName == clockRef && pr->persistentEndpoint && pr->sink) {
                        int32_t seq = 0; int32_t sz = (int32_t)sizeof(seq);
                        if (pr->sink->get_sourceoption(pr->persistentEndpoint, 1 /* kSbClientOurId */, aoo_opt_newest_seq, &seq, sz) > 0 && seq > 0) {
                            rx = (uint64_t)seq; found = true;
                        }
                        break;
                    }
                }
                if (!found || rx == 0 || rx < clockBaseRx) { clockBaseTicks = 0; }   // absent, or sequence reset (sender restart)
                else if (clockBaseTicks == 0) { clockBaseRx = rx; clockBaseProduced = clockProduced; clockBaseTicks = 1; clockBaseWall = nowStats; }
                else if (++clockBaseTicks >= clockBaseSteps) {
                    const double drx = (double)(rx - clockBaseRx), dpr = (double)(clockProduced - clockBaseProduced);
                    const auto wallNow = nowStats;
                    if (dpr > 1000 && drx > 0.98 * dpr && drx < 1.02 * dpr) {   // sender present, no gap/dup storm
                        const double errPpm = (drx / dpr - 1.0) * 1e6;          // + = sender faster than our clock -> shorten the period
                        clockAdjPpm += errPpm * (clockGainPct / 100.0);
                        clockAdjPpm = std::max(-(double)clockMaxPpm, std::min((double)clockMaxPpm, clockAdjPpm));
                        blockTicksF = blockTicksF0 * (1.0 - clockAdjPpm * 1e-6);   // Continuous, not whole ticks
                        blockTicks = (uint64_t) llround(blockTicksF);
                        const double wallS = std::chrono::duration<double>(nowStats - clockBaseWall).count();
                        rtLogPush(RtLogTag::Clock, 0, clockRef.c_str(), 0, errPpm, clockAdjPpm, drx, dpr * 1e6 + wallS * 1e3);   // f3 = dpr*1e6 + wall_ms
                    }
                    clockBaseRx = rx; clockBaseProduced = clockProduced; clockBaseTicks = 1; clockBaseWall = wallNow;
                }
            }
            for (int i = 0; i < numPeers; ++i) {
                auto& peer = mCurrentSnap[i];
                if (!peer || !peer->active) continue;
                // Publish chirp onsets (absolute mach ms; offline analysis diffs peers' onsets, so only deltas matter).
                // No stdout on the audio thread: a blocking write() on the RT deadline path can stall a block. Push
                // POD records into the lock-free SPSC ring; statsWriterThread drains and printf-formats them with the
                // same line formats. Push cost: bounded name copy + a few stores.
                {
                    uint64_t ct = peer->chirpOnsetTicks.load(std::memory_order_relaxed);
                    if (ct != 0 && ct != peerChirpPrinted[i]) {
                        peerChirpPrinted[i] = ct;
                        double tms = (double)(ct * (uint64_t)tb.numer / (uint64_t)tb.denom) / 1e6;
                        rtLogPush(RtLogTag::Chirp, i, peer->userName.c_str(), ct, tms);
                    }
                }
                {
                    float rp = peer->resamplerPeakMs.exchange(0.0f, std::memory_order_relaxed);
                    if (rp > 0.0f) {
                        rtLogPush(RtLogTag::Resamp, i, peer->userName.c_str(),
                                  blockStartTicks, (double)rp);
                    }
                }
                rtLogPush(RtLogTag::Audio, i, peer->userName.c_str(), blockStartTicks,
                          (double)peerRxBlocks[i], (double)peerRxNonZeroBlocks[i]);
                // Publish the 2-second window to the GUI snapshot atomics.
                // Latency note: one relaxed store per peer per 2 seconds —
                // essentially free, and only fires inside the already-existing
                // logging branch (not the per-block hot path).
                peer->lastBlocks.store(peerRxBlocks[i], std::memory_order_relaxed);
                peer->lastBlocksNonZero.store(peerRxNonZeroBlocks[i], std::memory_order_relaxed);
                peerRxBlocks[i] = 0;
                peerRxNonZeroBlocks[i] = 0;
            }
            lastStatsTime = nowStats;
        }

        // Pace against absolute deadline using kernel primitives.
        hubWaitUntilTicks(nextDeadlineMach);
        deadlineF += blockTicksF;                       // Fractional period
        nextDeadlineMach = (uint64_t) llround(deadlineF);
        ++clockProduced;
        // If we're badly behind (scheduler slipped), don't try to "catch up" by
        // running back-to-back — re-sync to now to avoid burning CPU in a spin.
        uint64_t nowMach = hubNowTicks();
        // Time-based (12 ms) so it holds at every blocksize; see catchupSlipTicks above.
        if (nowMach > nextDeadlineMach + catchupSlipTicks) {
            nextDeadlineMach = nowMach + blockTicks;
            deadlineF = (double) nextDeadlineMach;      // Re-anchor the fractional deadline too
            // The pump's only restart-like event —
            // we abandoned >4 blocks and re-synced the deadline, i.e. a real
            // production gap, not a small hiccup (small hiccups run catch-up
            // blocks back-to-back and the synthetic clock stays exactly
            // right). Re-anchor base/index here so the synthetic timeline
            // doesn't (a) pretend continuity across a genuine gap or
            // (b) drift unboundedly behind wall time across many stalls.
            // aoo_osctime_get() here is off the per-block hot path (this
            // branch fires only after a >4-block scheduler slip).
            feedBaseOscTime = aoo_osctime_get();
            feedBlockIndex = 0;
        }
    }

    std::cout << "[HUB] Audio thread stopped.\n";
}

// Per-peer outbound feed-pump thread. One instance per HubPeer (started in addPeer, joined in
// ~HubPeer). N parallel per-listener threads, which the central audio thread fork-joins on each block,
// keep the N²-feed wall-clock out of the per-block budget.
//
// Per-block protocol:
//   audio thread: mBarrierPending += 1, listenerGoGen++ (under listenerMutex), notify
//   this thread:  wait for new goGen, do work, listenerDoneGen = goGen,
//                 listenerBarrierDone()  (mBarrierPending -= 1; last one notifies)
//   audio thread: pause-spin then cv-wait until mBarrierPending == 0 (barrier)
// Exit protocol: clear listenerAlive under listenerMutex, and if a go was consumed but not yet
// acknowledged, acknowledge it on the way out. The audio thread may only count a listener it saw
// alive under that mutex, so the barrier count always drains.
//
// Reads from server members mCurrent* (set by audio thread before notify; safe because audio thread
// blocks at barrier before next iteration writes). Reads other peers' decodedBlock, also safe because
// the audio thread's Step 1 finished before fan-out, so no concurrent writer.
void SonobusHubServer::listenerProcessThread(std::shared_ptr<HubPeer> selfPeer) {
    if (!selfPeer) return;
    hub_flush_denormals();
    const int32_t peerId = selfPeer->id;
    // The RT audio thread waits on these listener threads every block, so their scheduling is the audio
    // deadline: at default QoS, any preemption of a listener thread stalls the audio thread past its
    // deadline, and the glitched block is an audible pop on all feeds. Mach TIME_CONSTRAINT is the proper
    // primitive, scoped to exactly the threads inside the audio deadline path. A broad QoS boost is not:
    // many threads at USER_INTERACTIVE starve a co-resident client's audio callbacks.

    hub_set_thread_name(("hub-listen-" + std::to_string(peerId)).c_str());

#if defined(__APPLE__)
    // THREAD_TIME_CONSTRAINT like the central audio thread: these are real-time audio-path threads.
    // Period matches one block; constraint stays a full period (hard deadline).
    // Computation claim: max(400µs, blockNs/4), clamped ≤ period. Actual work per listener per block is
    // 10-50µs, but per-wake costs (context switch, cv wake, cache refill) are absolute, so a purely
    // proportional claim shrinks at small blocks and the kernel demotes these threads at load peaks.
    // preemptible=1 because a non-preemptible 50% claim per listener runs into the RT admission ceiling
    // with several peers, while a preemptible claim is reclaimed when unused.
    // (The central audio thread's own policy at the top of audioProcessThread is deliberately different.)
    hub_tb_t tb;
    hub_timebase(&tb);
    const uint64_t blockNs = (uint64_t)(1000.0 * mBlockSize / mSampleRate * 1e6);
    auto nsToMachTicks = [&tb](uint64_t ns) -> uint32_t {
        return (uint32_t)((ns * (uint64_t)tb.denom) / (uint64_t)tb.numer);
    };
    {
        thread_time_constraint_policy_data_t policy;
        policy.period      = nsToMachTicks(blockNs);
        policy.computation = nsToMachTicks(blockNs < 1000000ULL
            ? blockNs * 35ULL / 100ULL                                 // Sub-ms blocks (32) claim 35% (≈233µs @667µs; real work 10-50µs)
            : std::min<uint64_t>(std::max<uint64_t>(400000ULL, blockNs / 4), blockNs));  // Floor 400µs; clamped ≤ period for tiny blocks
        policy.constraint  = nsToMachTicks(blockNs);
        policy.preemptible = 1;
        thread_policy_set(pthread_mach_thread_np(pthread_self()),
                          THREAD_TIME_CONSTRAINT_POLICY,
                          (thread_policy_t)&policy,
                          THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    }
#elif defined(__linux__) || defined(_WIN32)
    hub_set_fifo(3, "listener thread");
#endif

    // selfPeer arrives by value from addPeer, so there is no mPeerMutex self-lookup. The strong ref is
    // dropped when this function returns; see stopAndJoinListenerThread for the ownership-cycle rationale.
    HubPeer* self = selfPeer.get();

    uint64_t lastSeenGoGen = 0;
    bool unackedGo = false;
    for (;;) {
        // Wait for the audio thread to bump goGen for this block.
        {
            std::unique_lock<std::mutex> lk(self->listenerMutex);
            self->listenerCv.wait(lk, [&]() {
                return self->listenerGoGen != lastSeenGoGen
                    || self->listenerThreadShouldStop.load(std::memory_order_acquire);
            });
            if (self->listenerThreadShouldStop.load(std::memory_order_acquire)) {
                // Exit protocol: under the same mutex the audio thread uses to count us, declare ourselves gone and
                // note whether a counted go is still outstanding (at most one: the audio thread never issues a
                // second before the barrier).
                self->listenerAlive.store(false, std::memory_order_relaxed);
                unackedGo = (self->listenerGoGen != lastSeenGoGen);
                lastSeenGoGen = self->listenerGoGen;   // for the diagnostic doneGen store below
                break;
            }
            lastSeenGoGen = self->listenerGoGen;
        }

        // Find self's index in mCurrentSnap to pick our coefficient row +
        // solo flag. Audio thread guarantees mCurrentSnap is stable while
        // we're between go and done.
        int selfIdx = -1;
        for (int i = 0; i < mCurrentNumPeers; ++i) {
            if (mCurrentSnap[i].get() == self) { selfIdx = i; break; }
        }
        if (selfIdx < 0) {
            // We weren't included in this block's snapshot (e.g., just
            // added). Skip — still signal done so audio thread doesn't
            // wait on us indefinitely.
            self->listenerDoneGen.store(lastSeenGoGen, std::memory_order_release);
            listenerBarrierDone();
            continue;
        }

        // The per-listener work lives in listenerPumpFeeds() / listenerCutThroughEmit() so the audio thread
        // can run it inline (--inline-listeners). Read the send mode once per block; hold outFeedsLock across
        // pump -> barrier-done -> (cut-through) emit; feed->lock per feed inside. listenerBarrierDone() sits
        // between pump and emit so the audio thread's barrier wait never includes our sendto.
        //   paced       -> queue only; the pacer drains in this listener's slot
        //   cut-through -> queue, then drain-all + bundle-flush ourselves
        //   inline      -> legacy: one send() per feed right after process()
        const bool cutThrough = mCutThrough.load(std::memory_order_relaxed);
        const bool inlineSend = !cutThrough && !mSendPacing.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> mlock(self->outFeedsLock);
        const uint64_t feedMax = listenerPumpFeeds(self, selfIdx, inlineSend);

        // Publish per-block max for audio-thread stats aggregation, then signal done. The acq_rel fetch_sub
        // inside listenerBarrierDone() pairs with the audio thread's acquire read of mBarrierPending==0
        // (listenerDoneGen is a release-published diagnostic only).
        self->listenerSourceMaxTicks.store(feedMax, std::memory_order_relaxed);
        self->listenerDoneGen.store(lastSeenGoGen, std::memory_order_release);
        listenerBarrierDone();

        if (cutThrough) listenerCutThroughEmit(self);
    }
    // Exit protocol: drain a go that was counted but never processed.
    if (unackedGo) {
        self->listenerDoneGen.store(lastSeenGoGen, std::memory_order_release);
        listenerBarrierDone();
    }
}

// Per-listener Step-2 work, shared.
// Called either from a listener RT thread (threaded mode) or from the audio thread
// (--inline-listeners). Caller holds self->outFeedsLock. Reads mCurrent* (stable: the audio thread
// does not rewrite them until every listener of this block is done, trivially so when the audio
// thread itself is the caller) and other peers' published decoded slots (Step 1 finished before
// Step 2). Returns the max ticks spent in one feed's process(+send).
uint64_t SonobusHubServer::listenerPumpFeeds(HubPeer* self, int selfIdx, bool inlineSend) {
    const bool listenerHasSolo = (mCurrentListenerSolo[selfIdx] != 0);
    const HubMixOverride* row = &mCurrentCoefs[selfIdx * HUB_MAX_PEERS];
    // Feed sources get the synthetic monotonic block timestamp (base + n*period), not wall clock, so
    // wall-clock hiccups do not jitter the feed DLLs or trigger empty "dropped" blocks. See
    // feedBaseOscTime in audioProcessThread.
    const uint64_t t = mFeedOscTime;
    const int blockSize = mBlockSize;
    uint64_t feedMax = 0;

    for (auto& kv : self->outFeeds) {
        int32_t senderId = kv.first;
        auto& feed = kv.second;
        if (!feed || !feed->source) continue;

        // Find sender's index in the snapshot: flat int array filled at snapshot rebuild, no shared_ptr deref
        // per slot. Empty slots are kNoPeerId, which no real peer id equals.
        int j = -1;
        for (int k = 0; k < mCurrentNumPeers; ++k) {
            if (mCurrentIds[k] == senderId) { j = k; break; }
        }

        if (j < 0 || !mCurrentSnap[j] || !mCurrentSnap[j]->active) {
            // Sender absent — feed silence to keep the stream alive.
            std::lock_guard<std::mutex> flock(feed->lock);
            feed->rampCoef = 0.0f;   // a sender that comes back fades in
            int fch = feed->channels;
            if ((int)tlsListenerZeroBuf.size() < blockSize * fch) tlsListenerZeroBuf.assign(blockSize * fch, 0.0f);
            if ((int)tlsListenerZeroPtrs.size() < fch) tlsListenerZeroPtrs.resize(fch);
            for (int ch = 0; ch < fch; ++ch) tlsListenerZeroPtrs[ch] = tlsListenerZeroBuf.data() + ch * blockSize;
            uint64_t fpStart = hubNowTicks();
            feed->source->process((const aoo_sample**)tlsListenerZeroPtrs.data(), blockSize, t);
            if (inlineSend)
                feed->source->send();  // legacy inline send: minimize wire-side inter-packet jitter; under --send-pace the pacer drains post-barrier, under --cut-through the caller drains after the barrier
            uint64_t fpDur = hubNowTicks() - fpStart;
            if (fpDur > feedMax) feedMax = fpDur;
            continue;
        }

        const HubMixOverride& ov = row[j];
        const bool soloGated = (listenerHasSolo && !ov.soloed);
        const float coef = ov.gain;
        // Gain ramp: the gain in force moves toward its target at a fixed slope, through the real audio, so a
        // mute, solo or gain change is a short fade instead of a step. A new feed starts at 0 and fades in.
        // Costs one compare per feed while nothing changes.
        const float rampStep = mGainRampStep;
        const float rampTarget = (ov.muted || soloGated) ? 0.0f : coef;
        const bool ramping = (rampStep > 0.0f) && (feed->rampCoef != rampTarget);

        if (!ramping && (ov.muted || soloGated || coef == 0.0f)) {
            // Muted / solo-gated / zero-gain: pump zeros.
            std::lock_guard<std::mutex> flock(feed->lock);
            int fch = feed->channels;
            if ((int)tlsListenerMuteBuf.size() < blockSize * fch) tlsListenerMuteBuf.assign(blockSize * fch, 0.0f);
            if ((int)tlsListenerMutePtrs.size() < fch) tlsListenerMutePtrs.resize(fch);
            for (int ch = 0; ch < fch; ++ch) tlsListenerMutePtrs[ch] = tlsListenerMuteBuf.data() + ch * blockSize;
            uint64_t fpStart = hubNowTicks();
            feed->source->process((const aoo_sample**)tlsListenerMutePtrs.data(), blockSize, t);
            if (inlineSend)
                feed->source->send();
            uint64_t fpDur = hubNowTicks() - fpStart;
            if (fpDur > feedMax) feedMax = fpDur;
            continue;
        }

        std::lock_guard<std::mutex> flock(feed->lock);
        HubPeer* sender = mCurrentSnap[j].get();
        int fch = std::min(feed->channels,
                           std::min(sender->decodedChannels, HUB_MAX_CHANNELS_PER_PEER));
        if (fch <= 0) continue;

        // Read the PUBLISHED slot only.
        uint32_t rseq = sender->decodedSeq.load(std::memory_order_acquire);
        // Dup/skip detection.
        if (feed->lastSeqRead != 0) {
            if (rseq == feed->lastSeqRead)
                sender->feedDupReads.fetch_add(1, std::memory_order_relaxed);
            else if (rseq > feed->lastSeqRead + 1)
                sender->feedSkipReads.fetch_add(1, std::memory_order_relaxed);
        }
        feed->lastSeqRead = rseq;
        int rslot = (int)(rseq & 1);
        auto& rptrs = sender->decodedPtrSlots[rslot];
        if ((int)rptrs.size() < fch) continue;   // not yet initialized

        // A feed can have more channels than its sender sends, for the blocks until it is rebuilt. Its source reads
        // every one of them, so the missing ones are silence.
        const int feedCh = std::min((int)feed->channels, HUB_MAX_CHANNELS_PER_PEER);
        if (!ramping && coef == 1.0f && feedCh == fch) {
            uint64_t fpStart = hubNowTicks();
            feed->source->process((const aoo_sample**)rptrs.data(),
                                  blockSize, t);
            if (inlineSend)
                feed->source->send();
            uint64_t fpDur = hubNowTicks() - fpStart;
            if (fpDur > feedMax) feedMax = fpDur;
        } else {
            if ((int)tlsListenerGainBuf.size() < blockSize * HUB_MAX_CHANNELS_PER_PEER)
                tlsListenerGainBuf.resize(blockSize * HUB_MAX_CHANNELS_PER_PEER);
            if ((int)tlsListenerGainPtrs.size() < HUB_MAX_CHANNELS_PER_PEER)
                tlsListenerGainPtrs.resize(HUB_MAX_CHANNELS_PER_PEER);
            float rampEnd = rampTarget;
            for (int ch = 0; ch < fch; ++ch) {
                tlsListenerGainPtrs[ch] = tlsListenerGainBuf.data() + ch * blockSize;
                const float* src = rptrs[ch];   // Published slot (double buffer)
                float* dst = tlsListenerGainPtrs[ch];
                if (ramping) {
                    float g = feed->rampCoef;   // every channel takes the same slope
                    for (int s = 0; s < blockSize; ++s) {
                        const float d = rampTarget - g;
                        g = (d > rampStep) ? g + rampStep : (d < -rampStep) ? g - rampStep : rampTarget;
                        dst[s] = src[s] * g;
                    }
                    rampEnd = g;
                } else {
                    for (int s = 0; s < blockSize; ++s) dst[s] = src[s] * coef;
                }
            }
            if (feedCh > fch) {
                if ((int)tlsListenerZeroBuf.size() < blockSize) tlsListenerZeroBuf.assign(blockSize, 0.0f);
                for (int ch = fch; ch < feedCh; ++ch) tlsListenerGainPtrs[ch] = tlsListenerZeroBuf.data();
            }
            if (ramping) feed->rampCoef = rampEnd;
            uint64_t fpStart = hubNowTicks();
            feed->source->process((const aoo_sample**)tlsListenerGainPtrs.data(), blockSize, t);
            if (inlineSend)
                feed->source->send();
            uint64_t fpDur = hubNowTicks() - fpStart;
            if (fpDur > feedMax) feedMax = fpDur;
        }
    }
    return feedMax;
}

// Emit
// this listener's block NOW on the calling thread instead of waiting for a
// pacer slot. In threaded mode the caller invokes this AFTER
// listenerBarrierDone() so the audio thread's barrier wait does not include
// the sendto; in --inline-listeners mode the caller IS the audio thread and
// the sendto cost is inside its measured per-listener time (governor).
// CALLER HOLDS self->outFeedsLock (every outFeeds insert/erase site takes
// that lock, so feed lifetime is pinned for the drain); feed->lock per feed
// is the same pair the pacer takes. The builder is ours alone: the pacer
// thread does not exist in cut-through mode (start()).
// Cost model (6 peers → 5 feeds, blocksize 32, bundle ON): 5×send() packs
// ~200-byte messages by memcpy (≈1-3 µs each) + ONE sendto for the ~1 KB
// bundle (≈20-30 µs) → ≈35-45 µs added to a 10-50 µs block. Without
// bundling it is 5 (LAN) / 10 (WAN, redundancy 2) sendto ≈ 100-200 µs.
// RT audit: no allocation, no new lock objects, no I/O beyond the sendto
// that pacing would have issued from another thread.
void SonobusHubServer::listenerCutThroughEmit(HubPeer* self) {
    HubBundleBuilder* bb = mBundleEnabled.load(std::memory_order_relaxed) ? &self->outBundle : nullptr;
    tlsPacerBundle = bb;
    for (auto& kv : self->outFeeds) {
        auto& feed = kv.second;
        if (!feed || !feed->source) continue;
        std::lock_guard<std::mutex> fl(feed->lock);
        int drainGuard = 0;
        while (feed->source->send() > 0 && ++drainGuard < 256) {}
    }
    tlsPacerBundle = nullptr;
    if (bb) {
        hub_bundle_flush(bb);   // at most one sendto for what is pending
        mPaceStatDatagrams.fetch_add(bb->statDatagrams, std::memory_order_relaxed);
        mPaceStatMsgs.fetch_add(bb->statMsgs, std::memory_order_relaxed);
        mPaceStatBundles.fetch_add(bb->statBundles, std::memory_order_relaxed);
        mPaceStatMsgsInBundles.fetch_add(bb->statMsgsInBundles, std::memory_order_relaxed);
        bb->statDatagrams = bb->statMsgs = bb->statBundles = bb->statMsgsInBundles = 0;
    }
    // one increment per LISTENER-block (N per audio block) — printed
    // as listener_blocks= in the cut-through [HUB-PACE] line
    mPaceStatBlocks.fetch_add(1, std::memory_order_relaxed);
}

// The inline governor refused the mode. Runs
// on the stats thread (never RT): under EXCLUSIVE mPeerMutex start a
// listener thread for every current peer that has none (same recipe as
// addPeer: stop=false, alive=true, thread holds its own strong ref), THEN
// clear mInlineActive (release). The audio thread's acquire load sees the
// flag flip only after every thread it will count exists; addPeer decides
// under the same exclusive lock, so no peer can be missed either side of
// the flip. Send mode is left as configured (paced / cut-through /
// legacy) — the threaded path supports all three.
void SonobusHubServer::inlineListenersFallback() {
    int started = 0;
    {
        std::unique_lock<std::shared_mutex> lock(mPeerMutex);
        for (auto& p : mPeers) {
            if (!p || p->listenerThread) continue;
            p->listenerThreadShouldStop.store(false, std::memory_order_release);
            p->listenerAlive.store(true, std::memory_order_release);
            std::shared_ptr<HubPeer> sp = p;
            p->listenerThread = std::make_unique<std::thread>(
                [this, sp = std::move(sp)]() mutable { listenerProcessThread(std::move(sp)); });
            ++started;
        }
        mInlineActive.store(false, std::memory_order_release);
    }
    std::cout << "[HUB] --inline-listeners REFUSED: projected " << mInlineMeasPeersMax.load(std::memory_order_relaxed)
              << " listeners x " << (mInlineMeasPerListenerMaxNs.load(std::memory_order_relaxed) / 1000)
              << " us = " << (mInlineMeasProjectedNs.load(std::memory_order_relaxed) / 1000)
              << " us > budget " << (mInlineMeasBudgetNs.load(std::memory_order_relaxed) / 1000)
              << " us (60% of P/2) in 2 consecutive windows -> falling back to per-listener threads ("
              << started << " started; send mode unchanged).\n";
}

// RT log ring consumer.
// Runs on statsWriterThread (~every 200 ms, the tick loop's sleep step). Pops records the audio thread
// pushed and does the printf formatting here, off the RT path. Log analyzers match these tags with
// tolerant [\d.]+ numeric patterns, so keep the line formats stable:
//   [HUB-CHIRP]  t_ms             -> %.2f
//   [HUB-RESAMP] peak_ms          -> %g
//   [HUB-AUDIO]  blocks/non_zero  -> %llu
// printf is immune to std::cout's sticky fixed/precision flags. stdout is line-buffered (HubMain
// setvbuf) and cout is stdio-synced, so ordering vs other log lines is preserved.
void SonobusHubServer::drainRtLog() {
    uint32_t tail = mRtLogTail.load(std::memory_order_relaxed);
    const uint32_t head = mRtLogHead.load(std::memory_order_acquire);
    const bool probes = hub_probe_log();   // records are always taken off the ring; the probe ones print only on request
    while (tail != head) {
        const RtLogRec& r = mRtLogRing[tail % kRtLogRingSize];
        switch ((RtLogTag)r.tag) {
        case RtLogTag::Chirp:
            if (probes) std::printf("[HUB-CHIRP] peer='%s' t_ms=%.2f\n", r.peerName, r.f0);
            break;
        case RtLogTag::Resamp:
            if (probes) std::printf("[HUB-RESAMP] peer='%s' peak_ms=%g\n", r.peerName, r.f0);
            break;
        case RtLogTag::Clock:   // Hub clock-lock step
            std::printf("[HUB-CLOCK] ref='%s' err_ppm=%.1f adj_ppm=%.1f rx_blocks=%.0f produced=%.0f wall_s=%.3f\n", r.peerName, r.f0, r.f1, r.f2, std::floor(r.f3 / 1e6), std::fmod(r.f3, 1e6) / 1e3);
            break;
        case RtLogTag::ClockFast:   // Fast arrival-regression lock step
            std::printf("[HUB-CLOCK-FAST] ref='%s' step=%d err_ppm=%.1f period_ppm=%.1f measured_ticks=%.3f\n", r.peerName, r.peerIndex, r.f0, r.f1, r.f2);
            break;
        case RtLogTag::Audio:
            if (probes) std::printf("[HUB-AUDIO] peer='%s' blocks=%llu non_zero=%llu\n",
                        r.peerName,
                        (unsigned long long)r.f0, (unsigned long long)r.f1);
            break;
        default:
            break;   // unknown tag: skip (forward-compat)
        }
        ++tail;
        // Publish per-record so the producer sees freed slots ASAP even if
        // formatting a long batch.
        mRtLogTail.store(tail, std::memory_order_release);
    }
    // Overflow visibility: if the producer dropped records since the last drain, say so.
    uint64_t drops = mRtLogDrops.exchange(0, std::memory_order_relaxed);
    if (drops > 0) {
        std::printf("[HUB-RTLOG] dropped=%llu (ring full)\n",
                    (unsigned long long)drops);
    }
}

// Off-audio-thread stats flusher. Reads the mStats atomics every 5 s, computes percentiles from the
// histogram, snapshots peer/feed counts, appends a CSV row. The CSV can be tailed during live sessions
// to correlate timing drift with audible quality.
// ─── [HUB-HOST]: did the hub's own side hold back incoming audio? ─────────────────────────────────
// Each stream's arrivals between two reports are laid out on the hub's clock; a gap is long when it is over twice
// that stream's own usual spacing (and at least 3 ms). The line is printed only when every stream from the network
// is inside a long gap at the same moment. All of it runs on the stats thread from the copy [HUB-JIT] already takes.
namespace {
using HostClock = std::chrono::steady_clock;
struct HostGap { double startMs = 0, endMs = 0; };   // relative to the report time (negative = before it)
struct HostStream {
    bool local = false;            // a player on the hub computer itself (never crosses the network card)
    double usualMs = 0, limitMs = 0;
    std::vector<HostGap> gaps;     // the long ones, oldest first
};
// False = this stream cannot be judged for this window (first report, too few arrivals, an outage over a second).
bool hub_host_stream(const HubPeer::JitterStats::Order& o, int prevPos, uint64_t prevPackets, HostClock::time_point prevLast,
                     HostClock::time_point ref, HostStream& out) {
    constexpr int kRing = HubPeer::JitterStats::kRing;
    if (prevPos < 0 || o.count < 32 || o.packets - prevPackets >= (uint64_t) kRing) return false;
    const int n = (o.pos - prevPos + kRing) % kRing;
    if (n < 32 || n > o.count) return false;
    std::vector<float> d((size_t) n);
    double sum = 0;
    for (int i = 0; i < n; ++i) { d[(size_t) i] = o.ring[(size_t) ((o.pos - n + i + kRing) % kRing)]; sum += d[(size_t) i]; }
    const double spanMs = std::chrono::duration<double, std::milli>(o.last - prevLast).count();
    // Arrivals closer than the coalescing step are not in the ring, so the entries add up to a little less than
    // the true span; the difference is spread evenly. More than a second missing is an outage, not judged here.
    if (sum <= 0 || spanMs <= 0 || spanMs - sum >= 1000.0) return false;
    const double scale = spanMs / sum;
    std::vector<float> sorted(d);
    std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
    out.usualMs = sorted[(size_t) (n / 2)];
    out.limitMs = std::max(3.0, 2.0 * out.usualMs);
    const double t0 = std::chrono::duration<double, std::milli>(prevLast - ref).count();
    double cum = 0;
    for (int i = 0; i < n; ++i) {
        cum += d[(size_t) i];
        if (d[(size_t) i] > out.limitMs) { const double end = t0 + cum * scale; out.gaps.push_back({ end - d[(size_t) i], end }); }
    }
    return true;
}
struct HostEvent { double startMs = 0, endMs = 0; bool localToo = false; };
// Moments when every network stream was inside a long gap for 2 ms or more together.
std::vector<HostEvent> hub_host_events(const std::vector<HostStream>& streams) {
    std::vector<HostEvent> ev;
    const HostStream* first = nullptr;
    int net = 0;
    for (auto& s : streams) if (!s.local) { ++net; if (!first || s.gaps.size() < first->gaps.size()) first = &s; }
    if (net < 2 || first->gaps.empty()) return ev;
    for (auto& g : first->gaps) {
        double lo = g.startMs, hi = g.endMs;
        bool all = true;
        for (auto& s : streams) {
            if (s.local || &s == first) continue;
            double bestLo = 0, bestHi = -1;
            for (auto& x : s.gaps) {
                const double l = std::max(lo, x.startMs), h = std::min(hi, x.endMs);
                if (h - l > bestHi - bestLo) { bestLo = l; bestHi = h; }
            }
            if (bestHi - bestLo < 2.0) { all = false; break; }
            lo = bestLo; hi = bestHi;
        }
        if (!all) continue;
        HostEvent e; e.startMs = lo; e.endMs = hi;
        for (auto& s : streams) if (s.local) for (auto& x : s.gaps) if (std::min(hi, x.endMs) - std::max(lo, x.startMs) >= 2.0) e.localToo = true;
        ev.push_back(e);
    }
    return ev;
}
}

static const char* const kHubStatsHeader =
    "ts,peers,feeds,blocks,misses,miss_pct,"
    "p50_us,p95_us,p99_us,max_us,"
    "snap_max_us,sinkloop_max_us,feedpump_max_us,"
    "worstpeer_sink_us,worstfeed_src_us\n";

void SonobusHubServer::statsWriterThread() {
    std::cout << "[HUB-STATS] writer thread started.\n";

    // Resolve the stats.csv path in the hub data folder.
    std::string outPath;
    {
        const auto dir = sb_hub_gui::hub_settings::dataDir();
        dir.createDirectory();
        outPath = dir.getChildFile("stats.csv").getFullPathName().toStdString();
    }

    // Write header if file is empty/new.
    bool needHeader = true;
    {
        struct stat st;
        if (::stat(outPath.c_str(), &st) == 0 && st.st_size > 0) needHeader = false;
    }
    {
        std::ofstream f(outPath, std::ios::app);
        if (!f.is_open()) {
            std::cerr << "[HUB-STATS] failed to open " << outPath << " — writer exiting.\n";
            return;
        }
        if (needHeader) f << kHubStatsHeader;
    }
    std::cout << "[HUB-STATS] writing to " << outPath << "\n";

    using clock = std::chrono::steady_clock;
    auto nextTick = clock::now() + std::chrono::seconds(5);
    // Stage directory totals kept by this thread (the retired sums are added when they are published).
    DirectoryStats dirSums;
    double dirUpBlocks = 0.0;
    // [HUB-PACE] 10-s window, printed here off the RT pacer thread. Only meaningful when pacing is on (the
    // pacer never wakes otherwise) or when --cut-through is on (listener-thread emitters feed the same
    // atomics; printed as a mode=cut-through line).
    auto nextPaceLog = clock::now() + std::chrono::seconds(10);
    int pacePeersPrinted = -1;   // players in the last [HUB-PACE] line printed
    // Connected-socket EPIPE self-heal
    // scan, once a second (a dead socket = a deaf listener until healed).
    auto nextHealScan = clock::now() + std::chrono::seconds(1);
    uint64_t stageStatusIn = 0, stageStatusOut = 0;   // totals at the last status file
    auto stageStatusAt = clock::now();
    bool stageStatusHave = false;

    // Tick stalls: this thread reads the tick's worst block-to-block gap of the window every 200 ms and logs a
    // rise past the limit once, with the time it was seen.
    struct TickStall { clock::time_point at; double ms; };
    std::deque<TickStall> tickStalls;   // the last few, for the [HUB-HOST] line
    uint64_t tickGapSeenNs = 0;
    const double tickPeriodMs = 1000.0 * mBlockSize / std::max(1, mSampleRate);
    auto noteTickGap = [&](uint64_t gapNs) {
        if (gapNs <= tickGapSeenNs) return;
        tickGapSeenNs = gapNs;
        const double stallMs = (double) gapNs / 1e6 - tickPeriodMs;
        if (stallMs < kTickStallLogMs) return;
        tickStalls.push_back({ clock::now(), stallMs });
        if (tickStalls.size() > 32) tickStalls.pop_front();
        char b[200];
        snprintf(b, sizeof(b), "[HUB-STALL] the hub tick stood still for %.1f ms (seen %s): this computer paused the hub\n", stallMs, hub_clock_stamp().c_str());
        std::cout << b;
    };

    // Apply hold changes outside mPeerMutex. In whole-block mode the sink takes the new depth in place
    // (a deeper hold is topped up, a shallower one is one splice); a set_buffersize resets its queue.
    auto applyHolds = [&](std::vector<std::tuple<std::shared_ptr<HubPeer>, double, int>>& list) {
        for (auto& a : list) {
            auto& pp = std::get<0>(a);
            double ms = std::get<1>(a);
            const int kind = std::get<2>(a);
            if (hub_hold_blocks()) {
                const double blockMs = 1000.0 * (double)mBlockSize / (double)std::max(1, mSampleRate);
                int32_t nb = hub_hold_to_blocks(ms, blockMs);
                ms = nb * blockMs;
                std::lock_guard<std::mutex> sl(pp->sinkLock);
                if (pp->sink) pp->sink->set_option(aoo_opt_iso_blocks, &nb, sizeof(int32_t));
            } else {
                std::lock_guard<std::mutex> sl(pp->sinkLock);
                if (pp->sink) pp->sink->set_buffersize((int32_t) std::lround(ms));
            }
            double prev = pp->abufCurrentMs;
            pp->abufCurrentMs = ms;
            if (kind != 6 && kind != 10) pp->abufCommitted = true;   // QUICK and EARLY keep measuring until the COMMIT
            pp->holdLastChangeMs = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            std::cout << "[HUB-HOLD] peer='" << pp->userName << "' "
                      << (kind == 0 ? "COMMIT" : kind == 1 ? "GROW" : kind == 2 ? "MODE" :  kind == 4 ? "GROW-EMERGENCY" : kind == 5 ? "DECAY" : kind == 7 ? "GROW-STALL" : kind == 8 ? "FOLLOW" : kind == 9 ? "DECAY-FAST" : kind == 10 ? "EARLY" : "QUICK") << " hold "
                      << std::fixed << std::setprecision(1) << prev << " -> " << ms << " ms\n";
        }
    };
    // The 60-s window the hold reads: with lateness sizing it comes from the player's sink (late events against
    // the stream's schedule) and replaces the arrival-gap window. clear = drop what was collected so far.
    auto holdLateWindow = [&](HubPeer* p, HubPeer::JitterStats::GapWindow* w, bool clear) {
        if (!hub_hold_lateness() || !p || !p->sink || !p->persistentEndpoint) return;
        aoo_late_window lw; lw.clear = clear ? 1 : 0;
        if (p->sink->get_sourceoption(p->persistentEndpoint, 1 /* kSbClientOurId */, aoo_opt_late_window, &lw, (int32_t) sizeof(lw)) <= 0) return;
        if (!w) return;
        w->total = lw.total; w->maxMs = lw.max_ms;
        for (int b = 0; b < HubPeer::JitterStats::kGapBuckets; ++b) w->above[b] = lw.above[b];
        for (int b = 0; b < HubPeer::JitterStats::kFineBuckets; ++b) w->aboveFine[b] = lw.above_fine[b];
    };
    // Early reaction, five times a second for WAN players that have not committed yet. Before the commit one
    // event is not evidence: a step up needs dry spells at more separate moments than a minute's allowance
    // (a burst of them inside one moment is one event), and the largest gap sets the hold only when a second
    // one reaches at least half of it. The join transient is dropped at 5 s, the quick jump comes 9 s later,
    // the commit at its fixed time. The 10-s pass owns the hold after that.
    auto holdEarlyTick = [&]() {
        std::vector<std::tuple<std::shared_ptr<HubPeer>, double, int>> early;
        const int64_t nowMs = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const double blockMs = 1000.0 * (double)mBlockSize / (double)std::max(1, mSampleRate);
        const double marginMs = hub_hold_margin_ms() + blockMs;
        const double floorMs = hub_hold_floor_ms(kHoldFloorMs);
        const bool holdBlocks = hub_hold_blocks();
        auto holdQuant = [&](double ms) { return holdBlocks ? hub_hold_to_blocks(ms, blockMs) * blockMs : ms; };
        const double allowPerMin = (mHoldMode.load(std::memory_order_relaxed) == 1) ? 0.0 : hub_hold_allow(kHoldJamPerMin);
        const uint32_t dryNeeded = (uint32_t) std::floor(allowPerMin) + 1;
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& p : mPeers) {
                if (!p || !p->active || p->isLan || p->abufCommitted || p->abufCurrentMs <= 0.0 || !p->sink || !p->persistentEndpoint) continue;
                const int64_t age = nowMs - p->joinedAtMs;
                if (!p->holdGapsCleared && age >= 5000) {   // Drop the join transient
                    p->jstats.clearGaps(); holdLateWindow(p.get(), nullptr, true); p->holdGapsCleared = true; p->holdClearedAtMs = nowMs;
                    continue;
                }
                auto gw = p->jstats.gapWindow();
                holdLateWindow(p.get(), &gw, false);
                const uint32_t uncoverable = gw.above[std::min(HubPeer::JitterStats::kGapBuckets - 1, (int) kHoldCeilMs)];
                auto level = [&](uint32_t allowed) {   // smallest whole ms that leaves at most `allowed` events above it
                    int H = 1;
                    for (H = 1; H < HubPeer::JitterStats::kGapBuckets - 1; ++H) if (gw.above[H] - std::min(gw.above[H], uncoverable) <= allowed) break;
                    return H;
                };
                auto holdFor = [&](int H) { return holdQuant(std::min(kHoldCeilMs, std::max(floorMs, (double) H + marginMs))); };
                auto cover = [&](uint32_t allowed) {   // the hold for what the window shows; a lone largest event is left out
                    const int h0 = level(allowed);
                    if (allowed > 0) return holdFor(h0);
                    const int h1 = level(1);
                    return holdFor(2 * h1 >= h0 ? h0 : h1);
                };
                // Dry spells of the sink, without the restarts a format message causes (a stream start has several).
                int32_t dryRaw = 0; int32_t sz = (int32_t) sizeof(dryRaw);
                const bool haveDry = p->sink->get_sourceoption(p->persistentEndpoint, 1 /* kSbClientOurId */, aoo_opt_rx_underruns, &dryRaw, sz) > 0;
                const uint32_t fmtSeen = p->fmtEvents.load(std::memory_order_relaxed);
                const uint32_t dryNow = (uint32_t) dryRaw > fmtSeen ? (uint32_t) dryRaw - fmtSeen : 0u;
                if (haveDry && dryNow > p->holdEarlyDry) { p->holdEarlyDry = dryNow; ++p->holdEarlyDryTicks; }
                const double windowSec = p->holdGapsCleared ? (double)(nowMs - p->holdClearedAtMs) / 1000.0 : 0.0;
                if (p->holdGapsCleared && !p->holdQuickDone && windowSec >= 9.0 && gw.total >= 100) {
                    // Quick jump: up to what the window shows. Down only when the window shows at most a third of
                    // what the early steps answered (they answered the join, not the line); the commit decides the rest.
                    const double quick = cover(0);
                    const bool up = quick >= p->abufCurrentMs + 0.5;
                    const bool down = quick <= p->abufCurrentMs - 0.5 && 3.0 * (quick - floorMs) <= (p->abufCurrentMs - floorMs);
                    if (up || down) { early.push_back({p, quick, 6}); p->holdEarlyDryTicks = 0; }
                    p->holdQuickDone = true;
                } else if (nowMs >= p->holdMeasureUntilMs && windowSec >= 55.0 && gw.total >= 1000) {
                    // COMMIT. The window counts as the full minute here, as it does in the 10-second pass.
                    early.push_back({p, holdFor(level((uint32_t) std::floor(allowPerMin))), 0});
                } else if (gw.total >= 100 && p->holdEarlyDryTicks >= dryNeeded) {
                    // Before the commit: repeated dry spells are the cause to grow, to what the window shows.
                    p->holdEarlyDryTicks = 0;
                    const uint32_t allowed = p->holdQuickDone ? (uint32_t) std::floor(allowPerMin * std::min(60.0, windowSec) / 60.0) : 0u;
                    const double need = cover(allowed);
                    if (need >= p->abufCurrentMs + blockMs - 0.01) early.push_back({p, need, 10});
                }
            }
        }
        applyHolds(early);
    };

    while (mRunning.load()) {
        // Sleep in 200ms chunks so shutdown isn't blocked by a full 5s sleep.
        auto now = clock::now();
        while (mRunning.load() && now < nextTick) {
            auto remain = nextTick - now;
            auto step = std::min<std::chrono::nanoseconds>(remain, std::chrono::milliseconds(200));
            std::this_thread::sleep_for(step);
            if (hub_hold_early()) holdEarlyTick();
            // Drain the audio thread's log ring on
            // every 200ms step, not just the 5s tick — keeps [HUB-CHIRP]/
            // [HUB-RESAMP]/[HUB-AUDIO] near-real-time for live tailing and
            // keeps the 256-slot ring far from full (worst case ~N peers × 3
            // records per 2s window).
            drainRtLog();
            noteTickGap(mAudioGapNsMax.load(std::memory_order_relaxed));
            latencyBroadcastTick();   // 10-s /sb/ping + /sb/hxlat cadence, viewer-independent
            // Free retired peer snapshots
            // (and so removed peers) that every RT reader has moved past —
            // THIS thread runs ~PeerSnapshot / ~HubPeer, never the pacer.
            drainRetiredSnapshots(false);
            // Act on the inline governor's
            // refusal here, off the RT path (thread creation + logging).
            if (mInlineFallbackReq.exchange(false, std::memory_order_acq_rel)
                && mInlineActive.load(std::memory_order_acquire))
                inlineListenersFallback();
            now = clock::now();
            if (mConnectedSockets && now >= nextHealScan) {
                nextHealScan = now + std::chrono::seconds(1);
                healEpipeSockets();
            }
            if (now >= nextPaceLog) {
                nextPaceLog = now + std::chrono::seconds(10);
                // Inline-listener governor report
                // (values published once per kInlineWindowBlocks by the audio
                // thread). Printed whenever the mode was requested, so a
                // fallback shows as active=0 with the last measured window.
                if (mInlineListenersReq.load(std::memory_order_relaxed)) {
                    std::cout << "[HUB-INLINE] active=" << (mInlineActive.load(std::memory_order_relaxed) ? 1 : 0)
                              << " windows=" << mInlineMeasWindows.load(std::memory_order_relaxed)
                              << " peers_max=" << mInlineMeasPeersMax.load(std::memory_order_relaxed)
                              << " per_listener_max_us=" << (mInlineMeasPerListenerMaxNs.load(std::memory_order_relaxed) / 1000)
                              << " projected_us=" << (mInlineMeasProjectedNs.load(std::memory_order_relaxed) / 1000)
                              << " budget_us=" << (mInlineMeasBudgetNs.load(std::memory_order_relaxed) / 1000)
                              << "\n";
                }
                {   // Audio-thread block timing, per 10-s window
                    const uint64_t gapNs  = mAudioGapNsMax.exchange(0, std::memory_order_relaxed);
                    noteTickGap(gapNs);   // a stall since the last look
                    tickGapSeenNs = 0;    // new window
                    const uint64_t late   = mAudioLateBlocks.exchange(0, std::memory_order_relaxed);
                    const uint64_t workNs = mAudioWorkNsMax.exchange(0, std::memory_order_relaxed);
                    const uint64_t skips  = mAudioSinkSkips.exchange(0, std::memory_order_relaxed);
                    char line[240];
                    snprintf(line, sizeof(line), "[HUB-TIMING] gap_max_us=%llu late_blocks=%llu work_max_us=%llu sink_skips=%llu (period_us=%.2f) at %s\n",
                             (unsigned long long) (gapNs / 1000), (unsigned long long) late, (unsigned long long) (workNs / 1000), (unsigned long long) skips,
                             1000000.0 * mBlockSize / std::max(1, mSampleRate), hub_clock_stamp().c_str());
                    std::cout << line;
#if defined(_WIN32)
                    {   // The tick's sleeps and final spin, same window
                        hub_win_tick_pub_t& tp = hub_win_tick_pub;
                        const uint64_t sleeps = tp.sleeps.exchange(0, std::memory_order_relaxed), blocks = tp.blocks.exchange(0, std::memory_order_relaxed);
                        const uint64_t spinT = tp.spinTicks.exchange(0, std::memory_order_relaxed);
                        const int mode = tp.mode.load(std::memory_order_relaxed);
                        if (const int sw = tp.switched.load(std::memory_order_relaxed); sw == 1 || sw == -1) {
                            tp.switched.store(sw == 1 ? 2 : -2, std::memory_order_relaxed);
                            snprintf(line, sizeof(line), "[HUB-TICK] this computer's timer wakes late (%u of %u blocks started late in one second): %s\n",
                                     (unsigned) tp.switchLate.load(std::memory_order_relaxed), (unsigned) tp.switchBlocks.load(std::memory_order_relaxed),
                                     sw == 1 ? "the block tick now follows the system timer tick" : "no finer system timer available, the fixed spin stays");
                            std::cout << line;
                        }
                        if (blocks > 0) {
                            snprintf(line, sizeof(line), "[HUB-TICK] mode=%s %s=%u timer_us=%u wake_late_us p99=%u max=%u slept=%llu of %llu blocks start_late_max_us=%u spin_pct=%.1f resync=%u off_tick=%u\n",
                                     mode == 0 ? "fixed" : "timer-tick", mode == 0 ? "spin_us" : "guard_us",
                                     (unsigned) tp.guardUs.load(std::memory_order_relaxed), (unsigned) tp.periodUs.load(std::memory_order_relaxed),
                                     (unsigned) tp.errP99Us.exchange(0, std::memory_order_relaxed), (unsigned) tp.errMaxUs.exchange(0, std::memory_order_relaxed),
                                     (unsigned long long) sleeps, (unsigned long long) blocks, (unsigned) tp.startLateMaxUs.exchange(0, std::memory_order_relaxed),
                                     100.0 * (double) spinT / (10.0 * (double) hub_qpc_freq()),
                                     (unsigned) tp.anchors.exchange(0, std::memory_order_relaxed), (unsigned) tp.misses.exchange(0, std::memory_order_relaxed));
                            std::cout << line;
                        }
                    }
#endif
                }
                if (mSendPacing.load(std::memory_order_relaxed)) {
                    const uint64_t blocks    = mPaceStatBlocks.exchange(0, std::memory_order_relaxed);
                    const uint64_t overNs    = mPaceStatOvershootNsMax.exchange(0, std::memory_order_relaxed);
                    const uint64_t collapsed = mPaceStatSlotsCollapsed.exchange(0, std::memory_order_relaxed);
                    // Bundle packing window counters
                    const uint64_t dgrams    = mPaceStatDatagrams.exchange(0, std::memory_order_relaxed);
                    const uint64_t msgs      = mPaceStatMsgs.exchange(0, std::memory_order_relaxed);
                    const uint64_t bundles   = mPaceStatBundles.exchange(0, std::memory_order_relaxed);
                    const uint64_t msgsInB   = mPaceStatMsgsInBundles.exchange(0, std::memory_order_relaxed);
                    char avgBuf[32];
                    snprintf(avgBuf, sizeof(avgBuf), "%.2f", bundles > 0 ? (double)msgsInB / (double)bundles : 0.0);
                    // An empty stage prints the line once (peers=0, for scripts that read the last one), then stays quiet.
                    const int pacePeers = mPaceLastPeers.load(std::memory_order_relaxed);
                    const uint64_t paceErrs = gHubSendErrors.exchange(0, std::memory_order_relaxed);
                    const bool paceQuiet = pacePeers == 0 && pacePeersPrinted == 0 && paceErrs == 0;
                    pacePeersPrinted = pacePeers;
                    if (!paceQuiet) std::cout << "[HUB-PACE] blocks=" << blocks
                              << " dither=" << (mPaceDither.load(std::memory_order_relaxed) ? 1 : 0)
                              << " peers=" << pacePeers
                              << " slot_us=" << (mPaceLastSlotNs.load(std::memory_order_relaxed) / 1000)
                              << " worst_wake_overshoot_us=" << (overNs / 1000)
                              << " slots_collapsed=" << collapsed
                              << " bundle=" << (mBundleEnabled.load(std::memory_order_relaxed) ? 1 : 0)
                              << " datagrams=" << dgrams
                              << " msgs_packed=" << msgs
                              << " bundles=" << bundles
                              << " avg_msgs_per_bundle=" << avgBuf
                              << " sock=" << (mConnectedSockets ? "connected" : "shared")   
                              << " send_err=" << paceErrs
                              << "\n";
                } else if (mCutThrough.load(std::memory_order_relaxed)) {
                    // Cut-through window — same atomics, fed
                    // by the listener threads (no slots, so no slot_us /
                    // overshoot / collapsed fields; blocks counts per
                    // listener-block, i.e. peers × audio blocks).
                    const uint64_t lblocks   = mPaceStatBlocks.exchange(0, std::memory_order_relaxed);
                    const uint64_t dgrams    = mPaceStatDatagrams.exchange(0, std::memory_order_relaxed);
                    const uint64_t msgs      = mPaceStatMsgs.exchange(0, std::memory_order_relaxed);
                    const uint64_t bundles   = mPaceStatBundles.exchange(0, std::memory_order_relaxed);
                    const uint64_t msgsInB   = mPaceStatMsgsInBundles.exchange(0, std::memory_order_relaxed);
                    char avgBuf[32];
                    snprintf(avgBuf, sizeof(avgBuf), "%.2f", bundles > 0 ? (double)msgsInB / (double)bundles : 0.0);
                    std::cout << "[HUB-PACE] mode=cut-through"
                              << " listener_blocks=" << lblocks
                              << " bundle=" << (mBundleEnabled.load(std::memory_order_relaxed) ? 1 : 0)
                              << " datagrams=" << dgrams
                              << " msgs_packed=" << msgs
                              << " bundles=" << bundles
                              << " avg_msgs_per_bundle=" << avgBuf
                              << " sock=" << (mConnectedSockets ? "connected" : "shared")   
                              << " send_err=" << gHubSendErrors.exchange(0, std::memory_order_relaxed)
                              << "\n";
                }
                // Per-peer socket error
                // report, rate-limited by construction to ONE line per peer per
                // 10 s window (deltas against the *Printed marks, which only this
                // thread touches). The emitters never log; a vanished peer's
                // ICMP storm therefore shows up here, once, until peer-timeout
                // removes the peer. Brief shared mPeerMutex, same as the
                // [HUB-JIT] pass below.
                if (mConnectedSockets) {
                    std::shared_lock<std::shared_mutex> lock(mPeerMutex);
                    for (auto& p : mPeers) {
                        if (!p || !p->persistentEndpoint) continue;
                        auto* ep = reinterpret_cast<HubEndpoint*>(p->persistentEndpoint);
                        const uint32_t se = ep->sendErrors.load(std::memory_order_relaxed);
                        const uint32_t re = ep->recvErrors.load(std::memory_order_relaxed);
                        if (se == ep->sendErrorsPrinted && re == ep->recvErrorsPrinted) continue;
                        const int err = ep->lastErrno.load(std::memory_order_relaxed);
                        std::cout << "[HUB-SOCK] peer '" << p->userName
                                  << "' fd=" << ep->dest.load(std::memory_order_acquire)->connFd
                                  << " send_err+=" << (se - ep->sendErrorsPrinted)
                                  << " recv_err+=" << (re - ep->recvErrorsPrinted)
                                  << " last_errno=" << err << " (" << strerror(err) << ")\n";
                        ep->sendErrorsPrinted = se;
                        ep->recvErrorsPrinted = re;
                    }
                }
            }
        }
        if (!mRunning.load()) break;
        nextTick += std::chrono::seconds(5);
        if (sb_hub_gui::hub_settings::isStage()) {   // a small status file for the main hub's Other stages list
            const UiSnapshot us = snapshotForUI();
            bool portsBlocked = false;
            { std::lock_guard<std::mutex> lk(mPortCheckMutex); portsBlocked = mPortCheckBlocked; }
            const auto at = clock::now();
            const double secs = std::chrono::duration<double>(at - stageStatusAt).count();
            std::vector<sb_hub_gui::hub_settings::StagePlayer> who;
            for (const auto& p : us.peers) {
                sb_hub_gui::hub_settings::StagePlayer w;
                w.user = p.shown(); w.instrument = p.clientInstrument; w.joinedMs = (long long) p.joinedAtMs; w.lan = p.isLan;
                who.push_back(std::move(w));
            }
            if (stageStatusHave && secs > 0.5)
                sb_hub_gui::hub_settings::writeStageStatus((int) us.peers.size(), us.bytesInTotal >= stageStatusIn ? (double) (us.bytesInTotal - stageStatusIn) / secs : 0.0,
                                                           us.bytesOutTotal >= stageStatusOut ? (double) (us.bytesOutTotal - stageStatusOut) / secs : 0.0,   // the out total falls when a player leaves
                                                           us.portCheckState == 2 && !portsBlocked ? 0 : us.portCheckState,   // "closed" only on a verdict from outside
                                                           mPortCheckRuns.load(std::memory_order_relaxed), us.portCheckText, who);
            stageStatusIn = us.bytesInTotal; stageStatusOut = us.bytesOutTotal; stageStatusAt = at; stageStatusHave = true;
        }

        // Drain the window: exchange-to-zero on counters + maxes, copy+clear
        // the histogram bucket-by-bucket. Audio thread keeps writing into the
        // *next* window in parallel — that's fine, we just lose strict
        // alignment which doesn't matter at this granularity.
        uint64_t blocks  = mStats.totalBlocks.exchange(0, std::memory_order_relaxed);
        uint64_t misses  = mStats.deadlineMisses.exchange(0, std::memory_order_relaxed);
        dirSums.ticks += blocks; dirSums.tickMiss += misses;
        uint64_t blkMax  = mStats.blockNsMax.exchange(0, std::memory_order_relaxed);
        uint64_t snpMax  = mStats.snapNsMax.exchange(0, std::memory_order_relaxed);
        uint64_t skMax   = mStats.sinkLoopNsMax.exchange(0, std::memory_order_relaxed);
        uint64_t fpMax   = mStats.feedPumpNsMax.exchange(0, std::memory_order_relaxed);
        uint64_t ppMax   = mStats.perPeerSinkNsMax.exchange(0, std::memory_order_relaxed);
        uint64_t pfMax   = mStats.perFeedSourceNsMax.exchange(0, std::memory_order_relaxed);

        uint32_t hist[256];
        uint64_t histTotal = 0;
        for (int i = 0; i < 256; ++i) {
            hist[i] = mStats.hist[i].exchange(0, std::memory_order_relaxed);
            histTotal += hist[i];
        }

        // Percentiles from the time-bucketed histogram; we report bucket-edge µs. Bucket width is
        // period-derived, same formula as the audio thread's fill site (max(4, blockNs/1000/256)), kept in
        // lockstep so reported percentiles stay in real µs.
        const uint64_t statBlockNs =
            (uint64_t)(1000.0 * mBlockSize / std::max(1, mSampleRate) * 1e6);
        const uint32_t statBucketUs =
            (uint32_t)std::max<uint64_t>(4ULL, statBlockNs / 1000ULL / 256ULL);
        auto pctile = [&](double p) -> uint32_t {
            if (histTotal == 0) return 0;
            uint64_t target = (uint64_t)((double)histTotal * p);
            uint64_t cum = 0;
            for (int i = 0; i < 256; ++i) {
                cum += hist[i];
                if (cum >= target) return (uint32_t)(i * statBucketUs);
            }
            return 255 * statBucketUs;
        };
        uint32_t p50 = pctile(0.50);
        uint32_t p95 = pctile(0.95);
        uint32_t p99 = pctile(0.99);

        // Peer / feed snapshot. Brief lock — contends only with addPeer /
        // removePeer / clientRunThread. Off the audio thread entirely.
        int peerCount = 0;
        int feedCount = 0;
        // Close a finished diagnostic dump (off audio thread).
        if (mDumpFile && mDumpFramesLeft.load(std::memory_order_relaxed) <= 0) {
            fclose(mDumpFile); mDumpFile = nullptr;
            std::cout << "[HUB-DUMP] dump complete.\n";
        }

        // Resize candidates gathered
        // under the shared lock, applied after release.
        std::vector<std::tuple<std::shared_ptr<HubPeer>, double, int>> abufApply;   // Kind 0 commit, 1 grow, 2 mode
        // Per-peer network-jitter log every 2nd tick (10s).
        // This is THE number adaptive sink-buffer sizing will key off:
        // buffer ≈ (p99 − p50) + margin. p50 ≈ packet cadence (block period).
        static int jitTick = 0;
        bool logJitter = ((jitTick++ % 2) == 1);
        std::vector<HostStream> hostStreams;   // streams judged for [HUB-HOST] in this window
        const std::string jitStamp = logJitter ? hub_clock_stamp() : std::string();
        const HostClock::time_point hostRef = HostClock::now();
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            if (logJitter) {
                // Stage directory totals, every 10 s. Before the walk below, which rotates a WAN player's gap slices.
                const int64_t dirNowMs = hub_dir_steady_ms();
                const int64_t wallNowMs = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                const double blockMs = 1000.0 * (double) mBlockSize / (double) std::max(1, mSampleRate);
                uint64_t liveIn = 0, liveOut = 0;
                for (auto& p : mPeers) {
                    if (!p) continue;
                    liveIn += p->bytesIn.load(std::memory_order_relaxed);
                    if (p->persistentEndpoint) liveOut += (uint64_t) std::max<int64_t>(0, reinterpret_cast<HubEndpoint*>(p->persistentEndpoint)->sentBytes);
                    const bool first = p->dirSeenMs == 0;
                    const int64_t ms = std::min<int64_t>(15000, std::max<int64_t>(0, first ? (p->joinedAtMs > 0 ? wallNowMs - p->joinedAtMs : 0) : dirNowMs - p->dirSeenMs));
                    p->dirSeenMs = dirNowMs;
                    dirSums.playerMs += (uint64_t) ms;
                    const bool reports = p->clientRxUnderruns10s.load(std::memory_order_relaxed) >= 0;
                    if (reports) dirSums.rxReportMs += (uint64_t) ms;
                    const uint32_t lostNow = p->blkLostTotal.load(std::memory_order_relaxed);
                    dirSums.upLost += (uint32_t) (lostNow - p->dirLostSnap);
                    p->dirLostSnap = lostNow;
                    const uint32_t concealNow = p->clientRxUnderrunsTotal.load(std::memory_order_relaxed) + p->clientRxPopsTotal.load(std::memory_order_relaxed);
                    dirSums.rxConceal += (uint32_t) (concealNow - p->dirConcealSnap);
                    p->dirConcealSnap = concealNow;
                    // Blocks are expected only from a player that sent in this window.
                    const uint64_t packets = p->jstats.packetsAtomic.load(std::memory_order_relaxed);
                    const bool sending = packets != p->dirPacketsSnap;
                    p->dirPacketsSnap = packets;
                    if (sending) dirUpBlocks += (double) ms / blockMs;
                    // Late = an arrival gap longer than the hold in force. Not in a player's first pass (join transient).
                    const int32_t lanBlocks = p->lanDepthBlocks.load(std::memory_order_relaxed);
                    const double holdMs = (p->isLan && lanBlocks > 0) ? lanBlocks * blockMs : p->abufCurrentMs;
                    // The walk below rotates the slices of an active WAN player only; the others are rotated here.
                    const uint32_t late = p->jstats.newestGapsAbove(holdMs > 0.0 ? (int) std::ceil(holdMs - 0.01) : 0, p->isLan || !p->active);
                    if (!first && sending && holdMs > 0.0 && p->active) dirSums.upLate += late;
                }
                // Retired sums are read under the same lock that removePeer moves them under: no player twice, none missing.
                dirSums.rxBytes = liveIn + mRetiredBytesIn.load(std::memory_order_relaxed);
                dirSums.txBytes = liveOut + mRetiredBytesOut.load(std::memory_order_relaxed);
                DirectoryStats pub = dirSums;
                pub.valid = true;
                pub.upBlocks = (uint64_t) dirUpBlocks;
                pub.upLost += mRetiredLost.load(std::memory_order_relaxed);
                pub.rxConceal += mRetiredConceal.load(std::memory_order_relaxed);
                pub.playerMs += mRetiredPlayerMs.load(std::memory_order_relaxed);
                pub.rxReportMs += mRetiredReportMs.load(std::memory_order_relaxed);
                std::lock_guard<std::mutex> dl(mDirStatsMutex);
                mDirStats = pub;
            }
            for (auto& p : mPeers) {
                if (!p || !p->active) continue;
                ++peerCount;
                {
                    std::lock_guard<std::mutex> fl(p->outFeedsLock);
                    feedCount += (int)p->outFeeds.size();
                }
                if (logJitter) {
                    // Own rate window, so the 1 Hz GUI snapshot cannot clobber the shared pps snapshot this
                    // [HUB-JIT] line reads.
                    HubPeer::JitterStats::Order order;
                    auto q = p->jstats.compute(p->jstats.statsWin, &order);
                    if (q.samples >= 32) {
                        uint32_t lost = p->blkLost.exchange(0, std::memory_order_relaxed);
                        uint32_t reord = p->blkReordered.exchange(0, std::memory_order_relaxed);
                        uint32_t resent = p->blkResent.exchange(0, std::memory_order_relaxed);
                        uint32_t bgap = p->blkGap.exchange(0, std::memory_order_relaxed);
                        std::cout << "[HUB-LOSS] peer='" << p->userName
                                  << "' lost=" << lost << " reordered=" << reord
                                  << " resent=" << resent << " gap=" << bgap
                                  << " (per 10s)\n";
                        uint32_t dups = p->feedDupReads.exchange(0, std::memory_order_relaxed);
                        uint32_t skips = p->feedSkipReads.exchange(0, std::memory_order_relaxed);
                        std::cout << "[HUB-CADENCE] sender='" << p->userName
                                  << "' dupReads=" << dups << " skipReads=" << skips
                                  << " (per 10s window)\n";
                        std::cout << "[HUB-JIT] peer='" << p->userName << "'"
                                  << (p->isLan ? " LAN" : " WAN")
                                  << std::fixed << std::setprecision(2)
                                  << " p50=" << q.p50 << "ms p95=" << q.p95
                                  << "ms p99=" << q.p99 << "ms max=" << q.maxMs
                                  << "ms rate=" << std::setprecision(0) << q.pps << "pps"
                                  << std::setprecision(2) << " gap=" << q.gapPct << "%"
                                  << " jit(p99-p50)=" << (q.p99 - q.p50) << "ms"
                                  << " unmatched=" << p->fallbackDispatch.exchange(0, std::memory_order_relaxed)   // Fallback-attributed datagrams per 10 s
                                  << " kbps=" << std::setprecision(0) << ((double)(p->bytesIn.load(std::memory_order_relaxed) - p->jitBytesSnap) * 8.0 / 10.0 / 1000.0)   // Wire rate this 10-s window
                                  << " down_kbps=" << ((double)((uint64_t) std::max<int64_t>(0, p->persistentEndpoint ? reinterpret_cast<HubEndpoint*>(p->persistentEndpoint)->sentBytes : 0) - p->jitBytesOutSnap) * 8.0 / 10.0 / 1000.0)
                                  << " at " << jitStamp << "\n";
                        p->jitBytesSnap = p->bytesIn.load(std::memory_order_relaxed);
                        p->jitBytesOutSnap = (uint64_t) std::max<int64_t>(0, p->persistentEndpoint ? reinterpret_cast<HubEndpoint*>(p->persistentEndpoint)->sentBytes : 0);
                        {   // This window's arrivals, in order, for [HUB-HOST]
                            HostStream hs;
                            if (hub_host_stream(order, p->hostPrevPos, p->hostPrevPackets, p->hostPrevLast, hostRef, hs)) {
                                char ip[INET_ADDRSTRLEN] = {};
                                const auto* sa4 = (const struct sockaddr_in*) &p->addr;
                                if (p->addr.ss_family == AF_INET) inet_ntop(AF_INET, &sa4->sin_addr, ip, sizeof(ip));
                                hs.local = p->addr.ss_family == AF_INET && ((ntohl(sa4->sin_addr.s_addr) >> 24) == 127 || advertisedLanHost() == ip);
                                hostStreams.push_back(std::move(hs));
                            }
                            p->hostPrevPos = order.pos; p->hostPrevPackets = order.packets; p->hostPrevLast = order.last;
                        }
                        {   // The same window from the kernel's receive timestamps
                            auto k = p->kstats.compute(p->kstats.statsWin);
                            if (k.pps > 0)
                                std::cout << "[HUB-KJIT] peer='" << p->userName << "'" << std::fixed << std::setprecision(2)
                                          << " p50=" << k.p50 << "ms p95=" << k.p95 << "ms p99=" << k.p99 << "ms max=" << k.maxMs
                                          << "ms gap=" << k.gapPct << "%"
                                          << " read_lag_max=" << (p->readLagMaxUs.exchange(0, std::memory_order_relaxed) / 1000.0) << "ms"   // stack timestamp -> read, this window
#if defined(_WIN32)
                                          << (hub_win_rx_ts_on ? " (kernel ts)\n" : " (read time)\n");
#else
                                          << " (kernel ts)\n";
#endif
                        }
                    }
                }
                // Per-player WAN hold: runs every 10 s (the logJitter tick), WAN players only. Candidates are
                // collected here under the shared lock and APPLIED after release (set_buffersize under the peer's
                // own sinkLock).
                if (logJitter && !p->isLan) {
                    const int64_t nowMs = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
                    const double blockMs = 1000.0 * (double)mBlockSize / (double)std::max(1, mSampleRate);
                    const double marginMs = hub_hold_margin_ms() + blockMs;
                    const double floorMs = hub_hold_floor_ms(kHoldFloorMs);
                    const bool holdBlocks = hub_hold_blocks();
                    auto holdQuant = [&](double ms) { return holdBlocks ? hub_hold_to_blocks(ms, blockMs) * blockMs : ms; };
                    const int mode = mHoldMode.load(std::memory_order_relaxed);   // 0 Jam, 1 Print
                    if (!p->holdGapsCleared && nowMs - p->joinedAtMs >= 5000) {   // Drop the join transient
                        p->jstats.clearGaps(); holdLateWindow(p.get(), nullptr, true); p->holdGapsCleared = true; p->holdClearedAtMs = nowMs;
                    }
                    auto gw = p->jstats.gapWindow();
                    p->jstats.rotateGapSlice();
                    holdLateWindow(p.get(), &gw, false);
                    if (hub_hold_lateness_log() && p->sink && p->persistentEndpoint) {
                        aoo_late_window lw; lw.clear = 0;
                        if (p->sink->get_sourceoption(p->persistentEndpoint, 1 /* kSbClientOurId */, aoo_opt_late_window, &lw, (int32_t) sizeof(lw)) > 0)
                            std::cout << "[HUB-LATE] peer='" << p->userName << "' late events in 60 s: >1ms=" << lw.above[1] << " >2ms=" << lw.above[2] << " >4ms=" << lw.above[4]
                                      << " >8ms=" << lw.above[8] << " >16ms=" << lw.above[16] << " max=" << std::fixed << std::setprecision(0) << lw.max_ms << " ms blocks=" << lw.total << "\n";
                    }
                    const double allowPerMin = hub_hold_allow(kHoldJamPerMin);
                    // Target hold for THIS link from the last 60 s: smallest integer H (ms) such that the
                    // number of gaps longer than H stays within the mode's allowance, scaled to the window.
                    double target = -1.0;
                    double needMs = -1.0;   // gap the target was sized for (log)
                    double target6 = -1.0, target12 = -1.0;   // log only: the target if 6 or 12 uncovered gaps a minute were allowed
                    // The window length is time, not sample count: record skips gaps < kCoalesceMs, so on a cable link
                    // the histogram counts bursts, not packets, and a count-derived window would round the 2-gaps/min
                    // allowance to zero. 6 x 10-s slices, full once the player has been in 60 s.
                    const double windowSec = p->holdGapsCleared ? std::min(60.0, (double)(nowMs - p->holdClearedAtMs) / 1000.0) : 0.0;
                    if (gw.total >= 1000 && windowSec >= 55.0) {
                        const double windowMin = windowSec / 60.0;
                        const uint32_t allowed = (mode == 1) ? 0u : (uint32_t) std::floor(allowPerMin * windowMin);
                        const uint32_t uncoverable = gw.above[std::min(HubPeer::JitterStats::kGapBuckets - 1, (int) kHoldCeilMs)];   // Stalls > ceiling never set the target
                        int H = 1;
                        for (H = 1; H < HubPeer::JitterStats::kGapBuckets - 1; ++H) if (gw.above[H] - std::min(gw.above[H], uncoverable) <= allowed) break;
                        double Hms = (double) H;
                        if (hub_hold_fine()) {
                            for (int f = 1; f < HubPeer::JitterStats::kFineBuckets - 1; ++f)
                                if (gw.aboveFine[f] - std::min(gw.aboveFine[f], uncoverable) <= allowed) { Hms = std::min(Hms, f * HubPeer::JitterStats::kFineStepMs); break; }
                        }
                        needMs = Hms;
                        // The operator's "Sink buffer WAN (ms)" is the start value, not the floor, so links with a ~1 ms
                        // tail do not pay for it. SB_HUB_HOLD_FLOOR_SETTING=1 makes it the floor of every WAN player's hold.
                        const bool floorIsSetting = hub_hold_floor_setting();
                        target = holdQuant(floorIsSetting
                            ? std::min(kHoldCeilMs, std::max({floorMs, mSinkBufferMs, Hms + marginMs}))
                            : std::min(kHoldCeilMs, std::max(floorMs, Hms + marginMs)));
                        auto targetAllowing = [&](double perMin) {   // same rule, larger allowance; whole-ms grid
                            const uint32_t a = (mode == 1) ? 0u : (uint32_t) std::floor(perMin * windowMin);
                            int h = 1;
                            for (h = 1; h < HubPeer::JitterStats::kGapBuckets - 1; ++h) if (gw.above[h] - std::min(gw.above[h], uncoverable) <= a) break;
                            return holdQuant(std::min(kHoldCeilMs, std::max(floorMs, (double) h + marginMs)));
                        };
                        target6 = targetAllowing(6.0); target12 = targetAllowing(12.0);
                    }
                    // Evidence counter for a target under the setting (12 consecutive samples = 2 min)
                    const uint32_t lostNow = p->blkLostTotal.load(std::memory_order_relaxed);
                    static thread_local std::unordered_map<int32_t, uint32_t> lastLost;   // per peer id, stats thread only
                    const uint32_t lost = lostNow - lastLost[p->id]; lastLost[p->id] = lostNow;
                    const double limitPerMin = (mode == 1) ? 0.0 : allowPerMin;
                    if (!p->abufCommitted) {
                        // QUICK — after ~10 s of clean measurement jump straight to the hold that covers
                        // every gap seen so far (no allowance yet); a clean link stays at the floor, a rough one jumps once.
                        if (!p->holdQuickDone && !hub_hold_floor_setting() && p->holdGapsCleared && windowSec >= 9.0 && gw.total >= 100) {
                            // Gaps no hold can cover (> the ceiling) are stalls, not lateness; one long freeze must not pin a
                            // player at a high hold for the whole session.
                            const uint32_t uncoverableQ = gw.above[std::min(HubPeer::JitterStats::kGapBuckets - 1, (int) kHoldCeilMs)];
                            int Hq = 1;
                            for (Hq = 1; Hq < HubPeer::JitterStats::kGapBuckets - 1; ++Hq) if (gw.above[Hq] - std::min(gw.above[Hq], uncoverableQ) == 0) break;
                            double HqMs = (double) Hq;
                            if (hub_hold_fine()) {
                                for (int f = 1; f < HubPeer::JitterStats::kFineBuckets - 1; ++f)
                                    if (gw.aboveFine[f] - std::min(gw.aboveFine[f], uncoverableQ) == 0) { HqMs = std::min(HqMs, f * HubPeer::JitterStats::kFineStepMs); break; }
                            }
                            const double quick = holdQuant(std::min(kHoldCeilMs, std::max(floorMs, HqMs + marginMs)));
                            if (std::fabs(quick - p->abufCurrentMs) >= 0.5) abufApply.push_back({p, quick, 6});   // QUICK (not a commit)
                            p->holdQuickDone = true;
                        }
                        // Commit at 75 s from a full measured minute, up or down.
                        if (nowMs >= p->holdMeasureUntilMs && target > 0.0)
                            abufApply.push_back({p, target, 0});
                    } else {
                        if (mHoldResizeAll.load(std::memory_order_relaxed) && target > 0.0 && std::fabs(target - p->abufCurrentMs) >= 1.0)
                            abufApply.push_back({p, target, 2});                        // MODE switch: re-size both ways
                        // Grow for cause: LATE blocks (gaps longer than the hold, from the histogram — not lost
                        // packets, which no hold can fix) above the limit for 12 consecutive 10-s windows (2 min)
                        const double latePerMin = (gw.total > 0) ? (double) gw.above[std::min(HubPeer::JitterStats::kGapBuckets - 1, std::max(0, (int) std::floor(p->abufCurrentMs - marginMs)))] / std::max(0.01, (double) gw.total / 1500.0 / 60.0) : 0.0;
                        // Rolling 2-min total (12 windows): bursty links never give 12 bad windows in a row.
                        const double windowMinNow = std::max(0.01, (double) gw.total / 1500.0 / 60.0);
                        // Split late gaps into moderate (hold < gap <= stall threshold) and stalls. A gap is late only when
                        // it is longer than the hold itself; counting gaps the hold absorbed would put commit and grow on the
                        // same edge, and normal variation would grow every link.
                        // A level on a whole millisecond (7 blocks less the margin = 3 ms) must read its own bucket, not the one below.
                        auto bucketOf = [&](double ms) { return std::min(HubPeer::JitterStats::kGapBuckets - 1, std::max(0, (int) std::floor(ms + 1e-6))); };
                        const double stallMs = std::max(2.0 * p->abufCurrentMs, p->abufCurrentMs + kHoldStallExtraMs);
                        const uint32_t allLate  = (gw.total > 0) ? gw.above[bucketOf(p->abufCurrentMs)] : 0u;
                        const uint32_t uncoverableG = (gw.total > 0) ? gw.above[bucketOf(kHoldCeilMs)] : 0u;   // > ceiling = not growable
                        const uint32_t stallsNowAll = (gw.total > 0) ? gw.above[bucketOf(stallMs)] : 0u;
                        const uint32_t stallsNow = stallsNowAll - std::min(stallsNowAll, uncoverableG);
                        const uint32_t lateNow = (allLate > stallsNow) ? (allLate - stallsNow) : 0u;   // moderate lateness only
                        (void) windowMinNow;
                        p->holdStallRing[p->holdStallIdx] = stallsNow; p->holdStallIdx = (p->holdStallIdx + 1) % 12;
                        uint64_t stallSum = 0; for (int k = 0; k < 12; ++k) stallSum += p->holdStallRing[k];
                        const double stall2minPerMin = (double) stallSum / 6.0 / 2.0;
                        // EMERGENCY grow — new late blocks in THIS 10-s sample (60-s count delta, clamped),
                        // so a stall grows the hold within 30 s instead of being concealed for up to 2 min.
                        const uint32_t newLate = (lateNow > p->holdLatePrev) ? (lateNow - p->holdLatePrev) : 0u;
                        p->holdLatePrev = lateNow;
                        bool decided = false;   // ONE hold decision per peer per sample — emergency > grow > decay
                        // With an explicit allowance, events within it are not a cause to grow.
                        const uint32_t allowedNow = (uint32_t) std::floor(allowPerMin * std::max(0.0, windowSec) / 60.0);
                        const bool overAllowance = !hub_hold_allow_set() || allLate > allowedNow;
                        const double stallGrowPerMin = hub_hold_allow_set() ? allowPerMin : kHoldStallGrowPerMin;
                        if (overAllowance && newLate >= kHoldEmergencyLate && p->abufCurrentMs < kHoldCeilMs - 0.5
                            && nowMs - p->holdLastChangeMs >= kHoldEmergencyGapMs) {
                            // With lateness sizing the measured target is what the line needs: one step to it.
                            const double growTo = (hub_hold_lateness() && target > p->abufCurrentMs + 0.5) ? target : std::min(kHoldCeilMs, p->abufCurrentMs * 1.33);
                            abufApply.push_back({p, growTo, 4});   // GROW now
                            for (int k = 0; k < 12; ++k) p->holdLateRing[k] = 0;
                            decided = true;
                        }
                        // Grow-stall: a new stall this sample (a burst the hold could not cover, costing late blocks) grows
                        // the hold at once toward the measured gap, capped at kHoldStallStepMs per sample. Recurring stalls
                        // still use the 2-min rule below; decay is untouched.
                        const uint32_t newStalls = (stallsNow > p->holdStallPrev) ? (stallsNow - p->holdStallPrev) : 0u;
                        p->holdStallPrev = stallsNow;
                        if (!decided && overAllowance && newStalls > 0 && p->abufCurrentMs < kHoldCeilMs - 0.5
                            && nowMs - p->holdLastChangeMs >= kHoldStallStepGapMs) {
                            const double measuredGap = std::min(gw.maxMs, kHoldCeilMs);                     // the stall we just saw (60-s window max)
                            const double need = std::min(kHoldCeilMs, measuredGap + marginMs);
                            const double step = std::min(need, p->abufCurrentMs + kHoldStallStepMs);
                            if (step > p->abufCurrentMs + 0.5) {
                                std::cout << "[HUB-HOLD] peer='" << p->userName << "' GROW-STALL gap=" << std::fixed << std::setprecision(1) << measuredGap
                                          << " ms new_stalls=" << newStalls << " need=" << need << " ms\n";
                                abufApply.push_back({p, step, 7});
                                decided = true;
                            }
                        }
                        p->holdLateRing[p->holdLateIdx] = lateNow; p->holdLateIdx = (p->holdLateIdx + 1) % 12;
                        uint64_t lateSum = 0; for (int k = 0; k < 12; ++k) lateSum += p->holdLateRing[k];
                        // gw.above is a 60-s count sampled every 10 s → the 12-entry ring sums ~6 overlapping minutes; divide back to per-minute
                        const double late2minPerMin = (double) lateSum / 6.0 / 2.0;
                        if (!decided && (late2minPerMin > limitPerMin || stall2minPerMin > stallGrowPerMin) && p->abufCurrentMs < kHoldCeilMs - 0.5
                            && nowMs - p->holdLastChangeMs >= 120000) {
                            abufApply.push_back({p, std::min(kHoldCeilMs, p->abufCurrentMs * 1.33), 1});   // GROW one step
                            for (int k = 0; k < 12; ++k) { p->holdLateRing[k] = 0; p->holdStallRing[k] = 0; }
                            decided = true;
                        }
                        // With lateness sizing the measured target is what the line needs beyond the allowance: a target a
                        // block or more above the hold is followed at the next sample.
                        if (!decided && hub_hold_lateness() && target > p->abufCurrentMs + blockMs - 0.01 && p->abufCurrentMs < kHoldCeilMs - 0.5
                            && nowMs - p->holdLastChangeMs >= 10000) {
                            abufApply.push_back({p, target, 8});
                            for (int k = 0; k < 12; ++k) p->holdLateRing[k] = 0;
                            decided = true;
                        }
                        // Follow a rising target. The rules above grow only when gaps are longer than the hold itself; a hold
                        // that sits on its target has no slack for that, so three samples in a row (30 s) with the target a
                        // block or more above the hold raise it to the target. Only while the hold still covers the gaps:
                        // gaps longer than the hold are late blocks or a burst, and the grow rules above own those.
                        if (hub_hold_follow()) {
                            const bool covered = needMs > 0.0 && needMs <= p->abufCurrentMs + 0.01;
                            if (covered && target > p->abufCurrentMs + blockMs - 0.01) p->holdFollowWindows++; else p->holdFollowWindows = 0;
                            if (!decided && p->holdFollowWindows >= 3 && p->abufCurrentMs < kHoldCeilMs - 0.5) {
                                abufApply.push_back({p, target, 8});
                                p->holdFollowWindows = 0;
                                p->holdNoDecayUntilMs = nowMs + 600000;   // 10 min: every change resets this player's queue
                                for (int k = 0; k < 12; ++k) p->holdLateRing[k] = 0;
                                decided = true;
                            }
                        }
                        // Live decay: 5 min with no moderate lateness and a measured target below the hold -> step down one
                        // notch (never below the target), at most every 5 min. Stalls do not block it.
                        // "clean" = no new stall this sample; moderate lateness only moves the target.
                        // With the fine grid a hold steps down only when one more grid step of need would still fit under it;
                        // otherwise a need that sits on a grid edge moves the hold up and down by a block all session.
                        const double decayTarget = (hub_hold_fine() && needMs > 0.0 && target > 0.0)
                            ? std::max(target, holdQuant(std::min(kHoldCeilMs, std::max(floorMs, needMs + HubPeer::JitterStats::kFineStepMs + marginMs)))) : target;
                        // Not quiet while gaps above the lower level keep coming, stalls beyond the ceiling included.
                        const uint32_t allowedDecay = (mode == 1) ? 0u : (uint32_t) std::floor(allowPerMin * std::max(0.0, windowSec) / 60.0);
                        const bool quietForDecay = !hub_hold_decay_gate() || decayTarget <= 0.0
                            || (gw.total > 0 && gw.above[bucketOf(std::max(0.0, decayTarget - marginMs))] <= allowedDecay);
                        if (decayTarget > 0.0 && decayTarget < p->abufCurrentMs - 0.5 && newStalls == 0 && quietForDecay) p->holdDecayWindows++; else p->holdDecayWindows = 0;
                        if (hub_hold_flap_guard()) {
                            // Flap guard. A step down that had to be taken back within kHoldFlapRegretMs was a mistake on this
                            // link: each one doubles the calm time the next step down needs (30 s up to 16 min), counted from
                            // the last change of the hold. Every hour a step down stands takes one doubling off again. Until
                            // the calm time is served, the one-step return goes no lower than the hold the last retraction
                            // chose, so the way back from a stall stays fast.
                            if (p->holdDownAtMs > 0) {
                                if (p->abufCurrentMs > p->holdDownToMs + 0.5) {
                                    if (nowMs - p->holdDownAtMs <= kHoldFlapRegretMs) {
                                        p->holdFlapLevel = std::min(kHoldFlapMaxLevel, p->holdFlapLevel + 1);
                                        p->holdFlapBackMs = p->abufCurrentMs;
                                        std::cout << "[HUB-HOLD] peer='" << p->userName << "' FLAP-GUARD level " << p->holdFlapLevel << ": a step below "
                                                  << std::fixed << std::setprecision(1) << p->holdFlapBackMs << " ms needs " << (30 << p->holdFlapLevel) << " s of calm\n";
                                    }
                                    p->holdDownAtMs = 0;
                                } else if (p->holdFlapLevel > 0 && (nowMs - p->holdDownAtMs) / kHoldFlapStoodMs > (int64_t) p->holdFlapCredited) {
                                    p->holdFlapCredited++;
                                    if (--p->holdFlapLevel == 0) p->holdFlapBackMs = 0.0;
                                    std::cout << "[HUB-HOLD] peer='" << p->userName << "' FLAP-GUARD level " << p->holdFlapLevel << ": the last step down stood\n";
                                }
                            }
                            const int needFast = 3 << p->holdFlapLevel;                       // 10-s samples
                            const int needSlow = std::max(kHoldDecayWindows, needFast);
                            const int64_t sinceChange = nowMs - p->holdLastChangeMs;
                            const bool proven = p->holdDecayWindows >= needFast && sinceChange >= (int64_t) needFast * 10000;
                            if (hub_hold_fast_decay() && !decided && decayTarget > 0.0 && sinceChange >= 30000) {
                                const bool wayBack = !proven && p->holdFlapLevel > 0 && p->holdFlapBackMs > 0.0 && p->holdDecayWindows >= 3;
                                const double to = proven ? decayTarget : std::max(decayTarget, p->holdFlapBackMs);
                                if ((proven || wayBack) && p->abufCurrentMs - to >= 2.0) {
                                    abufApply.push_back({p, to, 9});
                                    if (proven) { p->holdDecayWindows = 0; p->holdDownAtMs = nowMs; p->holdDownToMs = to; p->holdFlapCredited = 0; }
                                    decided = true;
                                }
                            }
                            if (!decided && p->holdDecayWindows >= needSlow && sinceChange >= std::max<int64_t>(kHoldDecayGapMs, (int64_t) needSlow * 10000)
                                && nowMs >= p->holdNoDecayUntilMs) {
                                std::cout << "[HUB-HOLD] peer='" << p->userName << "' DECAY toward need=" << std::fixed << std::setprecision(1) << decayTarget << " ms\n";
                                double decayTo = std::max(decayTarget, p->abufCurrentMs / 1.33);
                                if (holdBlocks) decayTo = std::max(decayTarget, std::min(holdQuant(decayTo), p->abufCurrentMs - blockMs));
                                abufApply.push_back({p, decayTo, 5});
                                p->holdDecayWindows = 0; p->holdDownAtMs = nowMs; p->holdDownToMs = decayTo; p->holdFlapCredited = 0;
                            }
                        } else {
                        // Fast way back after a stall: a hold 2 ms or more above its target for holdFastWindows samples in a row
                        // (30 s) with no new stall goes to the target in ONE step, one queue reset instead of one every two
                        // minutes. A hold that has to grow again within two minutes of that doubles the wait (up to 4 min);
                        // ten quiet minutes reset it.
                        if (hub_hold_fast_decay()) {
                            if (p->holdFastAtMs > 0 && nowMs - p->holdFastAtMs <= 120000 && p->abufCurrentMs > p->holdFastToMs + 0.5) {
                                p->holdFastWindows = std::min(24, p->holdFastWindows * 2); p->holdFastAtMs = 0;
                            } else if (p->holdFastAtMs > 0 && nowMs - p->holdFastAtMs > 600000) {
                                p->holdFastWindows = 3; p->holdFastAtMs = 0;
                            }
                            if (!decided && decayTarget > 0.0 && p->abufCurrentMs - decayTarget >= 2.0 && p->holdDecayWindows >= p->holdFastWindows
                                && nowMs - p->holdLastChangeMs >= 30000) {   // the stay after a follow holds off the slow decay only
                                abufApply.push_back({p, decayTarget, 9});
                                p->holdDecayWindows = 0; p->holdFastAtMs = nowMs; p->holdFastToMs = decayTarget;
                                decided = true;
                            }
                        }
                        if (!decided && p->holdDecayWindows >= kHoldDecayWindows && nowMs - p->holdLastChangeMs >= kHoldDecayGapMs && nowMs >= p->holdNoDecayUntilMs) {
                            std::cout << "[HUB-HOLD] peer='" << p->userName << "' DECAY toward need=" << std::fixed << std::setprecision(1) << decayTarget << " ms\n";
                            double decayTo = std::max(decayTarget, p->abufCurrentMs / 1.33);             // DECAY one step, never below the measured target
                            if (holdBlocks) decayTo = std::max(decayTarget, std::min(holdQuant(decayTo), p->abufCurrentMs - blockMs));   // at least one block down
                            abufApply.push_back({p, decayTo, 5});
                            p->holdDecayWindows = 0;
                        }
                        }
                    }
                    p->holdAtCeiling.store(p->abufCommitted && p->abufCurrentMs >= kHoldCeilMs - 0.5, std::memory_order_relaxed);
                    if (target > 0.0 && (mLatBroadcastCount % 3 == 0))
                        std::cout << "[HUB-HOLD] peer='" << p->userName << "' hold=" << std::fixed << std::setprecision(1) << p->abufCurrentMs
                                  << " ms target=" << target << " ms (stalls>ceil/60s=" << gw.above[std::min(HubPeer::JitterStats::kGapBuckets - 1, (int) kHoldCeilMs)] << " samples=" << gw.total << " gaps>target/min=" << (double)gw.above[std::min(HubPeer::JitterStats::kGapBuckets - 1, (int)std::ceil(target - marginMs))] / std::max(0.01, windowSec / 60.0)
                                  << " maxgap=" << gw.maxMs << " ms, lost10s=" << lost << ", need=" << std::setprecision(2) << needMs << std::setprecision(1)
                                  << ", target@6/min=" << target6 << " target@12/min=" << target12 << ")\n";
                }
            }
        }
        if (logJitter) {
            const auto events = hub_host_events(hostStreams);
            if (!events.empty()) {
                int net = 0; for (auto& s : hostStreams) if (!s.local) ++net;
                double longest = 0, tick = 0; bool localToo = false;
                for (auto& e : events) {
                    longest = std::max(longest, e.endMs - e.startMs);
                    localToo = localToo || e.localToo;
                    // A tick stall is noticed up to 0.2 s after it happened.
                    for (auto& st : tickStalls) {
                        const double at = std::chrono::duration<double, std::milli>(st.at - hostRef).count();
                        if (at >= e.startMs - 50.0 && at <= e.endMs + 450.0) tick = std::max(tick, st.ms);
                    }
                }
                char tickText[64] = "no hub tick stall";
                if (tick > 0) snprintf(tickText, sizeof(tickText), "hub tick stalled %.1f ms then", tick);
                const bool computer = tick > 0 || localToo;
                char b[420];
                snprintf(b, sizeof(b), "[HUB-HOST] all %d streams from the network stopped arriving together %d time%s in the last 10 s, longest %.1f ms (%s%s): %s, not one player's link (%s)\n",
                         net, (int) events.size(), events.size() == 1 ? "" : "s", longest, tickText,
                         localToo ? "; the player on this computer stopped too" : "",
                         computer ? "this computer paused" : "this computer's network path held them (network card, driver or the line into this site)",
                         hub_clock_stamp().c_str());
                std::cout << b;
            }
        }

        applyHolds(abufApply);
        if (!abufApply.empty() || mHoldResizeAll.load(std::memory_order_relaxed)) mHoldResizeAll.store(false, std::memory_order_relaxed);
        abufApply.clear();

        // Timestamp (epoch ms, easy to post-process and correlate).
        int64_t epochMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();

        double missPct = (blocks > 0) ? (100.0 * (double)misses / (double)blocks) : 0.0;

        {   // 8 MB, then one old copy (stats.csv.1); the new file starts with the header
            struct stat st;
            if (::stat(outPath.c_str(), &st) == 0 && st.st_size > 8L * 1024 * 1024) {
                const std::string old = outPath + ".1";
                std::remove(old.c_str());
                std::rename(outPath.c_str(), old.c_str());
                std::ofstream h(outPath, std::ios::app);
                if (h.is_open()) h << kHubStatsHeader;
            }
        }
        std::ofstream f(outPath, std::ios::app);
        if (f.is_open()) {
            f << epochMs << ','
              << peerCount << ','
              << feedCount << ','
              << blocks << ','
              << misses << ','
              << std::fixed << std::setprecision(3) << missPct << ','
              << p50 << ','
              << p95 << ','
              << p99 << ','
              << (blkMax / 1000ULL) << ','
              << (snpMax / 1000ULL) << ','
              << (skMax  / 1000ULL) << ','
              << (fpMax  / 1000ULL) << ','
              << (ppMax  / 1000ULL) << ','
              << (pfMax  / 1000ULL) << '\n';
        }
    }

    drainRtLog();   // Final flush at shutdown
    std::cout << "[HUB-STATS] writer thread stopped.\n";
}

// Receives UDP packets and dispatches them to the appropriate sink or client
void SonobusHubServer::networkRecvThread() {
    hub_flush_denormals();   // decoding and concealment run here
#if defined(__APPLE__)
    // Elevate above default QoS. These threads feed and drain the RT audio path, and default QoS lets
    // background-class work delay them, which shows up as correlated inter-arrival spikes across all
    // peers. USER_INTERACTIVE is the right tier (the audio thread keeps its stronger Mach time-constraint
    // policy).
    bool rxRt = false;
    if (hub_rx_rt()) {
        // Same claim as the listener threads: one block period, preemptible.
        hub_tb_t tb;
        hub_timebase(&tb);
        const uint64_t blockNs = (uint64_t)(1000.0 * mBlockSize / mSampleRate * 1e6);
        auto nsToMachTicks = [&tb](uint64_t ns) -> uint32_t {
            return (uint32_t)((ns * (uint64_t)tb.denom) / (uint64_t)tb.numer);
        };
        thread_time_constraint_policy_data_t policy;
        policy.period      = nsToMachTicks(blockNs);
        policy.computation = nsToMachTicks(blockNs < 1000000ULL
            ? blockNs * 35ULL / 100ULL
            : std::min<uint64_t>(std::max<uint64_t>(400000ULL, blockNs / 4), blockNs));
        policy.constraint  = nsToMachTicks(blockNs);
        policy.preemptible = 1;
        rxRt = thread_policy_set(pthread_mach_thread_np(pthread_self()),
                                 THREAD_TIME_CONSTRAINT_POLICY,
                                 (thread_policy_t)&policy,
                                 THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
    }
    if (!rxRt) pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    std::cout << "[HUB] receive thread scheduling: " << (rxRt ? "real-time" : "user-interactive") << "\n";
#elif defined(__linux__) || defined(_WIN32)
    hub_set_fifo(10, "recv thread");
#endif
    std::cout << "[HUB] WAN hold switches: floor " << hub_hold_floor_ms(kHoldFloorMs) << " ms, margin " << hub_hold_margin_ms()
              << " ms, whole blocks " << (hub_hold_blocks() ? 1 : 0) << ", fine grid " << (hub_hold_fine() ? 1 : 0) << ", follow " << (hub_hold_follow() ? 1 : 0)
              << ", lateness " << (hub_hold_lateness() ? 1 : 0) << ", early " << (hub_hold_early() ? 1 : 0) << ", allowance " << hub_hold_allow(kHoldJamPerMin) << "/min\n";

    char buf[AOO_MAXPACKETSIZE];
    struct sockaddr_storage srcAddr;
    socklen_t srcAddrLen;
    uint64_t ktsNs = 0;   // Kernel receive timestamp of the current datagram (0 = none)

    std::cout << "[HUB] Network receive thread started.\n";

    // Thread-local cached peer snapshot, refreshed
    // only when mPeerListGen moves (peer add/remove/addr change). One
    // acquire load per loop iteration in steady state. Refreshing on every
    // iteration (not just on packets) bounds how long a removed peer stays
    // pinned by this thread's strong refs to ≤ one iteration (500µs idle
    // sleep or one packet's processing).
    std::shared_ptr<const PeerSnapshot> rsnap;
    uint64_t rsnapGen = ~0ULL;

    // The poll set = the shared socket + every current peer's connected socket. A connected socket
    // receives all of that peer's inbound datagrams (kernel demux; the wildcard socket gets none of them),
    // so a datagram read from pfds[i] with pfdPeer[i] >= 0 is already attributed to rsnap->peers[pfdPeer[i]]
    // with no byAddr4 lookup. Preallocated on the stack (addPeer bounds connected-socket holders to
    // HUB_MAX_PEERS) and rebuilt only when the snapshot gen moves, from the snapshot this thread holds by
    // shared_ptr: every fd in the set belongs to a peer rsnap pins, so it stays open for exactly as long
    // as it can be in the set (see HubEndpoint::connFd). Shape of the loop in this mode: poll(<= 1 ms) ->
    // walk the ready set, draining each ready fd until EAGAIN (or kRecvBurstMax datagrams, for fairness)
    // -> one datagram per outer iteration into the dispatch below -> re-poll when the ready set is
    // exhausted. The 1 ms timeout only bounds how long a snapshot change or shutdown waits when the wire
    // is silent. Shared mode (default) uses recvfrom + a 500 us idle sleep.
    const bool connMode = mConnectedSockets;
    constexpr int kRecvBurstMax = 64;
    struct pollfd pfds[HUB_MAX_PEERS + 1];
    int pfdPeer[HUB_MAX_PEERS + 1];
    int npfds = 0;
    int rdCursor = 0;   // next pfds index to examine in the current ready set
    int rdCount = 0;    // pfds entries covered by the last poll (0 = must poll)
    int rdBurst = 0;    // datagrams taken from pfds[rdCursor] in a row
    if (connMode) std::cout << "[HUB] Network receive thread: polling the shared socket + connected sockets.\n";

    while (mRunning.load()) {
        if (mPeerListGen.load(std::memory_order_acquire) != rsnapGen) {
            {
                std::shared_lock<std::shared_mutex> lock(mPeerMutex);
                rsnapGen = mPeerListGen.load(std::memory_order_relaxed);  // under lock: exact
                rsnap = mPeerSnapshot;
                // Ack AFTER the old rsnap was
                // released above — its drop is never the last (see ownership rule).
                mRecvSnapAck.store(rsnapGen, std::memory_order_release);
            }
            if (connMode) {
                // Rebuild the poll set from the NEW snapshot.
                // No allocation; indices refer to rsnap->peers (this gen).
                npfds = 0;
                pfds[npfds].fd = mSocket; pfds[npfds].events = POLLIN; pfds[npfds].revents = 0;
                pfdPeer[npfds] = -1; ++npfds;
                const auto& ps = rsnap->peers;
                for (int i = 0; i < (int)ps.size() && npfds < HUB_MAX_PEERS + 1; ++i) {
                    auto* ep = reinterpret_cast<HubEndpoint*>(ps[(size_t)i]->persistentEndpoint);
                    // The CURRENT
                    // destination's fd. A rebind is always followed by a gen
                    // bump, so this rebuild is what moves the poll set to the
                    // new connected socket; the old one stays open (retired,
                    // not yet drained) until our ack passes the swap gen.
                    const int cfd = ep ? ep->dest.load(std::memory_order_acquire)->connFd : -1;
                    if (cfd < 0) continue;
                    pfds[npfds].fd = cfd; pfds[npfds].events = POLLIN; pfds[npfds].revents = 0;
                    pfdPeer[npfds] = i; ++npfds;
                }
                rdCursor = rdCount = rdBurst = 0;   // stale revents / indices: force a fresh poll
            }
        }

        ssize_t n = -1;
        HubPeer* preMatched = nullptr;   // Kernel-attributed sender (connected socket)
        if (connMode) {
            bool idle = false;
            for (;;) {
                if (rdCursor >= rdCount) {
                    const int pr = ::poll(pfds, (nfds_t)npfds, 1);   // <= 1 ms; wakes on the first datagram on ANY socket
                    rdCursor = 0; rdBurst = 0;
                    if (pr <= 0) {
                        rdCount = 0;
                        if (pr < 0 && hub_sockerr() != EINTR && hub_sockerr() != EAGAIN) {
                            std::cerr << "[HUB] poll error: " << strerror(hub_sockerr()) << "\n";
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));   // never spin on a hard error
                        }
                        idle = true;
                        break;
                    }
                    rdCount = npfds;
                }
                struct pollfd& pf = pfds[rdCursor];
                if (pf.revents == 0) { ++rdCursor; rdBurst = 0; continue; }
                if (pf.revents & POLLNVAL) {
                    // Cannot happen under the connFd lifetime rule (every fd in
                    // the set is pinned by rsnap); if it ever does, do not spin
                    // at 100% re-polling a dead descriptor — log once per
                    // occurrence, back off, and let the next snapshot rebuild
                    // drop it.
                    std::cerr << "[HUB] poll: POLLNVAL on fd " << pf.fd << " (pfd " << rdCursor << ")\n";
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    ++rdCursor; rdBurst = 0; continue;
                }
                srcAddrLen = sizeof(srcAddr);
                // recvfrom (not recv) on purpose: the control paths below
                // (/sb/* handlers, mClient->handle_message) consume srcAddr.
                n = hubRecvKts(pf.fd, buf, sizeof(buf), (struct sockaddr*)&srcAddr, &srcAddrLen, &ktsNs);   // + kernel ts
                if (n > 0) {
                    if (pfdPeer[rdCursor] >= 0) preMatched = rsnap->peers[(size_t)pfdPeer[rdCursor]].get();
                    if (++rdBurst >= kRecvBurstMax) { ++rdCursor; rdBurst = 0; }   // fairness: hand the walk to the next ready fd
                    break;
                }
                // n <= 0: EAGAIN / EWOULDBLOCK / EINTR (or an empty datagram) =
                // this socket is drained for now. Anything else on a CONNECTED
                // socket is the ICMP echo of a vanished peer (ECONNREFUSED /
                // EHOSTUNREACH): count it — the existing peer-timeout logic
                // removes the peer, and the kernel clears the pending error on
                // this read, so advancing the cursor cannot spin. Logging is
                // the stats thread's job ([HUB-SOCK], once per peer per 10 s).
                if (n == 0 && pfdPeer[rdCursor] >= 0) {
                    // EOF on a connected
                    // UDP socket = SS_CANTRCVMORE — the kernel defunct'ed / shut
                    // it down under us (the recv-side twin of EPIPE on send;
                    // AOO/OSC never emits a 0-byte datagram). poll() keeps it
                    // readable, so this walk re-arms immediately until
                    // healEpipeSockets (<= 1 s) swaps the fd out at its
                    // snapshot rebuild. Count only — same two relaxed atomics
                    // as the error path below, no log, no sleep (the other
                    // fds in the ready set are still served every pass).
                    auto* ep = reinterpret_cast<HubEndpoint*>(rsnap->peers[(size_t)pfdPeer[rdCursor]]->persistentEndpoint);
                    if (ep) {
                        ep->lastErrno.store(EPIPE, std::memory_order_relaxed);
                        ep->recvErrors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (n < 0 && hub_sockerr() != EAGAIN && hub_sockerr() != EWOULDBLOCK && hub_sockerr() != EINTR) {
                    if (pfdPeer[rdCursor] >= 0) {
                        auto* ep = reinterpret_cast<HubEndpoint*>(rsnap->peers[(size_t)pfdPeer[rdCursor]]->persistentEndpoint);
                        if (ep) {
                            ep->lastErrno.store(hub_sockerr(), std::memory_order_relaxed);
                            ep->recvErrors.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        std::cerr << "[HUB] recvfrom error: " << strerror(hub_sockerr()) << "\n";
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));   // as in shared mode: never spin
                    }
                }
                ++rdCursor; rdBurst = 0;
            }
            if (idle) continue;   // poll already waited; re-check mRunning + snapshot gen
        } else {
            srcAddrLen = sizeof(srcAddr);
            n = hubRecvKts(mSocket, buf, sizeof(buf), (struct sockaddr*)&srcAddr, &srcAddrLen, &ktsNs);   // + kernel ts
        }

        if (n > 0) {
            // Cumulative bytes-in counter for the GUI's
            // bandwidth display. Relaxed atomic add — no synchronization
            // attached, no audio-thread effect.
            mBytesInTotal.fetch_add((uint64_t)n, std::memory_order_relaxed);
            int32_t type = 0;
            int32_t id = 0;

            bool isAudio = (aoo_parse_pattern(buf, (int32_t)n, &type, &id) > 0);
            bool isNet = !isAudio && (aoonet_parse_pattern(buf, (int32_t)n, &type) > 0);

            if (kHubDebug) {
                static std::atomic<int> netrecv_n{0};
                static std::atomic<int> audio_recv_n{0};
                int nn = netrecv_n.fetch_add(1);
                bool is_sink_audio = (isAudio && type == AOO_TYPE_SINK);
                bool is_source_msg = (isAudio && type == AOO_TYPE_SOURCE);
                bool log_it = false;
                if (nn < 30) log_it = true;
                if (is_sink_audio) {
                    int an = audio_recv_n.fetch_add(1);
                    if (an < 20 || (an % 500) == 0) log_it = true;
                }
                if (is_source_msg) log_it = true;
                if (log_it) {
                    char srcStr[INET6_ADDRSTRLEN] = {};
                    int srcPortLog = 0;
                    if (((struct sockaddr*)&srcAddr)->sa_family == AF_INET) {
                        auto* sin = (struct sockaddr_in*)&srcAddr;
                        inet_ntop(AF_INET, &sin->sin_addr, srcStr, sizeof(srcStr));
                        srcPortLog = ntohs(sin->sin_port);
                    }
                    std::cerr << "[NETRECV #" << nn << "] from " << srcStr << ":" << srcPortLog
                              << " size=" << n
                              << " isAudio=" << isAudio << " isNet=" << isNet
                              << " type=" << type << " id=" << id << "\n";
                }
            }

            if (!isAudio && !isNet) {
                // Not an AOO/AOONET packet: try SonoBus /sb/... peer control messages (currently /sb/hxmute and
                // /sb/hxgain).
                handleSonobusControlMessage(buf, (int32_t)n, &srcAddr, srcAddrLen);
                continue;
            }

            if (isNet) {
                if (type == AOO_TYPE_CLIENT || type == AOO_TYPE_PEER) {
                    mClient->handle_message(buf, (int32_t)n, &srcAddr);
                }
                continue;
            }

            HubEndpoint epStack;
            epStack.socketFd = mSocket;
            memcpy(&epStack.dest0.addr, &srcAddr, srcAddrLen);   // inline dest0: no allocation per datagram
            epStack.dest0.addrlen = srcAddrLen;

            // Run AOO handle_message outside mPeerMutex against the cached immutable rsnap (refreshed above only
            // on gen change), which keeps each peer alive past removePeer mid-loop. `snap` is a const ref into
            // rsnap, which this iteration holds for its whole duration.
            const std::vector<std::shared_ptr<HubPeer>>& snap = rsnap->peers;

            // Find the peer matching the packet's source address and substitute its persistentEndpoint pointer
            // when handing to AOO: AOO::sink::find_source compares endpoints by pointer identity (sink.cpp:573).
            // A stable pointer for every packet from that peer keeps audio and the get_sourceoption() calls that
            // fill RTT and JitBuf in the GUI consistent.
            void* epForAoo = &epStack;
            // O(1) hash lookup keyed on (sin_addr, sin_port), built at snapshot-rebuild time. Raw pointer is
            // safe: rsnap (held for this whole iteration) owns a strong ref to the peer.
            // A datagram read from a peer's connected socket is attributed by the kernel; it joins the byAddr4-hit
            // path here with the lookup skipped. Shared-socket datagrams (joins, unknown peers, signaling) keep
            // the lookup.
            HubPeer* matchedPeer = preMatched;
            if (!matchedPeer && srcAddr.ss_family == AF_INET) {
                const auto* sa = (const struct sockaddr_in*)&srcAddr;
                auto mit = rsnap->byAddr4.find(addrKey4(sa));
                if (mit != rsnap->byAddr4.end()) {
                    matchedPeer = snap[(size_t)mit->second].get();
                }
            }
            if (matchedPeer && matchedPeer->persistentEndpoint) epForAoo = matchedPeer->persistentEndpoint;
            if (matchedPeer) matchedPeer->bytesIn.fetch_add((uint64_t)(n + hub_ip_udp_header_bytes(srcAddr.ss_family)), std::memory_order_relaxed);   // Per-player Up, as on the wire

            // Timestamp inbound
            // sink-bound traffic from the matched peer. Recv-thread only,
            // one ring write under an uncontended per-peer mutex — the audio
            // thread never sees any of this. Data packets dominate (≈375/s)
            // so the occasional ping/format message in the mix is noise.
            if (matchedPeer && type == AOO_TYPE_SINK) {
                const auto readNow = std::chrono::steady_clock::now();
                matchedPeer->jstats.record(readNow);
                if (ktsNs) {
                    matchedPeer->kstats.record(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(ktsNs)));
                    // How long the datagram waited between the stack and this read: the receive thread's own lateness.
                    const int64_t lagNs = (int64_t) std::chrono::duration_cast<std::chrono::nanoseconds>(readNow.time_since_epoch()).count() - (int64_t) ktsNs;
                    if (lagNs > 0 && lagNs < 1000000000LL) {
                        const uint32_t lagUs = (uint32_t) (lagNs / 1000);
                        uint32_t cur = matchedPeer->readLagMaxUs.load(std::memory_order_relaxed);
                        while (lagUs > cur && !matchedPeer->readLagMaxUs.compare_exchange_weak(cur, lagUs, std::memory_order_relaxed)) {}
                    }
                }
            }

            if (type == AOO_TYPE_SINK) {
                // Address-verified sink isolation: a packet from peer X's address may only enter peer X's sink, or a
                // stale or duplicate stream can land in the wrong peer's sink (one player's audio audible inside
                // another's feed). Fall back to the try-every-sink loop only when the sender address matches no peer
                // (e.g. first packets racing addPeer, or a NAT rebind changing the source port mid-session), logged at
                // low rate so silent misrouting stays visible.
                if (matchedPeer) {
                    if (matchedPeer->active && matchedPeer->sink) {
                        const int32_t handled = matchedPeer->sink->handle_message(buf, (int32_t)n, epForAoo,
                                                                                  (aoo_replyfn)hub_endpoint_send_impl);
                        // Only audio the sink accepted counts. Pings and audio from a stream it does not know must leave the
                        // re-invite armed, or a player whose invite was lost sends into nothing for as long as it runs.
                        const bool isAudio = id == AOO_ID_NONE || std::strstr(buf, "/data") != nullptr;
                        if (isAudio && handled != 0)
                            matchedPeer->lastDataTicks.store(hubNowTicks(), std::memory_order_relaxed);
                        // Fast clock lock: (arrival mach time, newest seq) regression for the reference sender.
                        // Recv thread only (single writer); publishes one measured block period per 20-s window.
                        if (matchedPeer->isClockRef.load(std::memory_order_relaxed) && matchedPeer->persistentEndpoint) {
                            int32_t seq = 0; int32_t sz = (int32_t)sizeof(seq);
                            if (matchedPeer->sink->get_sourceoption(matchedPeer->persistentEndpoint, 1 /* kSbClientOurId */, aoo_opt_newest_seq, &seq, sz) > 0
                                && seq > 0 && seq != matchedPeer->arrLastSeq) {
                                const uint64_t tnow = hubNowTicks();
                                HubPeer& rp = *matchedPeer;
                                static const double tbScale = [](){ hub_tb_t tb; hub_timebase(&tb); return (double) tb.denom / (double) tb.numer; }();
                                const double nomTicks = 1e9 * ((double) mBlockSize / (double) std::max(1, mSampleRate)) * tbScale;
                                const double dtPrev = rp.arrLastT ? (double)(tnow - rp.arrLastT) : nomTicks;
                                rp.arrLastT = tnow;
                                if (rp.arrSeq0 < 0 || seq < rp.arrSeq0){ rp.arrSeq0 = seq; rp.arrT0 = (double) tnow; rp.arrSx = rp.arrSy = rp.arrSxx = rp.arrSxy = 0; rp.arrN = 0; rp.arrWinStart = tnow; }
                                // Clump filter: only packets that arrived on cadence (0.2..2 blocks after the previous one) enter
                                // the regression, so a late clump cannot skew a window; the window clock still runs.
                                if (dtPrev >= 0.2 * nomTicks && dtPrev <= 2.0 * nomTicks){
                                    const double x = (double)(seq - rp.arrSeq0), y = (double) tnow - rp.arrT0;
                                    rp.arrSx += x; rp.arrSy += y; rp.arrSxx += x * x; rp.arrSxy += x * y; rp.arrN++;
                                }
                                rp.arrLastSeq = seq;
                                static const double winTicks = [](){ hub_tb_t tb; hub_timebase(&tb); return 20e9 * (double) tb.denom / (double) tb.numer; }();   // 20-s windows
                                if ((double)(tnow - rp.arrWinStart) >= winTicks && rp.arrN >= 5000){
                                    const double den = (double) rp.arrN * rp.arrSxx - rp.arrSx * rp.arrSx;
                                    if (den > 0){
                                        const double slope = ((double) rp.arrN * rp.arrSxy - rp.arrSx * rp.arrSy) / den;   // mach ticks per source block
                                        rp.arrPeriodTicks.store(slope, std::memory_order_relaxed);
                                        rp.arrGen.fetch_add(1, std::memory_order_release);
                                    }
                                    rp.arrSeq0 = -1;   // next sample re-anchors a fresh window
                                }
                            }
                        }
                    }
                } else {
                    static std::atomic<int> unmatched_n{0};
                    int un = unmatched_n.fetch_add(1);
                    if (un < 10 || (un % 1000) == 0) {
                        char srcStr[INET6_ADDRSTRLEN] = {};
                        if (((struct sockaddr*)&srcAddr)->sa_family == AF_INET) {
                            auto* sin = (struct sockaddr_in*)&srcAddr;
                            inet_ntop(AF_INET, &sin->sin_addr, srcStr, sizeof(srcStr));
                        }
                        std::cout << "[HUB-ISOLATE] sink msg #" << un
                                  << " from UNMATCHED addr " << srcStr
                                  << " — dropped\n";
                        connLog("udp-unknown", srcStr, "", "", "audio/sink datagram from an address that is not a peer", true);   
                    }
                    // Audio and its control messages are taken only from a player's own address. Anything else is
                    // dropped here: handed to the players' sinks it could add a stream to every one of them.
                    // SB_HUB_UNMATCHED_FALLBACK=1 (test aid) brings back the old hand-over to every sink.
                    static const int legacyFallback = hub_tap_int("SB_HUB_UNMATCHED_FALLBACK", 0);
                    if (legacyFallback)
                    for (auto& peer : snap) {
                        if (!peer->active || !peer->sink) continue;

                        if (id == AOO_ID_NONE) {
                            if (peer->sink->handle_message(buf, (int32_t)n, epForAoo,
                                                          (aoo_replyfn)hub_endpoint_send_impl)) {
                                // The sink that
                                // ACCEPTED the datagram is the sender — feed its
                                // telemetry and mark it as fallback-attributed,
                                // so [HUB-JIT] can never go silent for a peer
                                // whose audio is demonstrably arriving.
                                peer->jstats.record(std::chrono::steady_clock::now());
                                peer->fallbackDispatch.fetch_add(1, std::memory_order_relaxed);
                                break;
                            }
                            continue;
                        }

                        int32_t sinkId = sinkIdForPeer(peer->id);
                        if (id == AOO_ID_WILDCARD || id == sinkId) {
                            peer->sink->handle_message(buf, (int32_t)n, epForAoo,
                                                       (aoo_replyfn)hub_endpoint_send_impl);
                            if (id != AOO_ID_WILDCARD) {
                                peer->jstats.record(std::chrono::steady_clock::now());
                                peer->fallbackDispatch.fetch_add(1, std::memory_order_relaxed);
                                break;
                            }
                        }
                    }
                }
            } else if (type == AOO_TYPE_SOURCE) {
                // Dispatch AOO_TYPE_SOURCE messages (e.g., client oursink inviting our per-feed source, or sending
                // /ping back to us) into the matching feed source. Iterate all peers' outFeeds and forward by source
                // id. Per-peer outFeedsLock still acquired here (cheap, contention only against allocateOrUpdateFeed).
                // Only a player's own address may speak to the feeds the hub sends that player.
                for (auto& peer : snap) {
                    if (!peer->active) continue;
                    if (peer.get() != matchedPeer) continue;
                    std::lock_guard<std::mutex> flock(peer->outFeedsLock);
                    for (auto& kv : peer->outFeeds) {
                        auto& feed = kv.second;
                        if (!feed || !feed->source) continue;
                        if (id == AOO_ID_WILDCARD || id == feed->hubSourceId) {
                            feed->source->handle_message(buf, (int32_t)n, epForAoo,
                                                         (aoo_replyfn)hub_endpoint_send_impl);
                            if (id != AOO_ID_WILDCARD) break;
                        }
                    }
                }

            }
        } else if (n < 0) {
            if (hub_sockerr() == EAGAIN || hub_sockerr() == EWOULDBLOCK) {
#if defined(_WIN32)
                // A sleep is at least a millisecond here, which would read the packets in clumps: wait on the
                // socket itself, so the first datagram wakes the thread.
                struct pollfd pf; pf.fd = (SOCKET) mSocket; pf.events = POLLIN; pf.revents = 0;
                ::poll(&pf, 1, 1);
#else
                std::this_thread::sleep_for(std::chrono::microseconds(500));
#endif
            } else {
                std::cerr << "[HUB] recvfrom error: " << strerror(hub_sockerr()) << "\n";
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    }

    std::cout << "[HUB] Network receive thread stopped.\n";
}

// Client event thread only (never the receive thread).
void SonobusHubServer::peerJoined(const std::string& user, const std::string& group, void* sockaddr) {
    std::cout << "[HUB] Peer joined: '" << user << "' in group '" << group << "'\n";
    int32_t newId = mNextPeerId++;
    lanLookBeforeJoin(sockaddr);
    addPeer(newId, user, sockaddr);
}
void SonobusHubServer::peerLeft(const std::string& user) {
    std::cout << "[HUB] Peer left: '" << user << "'\n";
    // One removal path: resolve the id by name under a brief shared lock, then removePeer does erase,
    // snapshot rebuild, invite purge, feed unlink (under the exclusive lock), listener join + feed
    // teardown (outside it) and the retired-snapshot GC pass.
    int32_t leavingId = -1;
    {
        std::shared_lock<std::shared_mutex> lock(mPeerMutex);
        for (auto& p : mPeers) {
            if (p && p->userName == user) { leavingId = p->id; break; }
        }
    }
    if (leavingId >= 0) {
        removePeer(leavingId);
    } else {
        std::cout << "[HUB] Peer left: '" << user << "' was not in the peer table (nothing to remove)\n";
    }
}

// Runs the AOO client (TCP signaling with the AOO server)
void SonobusHubServer::clientRunThread() {
    std::cout << "[HUB] Client run thread started.\n";
    int64_t lastForgetMs = 0;
    for (auto& e : mEarlyPeerEvents) {   // from before this thread, in order
        if (e.joined) peerJoined(e.user, e.group, &e.addr); else peerLeft(e.user);
    }
    mEarlyPeerEvents.clear();

    while (mRunning.load()) {
        if (mClient) {
            // Handle client events (peer join/leave, errors, etc.)
            if (mClient->events_available()) {
                mClient->handle_events(
                    [](void* user, const aoo_event** events, int32_t n) -> int32_t {
                        auto* self = static_cast<SonobusHubServer*>(user);

                        for (int32_t i = 0; i < n; ++i) {
                            switch (events[i]->type) {
                            case AOONET_CLIENT_PEER_JOIN_EVENT: {
                                auto* e = (aoonet_client_peer_event*)events[i];
                                if (e->result > 0) self->peerJoined(e->user, e->group, e->address);
                                break;
                            }
                            case AOONET_CLIENT_PEER_LEAVE_EVENT: {
                                auto* e = (aoonet_client_peer_event*)events[i];
                                if (e->result > 0) self->peerLeft(e->user);
                                break;
                            }
                            case AOONET_CLIENT_DISCONNECT_EVENT:
                                std::cout << "[HUB] Disconnected from server\n";
                                self->mConnected = false;
                                break;
                            case AOONET_CLIENT_ERROR_EVENT: {
                                auto* e = (aoonet_client_event*)events[i];
                                std::cerr << "[HUB] Client error: " << (e->errormsg ? e->errormsg : "unknown") << "\n";
                                break;
                            }
                            default:
                                break;
                            }
                        }
                        return 1;
                    }, this);
            }
        }

        if (mIdNotesPending.exchange(false, std::memory_order_acquire)) handlePlayerIdNotes();
        if (mChannelLimitPending.exchange(false, std::memory_order_acquire)
            || mLimitAnnouncePending.load(std::memory_order_acquire)) handleChannelLimit();
        // Once an hour: addresses of players not seen for 30 days are forgotten (control path, two small files)
        if (const int64_t nowMs = hub_now_ms(); nowMs - lastForgetMs >= 3600 * 1000) {
            lastForgetMs = nowMs;
            std::lock_guard<std::mutex> g(mRecentMutex);
            if (forgetOldAddressesLocked()) sessionsSaveLocked();
        }
        // Previous players file: written here, never on the receive path
        if (mHistoryDirty.exchange(false, std::memory_order_relaxed)) { std::lock_guard<std::mutex> g(mRecentMutex); historySaveLocked(); }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (mHistoryDirty.exchange(false, std::memory_order_relaxed)) { std::lock_guard<std::mutex> g(mRecentMutex); historySaveLocked(); }

    std::cout << "[HUB] Client run thread stopped.\n";
}

// Periodically sends outgoing data (AOO source packets and client messages)
void SonobusHubServer::sendThread() {
    // Default QoS on purpose: a USER_INTERACTIVE boost here is a priority flood (many threads, ~36k
    // sends/s) that starves a co-resident client's audio callbacks (CoreAudio ClientTimeout overloads,
    // audible noise in that client's sent feed). Only networkRecvThread is boosted.

    std::cout << "[HUB] Send thread started.\n";

    while (mRunning.load()) {
        // Send AOO client messages (TCP signaling keepalive, etc.)
        if (mClient) {
            mClient->send();
        }


        // Outbound feed source->send() happens in each per-listener thread, right after that thread's
        // source->process(). Iterating N×(N-1) feeds back-to-back here would make the wire spacing between
        // consecutive packets of any one source vary with N, which looks like clock jitter to receivers'
        // jitter buffers. The hub remains responsible for sink->send() (peer-side ACKs/pings), which is cheap.
        {
            std::shared_lock<std::shared_mutex> lock(mPeerMutex);
            for (auto& peer : mPeers) {
                if (!peer || !peer->active) continue;
                if (peer->sink) peer->sink->send();
            }
        }

        // Periodic sink re-invite. AOO sink's
        // invite is one-shot — `invitation_state.exchange(NONE)` resets on the
        // very next send. If the peer's AOO source wasn't ready when the
        // single invite landed (PEER_JOIN race, fresh-launch ordering, NAT
        // open-up timing), the source never registers our sink → silent
        // upstream forever, no recovery without manual quit+restart.
        //
        // Re-invite every 5 seconds. invite_source is idempotent — if the
        // source already has us as a sink, the duplicate /invite is harmless
        // (AOO source matches by sink-id and ignores). Cost: ~one 40-byte
        // invite packet per peer per 5s = ~8 B/s/peer wire overhead.
        // Audio-thread safe: this happens on sendThread (1ms cadence) under
        // shared_lock(mPeerMutex), same context as peer->sink->send() above.
        {
            using clk = std::chrono::steady_clock;
            static auto lastReinvite = clk::now();
            auto now = clk::now();
            if (std::chrono::duration_cast<std::chrono::seconds>(
                    now - lastReinvite).count() >= 5) {
                lastReinvite = now;
                int reinvited = 0;
                std::shared_lock<std::shared_mutex> lock(mPeerMutex);
                constexpr int32_t kSbClientOurId = 1;
                // Only re-invite a peer whose audio has stopped arriving (no inbound packet for 3 s), the case this
                // loop exists for. If a client's source has no entry for the hub, the invite lands as a brand-new
                // connection: source start, userformat re-send, layout + peer-info re-broadcast.
                static const uint64_t staleTicks = [](){ hub_tb_t tb; hub_timebase(&tb); return (uint64_t)(3e9 * (double) tb.denom / (double) tb.numer); }();
                const uint64_t nowTicks = hubNowTicks();
                for (auto& peer : mPeers) {
                    if (!peer || !peer->active || !peer->sink
                        || !peer->persistentEndpoint) continue;
                    const uint64_t last = peer->lastDataTicks.load(std::memory_order_relaxed);
                    if (last != 0 && nowTicks - last < staleTicks) continue;   // streaming fine — leave it alone
                    // A player with its send muted is not stalled, whether it streamed before or joined muted.
                    // If its invite was lost, it is re-invited as soon as it un-mutes.
                    if (peer->isSendMuted.load(std::memory_order_relaxed) != 0) continue;
                    peer->sink->invite_source(peer->persistentEndpoint,
                                              kSbClientOurId,
                                              (aoo_replyfn)hub_endpoint_send_impl);
                    ++reinvited;
                }
                if (reinvited > 0) std::cerr << "[HUB-REINVITE] fired for " << reinvited << " stalled peer(s)\n";
            }
        }

        // Dispatch per-peer sink events on this same 1 ms cadence. AOO_SOURCE_FORMAT_EVENT detection happens
        // here; any sink rebuild takes peer->sinkLock exclusively, serializing with the audio thread.
        pollPeerSinkEvents();

        // Pump per-feed source events for RTT. Off the audio thread; updates relaxed atomics read by the
        // JUCE message thread.
        pollPeerSourceEvents();

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::cout << "[HUB] Send thread stopped.\n";
}

// Paced fan-out emission (--send-pace).
// See header comment on mSendPacing for the why. Protocol per block:
//   audio thread (post-barrier): ++mPacerGen, notify; all feeds have this
//     block's packets queued in their AOO sources (lock-free audioqueues).
//   here: snapshot active peers (fixed mPeers order), drain listener i's
//     feeds at absolute deadline base + i*(0.8*blockNs/N) via mach_wait_until
//     (same primitive as the audio pump; the 20% tail is headroom so the last
//     listener's drain never collides with the next block's hand-off).
// Deadlines already passed are skipped (drain immediately): the pacer can
// lag but never accumulates. AOO source queues absorb, next round drains.
// Locking: takes the same peer->outFeedsLock + feed->lock the listener
// threads take, but only during the drain itself (µs). Slot waits happen
// outside all locks, so worst-case audio-thread contention is one drain.
// [HUB-PACE] logs show wake overshoot.
void SonobusHubServer::pacerThread() {
    hub_set_thread_name("hub-pacer");
    hub_tb_t tb;
    hub_timebase(&tb);
#if defined(__APPLE__)
    // Promote to a time-constraint thread with a small preemptible reservation: this is a deadline thread
    // doing many timed sends per block, and at USER_INITIATED it loses the CPU exactly at load peaks and
    // misses slot deadlines. One thread with a modest claim is not a priority flood.
    {
        const uint64_t blockNsRt = (uint64_t)((double)mBlockSize / (double)mSampleRate * 1.0e9);
        // Blocksize-aware computation budget. The pacer's real per-block work (N timed sends + wakes) does not
        // shrink with the period, and if the declared budget under-represents it the kernel RT-throttles the
        // thread, leaving produced blocks unemitted. Declare max(700µs, 70% of period), clamped to the period
        // so computation never exceeds constraint (thread_policy_set rejects that). preemptible stays 1.
        // For sub-millisecond blocks the 700µs floor would declare 100% of the period, so claim 60% of the
        // period instead (real per-block work at 32 ≈ 6 sendto ≈ 150-250µs).
        const uint64_t compNsRt = blockNsRt < 1000000ULL
            ? blockNsRt * 6ULL / 10ULL
            : std::min<uint64_t>(std::max<uint64_t>(700000ULL, blockNsRt * 7ULL / 10ULL), blockNsRt);
        thread_time_constraint_policy_data_t pol;
        pol.period      = (uint32_t)(blockNsRt * (uint64_t)tb.denom / (uint64_t)tb.numer);
        pol.computation = (uint32_t)(compNsRt * (uint64_t)tb.denom / (uint64_t)tb.numer);
        pol.constraint  = pol.period;
        pol.preemptible = 1;
        thread_policy_set(pthread_mach_thread_np(pthread_self()),
                          THREAD_TIME_CONSTRAINT_POLICY,
                          (thread_policy_t)&pol,
                          THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    }
#elif defined(__linux__) || defined(_WIN32)
    hub_set_fifo(2, "pacer thread");
#endif
    auto nsToTicks = [&tb](uint64_t ns) -> uint64_t {
        return ns * (uint64_t)tb.denom / (uint64_t)tb.numer;
    };
    auto ticksToNs = [&tb](uint64_t ticks) -> uint64_t {
        return ticks * (uint64_t)tb.numer / (uint64_t)tb.denom;
    };
    std::cout << "[HUB] Pacer thread started (paced fan-out "
              << (mSendPacing.load(std::memory_order_relaxed) ? "ENABLED" : "disabled")
              << ").\n";

    const uint64_t blockNs =
        (uint64_t)(1000.0 * mBlockSize / std::max(1, mSampleRate) * 1e6);

    uint64_t lastGen = 0;
    // The pacer's peer view is the published immutable PeerSnapshot (ownership rule at PeerSnapshot in the
    // header). Held as a raw pointer across blocks; re-acquired with one atomic load only when
    // mPeerListGen moved. No mutex, no vector build, no shared_ptr traffic on this time-constraint thread,
    // and this thread never owns a reference, so ~HubPeer / ~PeerSnapshot can never run here.
    const PeerSnapshot* snap = nullptr;
    uint64_t snapGen = kSnapAckNone;   // gen of `snap`; kSnapAckNone = holding nothing

    // 10-s stat window: blocks paced, worst slot-wake overshoot, collapsed slots. A slot whose deadline is
    // already past fires immediately; counting it keeps a pacer that has degenerated into bursty emission
    // visible in [HUB-PACE]. Counters are mPaceStat* atomics (printed by statsWriterThread) so this RT
    // thread does no console I/O.

    while (mRunning.load()) {
        // PARK — we touch no snapshot while
        // waiting (and we wait forever when pacing is off), so tell the GC
        // it may free anything. Re-claimed + re-synced below before any use.
        mPacerSnapAck.store(kSnapAckNone, std::memory_order_seq_cst);
        {
            std::unique_lock<std::mutex> lk(mPacerMutex);
            mPacerCv.wait(lk, [&]() {
                return mPacerGen != lastGen || !mRunning.load();
            });
            if (!mRunning.load()) break;
            lastGen = mPacerGen;
        }

        const uint64_t base = hubNowTicks();
        // CLAIM, then check the list gen.
        // Our claim (seq_cst store) precedes our gen load (seq_cst); the
        // publisher's gen bump (seq_cst) precedes the GC's ack load — so
        // either the GC sees us busy with snapGen and keeps that snapshot,
        // or we see the new gen and switch to the new snapshot. Steady
        // state: 2 uncontended atomic stores + 1 load. Nothing here can
        // block, allocate, or run a destructor.
        mPacerSnapAck.store(snapGen, std::memory_order_seq_cst);
        if (mPeerListGen.load(std::memory_order_seq_cst) != snapGen) {
            snap = mPacerSnapPtr.load(std::memory_order_acquire);
            snapGen = snap ? snap->gen : kSnapAckNone;
            mPacerSnapAck.store(snapGen, std::memory_order_release);
        }
        const int n = snap ? (int)snap->pacerPeers.size() : 0;
        if (n == 0) continue;

        // A pure percentage spread narrows the slot with every extra listener until the pacer collapses slots
        // and spins. Floor the slot at mPaceMinSlotUs, but never let the whole fan-out exceed 95% of the block
        // period (then it is simply a burst, which is what plain fan-out does).
        uint64_t slotNs = (blockNs * (uint64_t)mPaceSpreadPct.load(std::memory_order_relaxed) / 100) / (uint64_t)n;
        {
            const uint64_t minSlot = (uint64_t)mPaceMinSlotUs.load(std::memory_order_relaxed) * 1000ULL;
            if (slotNs < minSlot) slotNs = minSlot;
            const uint64_t maxSlot = (blockNs * 95 / 100) / (uint64_t)n;
            if (slotNs > maxSlot) slotNs = maxSlot;
        }

        // --pace-dither, default on: perfectly regular slots sit at a fixed phase vs each client's block
        // clock; slow clock drift walks that phase into a consistently-just-late regime for minutes at a time,
        // and the sustained late-arrival signal makes clients' auto netbuf creep up. Adding uniform random
        // [0, slotNs) to the whole schedule each block decorrelates the phase without bursts (bounded to one
        // slot). Cheap LCG: no libc rand contention.
        uint64_t ditherNs = 0;
        if (mPaceDither.load(std::memory_order_relaxed) && slotNs > 0) {
            mPacerLcg = mPacerLcg * 6364136223846793005ULL + 1442695040888963407ULL;
            ditherNs = (mPacerLcg >> 33) % slotNs;
        }
        // Read the bundle switch once per block.
        const bool bundling = mBundleEnabled.load(std::memory_order_relaxed);

        for (int i = 0; i < n; ++i) {
            if (i > 0 || ditherNs > 0) {
                const uint64_t deadline = base + nsToTicks(slotNs * (uint64_t)i + ditherNs);
                const uint64_t now = hubNowTicks();
                if (now < deadline) {
                    hubWaitUntilTicks(deadline);
                    const uint64_t after = hubNowTicks();
                    if (after > deadline) {
                        const uint64_t over = ticksToNs(after - deadline);
                        // CAS-max into the shared stat (rare path).
                        uint64_t cur = mPaceStatOvershootNsMax.load(std::memory_order_relaxed);
                        while (over > cur && !mPaceStatOvershootNsMax.compare_exchange_weak(
                                   cur, over, std::memory_order_relaxed)) {}
                    }
                } else {
                    // Deadline already passed — the
                    // slot collapses into the previous one (immediate fire,
                    // no stagger). Record it so [HUB-PACE] shows when paced
                    // emission has degenerated into a burst.
                    mPaceStatSlotsCollapsed.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // Raw pointer, pinned by the
            // snapshot claimed above (see PeerSnapshot ownership rule).
            HubPeer* const peer = snap->pacerPeers[i];
            std::lock_guard<std::mutex> ml(peer->outFeedsLock);
            // Arm this listener's bundle
            // builder for the duration of the slot. Every feed send below
            // that targets this listener is packed by hub_endpoint_send_impl;
            // flush once at slot end. Pointer set/clear only — no lock, no
            // allocation, no timing change to the slot schedule above.
            HubBundleBuilder* bb = bundling ? &peer->outBundle : nullptr;
            tlsPacerBundle = bb;
            for (auto& kv : peer->outFeeds) {
                auto& feed = kv.second;
                if (!feed || !feed->source) continue;
                std::lock_guard<std::mutex> fl(feed->lock);
                // Drain-all safety net. A single send() emits at most one audio block (source::send_data), so a missed
                // pacer pass would lose that slot's emission budget for good and clients would starve. send() returns
                // 1 while it did any work (format/data/resend/ping, see deps/aoo/lib/src/source.cpp source::send) and
                // 0 when idle, so looping while it reports work drains the whole audioqueue backlog in one pass: a
                // rate deficit becomes bounded burstiness. Bounds: the audioqueue holds ~10 ms
                // (HUB_SOURCE_BUFFERTIME_MS), dropped_ is capped to that too, and ping/format fire at most once per
                // interval. The guard is a pure safety valve against a send() that misreports work done.
                int drainGuard = 0;
                while (feed->source->send() > 0 && ++drainGuard < 256) {}
            }
            tlsPacerBundle = nullptr;
            if (bb) {
                hub_bundle_flush(bb);   // end of slot: at most one sendto for what is pending
                // fold the slot's counters into the 10s window (4 relaxed adds/slot)
                mPaceStatDatagrams.fetch_add(bb->statDatagrams, std::memory_order_relaxed);
                mPaceStatMsgs.fetch_add(bb->statMsgs, std::memory_order_relaxed);
                mPaceStatBundles.fetch_add(bb->statBundles, std::memory_order_relaxed);
                mPaceStatMsgsInBundles.fetch_add(bb->statMsgsInBundles, std::memory_order_relaxed);
                bb->statDatagrams = bb->statMsgs = bb->statBundles = bb->statMsgsInBundles = 0;
            }
        }

        // The 10-s [HUB-PACE] line is printed by statsWriterThread from these relaxed atomics, so the pacer
        // does no I/O on this time-constraint thread.
        mPaceStatBlocks.fetch_add(1, std::memory_order_relaxed);
        mPaceLastPeers.store(n, std::memory_order_relaxed);
        mPaceLastSlotNs.store(slotNs, std::memory_order_relaxed);
    }

    std::cout << "[HUB] Pacer thread stopped.\n";
}

// ─── Stage limits, kick and the listing status (control path only) ───────────────────────
void SonobusHubServer::applyStageSettings(const StageSettings& st) {
    {
        std::lock_guard<std::mutex> l(mStageMutex);
        const bool wasListed = mStage.list;
        mStage = st;
        if (mStage.list && !wasListed) { mStageListingState = 4; mStageListingText = "Checking with the stage directory..."; }
    }
    if (mStageMaxChannels.exchange(st.maxChannels, std::memory_order_relaxed) != st.maxChannels)
        mLimitAnnouncePending.store(true, std::memory_order_release);   // players on the stage learn the new limit
    aoo_sb_set_stage_max_players(st.maxPlayers);
    aoo_sb_set_stage_max_channels(st.maxChannels);
    mStageGen.fetch_add(1, std::memory_order_relaxed);
}

SonobusHubServer::StageSettings SonobusHubServer::stageSettings() const {
    std::lock_guard<std::mutex> l(mStageMutex);
    return mStage;
}

int SonobusHubServer::stageListingHold(std::string& why) const {
    if (!mStarted.load()) { why = "the hub did not start"; return 3; }
    if (mPublicUnknown.load()) { why = "the hub's public address is unknown"; return 2; }
    std::lock_guard<std::mutex> lk(mPortCheckMutex);
    if (!mPortCheckDone) { why = "waiting for the port check"; return 1; }
    if (mPortCheckBlocked) { why = mPortCheckFailed + " is closed to players outside this network"; return 2; }
    return 0;
}

void SonobusHubServer::setStageListingStatus(int state, const std::string& text) {
    std::lock_guard<std::mutex> l(mStageMutex);
    mStageListingState = state;
    mStageListingText = text;
}

// A timed removal ends by itself; the other two stay until the host lifts them (or, for UntilRestart, the hub restarts).
static bool hub_removal_over(const SonobusHubServer::RemovedPlayer& b, int64_t now) {
    return b.kind == SonobusHubServer::RemovalKind::Timed && b.untilMs <= now;
}

static std::string hub_removal_reason(const SonobusHubServer::RemovedPlayer& b, int64_t now) {
    if (b.kind != SonobusHubServer::RemovalKind::Timed) return "The host removed you from this stage.";
    const int64_t mins = std::max<int64_t>(1, (b.untilMs - now + 59999) / 60000);
    return "The host removed you from this stage. You can rejoin in " + std::to_string(mins) + (mins == 1 ? " minute." : " minutes.");
}

// A player's install id arrives after its join. One that a removal in force holds is the removed player under
// another name: it is told why and dropped, and the new name joins the removal so the next join is refused at once.
void SonobusHubServer::handlePlayerIdNotes() {
    std::vector<PlayerIdNote> notes;
    { std::lock_guard<std::mutex> il(mIdNoteMutex); notes.swap(mIdNotes); }
    for (const auto& n : notes) {
        {
            std::lock_guard<std::mutex> g(mRecentMutex);
            for (auto& h : mHistory) if (h.user == n.user) {
                if (!n.id.empty() && h.id != n.id) { h.id = n.id; mHistoryDirty.store(true, std::memory_order_relaxed); }
                if (!n.app.version.empty() && (h.appVersion != n.app.version || h.appSystem != n.app.system || h.appDaw != n.app.daw)) {
                    h.appVersion = n.app.version; h.appSystem = n.app.system; h.appDaw = n.app.daw;
                    mHistoryDirty.store(true, std::memory_order_relaxed);
                }
                break;
            }
        }
        if (mSocket >= 0 && n.addrlen > 0) sendStageLimit((const struct sockaddr*)&n.addr, n.addrlen);   // with the join's first report
        if (!n.checkId) continue;
        const int64_t now = hub_now_ms();
        std::string why, oldName, ip;
        bool savePermanent = false;
        {
            std::lock_guard<std::mutex> l(mStageMutex);
            for (auto& b : mStageBlocks) {
                if (hub_removal_over(b, now) || b.id.empty() || b.id != n.id) continue;
                why = hub_removal_reason(b, now); oldName = b.user;
                if (b.user != n.user && std::find(b.aka.begin(), b.aka.end(), n.user) == b.aka.end() && b.aka.size() < 50) {
                    b.aka.push_back(n.user);
                    savePermanent = b.kind == RemovalKind::Permanent;
                }
                break;
            }
        }
        if (why.empty()) continue;
        if (savePermanent) removedPlayersSave();
        char ipBuf[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &((const struct sockaddr_in*)&n.addr)->sin_addr, ipBuf, sizeof(ipBuf));
        connLog("join-refused", ipBuf, n.user, mGroupName, "removed by the host (same player as removed '" + oldName + "')");
        if (mSocket >= 0) {
            char rbuf[384];
            try {
                osc::OutboundPacketStream m(rbuf, sizeof(rbuf));
                m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxremoved") << why.c_str() << osc::EndMessage;
                for (int k = 0; k < 2; ++k) ::sendto(mSocket, m.Data(), m.Size(), 0, (const struct sockaddr*)&n.addr, n.addrlen);
            } catch (const osc::Exception&) {}
        }
        aoo_sb_kick_user(n.user.c_str());
    }
}

// Unseen: "/sb/hxlimit i:maxChannels" (0 = no limit). A current player refuses to send more; older ones ignore it.
void SonobusHubServer::sendStageLimit(const struct sockaddr* to, socklen_t tolen) {
    char buf[64];
    try {
        osc::OutboundPacketStream m(buf, sizeof(buf));
        m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxlimit") << (int32_t) mStageMaxChannels.load(std::memory_order_relaxed) << osc::EndMessage;
        ::sendto(mSocket, m.Data(), m.Size(), 0, to, tolen);
    } catch (const osc::Exception&) {}
}

// The same words the player uses when it refuses by itself.
static std::string hub_channel_limit_text(int limit, int sending) {
    return "This stage allows up to " + std::to_string(limit) + (limit == 1 ? " channel" : " channels") + " per player. You're sending "
         + std::to_string(sending) + ". Reduce your input channels and join again.";
}

// Client thread. Players whose stream is over the stage's channel limit are told why and disconnected; they are not
// kept out and can rejoin at once. A changed limit goes to every player.
void SonobusHubServer::handleChannelLimit() {
    struct Player { std::string user, ip; int channels = 0; struct sockaddr_storage addr {}; socklen_t addrlen = 0; };
    std::vector<Player> over, all;
    const bool announce = mLimitAnnouncePending.exchange(false, std::memory_order_acquire);
    {
        std::shared_lock<std::shared_mutex> lk(mPeerMutex);
        for (auto& p : mPeers) {
            if (!p || !p->active || p->addrlen <= 0) continue;
            Player e;
            e.user = p->userName; e.addr = p->addr; e.addrlen = (socklen_t) p->addrlen;
            e.channels = p->overLimitChannels.exchange(0, std::memory_order_relaxed);
            if (announce) all.push_back(e);
            if (e.channels <= 0) continue;
            char ipBuf[INET6_ADDRSTRLEN] = {0};
            if (p->addr.ss_family == AF_INET) inet_ntop(AF_INET, &((const struct sockaddr_in*)&p->addr)->sin_addr, ipBuf, sizeof(ipBuf));
            else if (p->addr.ss_family == AF_INET6) inet_ntop(AF_INET6, &((const struct sockaddr_in6*)&p->addr)->sin6_addr, ipBuf, sizeof(ipBuf));
            e.ip = hub_plain_ip(ipBuf);
            over.push_back(std::move(e));
        }
    }
    if (mSocket >= 0) for (const auto& p : all) sendStageLimit((const struct sockaddr*)&p.addr, p.addrlen);
    const int cap = mStageMaxChannels.load(std::memory_order_relaxed);
    for (const auto& p : over) {
        // The stream was not set up, so the player rejoins also when the limit was lifted in the meantime.
        const std::string why = cap > 0 && p.channels > cap ? hub_channel_limit_text(cap, p.channels)
                                                            : std::string("This stage's channel limit changed while you joined. Join again.");
        connLog("channel-limit", p.ip, p.user, mGroupName, "sends " + std::to_string(p.channels) + " channels, stage limit " + std::to_string(cap) + ": disconnected");
        if (mSocket >= 0) {
            char rbuf[384];
            try {   // twice: one lost datagram must not hide the reason
                osc::OutboundPacketStream m(rbuf, sizeof(rbuf));
                m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxremoved") << why.c_str() << osc::EndMessage;
                for (int k = 0; k < 2; ++k) ::sendto(mSocket, m.Data(), m.Size(), 0, (const struct sockaddr*)&p.addr, p.addrlen);
            } catch (const osc::Exception&) {}
        }
        aoo_sb_kick_user(p.user.c_str());
    }
}

// Empty unless this member's server connection came from the router (the default gateway, or the hub's own public
// address) while its audio address is another one: a player on this network who used the public address.
std::string SonobusHubServer::hairpinViaFor(const std::string& user, const std::string& peerIp) {
    if (!mRunLocalServer || advertisedLanHost().empty() || user == mHubUserName) return {};
    std::lock_guard<std::mutex> hl(mHairpinMutex);
    const auto it = mJoinIpByUser.find(user);
    if (it == mJoinIpByUser.end() || it->second.empty()) return {};
    const std::string& via = it->second;
    if (!mHairpinPublicIp.empty() && via == mHairpinPublicIp) return via;
    if (!mHairpinGatewayIp.empty() && via == mHairpinGatewayIp && !peerIp.empty() && peerIp != via) return via;
    return {};
}

// The colour a player has for this hub's run: by install id (it survives renames and rejoins), else by name. A new
// player starts at the colour its id points to and takes the next one no known player has.
int SonobusHubServer::colorPick(const std::string& id, const std::string& joinName, unsigned presentUsed) {
    std::lock_guard<std::mutex> cl(mColorMemoryMutex);
    const std::string nameKey = "name:" + joinName;
    if (!id.empty()) {
        const auto it = mColorByKey.find("id:" + id);
        if (it != mColorByKey.end()) { const int c = it->second; mColorByKey[nameKey] = c; return c; }
    } else {
        const auto it = mColorByKey.find(nameKey);
        if (it != mColorByKey.end()) return it->second;
    }
    unsigned known = presentUsed;
    for (const auto& kv : mColorByKey) if (kv.second >= 0 && kv.second < 10) known |= 1u << kv.second;
    const std::string& seed = id.empty() ? joinName : id;
    uint32_t h = 2166136261u;
    for (const unsigned char c : seed) { h ^= c; h *= 16777619u; }
    const int start = (int) (h % 10u);
    int idx = -1;
    for (int k = 0; k < 10 && idx < 0; ++k) { const int c = (start + k) % 10; if (!((known >> c) & 1u)) idx = c; }
    for (int k = 0; k < 10 && idx < 0; ++k) { const int c = (start + k) % 10; if (!((presentUsed >> c) & 1u)) idx = c; }
    if (idx < 0) idx = start;
    if (!id.empty()) mColorByKey["id:" + id] = idx;
    mColorByKey[nameKey] = idx;
    return idx;
}

void SonobusHubServer::sendColorNote(const HubPeer& to, const HubPeer& about) {
    char cbuf[256];
    try {
        osc::OutboundPacketStream m(cbuf, sizeof(cbuf));
        m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxcolor") << about.userName.c_str() << (int32_t) about.colorIndex.load(std::memory_order_relaxed) << osc::EndMessage;
        for (int k = 0; k < 2; ++k) ::sendto(mSocket, m.Data(), m.Size(), 0, (const struct sockaddr*)&to.addr, to.addrlen);
    } catch (const osc::Exception&) {}
}

// Receive thread: takes no lock; the address was copied into the player at its join.
void SonobusHubServer::sendLanHint(const struct sockaddr* to, socklen_t tolen, const std::string& lanHost) {
    // Unseen: "/sb/hxlanhost s:host i:port". A current player joins here directly from then on; older ones ignore it.
    char buf[256];
    try {
        osc::OutboundPacketStream m(buf, sizeof(buf));
        m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxlanhost") << lanHost.c_str() << (int32_t) mLocalServerPort << osc::EndMessage;
        ::sendto(mSocket, m.Data(), m.Size(), 0, to, tolen);
    } catch (const osc::Exception&) {}
}

// This computer's default gateway (IPv4 text), empty when not found. Asked once at start.
static std::string hub_default_gateway() {
    std::string gw;
#if defined(_WIN32)
    MIB_IPFORWARDROW row {};
    if (GetBestRoute(htonl(0x08080808u), 0, &row) == NO_ERROR && row.dwForwardNextHop != 0) {
        struct in_addr a {}; a.s_addr = row.dwForwardNextHop;
        char buf[INET_ADDRSTRLEN] = {0};
        if (inet_ntop(AF_INET, &a, buf, sizeof(buf))) gw = buf;
    }
#elif defined(__APPLE__)
    if (FILE* p = popen("/sbin/route -n get default 2>/dev/null", "r")) {
        char line[256];
        while (fgets(line, sizeof(line), p)) {
            const char* g = std::strstr(line, "gateway:");
            if (!g) continue;
            g += 8; while (*g == ' ' || *g == '\t') ++g;
            gw.assign(g); while (!gw.empty() && (gw.back() == '\n' || gw.back() == '\r' || gw.back() == ' ')) gw.pop_back();
        }
        pclose(p);
    }
#else
    std::ifstream f("/proc/net/route");
    std::string line;
    while (std::getline(f, line)) {
        char ifn[64]; unsigned long dest = 1, gate = 0; unsigned flags = 0;
        if (std::sscanf(line.c_str(), "%63s %lx %lx %x", ifn, &dest, &gate, &flags) != 4 || dest != 0 || !(flags & 0x2) || gate == 0) continue;
        struct in_addr a {}; a.s_addr = (in_addr_t) gate;   // the file holds it in network byte order
        char buf[INET_ADDRSTRLEN] = {0};
        if (inet_ntop(AF_INET, &a, buf, sizeof(buf))) gw = buf;
        break;
    }
#endif
    struct in_addr chk {};
    if (inet_pton(AF_INET, gw.c_str(), &chk) != 1) gw.clear();
    return gw;
}

bool SonobusHubServer::kickPlayer(const std::string& userName, int blockMinutes, RemovalKind kind) {
    if (userName.empty()) return false;
    std::string ip, id;
    bool found = false;
    struct sockaddr_storage toAddr {};
    socklen_t toLen = 0;
    {
        std::shared_lock<std::shared_mutex> lk(mPeerMutex);
        for (auto& p : mPeers) {
            if (!p || p->userName != userName) continue;
            found = true;
            { std::lock_guard<std::mutex> vl(p->verLock); id = p->clientId; }
            if (p->active && p->addrlen > 0) { std::memcpy(&toAddr, &p->addr, sizeof(toAddr)); toLen = (socklen_t) p->addrlen; }
            char ipBuf[INET6_ADDRSTRLEN] = {0};
            if (p->addr.ss_family == AF_INET) inet_ntop(AF_INET, &((const struct sockaddr_in*)&p->addr)->sin_addr, ipBuf, sizeof(ipBuf));
            else if (p->addr.ss_family == AF_INET6) inet_ntop(AF_INET6, &((const struct sockaddr_in6*)&p->addr)->sin6_addr, ipBuf, sizeof(ipBuf));
            ip = hub_plain_ip(ipBuf);
            break;
        }
    }
    if (ip.empty() || id.empty()) {   // gone: the address and the install id from the previous players list
        std::lock_guard<std::mutex> g(mRecentMutex);
        for (const auto& h : mHistory) if (h.user == userName) { if (ip.empty()) ip = hub_plain_ip(h.ip); if (id.empty()) id = h.id; break; }
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    bool savePermanent = kind == RemovalKind::Permanent;
    {
        std::lock_guard<std::mutex> l(mStageMutex);
        mStageBlocks.erase(std::remove_if(mStageBlocks.begin(), mStageBlocks.end(), [now](const RemovedPlayer& b) { return hub_removal_over(b, now); }), mStageBlocks.end());
        if (kind != RemovalKind::Timed || blockMinutes > 0) {
            RemovedPlayer e;
            e.user = userName; e.ip = ip; e.id = id; e.removedAtMs = now; e.kind = kind;
            e.untilMs = kind == RemovalKind::Timed ? now + (int64_t) blockMinutes * 60000 : 0;
            // One entry per name: a new removal replaces the old one and keeps what it knew when the player is gone.
            for (auto it = mStageBlocks.begin(); it != mStageBlocks.end();) {
                if (it->user != userName) { ++it; continue; }
                if (e.ip.empty()) e.ip = it->ip;
                if (e.id.empty()) e.id = it->id;
                if (e.id == it->id) e.aka = it->aka;
                if (it->kind == RemovalKind::Permanent) savePermanent = true;
                it = mStageBlocks.erase(it);
            }
            mStageBlocks.push_back(std::move(e));
        }
    }
    if (savePermanent) removedPlayersSave();
    connLog("kick", ip, userName, mGroupName, kind == RemovalKind::Permanent ? std::string("removed by the host, kept out permanently")
                                             : kind == RemovalKind::UntilRestart ? std::string("removed by the host, kept out until the hub restarts")
                                             : "removed by the host, kept out " + std::to_string(blockMinutes) + " min");
    // Tell the player why before the connection closes (twice: one lost datagram must not hide it). Control path only.
    if (toLen > 0 && mSocket >= 0) {
        std::string why = "The host removed you from this stage.";
        if (kind == RemovalKind::Timed && blockMinutes > 0) why += " You can rejoin in " + std::to_string(blockMinutes) + (blockMinutes == 1 ? " minute." : " minutes.");
        char rbuf[384];
        try {
            osc::OutboundPacketStream m(rbuf, sizeof(rbuf));
            m << osc::BeginMessage(SB_HXMSG_DOMAIN "/hxremoved") << why.c_str() << osc::EndMessage;
            for (int k = 0; k < 2; ++k) ::sendto(mSocket, m.Data(), m.Size(), 0, (const struct sockaddr*)&toAddr, toLen);
        } catch (const osc::Exception&) {}
    }
    aoo_sb_kick_user(userName.c_str());
    return found;
}

std::vector<SonobusHubServer::RemovedPlayer> SonobusHubServer::removedPlayers() const {
    const int64_t now = hub_now_ms();
    std::vector<RemovedPlayer> out;
    std::lock_guard<std::mutex> l(mStageMutex);
    for (auto it = mStageBlocks.rbegin(); it != mStageBlocks.rend(); ++it) if (!hub_removal_over(*it, now)) out.push_back(*it);
    return out;
}

int SonobusHubServer::removedPlayerCount() const {
    const int64_t now = hub_now_ms();
    int n = 0;
    std::lock_guard<std::mutex> l(mStageMutex);
    for (const auto& b : mStageBlocks) if (!hub_removal_over(b, now)) ++n;
    return n;
}

bool SonobusHubServer::allowBack(const std::string& userName, const std::string& ip) {
    bool found = false, wasPermanent = false;
    {
        std::lock_guard<std::mutex> l(mStageMutex);
        for (auto it = mStageBlocks.begin(); it != mStageBlocks.end();) {
            if (it->user != userName || it->ip != ip) { ++it; continue; }
            found = true;
            if (it->kind == RemovalKind::Permanent) wasPermanent = true;
            it = mStageBlocks.erase(it);
        }
    }
    if (!found) return false;
    if (wasPermanent) removedPlayersSave();
    connLog("allow-back", ip, userName, mGroupName, "allowed back by the host");
    return true;
}

// hub_removed_players.json: {"_schema":1,"removed":[{"user":"name","ip":"1.2.3.4","at":ms,"id":"hex","aka":["name"]}, ...]}
// Permanent removals only, oldest first. Written whole on every change (a rare event).
void SonobusHubServer::removedPlayersSave() {
    std::lock_guard<std::mutex> fl(mRemovedFileMutex);
    if (mRemovedFile.empty()) return;
    std::ostringstream o; o << "{\"_schema\":1,\"removed\":[\n";
    {
        std::lock_guard<std::mutex> l(mStageMutex);
        bool first = true;
        for (const auto& b : mStageBlocks) {
            if (b.kind != RemovalKind::Permanent) continue;
            o << (first ? "" : ",\n") << " {\"user\":\"" << hub_json_esc(b.user) << "\",\"ip\":\"" << hub_json_esc(b.ip) << "\",\"at\":" << b.removedAtMs;
            if (!b.id.empty()) o << ",\"id\":\"" << hub_json_esc(b.id) << "\"";
            if (!b.aka.empty()) {
                o << ",\"aka\":[";
                for (size_t i = 0; i < b.aka.size(); ++i) o << (i ? "," : "") << "\"" << hub_json_esc(b.aka[i]) << "\"";
                o << "]";
            }
            o << "}";
            first = false;
        }
    }
    o << "\n]}\n";
    const std::string tmp = mRemovedFile + ".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) {   // the data folder is made by the first settings save; make it here so a removal is never lost
#if defined(_WIN32)
        const size_t slash = mRemovedFile.find_last_of("/\\");
        if (slash != std::string::npos && slash > 0) CreateDirectoryA(mRemovedFile.substr(0, slash).c_str(), nullptr);
#else
        const size_t slash = mRemovedFile.find_last_of('/');
        if (slash != std::string::npos && slash > 0) ::mkdir(mRemovedFile.substr(0, slash).c_str(), 0755);
#endif
        f.open(tmp, std::ios::binary | std::ios::trunc);
    }
    if (f) { f << o.str(); f.close(); }
#if defined(_WIN32)
    // rename() does not replace an existing file on Windows
    const bool moved = f && MoveFileExA(tmp.c_str(), mRemovedFile.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    const bool moved = f && ::rename(tmp.c_str(), mRemovedFile.c_str()) == 0;
#endif
    if (!moved) {
        ::remove(tmp.c_str());
        std::cout << "[HUB-REMOVED] could not write " << mRemovedFile << ": permanent removals last only until the hub restarts\n";
    }
}

void SonobusHubServer::setRemovedPlayersFile(const std::string& path) {
    std::vector<RemovedPlayer> loaded;
    if (!path.empty()) {
        std::ifstream f(path, std::ios::binary);
        if (f) {
            std::stringstream ss; ss << f.rdbuf();
            std::string arr;
            for (const auto& kv : hub_json_members(ss.str())) if (kv.first == "removed") arr = kv.second;
            for (const auto& item : hub_json_items(arr)) {
                const auto m = hub_json_members(item);
                RemovedPlayer e;
                e.user = hub_json_member(m, "user"); e.ip = hub_json_member(m, "ip");
                e.removedAtMs = atoll(hub_json_member(m, "at").c_str());
                e.id = hub_clean_id(hub_json_member(m, "id"));
                for (const auto& kv : m) if (kv.first == "aka") for (const auto& a : hub_json_items(kv.second)) { const std::string n = hub_json_unquote(a); if (!n.empty()) e.aka.push_back(n); }
                e.kind = RemovalKind::Permanent;
                if (!e.user.empty() || !e.ip.empty()) loaded.push_back(std::move(e));
            }
        }
    }
    {
        std::lock_guard<std::mutex> fl(mRemovedFileMutex);
        mRemovedFile = path;
        std::lock_guard<std::mutex> l(mStageMutex);
        mStageBlocks.erase(std::remove_if(mStageBlocks.begin(), mStageBlocks.end(), [](const RemovedPlayer& b) { return b.kind == RemovalKind::Permanent; }), mStageBlocks.end());
        mStageBlocks.insert(mStageBlocks.begin(), loaded.begin(), loaded.end());
    }
    if (!loaded.empty()) std::cout << "[HUB-REMOVED] " << loaded.size() << " permanent removal(s) loaded from " << path << "\n";
}

static bool hub_ip_inside(const std::string& ip) {   // a private address, or no IPv4 at all
    struct in_addr a4 {};
    if (inet_pton(AF_INET, ip.c_str(), &a4) != 1) return true;
    const uint32_t h = ntohl(a4.s_addr);
    return (h >> 24) == 10 || (h >> 20) == 0xAC1 || (h >> 16) == 0xC0A8 || (h >> 24) == 127 || (h >> 16) == 0xA9FE;
}
// While the public address may be found any moment, a player from outside is only sent away: a refusal would end the
// player's own attempts to come back. That is so for kPublicQuietMs, and until a look made for this player has failed.
// Server thread.
bool SonobusHubServer::joinMustWait(const std::string& ip) {
    if (!mPublicUnknown.load() || hub_ip_inside(hub_plain_ip(ip))) return false;
    const int64_t now = hub_steady_ms();
    const int fails = mPublicFails.load();
    if (mPublicAskMs == 0 || now - mPublicAskMs > 600000) mPublicAskFails = fails;
    mPublicAskMs = now;
    mPublicAsked.store(true);
    return now < mPublicQuietUntilMs.load() || fails == mPublicAskFails;
}

std::string SonobusHubServer::stageJoinRefusal(const std::string& ipRaw, const std::string& user, int othersInStage) {
    const std::string ip = hub_plain_ip(ipRaw);
    // "Hub" is the name the host's own messages carry; a player with that name could speak as the host.
    if (hub_same_name(user, "Hub"))
        return "The name \"" + user + "\" is kept for the stage host. Please choose another name.";
    // Without a public address a player on the internet could only be told 127.0.0.1. Players on private
    // addresses (the hub's own network) are not affected.
    if (mPublicUnknown.load() && !hub_ip_inside(ip))
        return "This stage's hub does not know its public address yet, so players outside its network cannot connect. "
               "The host should check the hub's internet connection.";
    {
        std::lock_guard<std::mutex> hl(mHairpinMutex);
        if (mJoinIpByUser.size() > 512) mJoinIpByUser.clear();
        mJoinIpByUser[user] = hub_plain_ip(ip);
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> l(mStageMutex);
    mStageBlocks.erase(std::remove_if(mStageBlocks.begin(), mStageBlocks.end(), [now](const RemovedPlayer& b) { return hub_removal_over(b, now); }), mStageBlocks.end());
    // Players who come in through the router's own address (the public name used from inside the network) all show
    // the gateway's address, so that address alone keeps nobody out: there the name and the install id decide.
    const bool sharedAddr = !mGatewayIp.empty() && ip == mGatewayIp;
    for (const auto& b : mStageBlocks) {
        if (hub_removal_holds(b, user, std::string()) || (!sharedAddr && !b.ip.empty() && b.ip == ip)) return hub_removal_reason(b, now);
    }
    if (mStage.maxPlayers > 0 && othersInStage >= mStage.maxPlayers)
        return "This stage is full (" + std::to_string(othersInStage) + " of " + std::to_string(mStage.maxPlayers) + " players).";
    return {};
}

