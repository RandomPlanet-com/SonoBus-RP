/* Copyright (c) 2010-Now Christof Ressi, Winfried Ritsch and others. 
 * For information on usage and redistribution, and for a DISCLAIMER OF ALL
 * WARRANTIES, see the file, "LICENSE.txt," in this distribution.  */

#include "sink.hpp"
#include "aoo/aoo_utils.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Verbose per-packet/per-tick diagnostic logs are gated behind AOO_HUB_DEBUG=1.
// Off by default; the high-signal events ([AOO-FORMAT] format-negotiation,
// [AOO-DISPATCH-D] first-N dispatch results) remain because they're rare and
// load-bearing for connection setup.
static const bool kSinkDebug = []() {
    const char* v = std::getenv("AOO_HUB_DEBUG");
    return v && *v && v[0] != '0';
}();

// Conf-gated sink EVENT log — every audible-

// The taps file lives in a persistent location so it survives a reboot, see SbDataPaths.h.
// /tmp/sb_taps.conf is the last fallback.
#include <cstdio>
#include <cstdlib>
#include <string>
#include "../../../../Source/SbDataPaths.h"
static inline const char* sb_taps_path() {
    static std::string p;
    if (p.empty()) {
        // SB_TAPS_FILE pins the taps path per process. The hub sets it in main() so hub sinks
        // never read the taps of a client running on the same host.
        if (const char* forced = std::getenv("SB_TAPS_FILE"); forced && forced[0]) { p = forced; return p.c_str(); }
        for (const std::string& cand : { sbTapsPath(), sbOldTapsPath() }) {
            if (FILE* f = std::fopen(cand.c_str(), "r")) { std::fclose(f); p = cand; break; }
        }
        if (p.empty()) p = "/tmp/sb_taps.conf";
    }
    return p.c_str();
}
static inline FILE* sb_taps_fopen() { return std::fopen(sb_taps_path(), "r"); }

// Every audible-event site (recovery, drop, fade splice, governor drain) appends a
// timestamped line to SB_SINK_EVLOG (env or taps file).
#ifdef _WIN32
// No <sys/time.h>/gettimeofday on MSVC — struct timeval comes
// from winsock2.h and the wall clock from std::chrono.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <chrono>
static inline int gettimeofday(struct timeval* tv, void*)
{
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    tv->tv_sec = (long)(us / 1000000); tv->tv_usec = (long)(us % 1000000); return 0;
}
#else
#include <sys/time.h>
#endif
// Producers (audio + network threads) push fixed records into a lock-free ring; ONE background
// writer thread drains it to the file. Nothing on the audio path touches the file system.
// Ring overflow drops records and reports the count as an "evlog_dropped" line.
#include <thread>
#include <chrono>
// The sink's elapsed_time only advances when the audio callback runs, so a bunched or stalled
// callback makes on-time packets look like late arrival gaps. The gap histogram (the LAN "need")
// therefore uses a monotonic wall clock for arrivals; SB_AOO_ADAPT_WALLCLOCK=0 selects the audio clock.
// Everything else in the tracker keeps the audio clock (consistent with the tick).
static double sb_wall_seconds(){
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
namespace {
struct SbEvRec { std::atomic<uint64_t> seq{0}; long sec; int msec; const char* tag; int32_t detail; int32_t sink; int32_t src; };
// Which stream an event belongs to. Set at the source_desc entry points (any thread);
// -1 = not inside a stream. Logged as s=<sink id>:<source id>; the hub prints "evlog s=<id>" per player.
thread_local int32_t g_sbEvSink = -1;
thread_local int32_t g_sbEvSrc = -1;
constexpr uint32_t kSbEvRing = 16384;   // power of two
SbEvRec g_sbEvRing[kSbEvRing];
std::atomic<uint64_t> g_sbEvHead{0};        // next index to claim (producers)
std::atomic<uint64_t> g_sbEvDropped{0};
std::atomic<int> g_sbEvState{0};            // 0 = unresolved, 1 = enabled, 2 = disabled
FILE* g_sbEvFile = nullptr;
std::string g_sbEvPath;   // Kept for rotation
// Rotate the evlog at 32 MB: <path>.1 keeps the previous slice, older is dropped. Writer thread only.
constexpr long kSbEvRotateBytes = 32L * 1024 * 1024;
void sb_evlog_rotate_if_needed(){
    if (!g_sbEvFile || g_sbEvPath.empty()) return;
    long pos = ftell(g_sbEvFile);
    if (pos < kSbEvRotateBytes) return;
    fclose(g_sbEvFile); g_sbEvFile = nullptr;
    const std::string old = g_sbEvPath + ".1";
    std::remove(old.c_str());
    std::rename(g_sbEvPath.c_str(), old.c_str());
    g_sbEvFile = fopen(g_sbEvPath.c_str(), "a");
    if (g_sbEvFile) { struct timeval tv; gettimeofday(&tv, nullptr); fprintf(g_sbEvFile, "%ld.%03d evlog_rotated %ld\n", (long)tv.tv_sec, (int)(tv.tv_usec/1000), pos); }
}
void sb_evlog_writer(){
    uint64_t next = 0;
    uint64_t lastDropReport = 0;
    for (;;){
        if (!g_sbEvFile) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; }
        bool wrote = false;
        for (int n = 0; n < 4096; ++n){
            SbEvRec& r = g_sbEvRing[next & (kSbEvRing - 1)];
            if (r.seq.load(std::memory_order_acquire) != next + 1) break;   // not yet published
            if (r.sink >= 0) fprintf(g_sbEvFile, "%ld.%03d %s %d s=%d:%d\n", r.sec, r.msec, r.tag, r.detail, r.sink, r.src);
            else             fprintf(g_sbEvFile, "%ld.%03d %s %d\n", r.sec, r.msec, r.tag, r.detail);
            ++next; wrote = true;
        }
        const uint64_t d = g_sbEvDropped.load(std::memory_order_relaxed);
        if (d != lastDropReport){
            struct timeval tv; gettimeofday(&tv, nullptr);
            fprintf(g_sbEvFile, "%ld.%03d evlog_dropped %lld\n", (long)tv.tv_sec, (int)(tv.tv_usec/1000), (long long)(d - lastDropReport));
            lastDropReport = d; wrote = true;
        }
        if (wrote) { fflush(g_sbEvFile); sb_evlog_rotate_if_needed(); }
        std::this_thread::sleep_for(std::chrono::milliseconds(wrote ? 20 : 100));
    }
}
} // namespace
static void sink_evlog(const char* tag, int32_t detail){
    int st = g_sbEvState.load(std::memory_order_acquire);
    if (st == 0){
        // First call per process (setup time, not steady-state audio): resolve the path,
        // open the file, start the writer.
        const char* p = getenv("SB_SINK_EVLOG");
        char pathbuf[256] = {0};
        if (!p){
            FILE* cf = sb_taps_fopen();
            if (cf){
                char line[256];
                while (fgets(line, sizeof(line), cf)){
                    if (!strncmp(line, "SB_SINK_EVLOG=", 14)){
                        strncpy(pathbuf, line + 14, sizeof(pathbuf) - 1);
                        char* nl = strchr(pathbuf, '\n'); if (nl) *nl = 0;
                        p = pathbuf;
                        break;
                    }
                }
                fclose(cf);
            }
        }
        g_sbEvFile = p && *p ? fopen(p, "a") : nullptr;
        if (g_sbEvFile) g_sbEvPath = p;   // For rotation
        int expected = 0;
        if (g_sbEvFile){
            if (g_sbEvState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)){
                std::thread(sb_evlog_writer).detach();
            }
        } else {
            g_sbEvState.compare_exchange_strong(expected, 2, std::memory_order_acq_rel);
        }
        st = g_sbEvState.load(std::memory_order_acquire);
    }
    if (st != 1) return;
    struct timeval tv; gettimeofday(&tv, nullptr);
    const uint64_t idx = g_sbEvHead.fetch_add(1, std::memory_order_acq_rel);
    SbEvRec& r = g_sbEvRing[idx & (kSbEvRing - 1)];
    // Overflow guard: the slot is still unread if its seq is not the previous lap's.
    // (seq == idx+1-kSbEvRing means the writer consumed it; 0 = never used.)
    const uint64_t have = r.seq.load(std::memory_order_acquire);
    if (idx >= kSbEvRing && have != idx + 1 - kSbEvRing){ g_sbEvDropped.fetch_add(1, std::memory_order_relaxed); return; }
    r.sec = (long)tv.tv_sec; r.msec = (int)(tv.tv_usec/1000); r.tag = tag; r.detail = detail; r.sink = g_sbEvSink; r.src = g_sbEvSrc;
    r.seq.store(idx + 1, std::memory_order_release);
}

// ONE reader for integer taps: env first, then the taps file (open()-launched GUI apps have
// no env). Returns 'def' when unset; *set (optional) reports whether a value was found. Call sites
// cache the result in function statics (read once per process); rebuild/setup time only, never
// on the audio thread, never on the per-packet path.
static int32_t sink_tap_int(const char* name, int32_t def, bool* set){
    if (set) *set = false;
    const char* e = getenv(name);
    if (e && *e){
        if (set) *set = true;
        return atoi(e);
    }
    const size_t n = strlen(name);
    FILE* cf = sb_taps_fopen();
    if (cf){
        char line[256];
        while (fgets(line, sizeof(line), cf)){
            if (!strncmp(line, name, n) && line[n] == '='){
                if (set) *set = true;
                def = atoi(line + n + 1);
                break;
            }
        }
        fclose(cf);
    }
    return def;
}

// 1 in the hub (it sets SB_HUB_SINKS in its own process before its first sink), 0 in a player: the default of
// the changes that are for the hub's sinks. Their own switches still decide when set.
static int32_t sink_hub_default(){
    const char* e = getenv("SB_HUB_SINKS");
    return (e && *e && atoi(e) > 0) ? 1 : 0;
}

// SB_AOO_RESAMP_FLAT=0: the drift resampler table uses Kaiser beta 8 / cutoff 0.92 instead of the flat shape.
// Read once, when the table is built at setup time.
extern "C" int32_t aoo_sb_resamp_flat_on(){
    static const int32_t v = sink_tap_int("SB_AOO_RESAMP_FLAT", 1, nullptr);
    return v;
}
// SB_AOO_LATE_RESYNC=0: after the buffer ran dry, refill with silence up to the target at once.
static int32_t late_resync_on(){
    static const int32_t v = sink_tap_int("SB_AOO_LATE_RESYNC", 1, nullptr);
    return v;
}
// SB_AOO_GATE_TIME=0: the resume after a dry spell waits for one callback without a jump in arrivals, whatever the
// length of a callback.
static int32_t gate_time_on(){
    static const int32_t v = sink_tap_int("SB_AOO_GATE_TIME", 1, nullptr);
    return v;
}
// SB_AOO_LOSS_FILL=0: a lost block gets the pitch-period PLC instead of the loss fill, and a block is given up as
// soon as a newer one is here.
extern "C" int32_t aoo_sb_loss_fill_on(){
    static const int32_t v = sink_tap_int("SB_AOO_LOSS_FILL", 1, nullptr);
    return v;
}
// SB_HOLD_LATENESS=1: the depth is sized from how late blocks arrive against their schedule, not from the gaps
// between arrivals. 2 = measure and log only.
static int32_t hold_lateness_mode(){
    static const int32_t v = sink_tap_int("SB_HOLD_LATENESS", 0, nullptr);
    return v;
}
static bool hold_lateness_on(){ return hold_lateness_mode() == 1; }
// SB_AOO_ISO_INPLACE=0: every change of an iso sink's depth rebuilds its queues.
static int32_t iso_inplace_on(){
    static const int32_t v = sink_tap_int("SB_AOO_ISO_INPLACE", 1, nullptr);
    return v;
}
// SB_AOO_GOV_ARM_BLOCKS=<n> overrides the governor's arm band (-1 = not set).
static int32_t gov_arm_override(){
    static const int32_t v = sink_tap_int("SB_AOO_GOV_ARM_BLOCKS", -1, nullptr);
    return v;
}
// Arm band for target depth T.
static int32_t gov_arm_for(int32_t T, bool v4, bool adaptive){
    int32_t arm = v4 ? std::max<int32_t>(2, (T + 1) / 2) : 2;
    if (adaptive) arm = 2;   // the adaptive sink owns its depth; the skew bleeder stays tight
    if (gov_arm_override() >= 1) arm = std::min<int32_t>(gov_arm_override(), std::max<int32_t>(1, T));
    return arm;
}

// Fast recovery after a rough patch (default on). Read once per process, first from the network thread.
static bool adapt_fast_recover(){
    static const bool on = sink_tap_int("SB_AOO_ADAPT_FAST_RECOVER", 1, nullptr) != 0;
    return on;
}
// The same on the LAN profile, where the wait is short (SB_AOO_ADAPT_LAN_FAST=0 keeps the slow release only).
static bool adapt_lan_fast(){
    static const bool on = sink_tap_int("SB_AOO_ADAPT_LAN_FAST", 1, nullptr) != 0;
    return on;
}
// SB_AOO_ADAPT_GLIDE_PPM: speed-up used to play out excess depth without a splice (default 10000 = 1 %; 0 = splice).
static double adapt_glide_max(){
    static const double g = std::max<int32_t>(0, std::min<int32_t>(30000, sink_tap_int("SB_AOO_ADAPT_GLIDE_PPM", 10000, nullptr))) * 1e-6;
    return g;
}
// SB_AOO_GROW_GLIDE=1: a depth that grows by up to about 10 ms is reached by playing slightly slower (at most the
// glide speed above) instead of inserting blocks without sound. Default 0: the refill.
static bool grow_glide_on(){
    static const bool on = sink_tap_int("SB_AOO_GROW_GLIDE", 0, nullptr) != 0;
    return on;
}
// SB_AOO_RO_FAST=0: the period search of the ring-out runs frame by frame (ro_find_period_ref).
static bool ro_fast(){
    static const bool on = sink_tap_int("SB_AOO_RO_FAST", 1, nullptr) != 0;
    return on;
}

/*//////////////////// aoo_sink /////////////////////*/

aoo_sink * aoo_sink_new(int32_t id) {
    return new aoo::sink(id);
}

void aoo_sink_free(aoo_sink *sink) {
    // cast to correct type because base class
    // has no virtual destructor!
    delete static_cast<aoo::sink *>(sink);
}

int32_t aoo_sink_setup(aoo_sink *sink, int32_t samplerate,
                       int32_t blocksize, int32_t nchannels) {
    return sink->setup(samplerate, blocksize, nchannels);
}

int32_t aoo::sink::setup(int32_t samplerate,
                         int32_t blocksize, int32_t nchannels){
    if (samplerate > 0 && blocksize > 0 && nchannels > 0)
    {
        nchannels_ = nchannels;
        samplerate_ = samplerate;
        blocksize_ = blocksize;

        // Room for a callback of up to 8192 frames, so that process() does not allocate when the host hands over
        // more frames than this set-up was made for (see process()).
        buffer_.reserve((size_t) std::max<int32_t>(blocksize_, 8192) * (size_t) nchannels_);
        buffer_.resize((size_t) blocksize_ * (size_t) nchannels_);

        // reset timer + time DLL filter
        timer_.setup(samplerate_, blocksize_);

        // don't need to lock
        update_sources();

        return 1;
    }
    return 0;
}

int32_t aoo_sink_invite_source(aoo_sink *sink, void *endpoint,
                              int32_t id, aoo_replyfn fn)
{
    return sink->invite_source(endpoint, id, fn);
}

int32_t aoo::sink::invite_source(void *endpoint, int32_t id, aoo_replyfn fn){
    // try to find existing source
    auto src = find_source(endpoint, id);
    if (!src){
        // discard data message, add source and request format!
        sources_.emplace_front(endpoint, fn, id, 0);
        src = &sources_.front();
        src->set_protocol_flags(protocol_flags_);
    }
    src->request_invite();

    return 1;
}

int32_t aoo_sink_uninvite_source(aoo_sink *sink, void *endpoint,
                                int32_t id, aoo_replyfn fn)
{
    return sink->uninvite_source(endpoint, id, fn);
}

int32_t aoo::sink::uninvite_source(void *endpoint, int32_t id, aoo_replyfn fn){
    // try to find existing source
    auto src = find_source(endpoint, id);
    if (src){
        src->request_uninvite();
        return 1;
    } else {
        return 0;
    }
}

int32_t aoo_sink_uninvite_all(aoo_sink *sink){
    return sink->uninvite_all();
}

int32_t aoo::sink::uninvite_all(){
    for (auto& src : sources_){
        src.request_uninvite();
    }
    return 1;
}

int32_t aoo::sink::request_source_codec_change(void *endpoint, int32_t id, aoo_format & f)
{
    auto src = find_source(endpoint, id);
    if (src){
        src->request_codec_change(f);
        return 1;
    } else {
        return 0;
    }
}

// See isink::request_source_format.
int32_t aoo::sink::request_source_format(void *endpoint, int32_t id)
{
    auto src = find_source(endpoint, id);
    if (src){
        src->request_format();
        return 1;
    } else {
        return 0;
    }
}


// Per-reason counters for every streamstate_.add_lost site,
// process-wide, read by the client's 30-s [SB-DROPS] log. 0 recovery_dropped  1 underrun_recovery  2 skim  3 overflow_flush(nqueued)
// 4 skipped_range  5 drop_unresent  6 outdated_pop. Relaxed atomics, no locks, audio-thread safe.
static std::atomic<uint64_t> g_sbLostSite[8];
extern "C" void aoo_sb_lost_sites(uint64_t* out, int n){ for (int k = 0; k < n && k < 8; ++k) out[k] = g_sbLostSite[k].load(std::memory_order_relaxed); }

namespace aoo {

template<typename T>
T& as(void *p){
    return *reinterpret_cast<T *>(p);
}

} // aoo

#define CHECKARG(type) assert(size == sizeof(type))

int32_t aoo_sink_set_option(aoo_sink *sink, int32_t opt, void *p, int32_t size)
{
    return sink->set_option(opt, p, size);
}

int32_t aoo::sink::set_option(int32_t opt, void *ptr, int32_t size)
{
    switch (opt){
    // id
    case aoo_opt_id:
    {
        CHECKARG(int32_t);
        auto newid = as<int32_t>(ptr);
        if (id_.exchange(newid) != newid){
            // LATER think of a way to safely clear source list
            update_sources();
            timer_.reset();
        }
        break;
    }
    // reset
    case aoo_opt_reset:
        update_sources();
        // reset time DLL
        timer_.reset();
        break;
    // buffer size
    case aoo_opt_buffersize:
    {
        CHECKARG(int32_t);
        auto bufsize = std::max<int32_t>(0, as<int32_t>(ptr));
        if (bufsize != buffersize_){
            // In LAN-isochronous mode (SB_AOO_ISO_BLOCKS>0) the depth is fixed in blocks by do_update(); a ms
            // change would only rebuild the queues (allocations under the writer lock + silence re-prime).
            // Accept the FIRST value (so do_update runs once with a sane ms) and ignore all later changes.
            static const int32_t iso_tap = sink_tap_int("SB_AOO_ISO_BLOCKS", 0, nullptr);
            // Same rule for the WAN adaptive sink (depth owned by adapt_retarget)
            if ((iso_tap > 0 || iso_blocks_.load(std::memory_order_relaxed) > 0
                 || adapt_.load(std::memory_order_relaxed) > 0) && buffersize_ > 0){
                break;
            }
            buffersize_ = bufsize;
            update_sources();
        }
        break;
    }
    // Per-sink LAN-isochronous depth (blocks). Idempotent;
    // a real change rebuilds the source queues ONCE.
    case aoo_opt_iso_blocks:
    {
        CHECKARG(int32_t);
        auto n = std::max<int32_t>(0, as<int32_t>(ptr));
        if (n != iso_blocks_.load(std::memory_order_relaxed)){
            const int32_t old = iso_blocks_.exchange(n, std::memory_order_relaxed);
            // A running iso sink whose queues were sized for the new depth takes it in place: each source picks it
            // up on its next packet. Anything else rebuilds the queues.
            if (!(iso_inplace_on() && old > 0 && n > 0 && n <= iso_max_blocks_.load(std::memory_order_relaxed))){
                update_sources();
            }
        }
        break;
    }
    case aoo_opt_iso_max_blocks:
    {
        CHECKARG(int32_t);
        auto n = std::max<int32_t>(0, as<int32_t>(ptr));
        if (n != iso_max_blocks_.exchange(n, std::memory_order_relaxed) && iso_blocks_.load(std::memory_order_relaxed) > 0){
            update_sources();
        }
        break;
    }
    // Per-sink WAN adaptive depth (0/1). Idempotent; a real
    // change rebuilds the source queues ONCE (capacity sized for the max depth).
    case aoo_opt_adapt:
    {
        CHECKARG(int32_t);
        auto n = std::max<int32_t>(0, std::min<int32_t>(2, as<int32_t>(ptr)));   // 1 = WAN profile, 2 = LAN profile
        if (n != adapt_.load(std::memory_order_relaxed)){
            adapt_.store(n, std::memory_order_relaxed);
            update_sources();
        }
        break;
    }
    // dynamic resampling
    case aoo_opt_dynamic_resampling:
        CHECKARG(int32_t);
        dynamic_resampling_ = std::max<int32_t>(0, as<int32_t>(ptr));
        if (kSinkDebug) fprintf(stderr, "[AOO-DYNRES] sink id=%d dynamic_resampling <- %d\n", (int) id(), (int) dynamic_resampling_.load());
        break;
    // timefilter bandwidth
    case aoo_opt_timefilter_bandwidth:
        CHECKARG(float);
        bandwidth_ = std::max<double>(0, std::min<double>(1, as<float>(ptr)));
        timer_.reset(); // will update time DLL and reset timer
        break;
    // packetsize
    case aoo_opt_packetsize:
    {
        CHECKARG(int32_t);
        const int32_t minpacketsize = 64;
        auto packetsize = as<int32_t>(ptr);
        if (packetsize < minpacketsize){
            LOG_WARNING("packet size too small! setting to " << minpacketsize);
            packetsize_ = minpacketsize;
        } else if (packetsize > AOO_MAXPACKETSIZE){
            LOG_WARNING("packet size too large! setting to " << AOO_MAXPACKETSIZE);
            packetsize_ = AOO_MAXPACKETSIZE;
        } else {
            packetsize_ = packetsize;
        }
        break;
    }
    // resend limit
    case aoo_opt_resend_limit:
        CHECKARG(int32_t);
        resend_limit_ = std::max<int32_t>(0, as<int32_t>(ptr));
        break;
    // resend interval
    case aoo_opt_resend_interval:
        CHECKARG(int32_t);
        resend_interval_ = std::max<int32_t>(0, as<int32_t>(ptr)) * 0.001;
        break;
    // resend maxnumframes
    case aoo_opt_resend_maxnumframes:
        CHECKARG(int32_t);
        resend_maxnumframes_ = std::max<int32_t>(1, as<int32_t>(ptr));
        break;
    // buffer size
    case aoo_opt_protocol_flags:
        CHECKARG(int32_t);
        protocol_flags_ = as<int32_t>(ptr) & 0xff;
        break;
    // unknown
    default:
        LOG_WARNING("aoo_sink: unsupported option " << opt);
        return 0;
    }
    return 1;
}

int32_t aoo_sink_get_option(aoo_sink *sink, int32_t opt, void *p, int32_t size)
{
    return sink->get_option(opt, p, size);
}

int32_t aoo::sink::get_option(int32_t opt, void *ptr, int32_t size)
{
    switch (opt){
    // id
    case aoo_opt_id:
        as<int32_t>(ptr) = id();
        break;
    // buffer size
    case aoo_opt_buffersize:
        CHECKARG(int32_t);
        as<int32_t>(ptr) = buffersize_;
        break;
    // timefilter bandwidth
    case aoo_opt_timefilter_bandwidth:
        CHECKARG(float);
        as<float>(ptr) = bandwidth_;
        break;
    // resend packetsize
    case aoo_opt_packetsize:
        CHECKARG(int32_t);
        as<int32_t>(ptr) = packetsize_;
        break;
    // resend limit
    case aoo_opt_resend_limit:
        CHECKARG(int32_t);
        as<int32_t>(ptr) = resend_limit_;
        break;
    // resend interval
    case aoo_opt_resend_interval:
        CHECKARG(int32_t);
        as<int32_t>(ptr) = resend_interval_ * 1000;
        break;
    // resend maxnumframes
    case aoo_opt_resend_maxnumframes:
        CHECKARG(int32_t);
        as<int32_t>(ptr) = resend_maxnumframes_;
        break;
    case aoo_opt_protocol_flags:
        CHECKARG(int32_t);
        as<int32_t>(ptr) = protocol_flags_;
        break;
    // unknown
    default:
        LOG_WARNING("aoo_sink: unsupported option " << opt);
        return 0;
    }
    return 1;
}

int32_t aoo_sink_set_sourceoption(aoo_sink *sink, void *endpoint, int32_t id,
                              int32_t opt, void *p, int32_t size)
{
    return sink->set_sourceoption(endpoint, id, opt, p, size);
}

int32_t aoo::sink::set_sourceoption(void *endpoint, int32_t id,
                                   int32_t opt, void *ptr, int32_t size)
{
    auto src = find_source(endpoint, id);
    if (src){
        switch (opt){
        // reset
        case aoo_opt_reset:
            src->update(*this);
            break;
        // unsupported
        default:
            LOG_WARNING("aoo_sink: unsupported source option " << opt);
            return 0;
        }
        return 1;
    } else {
        return 0;
    }
}

int32_t aoo_sink_get_sourceoption(aoo_sink *sink, void *endpoint, int32_t id,
                              int32_t opt, void *p, int32_t size)
{
    return sink->get_sourceoption(endpoint, id, opt, p, size);
}

int32_t aoo::sink::get_sourceoption(void *endpoint, int32_t id,
                              int32_t opt, void *p, int32_t size)
{
    auto src = find_source(endpoint, id);
    if (src){
        switch (opt){
        // format
        case aoo_opt_format:
            CHECKARG(aoo_format_storage);
            return src->get_format(as<aoo_format_storage>(p));
        case aoo_opt_resampler_backlog:
            CHECKARG(float);
            return src->get_resampler_backlog(as<float>(p));
        case aoo_opt_buffer_fill_ratio:
            CHECKARG(float);
            return src->get_buffer_fill_ratio(as<float>(p));
        case aoo_opt_userformat:
            return src->get_userformat(static_cast<char*>(p), size);
        case aoo_opt_newest_seq:   // Sender's clock in blocks (read-only)
            CHECKARG(int32_t);
            as<int32_t>(p) = src->get_newest_seq();
            return 1;
        case aoo_opt_depth_blocks:   // Current receive depth target in blocks (read-only)
            CHECKARG(int32_t);
            as<int32_t>(p) = src->get_depth_blocks();
            return 1;
        case aoo_opt_rx_underruns:   // (read-only)
            CHECKARG(int32_t);
            as<int32_t>(p) = src->get_rx_underruns();
            return 1;
        case aoo_opt_protocol_flags:   // The flags this source announced in its format version
            CHECKARG(int32_t);
            as<int32_t>(p) = src->protocol_flags();
            return 1;
        case aoo_opt_rx_bytes:         // Wire bytes received on this stream (wraps at 2^32)
            CHECKARG(int32_t);
            as<int32_t>(p) = (int32_t)(uint32_t) src->rx_bytes_.load(std::memory_order_relaxed);
            return 1;
        case aoo_opt_rx_payload_bytes:   // Audio payload bytes only (wraps at 2^32)
            CHECKARG(int32_t);
            as<int32_t>(p) = (int32_t)(uint32_t) src->rx_payload_bytes_.load(std::memory_order_relaxed);
            return 1;
        case aoo_opt_adapt_events:   // Adaptive-depth decisions since `since`
            CHECKARG(aoo_adapt_events);
            src->adapt_events(as<aoo_adapt_events>(p));
            return 1;
        case aoo_opt_rx_pops:        // (read-only)
            CHECKARG(int32_t);
            as<int32_t>(p) = src->get_rx_pops();
            return 1;
        case aoo_opt_late_window:    // (read-only)
            CHECKARG(aoo_late_window);
            src->late_window(as<aoo_late_window>(p));
            return 1;
        // unsupported
        default:
            LOG_WARNING("aoo_sink: unsupported source option " << opt);
            return 0;
        }
        return 1;
    } else {
        return 0;
    }
}

int32_t aoo_sink_handle_message(aoo_sink *sink, const char *data, int32_t n,
                                void *src, aoo_replyfn fn) {
    return sink->handle_message(data, n, src, fn);
}

int32_t aoo::sink::handle_message(const char *data, int32_t n,
                                  void *endpoint, aoo_replyfn fn) {
    try {
        osc::ReceivedPacket packet(data, n);
        osc::ReceivedMessage msg(packet);

        if (samplerate_ == 0){
            return 0; // not setup yet
        }

        int32_t type, sinkid;
        auto onset = aoo_parse_pattern(data, n, &type, &sinkid);
        if (!onset){
            LOG_WARNING("not an AoO message!");
            return 0;
        }
        
        if (type != AOO_TYPE_SINK){
            LOG_WARNING("not a sink message!");
            return 0;
        }
        if (sinkid == AOO_ID_NONE) {
            // special case, this is a be a compact data message
            // use the salt to see if it matches the current salt for us
            // using salt as unique token instead of dealing with a long OSC message and arguments
            auto it = msg.ArgumentsBegin();
            //auto id = (it++)->AsInt32();
            auto salt = (it++)->AsInt32();
            auto src = find_source_by_salt(endpoint, salt);
            if (src){
                static int cd_ok_logged = 0;
                if (cd_ok_logged < 5) {
                    fprintf(stderr, "[AOO-DISPATCH-D] OK ep=%p salt=0x%x (sample %d)\n",
                            endpoint, (unsigned)salt, ++cd_ok_logged);
                }
                return handle_compact_data_message(endpoint, fn, msg, n);
            }
            else {
                static int cd_drop_logged = 0;
                if (cd_drop_logged < 8) {
                    fprintf(stderr, "[AOO-DISPATCH-D] DROP ep=%p salt=0x%x (sources_=%d) (sample %d)\n",
                            endpoint, (unsigned)salt, (int)sources_.size(), ++cd_drop_logged);
                    for (auto& s : sources_) {
                        fprintf(stderr, "    existing src: ep=%p id=%d salt=0x%x\n",
                                s.endpoint(), s.id(), (unsigned)s.get_current_salt());
                    }
                }
                // The short form names its stream only by a tag. A stream of this sender that stands still here
                // may be the one this packet belongs to, with its format message lost: ask for the format again.
                // Latency: none; this is the path of a packet that is thrown away.
                static const bool ask = sink_tap_int("SB_AOO_SHORT_ASK", 1, nullptr) != 0;   // 0 = never ask (test)
                if (ask) {
                    const int64_t now_ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    for (auto& s : sources_) {
                        if (s.endpoint() == endpoint) s.ask_format_if_stalled(now_ms);
                    }
                }
                return 0;
            }
        }
        if (sinkid != id() && sinkid != AOO_ID_WILDCARD){
            LOG_WARNING("wrong sink ID!");
            return 0;
        }

        auto pattern = msg.AddressPattern() + onset;
        if (!strcmp(pattern, AOO_MSG_FORMAT)){
            return handle_format_message(endpoint, fn, msg);
        } else if (!strcmp(pattern, AOO_MSG_DATA)){
            return handle_data_message(endpoint, fn, msg, n);
        } else if (!strcmp(pattern, AOO_MSG_PING)){
            return handle_ping_message(endpoint, fn, msg);
        } else {
            LOG_WARNING("unknown message " << pattern);
        }
    } catch (const std::exception& e){   // also a failed allocation: a bad packet never takes the program down
        LOG_ERROR("aoo_sink: exception in handle_message: " << e.what());
    }
    return 0;
}

int32_t aoo_sink_send(aoo_sink *sink){
    return sink->send();
}

int32_t aoo::sink::send(){
    bool didsomething = false;
    for (auto& s: sources_){
        if (s.send(*this)){
            didsomething = true;
        }
    }
    return didsomething;
}

int32_t aoo_sink_process(aoo_sink *sink, aoo_sample **data,
                         int32_t nsamples, uint64_t t) {
    return sink->process(data, nsamples, t);
}

#define AOO_MAXNUMEVENTS 256

int32_t aoo::sink::process(aoo_sample **data, int32_t nsampframes, uint64_t t){
    // we need to respect the nframes passed in here, which may be smaller than
    // the blocksize (the host may be splitting the processing, etc)
    // ... or LARGER: a plugin host hands over more frames than the sink was set up for (a track that goes from
    // the small buffer to the big one) before anyone can call setup() again. The channels then lie nsampframes
    // apart in buffer_, not blocksize_ apart: with the old spacing the last channel was written, and every
    // channel copied out, past the end of buffer_. Growing it here is rare (the first such callback only), does
    // not allocate up to 8192 frames (setup() reserved that) and is safe: setup() and process() never run at the
    // same time (the caller's lock).
    const int32_t stride = std::max(blocksize_, nsampframes);
    const size_t used = (size_t) stride * (size_t) std::max<int32_t>(nchannels_, 0);
    if (buffer_.size() < used){
        buffer_.resize(used);
    }
    std::fill(buffer_.begin(), buffer_.begin() + (std::ptrdiff_t) used, 0);

    bool didsomething = false;

    // update time DLL filter
    // TODO deal with when we are called with less than the blocksize for this
    double error;
    auto state = timer_.update(t, error);
    
   
    if (state == timer::state::reset){
        LOG_DEBUG("setup time DLL filter for sink");
        dll_.setup(samplerate_, blocksize_, bandwidth_, 0);
    } else if (state == timer::state::error){
        // recover sources
        for (auto& s : sources_){
            s.request_recover();
        }
        timer_.reset();
    } else {
        auto elapsed = timer_.get_elapsed();
        dll_.update(elapsed);
    #if AOO_DEBUG_DLL
        DO_LOG("time elapsed: " << elapsed << ", period: " << dll_.period()
               << ", samplerate: " << dll_.samplerate());
    #endif
    }

    // if the DLL samplerate is any more than +/- 10% of our nominal, we'll ignore it
    // some shenanigans are going on
    bool ignoredll = !dynamic_resampling_.load();
    if (!ignoredll && fabs(dll_.samplerate() - ((double)samplerate_)) > 0.1*samplerate_) {
        ignoredll = true;
    }
    ignore_dll_ = ignoredll;
    
    // the mutex is uncontended most of the time, but LATER we might replace
    // this with a lockless and/or waitfree solution
    int alive = 0;
    int produced = 0;
    for (auto& src : sources_){
        if (src.process(*this, buffer_.data(), stride, nsampframes)){
            didsomething = true;
            produced++;
        }
        alive++;
    }

    if (kSinkDebug) {
        static std::atomic<uint64_t> proc_n{0};
        uint64_t n = proc_n.fetch_add(1);
        if ((n & 0xFF) == 0) {  // every 256 process() calls (~0.7 sec at 375/s)
            float peak = 0.0f;
            for (auto v : buffer_) {
                float a = std::fabs(v);
                if (a > peak) peak = a;
            }
            std::cerr << "[SINK-PROCESS #" << n << "] sink=" << (void*)this
                      << " sources=" << alive
                      << " produced=" << produced
                      << " nsampframes=" << nsampframes
                      << " buffer_peak=" << peak
                      << " didsomething=" << didsomething << "\n";
            int idx = 0;
            for (auto& src : sources_) {
                std::cerr << "  [SD-STATE] idx=" << idx
                          << " sd=" << (void*)&src
                          << " id=" << src.id()
                          << " salt=0x" << std::hex << src.get_current_salt() << std::dec
                          << "\n";
                idx++;
            }
        }
    }

    if (didsomething){
    #if AOO_CLIP_OUTPUT
        for (auto it = buffer_.begin(); it != buffer_.begin() + (std::ptrdiff_t) used; ++it){
            if (*it > 1.0){
                *it = 1.0;
            } else if (*it < -1.0){
                *it = -1.0;
            }
        }
    #endif
        // copy buffers
        for (int i = 0; i < nchannels_; ++i){
            auto buf = &buffer_[(size_t) i * (size_t) stride];
            std::copy(buf, buf + nsampframes, data[i]);
        }
        return 1;
    } else {
        return 0;
    }
}
int32_t aoo_sink_events_available(aoo_sink *sink){
    return sink->events_available();
}

int32_t aoo::sink::events_available(){
    for (auto& src : sources_){
        if (src.has_events()){
            return true;
        }
    }
    return false;
}

int32_t aoo_sink_handle_events(aoo_sink *sink,
                              aoo_eventhandler fn, void *user){
    return sink->handle_events(fn, user);
}

#define EVENT_THROTTLE 1000

int32_t aoo::sink::handle_events(aoo_eventhandler fn, void *user){
    if (!fn){
        return 0;
    }
    int total = 0;
    // handle_events() and the source list itself are both lock-free!
    // NOTE: the source descs are never freed, so they are always valid
    for (auto& src : sources_){
        total += src.handle_events(fn, user);
        if (total > EVENT_THROTTLE){
            break;
        }
    }
    return total;
}

namespace aoo {

aoo::source_desc * sink::find_source(void *endpoint, int32_t id){
    for (auto& src : sources_){
        if ((src.endpoint() == endpoint) && (src.id() == id)){
            return &src;
        }
    }
    return nullptr;
}

aoo::source_desc * sink::find_source_by_salt(void *endpoint, int32_t salt){
    for (auto& src : sources_){
        if ((src.endpoint() == endpoint) && (src.get_current_salt() == salt)){
            return &src;
        }
    }
    return nullptr;
}

void sink::update_sources(){
    for (auto& src : sources_){
        src.update(*this);
    }
}

int32_t sink::handle_format_message(void *endpoint, aoo_replyfn fn,
                                    const osc::ReceivedMessage& msg)
{
    auto it = msg.ArgumentsBegin();

    int32_t id = (it++)->AsInt32();
    int32_t version = (it++)->AsInt32();

    // LATER handle this in the source_desc (e.g. ignoring further messages)
    if (!check_version(version)){
        LOG_ERROR("aoo_sink: source version not supported");
        return 0;
    }

    int32_t salt = (it++)->AsInt32();
    // get format from arguments
    aoo_format f;
    f.nchannels = (it++)->AsInt32();
    f.samplerate = (it++)->AsInt32();
    f.blocksize = (it++)->AsInt32();
    f.codec = (it++)->AsString();
    const void *settings;
    osc::osc_bundle_element_size_t size;
    (it++)->AsBlob(settings, size);
    // a format from the network sizes every buffer of this stream: only values a real stream can have
    if (f.nchannels < 1 || f.nchannels > 64 || f.samplerate < 8000 || f.samplerate > 384000
        || f.blocksize < 1 || f.blocksize > 8192 || f.codec == nullptr || size < 0 || size > 4096){
        LOG_WARNING("aoo_sink: format with out-of-range values dropped");
        return 0;
    }

    const void *userfmt = nullptr;
    osc::osc_bundle_element_size_t ufsize = 0;

    if (msg.ArgumentCount() > 8) {
        (it++)->AsBlob(userfmt, ufsize);
    }

    if (id < 0){
        LOG_WARNING("bad ID for " << AOO_MSG_FORMAT << " message");
        return 0;
    }
    // try to find existing source
    auto src = find_source(endpoint, id);

    fprintf(stderr, "[AOO-FORMAT] ep=%p id=%d salt=0x%x ver=0x%x codec='%s' nch=%d sr=%d bs=%d settings_size=%d existing_src=%p\n",
            endpoint, id, (unsigned)salt, (unsigned)version,
            f.codec, f.nchannels, f.samplerate, f.blocksize, (int)size, (void*)src);

    if (!src){
        // not found - add new source
        sources_.emplace_front(endpoint, fn, id, salt);
        src = &sources_.front();
        src->set_protocol_flags(protocol_flags_);
        fprintf(stderr, "[AOO-FORMAT] ADDED new source_desc: ep=%p id=%d salt=0x%x (sources_ now=%d)\n",
                endpoint, id, (unsigned)salt, (int)sources_.size());
    }
    // Test only, SB_AOO_TEST_DROP_FORMAT=<n>: the first n format messages of every new stream are thrown away
    // here, as if they had been lost on the way. Off by default.
    {
        static const int32_t drop = sink_tap_int("SB_AOO_TEST_DROP_FORMAT", 0, nullptr);
        if (drop > 0 && src->test_drop_format(salt, drop)){
            fprintf(stderr, "[AOO-FORMAT] TEST dropped a format of id=%d salt=0x%x\n", id, (unsigned)salt);
            return 0;
        }
    }
    note_source_change();   // A new or re-announced source starts a churn window for every source in this sink

    return src->handle_format(*this, salt, f, (const char *)settings, size, version, (const char *) userfmt, ufsize);
}

int32_t sink::handle_data_message(void *endpoint, aoo_replyfn fn,
                                  const osc::ReceivedMessage& msg, int32_t wiresize)
{
    auto it = msg.ArgumentsBegin();

    auto id = (it++)->AsInt32();
    auto salt = (it++)->AsInt32();
    aoo::data_packet d;
    d.sequence = (it++)->AsInt32();
    d.samplerate = (it++)->AsDouble();
    d.channel = (it++)->AsInt32();
    d.totalsize = (it++)->AsInt32();
    d.nframes = (it++)->AsInt32();
    d.framenum = (it++)->AsInt32();
    const void *blobdata;
    osc::osc_bundle_element_size_t blobsize;
    (it++)->AsBlob(blobdata, blobsize);
    d.data = (const char *)blobdata;
    d.size = blobsize;
    d.wiresize = wiresize;

    if (id < 0){
        LOG_WARNING("bad ID for " << AOO_MSG_DATA << " message");
        return 0;
    }
    // try to find existing source
    auto src = find_source(endpoint, id);
    if (src){
        return src->handle_data(*this, salt, d);
    } else {
        // discard data message, add source and request format!
        sources_.emplace_front(endpoint, fn, id, salt);
        src = &sources_.front();
        src->set_protocol_flags(protocol_flags_);
        src->request_format();
        return 0;
    }
}

int32_t sink::handle_compact_data_message(void *endpoint, aoo_replyfn fn,
                                          const osc::ReceivedMessage& msg, int32_t wiresize)
{
    // /d <i:salt> <i:seq> <b:data>
    // /d <i:salt> <i:seq> <f:srate> <b:data>
    auto it = msg.ArgumentsBegin();

    aoo::data_packet d;

    auto salt = (it++)->AsInt32();
    d.sequence = (it++)->AsInt32();
    if (msg.ArgumentCount() == 4) {
        d.samplerate = (it++)->AsDouble();
    }
    else {
        d.samplerate = 0; // marker to use last
    }
    const void *blobdata;
    osc::osc_bundle_element_size_t blobsize;
    (it++)->AsBlob(blobdata, blobsize);
    // reconstruct the rest from prior format
    d.channel = 0 ;
    d.nframes = 1;
    d.framenum = 0;
    d.data = (const char *)blobdata;
    d.size = blobsize;
    d.totalsize = d.size;
    d.wiresize = wiresize;

    // try to find existing source by salt
    auto src = find_source_by_salt(endpoint, salt);
    if (src){
        if (kSinkDebug) {
            fprintf(stderr, "[AOO-COMPACT-DATA] OK sink=%p ep=%p salt=0x%x seq=%d size=%d srcs=%d\n",
                    (void*)this, endpoint, (unsigned)salt, d.sequence, d.size, (int)sources_.size());
        }
        return src->handle_data(*this, salt, d);
    } else {
        fprintf(stderr, "[AOO-COMPACT-DATA] DROP ep=%p salt=0x%x seq=%d (no matching source_desc; current sources_=%d)\n",
                endpoint, (unsigned)salt, d.sequence, (int)sources_.size());
        for (auto& s : sources_) {
            fprintf(stderr, "    existing src: ep=%p id=%d salt=0x%x\n",
                    s.endpoint(), s.id(), (unsigned)s.get_current_salt());
        }
        return 0;
    }
}

int32_t sink::handle_ping_message(void *endpoint, aoo_replyfn fn,
                                  const osc::ReceivedMessage& msg)
{
    auto it = msg.ArgumentsBegin();

    auto id = (it++)->AsInt32();
    time_tag tt = (it++)->AsTimeTag();

    if (id < 0){
        LOG_WARNING("bad ID for " << AOO_MSG_PING << " message");
        return 0;
    }
    // try to find existing source
    auto src = find_source(endpoint, id);
    if (src){
        return src->handle_ping(*this, tt);
    } else {
        LOG_WARNING("couldn't find source " << id << " for " << AOO_MSG_PING << " message");
        return 0;
    }
}

/*////////////////////////// source_desc /////////////////////////////*/

source_desc::source_desc(void *endpoint, aoo_replyfn fn, int32_t id, int32_t salt)
    : endpoint_(endpoint), fn_(fn), id_(id), salt_(salt)
{
    eventqueue_.resize(AOO_EVENTQUEUESIZE, 1);
    // push "add" event
    event e;
    e.ping.type = AOO_SOURCE_ADD_EVENT;
    e.ping.endpoint = endpoint;
    e.ping.id = id;
    eventqueue_.write(e); // no need to lock
    LOG_DEBUG("add new source with id " << id);
    resendqueue_.resize(256, 1);
}

int32_t source_desc::get_format(aoo_format_storage &format){
    // synchronize with handle_format() and update()!
    shared_lock lock(mutex_);
    if (decoder_){
        return decoder_->get_format(format);
    } else {
        return 0;
    }
}

void source_desc::request_codec_change(aoo_format & f)
{    
    auto c = aoo::find_codec(f.codec);
    if (c){
        char buf[256];
        int32_t optsize = c->serialize_format(f, buf, sizeof(buf));
        streamstate_.request_codec_change(f, buf, optsize);     
    } else {
        LOG_ERROR("codec '" << f.codec << "' not supported!");
        return;
    }
}

int32_t source_desc::get_resampler_backlog(float &samples){
    // Expose the resampler's held samples (per channel).
    samples = (float)resampler_.read_available() / (float)std::max(1, decoder_ ? decoder_->nchannels() : 1);
    return 1;
}

int32_t source_desc::get_buffer_fill_ratio(float &ratio){
    // Ratio against the target, not the physical capacity (capacity is target + blockqueue
    // headroom, see do_update). Clamped to 1.0 for every consumer (AutoFull / Smart Pin MEASURE
    // statistics, JitterBufferMeter, hub peak-fill sampler): depth beyond the target reads as 1.0.
    // Lock-free: one acquire load (read_available) + one relaxed load.
    const int32_t target = audioqueue_target_samples_.load(std::memory_order_relaxed);
    if (target > 0) {
        ratio = (audioqueue_.read_available() * audioqueue_.blocksize()) / (float)target;
        if (ratio > 1.0f) ratio = 1.0f;
    } else {
        ratio = 0.0f;
    }
    return 1;
}

int32_t source_desc::get_userformat(char *buf, int32_t size){
    shared_lock lock(mutex_);
    if (userformat_.empty()) return 0;

    if (size < userformat_.size()) {
        // return how much space is needed in buffer (negative)
        return -(int32_t)userformat_.size();
    }
    std::copy(userformat_.begin(), userformat_.end(), buf);
    return (int32_t)userformat_.size();
}


void source_desc::update(const sink &s){
    g_sbEvSink = s.id(); g_sbEvSrc = id_;   // Evlog stream identity
    // take writer lock!
    unique_lock lock(mutex_);
    do_update(s);
}

void source_desc::do_update(const sink &s){
    // Observability — every (re)configuration of this source's
    // sink-side state (buffersize change, format receipt) is a queue rebuild.
    sink_evlog("do_update", (int32_t) s.buffersize());   // ms
    s.note_source_change();   // A rebuild is churn, not lateness
    // resize audio ring buffer
    if (decoder_ && decoder_->blocksize() > 0 && decoder_->samplerate() > 0){
        // recalculate buffersize from ms to samples
        double bufsize = (double)s.buffersize() * decoder_->samplerate() * 0.001;
        bufsize = std::max(bufsize, (double)s.blocksize()); // needs to be at least one processing blocksize worth!
        auto d = div(bufsize, decoder_->blocksize());
        int32_t nbuffers = d.quot + (d.rem != 0); // round up
        nbuffers = std::max<int32_t>(1, nbuffers); // e.g. if buffersize_ is 0
        // Slack: blocks of committed depth above the ms pin. The pin (nbuffers, ceil(ms/block)) is what
        // the UI / Smart Pin asked for; slack is hidden depth that absorbs a late packet at the cost of
        // one block of latency each (0.67 ms @32smp, 1.33 ms @64smp). It is applied here, at the ms->blocks
        // conversion, so audioqueue/infoqueue capacity, the blockqueue and the governor target all see
        // target = pin + slack, and the governor never bleeds the slack away.
        //   SB_AOO_SLACK_BLOCKS=<n>  explicit slack (default 0)
        //   SB_AOO_GOV_V4=0          fixed-threshold governor
        // Read once per process (env, then taps file).
        {
            static int32_t v4_tap = -1;      // -1 = not read yet
            static int32_t slack_tap = -1;   // -1 = unset (auto), else explicit >= 0
            if (v4_tap < 0){
                bool set = false;
                v4_tap = sink_tap_int("SB_AOO_GOV_V4", 1, nullptr) != 0 ? 1 : 0;
                const int32_t sv = sink_tap_int("SB_AOO_SLACK_BLOCKS", -1, &set);
                slack_tap = set ? std::max<int32_t>(0, sv) : -1;
                fprintf(stderr, "aoo_sink: governor v4 = %d, slack blocks = %d (-1 = auto)\n",
                        v4_tap, slack_tap);
            }
            governor_v4_ = v4_tap != 0;
            governor_slack_blocks_ = slack_tap >= 0 ? slack_tap : 0;   // Default 0: the iso sink carries the margin
            nbuffers += governor_slack_blocks_;
        }
        // ─── LAN-ISOCHRONOUS depth (SB_AOO_ISO_BLOCKS=<n>) ───
        // The hub's pacer delivers one block per slot; on a clean LAN the
        // receive depth can be a FIXED small number of blocks. The ms API
        // (set_buffersize, int32 ms) cannot express sub-ms depths (2.67 and
        // 2.0 both truncate to 2 ms = 3 blocks @32smp) — so in iso mode the
        // depth is pinned HERE in blocks, slack is 0, and later ms changes
        // (the AutoFull/MCP ratchet) are ignored by the option handler, so
        // an underrun recovery conceals (PLC refill to target) and never grows.
        {
            static const int32_t iso_tap = sink_tap_int("SB_AOO_ISO_BLOCKS", 0, nullptr);
            // per-sink option (SonoBus sets it for LAN peers) wins over the global experiment tap
            iso_blocks_ = s.iso_blocks() > 0 ? s.iso_blocks() : std::max<int32_t>(0, iso_tap);
            if (iso_blocks_ > 0){
                governor_slack_blocks_ = 0;
                nbuffers = iso_blocks_;
                static bool logged = false;
                if (!logged){ logged = true; fprintf(stderr, "aoo_sink: LAN-ISOCHRONOUS depth = %d blocks (ms pin ignored)\n", iso_blocks_); }
            }
        }
        // ─── WAN ADAPTIVE depth (aoo_opt_adapt, or SB_AOO_ADAPT=1 global) ───
        // The depth is OWNED by adapt_retarget() from here on: initial depth =
        // SB_AOO_ADAPT_INIT_MS (default: the floor), clamped to [SB_AOO_ADAPT_FLOOR_MS (4),
        // SB_AOO_ADAPT_MAX_MS (100)]; slack 0; the ms pin is ignored (option
        // handler). Queues are sized ONCE for the max depth so a retarget never
        // rebuilds them (no do_update storms, no writer-lock allocations).
        {
            static const int32_t adapt_tap = sink_tap_int("SB_AOO_ADAPT", 0, nullptr);
            adapt_on_ = (s.adapt() > 0 || adapt_tap > 0) && iso_blocks_ <= 0;
            if (adapt_on_){
                const double block_ms = 1000.0 * decoder_->blocksize() / decoder_->samplerate();
                static const int32_t floor_ms = sink_tap_int("SB_AOO_ADAPT_FLOOR_MS", 4, nullptr);
                static const int32_t max_ms   = sink_tap_int("SB_AOO_ADAPT_MAX_MS", 100, nullptr);
                // A WAN stream starts at the floor (4 ms); the quick-jump below covers what the first seconds show.
                static const int32_t init_ms  = sink_tap_int("SB_AOO_ADAPT_INIT_MS", floor_ms, nullptr);
                // LAN profile: same controller, LAN numbers. Grows on repeated strikes up to 12 blocks (8 ms),
                // releases slowly.
                static const int32_t lan_floor_blocks = std::max<int32_t>(2, sink_tap_int("SB_AOO_ADAPT_LAN_FLOOR_BLOCKS", 2, nullptr));   // 2-block floor: at 1 block, hub inbound streams conceal constantly
                static const int32_t lan_max_blocks   = std::max<int32_t>(lan_floor_blocks + 1, sink_tap_int("SB_AOO_ADAPT_LAN_MAX_BLOCKS", 12, nullptr));
                adapt_lan_profile_ = (s.adapt() == 2);
                if (adapt_lan_profile_){
                    adapt_floor_blocks_ = lan_floor_blocks; adapt_max_blocks_ = lan_max_blocks;
                } else {
                    adapt_floor_blocks_ = std::max<int32_t>(2, (int32_t) std::ceil(floor_ms / block_ms));
                    adapt_max_blocks_   = std::max<int32_t>(adapt_floor_blocks_ + 1, (int32_t) std::ceil(max_ms / block_ms));
                }
                // Start a LAN stream at SB_AOO_ADAPT_LAN_WARM_BLOCKS (6 = 4 ms), not at the floor, so it does not
                // underrun on every stall until the stats catch up; the commit at 30 s trims to need.
                static const int32_t lan_warm_blocks = std::max<int32_t>(lan_floor_blocks, sink_tap_int("SB_AOO_ADAPT_LAN_WARM_BLOCKS", 6, nullptr));
                const int32_t init  = adapt_lan_profile_ ? lan_warm_blocks : (int32_t) std::ceil(init_ms / block_ms);
                nbuffers = std::min<int32_t>(std::max<int32_t>(init, adapt_floor_blocks_), adapt_max_blocks_);
                governor_slack_blocks_ = 0;
                adapt_headroom_blocks_ = 0; adapt_base_blocks_ = nbuffers;
                adapt_block_s_ = block_ms * 1e-3;
                adapt_t0_ = -1; adapt_win_start_ = -1; adapt_ewma_max_ = -1; adapt_ewma_sd_ = 0;
                adapt_last_retarget_ = -1; adapt_last_shrink_ = -1e9;
                adapt_glide_active_.store(false, std::memory_order_relaxed); adapt_glide_g_ = 0; adapt_fast_wait_s_ = 0; adapt_fast_last_t_ = -1e9; adapt_fast_depth_ = 0;
                (void) adapt_fast_recover(); (void) adapt_lan_fast(); (void) adapt_glide_max();   // read the switches here, never first on the audio thread
                adapt_underruns_sec_ = 0; adapt_strike_secs_ = 0; adapt_clean_secs_ = 0; adapt_shrink_pending_ = false; adapt_headroom_prev_ = 0; adapt_warm_ = false; adapt_warm_at_ = -1; adapt_committed_ = false; adapt_commit_blocks_ = 0; adapt_last_shadow_ = -1e9;
                memset(adapt_hist_, 0, sizeof(adapt_hist_)); adapt_hist_slice_ = 0; adapt_hist_filled_ = 0; adapt_hist_slice_t0_ = -1; adapt_last_arrival_ = -1; adapt_hist_blocks_ = 0; adapt_up_secs_ = 0; adapt_last_up_ = -1e9; adapt_emerg_late_ms_ = 0; adapt_emerg_win_grown_ = 0; memset(adapt_stall_ts_, 0, sizeof(adapt_stall_ts_)); adapt_stall_idx_ = 0; adapt_stall_n_ = 0; adapt_stalls_excluded_ = 0; adapt_stall_clean_secs_ = 0;
                fl_reset();
                static bool logged = false;
                if (!logged){ logged = true; fprintf(stderr, "aoo_sink: %s-ADAPTIVE depth: init %d floor %d max %d blocks (%.2f ms/block)\n", adapt_lan_profile_ ? "LAN" : "WAN", nbuffers, adapt_floor_blocks_, adapt_max_blocks_, block_ms); }
                sink_evlog("adapt_init", nbuffers);
            }
        }
        // ─── DRIFT ASRC + HQ resampler taps ───
        {
            static const int32_t drift_tap = sink_tap_int("SB_AOO_DRIFT_ASRC", 1, nullptr);
            static const int32_t hq_tap    = sink_tap_int("SB_AOO_RESAMP_HQ", 0, nullptr);
            drift_on_ = drift_tap > 0;
            { static const int32_t nd = sink_tap_int("SB_AOO_DRIFT_NO_DRAIN", 0, nullptr); drift_no_drain_ = nd > 0; }   // default 0: the governor owns the level, the ASRC owns the rate
            resampler_.set_hq(hq_tap > 0 || drift_on_);   // drift correction always uses the HQ path
            // The sender's clock does not change with a rebuild of its stream: what has been learned is kept.
            drift_last_t_ = -1; drift_ewma_bps_ = 0; drift_level_ewma_ = -1; drift_dirty_sec_ = 0;
            if (!reg_learned_) drift_ppm_ = 0;
            drift_trim_ppm_ = 0; lvl_init_ = false; lvl_t_ = -1; lvl_sum_ = 0; lvl_n_ = 0; lvl_dirty_seen_ = 0;
            lvl_hist_n_ = 0; lvl_credit_ = 0; lvl_target_seen_ = 0; lvl_restore_t_ = -1e9;
            drift_publish();
            reg_t0_ = -1; reg_last_ = -1; reg_block_until_ = -1; reg_dirty_seen_ = 0; reg_nb_ = 0; reg_ns_ = 0; reg_next_cp_ = 20;
            if (drift_on_ || hq_tap > 0){
                static bool logged = false;
                if (!logged){ logged = true; fprintf(stderr, "aoo_sink: DRIFT ASRC = %d, HQ resampler = %d\n", (int) drift_on_, (int) resampler_.hq()); aoo::dynamic_resampler::warm_sinc(); }
            }
        }
        // (audioqueue/infoqueue are sized below, once the blockqueue headroom
        // is known. Lead hand-off: capacity = target + bqcap.)
        auto nsamples = decoder_->nchannels() * decoder_->blocksize();
    #if 0
        // don't touch the event queue once constructed
        eventqueue_.reset();
    #endif
        // setup resampler
        resampler_.setup(decoder_->blocksize(), s.blocksize(),
                            decoder_->samplerate(), s.samplerate(), decoder_->nchannels());
        // resize block queue
        // Blocks accumulate in this queue under producer/consumer clock skew (the audioqueue stays full,
        // so the fill metric reads healthy) until it saturates at +extra blocks: hidden latency at every
        // sink crossing (+21.3 ms at 128smp/48k). Set by SB_AOO_BLOCKQ_EXTRA (env first, then the taps
        // file for open()-launched GUI apps), default 8.
        int32_t bq_extra = 8;
        {
            static int32_t cached = -1;
            if (cached < 0){
                const char* e = getenv("SB_AOO_BLOCKQ_EXTRA");
                if (e && *e){
                    cached = std::max(1, atoi(e));
                } else {
                    cached = 8;
                    FILE* cf = sb_taps_fopen();
                    if (cf){
                        char line[256];
                        while (fgets(line, sizeof(line), cf)){
                            if (!strncmp(line, "SB_AOO_BLOCKQ_EXTRA=", 20)){
                                cached = std::max(1, atoi(line + 20));
                                break;
                            }
                        }
                        fclose(cf);
                    }
                }
                fprintf(stderr, "aoo_sink: blockqueue extra = %d\n", cached);
            }
            bq_extra = cached;
        }
        // Target-scaled thresholds.
        //   T = nbuffers (pin + slack)         = governor target (blocks)
        //   H = max(2, ceil(T/2))              = arm band: arm when depth > T + H
        //   E = max(H + 1, bqcap - 2)          = emergency: completed lead >= E
        //   bq_extra >= H + 3                  = the hysteresis band always fits
        //                                        in the blockqueue (else the
        //                                        mass-clear overflow path would
        //                                        fire before the governor arms)
        // Fixed thresholds (SB_AOO_GOV_V4=0): H = 2, E = 5 (lead > 4), bq_extra untouched.
        // Hub LAN sinks see little arrival jitter, so a 1-block band (SB_AOO_GOV_ARM_BLOCKS) keeps their
        // operating depth at target instead of riding up to target+H.
        governor_arm_blocks_ = gov_arm_for(nbuffers, governor_v4_, adapt_on_);
        gov_bq_extra_ = bq_extra;
        // An iso sink that knows its largest depth is sized for it once, so a depth change never rebuilds the queues.
        iso_cap_blocks_ = (!adapt_on_ && iso_blocks_ > 0 && iso_inplace_on() && s.iso_max_blocks() > 0)
            ? std::max<int32_t>(nbuffers, s.iso_max_blocks()) : 0;
        if (governor_v4_){
            bq_extra = std::max<int32_t>(bq_extra, governor_arm_blocks_ + 3);
            if (iso_cap_blocks_ > 0) bq_extra = std::max<int32_t>(bq_extra, gov_arm_for(iso_cap_blocks_, true, false) + 3);   // room for the arm band of the largest depth
        }
        const int32_t cap_blocks = adapt_on_ ? adapt_max_blocks_ : (iso_cap_blocks_ > 0 ? iso_cap_blocks_ : nbuffers);
        blockqueue_.resize(cap_blocks + bq_extra);   // Sized once for the largest depth
        governor_thresholds(nbuffers);
        // SB_AOO_LATE_RESYNC=0: no hold after a dry spell. SB_AOO_DRY_FADE=0: a stream that runs dry stops at once.
        late_resync_ = late_resync_on() != 0;
        gate_time_ = gate_time_on() != 0;
        { static const int32_t df = sink_tap_int("SB_AOO_DRY_FADE", 1, nullptr); dry_fade_on_ = df != 0; }
        (void) ro_fast();   // read the switch here, never first on the audio thread
        {
            // ring-out about 16 ms (about 24 ms when the sound has a pitch), fade-in about 5 ms, in whole blocks;
            // the history holds about 70 ms for the pitch search, plus the fade-in and a margin
            const int32_t bs = std::max<int32_t>(1, decoder_->blocksize());
            const size_t nblk = (size_t) bs * (size_t) std::max<int32_t>(1, decoder_->nchannels());
            const int32_t ro_blocks = dry_fade_on_ ? std::max<int32_t>(1, (int32_t) std::ceil(0.016 * decoder_->samplerate() / bs)) : 0;
            const int32_t rop_blocks = dry_fade_on_ ? std::max<int32_t>(1, (int32_t) std::ceil(0.024 * decoder_->samplerate() / bs)) : 0;
            const int32_t fi_blocks = dry_fade_on_ ? std::max<int32_t>(1, (int32_t) std::ceil(0.005 * decoder_->samplerate() / bs)) : 1;
            const int32_t hist_blocks = std::max<int32_t>(rop_blocks, (int32_t) std::ceil(0.070 * decoder_->samplerate() / bs));
            ro_total_ = ro_blocks * bs; ro_total_pitch_ = rop_blocks * bs; fi_total_ = fi_blocks * bs;
            // SB_AOO_SPLICE_XFADE=0: a join made on the network side gets the plain one-block fade-in only.
            { static const int32_t xf = sink_tap_int("SB_AOO_SPLICE_XFADE", 1, nullptr); splice_xfade_ = xf != 0 && dry_fade_on_; }
            xf_total_ = std::min<int32_t>(fi_total_, std::max<int32_t>(2, (int32_t) std::ceil(0.003 * decoder_->samplerate() / bs)) * bs);   // about 3 ms
            (void) grow_glide_on(); (void) adapt_glide_max();   // read here, never first on the audio thread
            adapt_grow_pub_.store(0, std::memory_order_relaxed); adapt_grow_g_ = 0; adapt_grow_acc_ = 0; adapt_grow_open_ = false;
            hist_frames_ = dry_fade_on_ ? (hist_blocks + fi_blocks + 2) * bs : 0;
            hist_.assign((size_t) hist_frames_ * (size_t) std::max<int32_t>(1, decoder_->nchannels()), 0);
            scratch_.assign(nblk, 0);
        }
        hist_wf_ = 0; hist_nf_ = 0; ro_span_ = 0; ro_left_ = 0; ro_pos_ = 0; ro_base_ = 0; ro_period_ = 0; fi_span_ = 0; fi_left_ = 0; dry_ = false;
        gated_.store(false, std::memory_order_relaxed); gate_prev_ = 0; gate_dropped_ = 0; gate_frames_ = 0; gate_settle_ = 0;
        gate_refill_pub_.store(0, std::memory_order_relaxed); gate_lead_pub_.store(0, std::memory_order_relaxed);
        gate_fast_us_.store(0, std::memory_order_relaxed);
        // Remember the committed target depth
        // in blocks for the depth governor's hysteresis band.
        governor_target_blocks_ = nbuffers;
        depth_pub_.store(nbuffers, std::memory_order_relaxed);   

        // ─── LEAD HAND-OFF: audioqueue capacity = target + bqcap ───
        // The target is decoupled from capacity. process_blocks() runs at completion time, but its
        // transfer loop is gated on audioqueue_.write_available(). With capacity = target, every completed
        // block beyond the target would park in the blockqueue, which only the network thread can touch, and
        // a network-thread scheduling gap >= T block periods would underrun with playable audio in hand.
        // So the audioqueue (an SPSC ring the audio thread already reads lock-free) gets target + blockqueue
        // capacity blocks: process_blocks hands off every completed consecutive block the moment it
        // completes, and the blockqueue holds only incomplete blocks and blocks behind a hole. Target
        // semantics (prefill, recovery refill, fill ratio, governor thresholds) are expressed against
        // governor_target_blocks_ / audioqueue_target_samples_, not capacity.
        // Ownership: network thread writes, audio thread reads.
        // SB_AOO_HANDOFF=0 sizes the audioqueue to the target only. Default on.
        static const int32_t handoffOn = sink_tap_int("SB_AOO_HANDOFF", 1, nullptr);
        const int32_t aq_blocks = cap_blocks + (handoffOn ? (int32_t) blockqueue_.capacity() : 0);   // largest depth + bqcap
        audioqueue_.resize(aq_blocks * nsamples, nsamples);
        infoqueue_.resize(aq_blocks, 1);
        audioqueue_target_samples_.store(nbuffers * nsamples, std::memory_order_relaxed);
        // initial prefill: exactly the target depth in silence, not to capacity
        int count = 0;
        while (count < nbuffers && audioqueue_.write_available() && infoqueue_.write_available()){
            audioqueue_.write_commit();
            // push nominal samplerate + default channel (0)
            block_info i;
            i.sr = decoder_->samplerate();
            i.channel = 0;
            infoqueue_.write(i);
            count++;
        }
        LOG_VERBOSE("reset source queues to " << nbuffers << " buffers (audioqueue capacity "
                    << aq_blocks << " blocks)");
        sink_evlog("aq_capacity", aq_blocks);
        governor_armed_ = false;
        governor_armed_since_ = 0;
        governor_last_drain_time_ = -1e9;
        governor_last_emerg_time_ = -1e9;
        governor_v4_logged_ = false;
        newest_ = 0;
        next_ = -1;
        nextneedsfadein_ = 0;
        channel_ = 0;
        samplerate_ = decoder_->samplerate();
        streamstate_.reset();
        ack_list_.set_limit(s.resend_limit());
        ack_list_.clear();

        // start in a need recovery state so the buffer is re-filled when we get the first data
        streamstate_.request_recover();

        LOG_DEBUG("update source " << id_ << ": sr = " << decoder_->samplerate()
                    << ", blocksize = " << decoder_->blocksize() << ", nchannels = "
                    << decoder_->nchannels() << ", bufsize = " << nbuffers * nsamples);
    }
}

// /aoo/sink/<id>/format <src> <salt> <numchannels> <samplerate> <blocksize> <codec> <settings...>


// [mask][present channels' samples] → full interleaved PCM bytes (zeros for the
// absent channels) → the untouched codec decodes a normal block, so its PLC history stays consistent.
int32_t source_desc::decode_masked(const char *data, int32_t size, aoo_sample *out, int32_t nsamples){
    const int32_t nch = decoder_->nchannels();
    const int32_t frames = nch > 0 ? nsamples / nch : 0;
    const int32_t maskBytes = (nch + 7) / 8;
    if (nch <= 0 || frames <= 0 || size < maskBytes) return -1;
    const uint8_t* mask = (const uint8_t*) data;
    int32_t live = 0;
    for (int32_t c = 0; c < nch; ++c) if (mask[c >> 3] & (1u << (c & 7))) ++live;
    if (live == nch) return decoder_->decode(data + maskBytes, size - maskBytes, out, nsamples);
    masked_blocks_rx_.fetch_add(1, std::memory_order_relaxed);
    int32_t ss = mask_samplesize_;
    if (live > 0){
        const int32_t payload = size - maskBytes;
        if (payload <= 0 || payload % (live * frames) != 0) return -1;
        ss = payload / (live * frames);
        mask_samplesize_ = ss;
    }
    const size_t full = (size_t) nsamples * (size_t) ss;
    if (maskexp_.size() < full) maskexp_.resize(full);
    char* dst = maskexp_.data();
    const char* src = data + maskBytes;
    for (int32_t j = 0; j < frames; ++j){
        for (int32_t c = 0; c < nch; ++c){
            if (mask[c >> 3] & (1u << (c & 7))) { std::memcpy(dst, src, (size_t) ss); src += ss; }
            else std::memset(dst, 0, (size_t) ss);
            dst += ss;
        }
    }
    return decoder_->decode(maskexp_.data(), (int32_t) full, out, nsamples);
}

int32_t source_desc::handle_format(const sink& s, int32_t salt, const aoo_format& f,
                                   const char *settings, int32_t size, int32_t version,
                                   const char *userformat, int32_t ufsize){
    g_sbEvSink = s.id(); g_sbEvSrc = id_;   // Evlog stream identity
    sink_evlog("format_recv", salt);   // Observability
    // take writer lock!
    unique_lock lock(mutex_);

    // A repeat of the format already in use (same stream, same settings) changes nothing: keep the
    // buffer and the stream as they are. Only the user format may differ. Latency impact: none.
    {
        static const bool keep = sink_tap_int("SB_AOO_FMT_SAME_KEEP", 1, nullptr) != 0;
        const bool same = keep && fmt_seen_ && decoder_ && salt == fmt_salt_ && salt == salt_
            && version == fmt_version_ && f.nchannels == fmt_nch_ && f.samplerate == fmt_sr_
            && f.blocksize == fmt_bs_ && fmt_codec_ == f.codec
            && size == (int32_t) fmt_settings_.size()
            && (size <= 0 || (settings && memcmp(settings, fmt_settings_.data(), (size_t) size) == 0));
        if (same){
            sink_evlog("format_same", salt);
            if (userformat) {
                userformat_.assign(userformat, userformat+ufsize);
            }
            event e;
            e.type = AOO_SOURCE_FORMAT_EVENT;
            e.source.endpoint = endpoint_;
            e.source.id = id_;
            push_event(e);
            return 1;
        }
    }

    salt_ = salt;

    // create/change decoder if needed; a new one replaces the current one only after it has accepted the format
    std::unique_ptr<aoo::decoder> fresh;
    if (!decoder_ || strcmp(decoder_->name(), f.codec)){
        auto c = aoo::find_codec(f.codec);
        if (c){
            fresh = c->create_decoder();
        } else {
            LOG_ERROR("codec '" << f.codec << "' not supported!");
            return 0;
        }
        if (!fresh){
            LOG_ERROR("couldn't create decoder!");
            return 0;
        }
    }

    // see what protocol flags are in the LSB of the version
    protocol_flags_ = (0xFF & version);
    // The source only learns our capabilities from a format REQUEST (or an invite the
    // app forwards). When we can decode masked blocks but this stream is not masked, ask once per salt: a new source
    // re-salts with masking on; an old one re-sends the same salt and we stay quiet.
    if ((s.protocol_flags() & AOO_PROTOCOL_FLAG_IDLE_MASK) && !(protocol_flags_ & AOO_PROTOCOL_FLAG_IDLE_MASK)
        && !(mask_req_done_ && mask_req_salt_ == salt)) {
        mask_req_done_ = true; mask_req_salt_ = salt;
        streamstate_.request_format();
    }
    
    // read format; one the decoder refuses changes nothing (a new stream keeps no decoder, so its data is ignored
    // instead of meeting queues that were never sized)
    if ((fresh ? fresh : decoder_)->read_format(f, settings, size) < 0) return 0;
    if (fresh) decoder_ = std::move(fresh);
    fmt_seen_ = true; fmt_salt_ = salt; fmt_version_ = version;
    fmt_nch_ = f.nchannels; fmt_sr_ = f.samplerate; fmt_bs_ = f.blocksize; fmt_codec_ = f.codec;
    if (settings && size > 0) fmt_settings_.assign(settings, settings + size); else fmt_settings_.clear();

    // user format
    if (userformat) {
        userformat_.assign(userformat, userformat+ufsize);
    }

    do_update(s);

    // push event
    event e;
    e.type = AOO_SOURCE_FORMAT_EVENT;
    e.source.endpoint = endpoint_;
    e.source.id = id_;
    push_event(e);

    return 1;
}

// /aoo/sink/<id>/data <src> <salt> <seq> <sr> <channel_onset> <totalsize> <numpackets> <packetnum> <data>

// The sizes and counts of a data packet come from the network. One that does not add up is dropped before any of
// them is used to size or index a buffer.
static bool data_packet_sane(const aoo::data_packet& d){
    constexpr int32_t kMaxBlockBytes = 1 << 20;   // 64 channels x 4096 frames x 4 bytes
    if (d.data == nullptr || d.size < 0 || d.totalsize < 0 || d.totalsize > kMaxBlockBytes || d.size > d.totalsize) return false;
    if (d.nframes < 1 || d.nframes > 64 || d.framenum < 0 || d.framenum >= d.nframes) return false;
    if (d.framenum < d.nframes - 1 && (int64_t)d.framenum * d.size + d.size > (int64_t)d.totalsize) return false;
    if (d.channel > 255) return false;
    return true;
}

int32_t source_desc::handle_data(const sink& s, int32_t salt, const aoo::data_packet& d){
    if (!data_packet_sane(d)) return 0;
    g_sbEvSink = s.id(); g_sbEvSrc = id_;   // Evlog stream identity
    // synchronize with update()!
    shared_lock lock(mutex_);

    // Kbps readout as on the wire: the whole datagram + IPv4 and UDP headers (28), same count as the hub's
    rx_bytes_.fetch_add(d.wiresize > 0 ? (uint64_t) d.wiresize + 28u : (uint64_t) d.size + 52u, std::memory_order_relaxed);
    rx_payload_bytes_.fetch_add((uint64_t) d.size, std::memory_order_relaxed);
    // the source format might have changed and we haven't noticed,
    // e.g. because of dropped UDP packets.
    if (salt != salt_){
        streamstate_.request_format();
        return 0;
    }

#if 1
    if (!decoder_){
        LOG_DEBUG("ignore data message");
        return 0;
    }
#else
    assert(decoder_ != nullptr);
#endif
    LOG_DEBUG("got block: seq = " << d.sequence << ", sr = " << d.samplerate
              << ", chn = " << d.channel << ", totalsize = " << d.totalsize
              << ", nframes = " << d.nframes << ", frame = " << d.framenum << ", size " << d.size);

    if (next_ < 0){
        next_ = d.sequence;
        nextneedsfadein_ = next_;
    }

    // An iso depth change that fits the queues is applied here, in place: a deeper target is topped up, a
    // shallower one is one splice. No rebuild.
    if (iso_cap_blocks_ > 0){
        const int32_t want = s.iso_blocks();
        if (want > 0 && want != governor_target_blocks_ && want <= iso_cap_blocks_){
            sink_evlog("iso_retarget", want);
            iso_blocks_ = want;
            governor_thresholds(want);
            adapt_apply_target(want);
        }
    }
    {   // what the audio side dropped and how long it waited at its last resume
        const int32_t opens = gate_opens_pub_.load(std::memory_order_relaxed);
        if (opens != gate_opens_seen_){
            gate_opens_seen_ = opens;
            // the audio side has set the depth: nothing is left over from the refill or from a depth change
            refill_pending_.store(0, std::memory_order_relaxed); refill_drained_ = true; adapt_shrink_pending_ = false;
            sink_evlog("resync_trim", gate_trim_pub_.exchange(0, std::memory_order_relaxed));
            sink_evlog("resync_ms10", (int32_t) ((int64_t) gate_wait_pub_.exchange(0, std::memory_order_relaxed) * 10000 / std::max<int32_t>(1, s.samplerate())));   // wait in tenths of a ms
        }
    }

    // WAN adaptive depth — arrival tracker (fresh = first time we see a sequence)
    const bool adapt_fresh = adapt_on_ && d.sequence > newest_;
    const bool lt_fresh = hold_lateness_mode() > 0 && d.sequence > newest_ && d.framenum == 0 && d.totalsize != 0;
    const bool gate_fresh = d.sequence > newest_ && gated_.load(std::memory_order_relaxed);

    // check data packet
    if (!check_packet(d)){
        return 0;
    }

    if (gate_fresh && decoder_){
        // While playback holds after a dry spell: a packet that comes in faster than the stream runs is part of
        // the held burst, still landing.
        const double now = sb_wall_seconds();
        const double period = (double) decoder_->blocksize() / (double) std::max<int32_t>(1, decoder_->samplerate());
        if (gate_last_arr_ >= 0 && now - gate_last_arr_ < 0.5 * period)
            gate_fast_us_.store((int64_t) (now * 1e6), std::memory_order_relaxed);
        gate_last_arr_ = now;
    }
    if (lt_fresh) late_track(d, sb_wall_seconds());
    if (adapt_on_) adapt_track(s, d, adapt_fresh);

    // add data packet
    if (!add_packet(d)){
        return 0;
    }

    // process blocks and send audio
    process_blocks(s);

#if 1
    check_outdated_blocks();
#endif

    // check and resend missing blocks
    check_missing_blocks(s);

#if AOO_DEBUG_BLOCK_BUFFER
    DO_LOG("block buffer: size = " << blockqueue_.size() << " / " << blockqueue_.capacity());
#endif

    return 1;
}

// /aoo/sink/<id>/ping <src> <time>

int32_t source_desc::handle_ping(const sink &s, time_tag tt){
#if 1
    if (streamstate_.get_state() != AOO_SOURCE_STATE_PLAY){
        return 0;
    }
#endif

#if 0
    time_tag tt2 = s.absolute_time(); // use last stream time
#else
    time_tag tt2 = aoo_osctime_get(); // use real system time
#endif

    streamstate_.set_ping(tt, tt2);

    // push "ping" event
    event e;
    e.type = AOO_PING_EVENT;
    e.ping.endpoint = endpoint_;
    e.ping.id = id_;
    e.ping.tt1 = tt.to_uint64();
    e.ping.tt2 = tt2.to_uint64();
    e.ping.tt3 = 0;
    push_event(e);

    return 1;
}

bool source_desc::send(const sink& s){
    bool didsomething = false;

    if (send_format_request(s)){
        didsomething = true;
    }
    if (send_codec_change_request(s)){
        didsomething = true;
    }
    if (send_data_request(s)){
        didsomething = true;
    }
    if (send_notifications(s)){
        didsomething = true;
    }
    return didsomething;
}

bool source_desc::process(const sink& s, aoo_sample *buffer, int32_t stride, int32_t numsampleframes){
    g_sbEvSink = s.id(); g_sbEvSrc = id_;   // Evlog stream identity
    // synchronize with handle_format() and update()!
    // the mutex should be uncontended most of the time.
    // NOTE: We could use try_lock() and skip the block if we couldn't aquire the lock.
    shared_lock lock(mutex_);
    if (drift_on_) drift_entry_wall_ = sb_wall_seconds();   // when this callback began, for the clock lock
    drift_frames_entry_ += numsampleframes;   // The sink's callback clock, regardless of data availability
    if (numsampleframes != cb_frames_seen_ && decoder_){   // blocks one callback uses, for the level trim
        cb_frames_seen_ = numsampleframes;
        cb_blocks_pub_.store(std::max<int32_t>(1, (int32_t) std::ceil((double) numsampleframes * (double) decoder_->samplerate()
                             / ((double) std::max<int32_t>(1, s.samplerate()) * (double) std::max<int32_t>(1, decoder_->blocksize())))),
                             std::memory_order_relaxed);
    }

    if (kSinkDebug) {
        static std::atomic<uint64_t> sd_n{0};
        uint64_t cnt = sd_n.fetch_add(1);
        bool live = (decoder_ != nullptr);
        bool log_it = false;
        if (live && (cnt % 256) == 0) log_it = true;
        if (!live) {
            static std::atomic<uint64_t> seen_bits{0};
            uint64_t bit = ((uintptr_t)this >> 4) & 63;
            uint64_t mask = (1ULL << bit);
            if ((seen_bits.fetch_or(mask) & mask) == 0) log_it = true;
        }
        if (log_it) {
            std::cerr << "[SD-PROCESS #" << cnt << "] sd=" << (void*)this
                      << " salt=0x" << std::hex << salt_ << std::dec
                      << " decoder=" << (live ? "Y" : "N")
                      << " bq_size=" << blockqueue_.size()
                      << " aq_ravail=" << audioqueue_.read_available()
                      << " rs_ravail=" << resampler_.read_available()
                      << " rs_wavail=" << resampler_.write_available()
                      << " next=" << next_
                      << " newest=" << newest_
                      << "\n";
        }
    }

    if (!decoder_){
        return false;
    }

    // record stream state
    int32_t lost = streamstate_.get_lost();
    int32_t reordered = streamstate_.get_reordered();
    int32_t resent = streamstate_.get_resent();
    int32_t gap = streamstate_.get_gap();

    event e;
    e.source.endpoint = endpoint_;
    e.source.id = id_;
    if (lost > 0){
        // push packet loss event
        e.type = AOO_BLOCK_LOST_EVENT;
        e.block_loss.count = lost;
        push_event(e);
    }
    if (reordered > 0){
        // push packet reorder event
        e.type = AOO_BLOCK_REORDERED_EVENT;
        e.block_reorder.count = reordered;
        push_event(e);
    }
    if (resent > 0){
        // push packet resend event
        e.type = AOO_BLOCK_RESENT_EVENT;
        e.block_resend.count = resent;
        push_event(e);
    }
    if (gap > 0){
        // push packet gap event
        e.type = AOO_BLOCK_GAP_EVENT;
        e.block_gap.count = gap;
        push_event(e);
    }

    // don't process anything until the first few blocks are recv'd into the blockqueue
    // after a reset to keep the jitter buffer as full as possible at the start
    //if (streamstate_.get_blocks_recvd() <  std::min(infoqueue_.capacity()/2, 10)) {
    //    LOG_VERBOSE("waiting for some blocks: " << streamstate_.get_blocks_recvd());
    //    return false;
    //}
    
    int32_t nsamples = audioqueue_.blocksize();
    trace_calls_.fetch_add(1, std::memory_order_relaxed);   // Trace

    // read samples from resampler
    auto nchannels = decoder_->nchannels();
    // we need to respect the sample frame size passed in this method
    // because it may be less than the sink blocksize
    auto readsamples = numsampleframes * nchannels;

    if (numsampleframes != percb_frames_){
        // blocks one callback uses, for the network side
        percb_frames_ = numsampleframes;
        percb_pub_.store(std::max<int32_t>(1, (int32_t) std::ceil((double) numsampleframes * (double) decoder_->samplerate()
                             / ((double) std::max<int32_t>(1, s.samplerate()) * (double) std::max<int32_t>(1, decoder_->blocksize())))),
                         std::memory_order_relaxed);
    }

    // After a dry spell playback waits here until the buffer is back at its depth and the arrivals are calm again.
    // What sits in the queue beyond that depth is older than it should be by now (the refill, then the late part of
    // what the line held back): it is dropped from the front, so the stream goes on in time. For a short while after
    // the resume a jump in the queue is still trimmed the same way (the held packets were still landing).
    bool holding = false;
    const int bframes0 = nchannels > 0 ? nsamples / nchannels : 0;
    if (gated_.load(std::memory_order_relaxed)){
        const int32_t T0 = std::max<int32_t>(1, audioqueue_target_samples_.load(std::memory_order_relaxed) / std::max<int32_t>(1, nsamples));
        // blocks one callback uses
        const int32_t per_cb = std::max<int32_t>(1, (int32_t) std::ceil((double) numsampleframes * (double) decoder_->samplerate()
                                                   / ((double) std::max<int32_t>(1, s.samplerate()) * (double) std::max<int32_t>(1, decoder_->blocksize()))));
        const int32_t cap = std::max<int32_t>(1, (int32_t) audioqueue_.capacity() / std::max<int32_t>(1, nsamples));
        // Resume level: one block short of the depth is left after this callback's read. A tiny buffer resumes
        // one block above its depth, or it runs dry again at once.
        const int32_t topen = std::min<int32_t>(cap, std::max<int32_t>(T0 <= 2 ? T0 + 1 : T0, T0 + per_cb - 1));
        const int32_t before = (int32_t) audioqueue_.read_available();
        // arrivals since the last callback; what a recovery refill wrote is not an arrival
        const int32_t grew = before - gate_prev_ - gate_refill_pub_.exchange(0, std::memory_order_relaxed);
        const bool settling = gate_settle_ > 0;
        int32_t avail = before;
        if (avail > (settling ? topen + per_cb + 2 : topen)){
            while (avail > topen && infoqueue_.read_available()){
                block_info late;
                infoqueue_.read(late);
                audioqueue_.read_commit();
                --avail;
            }
            if (settling && bframes0 > 0 && hist_frames_ > 0){
                // a cut in running audio: what was playing rings out (backwards) under the fade-in of what follows
                ro_period_ = 0; ro_base_ = hist_wf_; ro_pos_ = 0;
                ro_span_ = ro_left_ = std::min<int32_t>(fi_total_, hist_nf_ - (hist_nf_ % bframes0));
                fi_left_ = 0; dry_ = true;
            }
        }
        gate_dropped_ += before - avail;
        if (!settling){
            gate_prev_ = avail; gate_frames_ += numsampleframes;
            // More arrivals than a callback uses plus a little: the held packets are still landing. A callback
            // longer than a block sees the whole burst as one jump, so the burst also counts as over once its
            // last packet came in a block period ago.
            bool landing = grew > per_cb + 2;
            if (landing && gate_time_){
                const int64_t fast = gate_fast_us_.load(std::memory_order_relaxed);
                const int64_t block_us = (int64_t) (1e6 * (double) decoder_->blocksize() / (double) std::max<int32_t>(1, decoder_->samplerate()));
                if (fast > 0 && (int64_t) (sb_wall_seconds() * 1e6) - fast >= block_us) landing = false;
            }
            // not full yet, or still landing, or finished blocks are waiting for room in the queue
            if (avail < topen || landing || gate_lead_pub_.load(std::memory_order_relaxed) > 0){
                holding = true;
            } else {
                gate_settle_ = std::max<int32_t>(2, (int32_t) std::ceil(0.010 * (double) std::max<int32_t>(1, s.samplerate()) / (double) std::max<int32_t>(1, numsampleframes)));
            }
        } else if (--gate_settle_ == 0){
            gate_trim_pub_.fetch_add(gate_dropped_, std::memory_order_relaxed);
            gate_wait_pub_.store((int32_t) std::min<int64_t>(gate_frames_, 0x7fffffff), std::memory_order_relaxed);
            gate_opens_pub_.fetch_add(1, std::memory_order_relaxed);
            gate_prev_ = 0; gate_dropped_ = 0; gate_frames_ = 0;
            gated_.store(false, std::memory_order_relaxed);
        }
    }

#if 0
    auto capacity = audioqueue_.capacity() / audioqueue_.blocksize();
    DO_LOG("audioqueue: " << audioqueue_.read_available() << " / " << capacity);
#endif

    const int bframes = nchannels > 0 ? nsamples / nchannels : 0;
    // one frame of the history, counted back from where the ring-out started
    auto ro_frame = [&](int32_t back) -> const aoo_sample* {
        int32_t idx = (ro_base_ - 1 - back) % hist_frames_;
        if (idx < 0) idx += hist_frames_;
        return hist_.data() + (size_t) idx * nchannels;
    };
    // One frame of the ring-out into dst, with gain g. A sound with a pitch goes on period by period (the last
    // period again, eased into the one before it at each turn); anything else is the history played backwards.
    auto ro_put = [&](aoo_sample* dst, float g, bool add){
        if (ro_period_ > 0){
            const int32_t q = ro_pos_ % ro_period_;
            const aoo_sample* h = ro_frame(ro_period_ - 1 - q);
            const int32_t ease = std::min<int32_t>(32, ro_period_ / 4);
            if (q >= ro_period_ - ease){
                const float w = (float)(q - (ro_period_ - ease) + 1) / (float)(ease + 1);
                const aoo_sample* h2 = ro_frame(2 * ro_period_ - 1 - q);
                for (int c = 0; c < nchannels; ++c){ const float v = (h[c] * (1.0f - w) + h2[c] * w) * g; dst[c] = add ? dst[c] + v : v; }
            } else {
                for (int c = 0; c < nchannels; ++c){ const float v = h[c] * g; dst[c] = add ? dst[c] + v : v; }
            }
        } else {
            const aoo_sample* h = ro_frame(ro_pos_);
            for (int c = 0; c < nchannels; ++c){ const float v = h[c] * g; dst[c] = add ? dst[c] + v : v; }
        }
        ++ro_pos_; --ro_left_;
    };
    // gain of the ring-out: a raised cosine that reaches nothing a few frames before the end, so the resampler's
    // look-ahead holds silence when it stops
    auto ro_gain = [&]() -> float {
        const int32_t span = ro_span_ > 16 ? ro_span_ - 8 : ro_span_;
        return ro_pos_ < span ? 0.5f + 0.5f * std::cos(3.14159265f * (float) ro_pos_ / (float) span) : 0.0f;
    };
    // the next block of the ring-out
    auto ro_block = [&](aoo_sample* dst){
        for (int j = 0; j < bframes; ++j){
            if (ro_left_ > 0){
                const float g = ro_gain();
                ro_put(dst + (size_t) j * nchannels, g, false);
            } else {
                for (int c = 0; c < nchannels; ++c) dst[(size_t) j * nchannels + c] = 0;
            }
        }
    };

    // Feed, set the ratio, then feed once more if the new ratio left the read short. The ratio moves after the
    // feed, so at a drift step a resampler holding exactly one block could not be read in that callback.
    for (int feed_pass = 0; feed_pass < 2; ++feed_pass){
    while (!holding && audioqueue_.read_available() && infoqueue_.read_available()
           && readsamples > resampler_.read_available() && resampler_.write_available() >= nsamples){

        // get block info and set current channel + samplerate
        block_info info;
        infoqueue_.read(info);
        channel_ = info.channel;
        samplerate_ = info.sr;

        // Sources stamp packets with a drifting DLL rate estimate. Snap near-nominal rates (<0.1%, crystal
        // tolerance) to the decoder's nominal so the ratio is exactly 1.0 (bit-exact path, no interpolation).
        if (decoder_){
            const double nom = (double)decoder_->samplerate();
            if (nom > 0 && samplerate_ > 0 && samplerate_ != nom
                && std::fabs(samplerate_ - nom) < nom * 0.001){
                static std::atomic<uint32_t> srlogcnt{0};
                if ((srlogcnt.fetch_add(1, std::memory_order_relaxed) % 4096u) == 0u){
                    fprintf(stderr, "[AOO-SR] raw=%.6f nominal=%.0f (snapped)\n",
                            samplerate_, nom);
                }
                samplerate_ = nom;
            }
        }

        // write audio into resampler
        const aoo_sample *blk = audioqueue_.read_data();
        if (info.refill && dry_fade_on_ && bframes > 0 && (size_t) nsamples <= scratch_.size()){
            // A refill block is time without sound from the stream. In a dry spell the ring-out goes on through
            // it; when depth is added while playing, the ring-out starts here. Either way the fade-in waits for
            // the first real block.
            if (!dry_){
                ro_base_ = hist_wf_; ro_pos_ = 0; fi_left_ = 0;
                ro_period_ = ro_find_period(nchannels, decoder_->samplerate());
                ro_span_ = ro_period_ > 0 ? ro_total_pitch_ : std::min<int32_t>(ro_total_, hist_nf_ - (hist_nf_ % bframes));
                ro_left_ = ro_span_;
                dry_ = true;
            }
            ro_block(scratch_.data());
            resampler_.write(scratch_.data(), nsamples);
        } else {
            const aoo_sample *played = blk;
            if (fi_left_ == 0) xf_ease_ = false;
            if (info.splice && !dry_ && xf_total_ > 0 && hist_frames_ > 0 && bframes > 0){
                // A join made on the network side: the sound before it goes on (period by period, or backwards)
                // and what follows fades in across it. Nothing is held back; the crossing takes the place of the
                // first blocks after the join.
                ro_base_ = hist_wf_; ro_pos_ = 0;
                ro_period_ = ro_find_period(nchannels, decoder_->samplerate());
                xf_ease_ = ro_period_ > 0;
                const int32_t have = hist_nf_ - (hist_nf_ % bframes);
                if (ro_period_ > 0 || have >= xf_total_){
                    ro_left_ = xf_total_; ro_span_ = 4 * xf_total_;   // level: the fade-in alone shapes the crossing
                } else {
                    ro_left_ = ro_span_ = have;
                }
                fi_span_ = fi_left_ = xf_total_;
            }
            if (dry_ && fi_left_ == 0){   // the first block after a dry spell (or after a cut) starts the fade-in
                fi_span_ = fi_left_ = std::max<int32_t>(1, fi_total_);
                hist_nf_ = 0;             // a later ring-out must not reach back across the gap
            }
            dry_ = false;
            if (fi_left_ > 0 && bframes > 0 && (size_t) nsamples <= scratch_.size()){
                // the stream fades in, across what is left of the ring-out
                for (int j = 0; j < bframes; ++j){
                    float gin = 1.0f;
                    if (fi_left_ > 0){
                        gin = 0.5f - 0.5f * std::cos(3.14159265f * (float)(fi_span_ - fi_left_ + 1) / (float) fi_span_);
                        --fi_left_;
                    }
                    for (int c = 0; c < nchannels; ++c) scratch_[(size_t) j * nchannels + c] = blk[j * nchannels + c] * gin;
                    if (ro_left_ > 0){
                        const float gro = ro_gain() * (1.0f - gin);
                        ro_put(scratch_.data() + (size_t) j * nchannels, gro, true);
                    }
                    if (xf_ease_){
                        // the repeated period starts where the sound left off: the mismatch one period back is
                        // taken out at the join and let go across the crossing
                        const aoo_sample* a = ro_frame(0); const aoo_sample* b = ro_frame(ro_period_);
                        const float w = (1.0f - gin) * (1.0f - gin);
                        for (int c = 0; c < nchannels; ++c) scratch_[(size_t) j * nchannels + c] += (a[c] - b[c]) * w;
                    }
                }
                if (fi_left_ == 0) ro_left_ = 0;   // the ring-out ends with the fade-in
                played = scratch_.data();
            } else {
                ro_left_ = 0;
            }
            resampler_.write(played, nsamples);
            // keep what was played, for a ring-out
            if (hist_frames_ >= bframes && bframes > 0){
                const int32_t first = std::min<int32_t>(bframes, hist_frames_ - hist_wf_);
                std::copy(played, played + (size_t) first * nchannels, hist_.begin() + (size_t) hist_wf_ * nchannels);
                if (first < bframes) std::copy(played + (size_t) first * nchannels, played + nsamples, hist_.begin());
                hist_wf_ = (hist_wf_ + bframes) % hist_frames_;
                hist_nf_ = std::min<int32_t>(hist_frames_, hist_nf_ + bframes);
            }
        }

        audioqueue_.read_commit();
        trace_moves_.fetch_add(1, std::memory_order_relaxed);   // Trace


    }
    // update resampler
    // Drift ASRC — the network thread's ratio scales the SOURCE rate (source faster
    // than us -> consume source samples faster -> ratio_ < 1 in the resampler's terms).
    {
        double dr = drift_on_ ? drift_ratio_.load(std::memory_order_relaxed) : 1.0;
        // Glide: while a fast recovery is playing out excess depth, consume the source slightly faster. The speed-up
        // tapers with the remaining excess and moves in small steps, so there is no splice and no pitch jump.
        const double gmax = adapt_glide_max();
        if (gmax > 0 && (adapt_glide_g_ > 0 || adapt_glide_active_.load(std::memory_order_relaxed))){
            double want = 0.0;
            if (adapt_glide_active_.load(std::memory_order_relaxed)){
                const int32_t tgt = audioqueue_target_samples_.load(std::memory_order_relaxed) / std::max<int32_t>(1, (int32_t) audioqueue_.blocksize());
                const int32_t excess = (int32_t) audioqueue_.read_available() - tgt;
                if (excess > 0) want = std::min(gmax, excess * (gmax / 10.0));
            }
            const double dg = gmax * (double) numsampleframes / (0.25 * (double) std::max<int32_t>(1, s.samplerate()));   // about 0.25 s from zero to full
            adapt_glide_g_ += std::max(-dg, std::min(dg, want - adapt_glide_g_));
            dr *= (1.0 + adapt_glide_g_);
        }
        // Growing by glide: the source is consumed slightly slower until the frames owed have been gained. The
        // slow-down moves at the pace of the speed-up above and eases out so that it ends when nothing is owed.
        if (gmax > 0 && feed_pass == 0 && (adapt_grow_g_ > 0 || adapt_grow_pub_.load(std::memory_order_relaxed) > 0)){
            const int32_t owed = (holding || dry_) ? 0 : std::max<int32_t>(0, adapt_grow_pub_.load(std::memory_order_relaxed));
            const double sr = (double) std::max<int32_t>(1, s.samplerate());
            const double srcsr = (double) std::max<int32_t>(1, decoder_->samplerate());
            // frames owed by a level restore are gained more gently than the glide's own speed
            const int32_t capppm = adapt_grow_cap_ppm_pub_.load(std::memory_order_relaxed);
            const double gm = capppm > 0 ? std::min(gmax, capppm * 1e-6) : gmax;
            const double want = owed > 0 ? std::min(gm, std::sqrt(8.0 * gm * (double) owed / srcsr)) : 0.0;
            const double dg = gmax * (double) numsampleframes / (0.25 * sr);
            adapt_grow_g_ += std::max(-dg, std::min(dg, want - adapt_grow_g_));
            if (owed > 0){
                adapt_grow_acc_ += adapt_grow_g_ * (double) numsampleframes * srcsr / sr;
                const int32_t k = std::min<int32_t>(owed, (int32_t) adapt_grow_acc_);
                if (k > 0){ adapt_grow_acc_ -= k; adapt_grow_pub_.fetch_sub(k, std::memory_order_relaxed); }
            }
        }
        if (adapt_grow_g_ > 0) dr *= (1.0 - adapt_grow_g_);
        resampler_.update(samplerate_ * dr, s.real_samplerate());
    }
    if (resampler_.read_available() >= readsamples) break;
    }
    // Running dry (only on the change from playing to dry): the ring-out starts, the dry spell is counted now, and
    // playback holds until the buffer is back at its depth (see the top of this function).
    if (!holding && resampler_.read_available() < readsamples){
        if (streamstate_.update_state(AOO_SOURCE_STATE_STOP)){
            dry_ = true; fi_left_ = 0;
            ro_base_ = hist_wf_; ro_pos_ = 0;
            ro_period_ = (dry_fade_on_ && bframes > 0) ? ro_find_period(nchannels, decoder_->samplerate()) : 0;
            ro_span_ = (dry_fade_on_ && bframes > 0)
                ? (ro_period_ > 0 ? ro_total_pitch_ : std::min<int32_t>(ro_total_, hist_nf_ - (hist_nf_ % bframes))) : 0;
            ro_left_ = ro_span_;
            // push "stop" event
            event e;
            e.type = AOO_SOURCE_STATE_EVENT;
            e.source_state.endpoint = endpoint_;
            e.source_state.id = id_;
            e.source_state.state = AOO_SOURCE_STATE_STOP;
            push_event(e);
            trace_dry_.fetch_add(1, std::memory_order_relaxed);   // Trace (state-change only)
            // this doesn't do anything if the stream simply stopped
            streamstate_.set_underrun();
            if (late_resync_){
                gate_prev_ = 0; gate_dropped_ = 0; gate_frames_ = 0; gate_settle_ = 0;
                gate_refill_pub_.store(0, std::memory_order_relaxed);
                gate_fast_us_.store(0, std::memory_order_relaxed);
                gated_.store(true, std::memory_order_relaxed);
            }
        }
    }
    // While dry, the ring-out plays on: as many blocks as this callback needs.
    if (dry_ && ro_left_ > 0 && (size_t) nsamples <= scratch_.size()){
        while (ro_left_ > 0 && resampler_.read_available() < readsamples && resampler_.write_available() >= nsamples){
            ro_block(scratch_.data());
            resampler_.write(scratch_.data(), nsamples);
        }
    }
    // read samples from resampler
    
    //LOG_VERBOSE("s.blocksize: " << s.blocksize() << "  size: " << numsampleframes << "  stride: " << stride << " readsamp: " << readsamples << " ravail: " << resampler_.read_available() << " wavail: " << resampler_.write_available());
    
    const int32_t ready = (int32_t) resampler_.read_available();
    // While dry, what is there (the ring-out) is played now and padded with silence, so nothing stale comes out
    // after the gap. Any other short callback waits.
    const int32_t take = ready >= readsamples ? readsamples
                         : (dry_ && dry_fade_on_ && nchannels > 0) ? ready - (ready % nchannels) : 0;
    if (take > 0){
        auto buf = (aoo_sample *)alloca(readsamples * sizeof(aoo_sample));
        if (take < readsamples) std::fill(buf + take, buf + readsamples, 0);
        resampler_.read(buf, take);
        trace_reads_.fetch_add(1, std::memory_order_relaxed);   // Trace

        drift_frames_ += numsampleframes;   // Counted only when frames are really delivered, not on early returns

        // sum source into sink (interleaved -> non-interleaved),
        // starting at the desired sink channel offset.
        // out of bound source channels are silently ignored.
        for (int i = 0; i < nchannels; ++i){
            auto chn = i + channel_;
            // ignore out-of-bound source channels!
            if (chn < s.nchannels()){
                auto n = numsampleframes;
                auto out = buffer + stride * chn;
                for (int j = 0; j < n; ++j){
                    out[j] += buf[j * nchannels + i];
                }
            }
        }

        // LOG_DEBUG("read samples from source " << id_);

        if (!dry_ && streamstate_.update_state(AOO_SOURCE_STATE_PLAY)){
            // push "start" event
            event e;
            e.type = AOO_SOURCE_STATE_EVENT;
            e.source_state.endpoint = endpoint_;
            e.source_state.id = id_;
            e.source_state.state = AOO_SOURCE_STATE_PLAY;
            push_event(e);
        }

        return true;
    }
    return false;
}

int32_t source_desc::handle_events(aoo_eventhandler fn, void *user){
    // copy events - always lockfree! (the eventqueue is never resized)
    auto n = eventqueue_.read_available();
    if (n > 0){
        auto events = (event *)alloca(sizeof(event) * n);
        for (int i = 0; i < n; ++i){
            eventqueue_.read(events[i]);
        }
        auto vec = (const aoo_event **)alloca(sizeof(aoo_event *) * n);
        for (int i = 0; i < n; ++i){
            vec[i] = (aoo_event *)&events[i];
        }
        fn(user, vec, n);
    }
    return n;
}

// Network thread only. Writes silence blocks into the audioqueue until it holds
// (target - headroom) blocks.
int32_t source_desc::refill_silence_to_target(int32_t headroom_blocks){
    // Rate-limit the per-slot decode-failed warning (first 30, then every 200th, like
    // [SINK-RECOVERY]). A catastrophic-loss recovery iterates every slot of the jitter buffer, and
    // unconditional stderr writes would slow the hub thread enough to cause more underruns.
    static std::atomic<int> decfail_log_n{0};
    const int32_t want = std::max<int32_t>(0, governor_target_blocks_ - headroom_blocks);
    const auto nsamples = audioqueue_.blocksize();
    int32_t count = 0;
    while ((int32_t) audioqueue_.read_available() < want
           && audioqueue_.write_available() && infoqueue_.write_available()){
        auto ptr = audioqueue_.write_data();
        if (decoder_->decode(nullptr, 0, ptr, nsamples) < 0) {
            int n = decfail_log_n.fetch_add(1);
            if (n < 30 || (n % 200) == 0) {
                LOG_WARNING("decode failed nsamples: " << nsamples << " audioqavail: " << audioqueue_.write_available() << " (#" << n << ")");
            }
        }
        audioqueue_.write_commit();
        // push nominal samplerate + current channel
        block_info i;
        i.sr = decoder_->samplerate();
        i.channel = channel_;
        i.refill = 1;
        infoqueue_.write(i);
        count++;
    }
    return count;
}

// Network thread only. Skip n sequence
// numbers starting at next_: whatever of them is physically queued is popped
// (ack entries released), the rest are discarded by check_packet ("discarded
// old block") when they arrive — including any redundancy duplicates and
// resends. The first block after the skipped range gets the fade-in splice.
void source_desc::skip_ahead(int32_t n){
    if (n <= 0) return;
    next_ += n;
    while (!blockqueue_.empty() && blockqueue_.front().sequence < next_){
        ack_list_.remove(blockqueue_.front().sequence);
        blockqueue_.pop_front();
    }
    nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);
}

bool source_desc::check_packet(const data_packet &d){
    if (d.sequence < next_){
        // block too old, discard!
        LOG_VERBOSE("discarded old block " << d.sequence);
        // out of order and too late for its place: how late, in blocks
        if (d.sequence < newest_ && d.framenum == 0) sink_evlog("late_discard", newest_ - d.sequence);
        return false;
    }
    auto diff = d.sequence - newest_;

    // check for large gap between incoming block and most recent block
    // (either network problem or stream has temporarily stopped.)
    bool large_gap = newest_ > 0 && diff > gap_limit();

    // check if we need to recover
    bool recover = streamstate_.need_recover();

    // check for empty block (= skipped)
    bool dropped = d.totalsize == 0;

    // check for buffer underrun
    bool underrun = streamstate_.have_underrun();

    // check and update newest sequence number
    if (diff < 0){
        // TODO the following distinction doesn't seem to work reliably.
        if (ack_list_.find(d.sequence)){
            LOG_DEBUG("resent block " << d.sequence);
            streamstate_.add_resent(1);
        } else {
            LOG_VERBOSE("block " << d.sequence << " out of order!");
            streamstate_.add_reordered(1);
        }
    } else {
        if (newest_ > 0 && diff > 1){
            LOG_VERBOSE("skipped " << (diff - 1) << " blocks");
        }
        // update newest sequence number
        newest_ = d.sequence;
        newest_pub_.store(newest_, std::memory_order_relaxed);   
    }

    // A source-side skip ("dropped", totalsize==0: the sender has nothing for ONE slot) is not a
    // buffer failure. Full recovery would clear the backlog and refill with silence, so handle it
    // as a single-block splice: advance, fade, one lost, done.
    if (dropped && !large_gap && !recover && !underrun){
        sink_evlog("recovery_dropped", (int32_t)blockqueue_.size());
        streamstate_.add_lost(1);
        g_sbLostSite[0].fetch_add((uint64_t)(1), std::memory_order_relaxed);   // Per-reason lost counter (SB-DROPS)
        next_++;
        nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);
        return false;
    }

    if (large_gap || recover || dropped || underrun){
        sink_evlog(large_gap ? "recovery_large_gap" : recover ? "recovery_recover"
                   : dropped ? "recovery_dropped" : "recovery_underrun", (int32_t)blockqueue_.size());
        if (!dropped) rx_underruns_pub_.fetch_add(1, std::memory_order_relaxed);   // Receive-health counter
        if (kSinkDebug) {
            static std::atomic<int> recov_log_n{0};
            int n = recov_log_n.fetch_add(1);
            if (n < 30 || (n % 200) == 0) {
                std::cerr << "[SINK-RECOVERY] #" << n
                          << " reason=" << (large_gap ? "large_gap " : "")
                                        << (recover   ? "recover "   : "")
                                        << (dropped   ? "dropped "   : "")
                                        << (underrun  ? "underrun "  : "")
                          << "diff=" << diff
                          << " seq=" << d.sequence
                          << " newest=" << newest_
                          << " bq_cap=" << blockqueue_.capacity()
                          << " bq_size=" << blockqueue_.size()
                          << " aq_avail=" << audioqueue_.write_available()
                          << " totalsize=" << d.totalsize
                          << "\n";
            }
        }
        // Completed depth the audio thread could still reach at this moment. An underrun recovery should
        // always log 0 here; a non-zero value means the consumer starved with audio in the ring
        // (resampler-side issue).
        sink_evlog("recovery_aq", (int32_t) audioqueue_.read_available());
        if (underrun){   // Had arrivals stopped, or did consumption outrun them?
            sink_evlog("underrun_since_fresh_ms", adapt_last_arrival_ >= 0 ? (int32_t) ((sb_wall_seconds() - adapt_last_arrival_) * 1e3) : -1);
            sink_evlog("underrun_seq_gap", (int32_t) (d.sequence - newest_));
        }
        // Adaptive depth — only TRUE starvation feeds the glitch budget
        // (loss = drop_unresent, PLC only; source skips = 'dropped', not counted).
        if (adapt_on_ && underrun) adapt_underruns_sec_++;
        drift_dirty_sec_++;   // Recovery refill is not skew
        // record dropped blocks
        // Report exactly 1 so underrun recoveries (empty blockqueue) are visible to the auto-buffer
        // control loop, never the queue size: size-proportional reports form a positive feedback loop
        // (bigger buffer -> bigger reported loss -> harder AutoFull growth). One recovery = one grow
        // event. Gap accounting below is separate.
        streamstate_.add_lost(1);
        g_sbLostSite[1].fetch_add((uint64_t)(1), std::memory_order_relaxed);   // Per-reason lost counter (SB-DROPS)
        if (diff > 1){
            // record gap (measured in blocks)
            streamstate_.add_gap(diff - 1);
        }
        // clear the block queue and fill audio buffer with zeros.
        blockqueue_.clear();
        ack_list_.clear();
        const bool jumped = next_ != d.sequence;
        next_ = d.sequence;
        // Refill to the target depth, not the ring's capacity (see refill_silence_to_target()).
        // Tiny buffers (target <= 2) refill fully, because keeping a slot free would leave them nearly
        // empty and re-dry at once; incoming blocks are absorbed by the blockqueue. Normal buffers keep
        // one slot of headroom so the next real block enters immediately.
        const int count = refill_silence_to_target((governor_target_blocks_ <= 2) ? 0 : 1);
        gate_refill_pub_.fetch_add(count, std::memory_order_relaxed);   // the audio side does not take these for arrivals
        adapt_grow_pub_.store(0, std::memory_order_relaxed);            // the refill has set the depth
        sink_evlog("recovery_fill", count);
        if (count > 0) refill_pending_.store(1, std::memory_order_relaxed);   // Overshoot after this refill is drained at once

        if (count > 0){
            auto reason = large_gap ? "transmission gap"
                          : recover ? "sink xrun"
                          : dropped ? "source xrun"
                          : underrun ? "buffer underrun"
                          : "?";
            LOG_VERBOSE("wrote " << count << " empty blocks for " << reason);
            //if (large_gap > 0) {
            nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);
            //}
        } else if (jumped && splice_xfade_){
            nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);   // a jump with nothing refilled is a join too
        }

        if (dropped){
            next_++;
            nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);
            return false;
        }
    }
    return true;
}

bool source_desc::add_packet(const data_packet& d){
    auto block = blockqueue_.find(d.sequence);
    if (!block){
        if (blockqueue_.full() && gated_.load(std::memory_order_relaxed)){
            // The audio side is holding after a dry spell and the held burst is longer than both queues: the
            // oldest queued block is late anyway.
            const auto old = blockqueue_.front().sequence;
            ack_list_.remove(old);
            blockqueue_.pop_front();
            if (next_ <= old) next_ = old + 1;
            nextneedsfadein_ = next_;
        }
        if (blockqueue_.full()){
            // if the queue is full, we have to drop a block;
            // in this case we send a block of zeros to the audio buffer.
            auto old = blockqueue_.front().sequence;
            // first we check if the first (complete) block is about to be read next,
            // which means that we have a buffer overflow (the source is too fast)
            if (old == next_ && blockqueue_.front().complete()){
                // Trickle skim: producer-faster-than-consumer skew (~44 ppm = one 128smp block per minute)
                // lands here. Skim exactly ONE oldest block per detection: a single-block trim, no zero-refill,
                // no mass drop, so latency oscillates +-1 block around the working point.
                // SB_AOO_SKIM=1 enables it (env or taps file; default off).
                static int skim_enabled = -1;
                if (skim_enabled < 0){
                    const char* e = getenv("SB_AOO_SKIM");
                    if (e && *e){ skim_enabled = atoi(e) != 0; }
                    else {
                        skim_enabled = 0;  // default off
                        FILE* cf = sb_taps_fopen();
                        if (cf){
                            char line[256];
                            while (fgets(line, sizeof(line), cf)){
                                if (!strncmp(line, "SB_AOO_SKIM=", 12)){
                                    skim_enabled = atoi(line + 12) != 0;
                                    break;
                                }
                            }
                            fclose(cf);
                        }
                    }
                    fprintf(stderr, "aoo_sink: trickle skim = %d\n", skim_enabled);
                }
                if (skim_enabled){
                    ack_list_.remove(blockqueue_.front().sequence);
                    blockqueue_.pop_front();
                    next_ = old + 1;
                    streamstate_.add_lost(1);
                    g_sbLostSite[2].fetch_add((uint64_t)(1), std::memory_order_relaxed);   // Per-reason lost counter (SB-DROPS)
                    LOG_VERBOSE("skimmed 1 block to relieve skew overrun");
                } else {
                // clear the block queue and fill audio buffer with zeros.
                // Reached only when the audioqueue itself is full (target + bqcap blocks) AND the blockqueue
                // is full behind it, i.e. the governor is off (SB_AOO_DRAIN=0) and the source runs fast.
                // The excess sits in the audioqueue, which this thread cannot pop, so the depth is reset to the
                // target by skipping ahead: the in-flight sequences that would refill it are discarded on arrival.
                const int32_t nqueued = blockqueue_.size();
                blockqueue_.clear();
                ack_list_.clear();
                // push empty blocks to keep the buffer at the target (headroom
                // rule as in check_packet) — a no-op here, the ring is full.
                const int count = refill_silence_to_target((governor_target_blocks_ <= 2) ? 0 : 1);
                // record dropped blocks
                streamstate_.add_lost(nqueued);
                g_sbLostSite[3].fetch_add((uint64_t)(nqueued), std::memory_order_relaxed);   // Per-reason lost counter (SB-DROPS)
                // update 'next'!
                next_ = d.sequence;
                LOG_VERBOSE("dropped " << nqueued << " blocks to handle buffer overrun ("
                            << count << " silence blocks written)");
                sink_evlog("overflow_clear", nqueued);
                const int32_t excess = (int32_t) audioqueue_.read_available() - governor_target_blocks_;
                if (excess > 0){
                    skip_ahead(excess);
                    sink_evlog("overflow_skip", excess);
                } else if (count == 0 && splice_xfade_){
                    nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);
                }
                if (d.sequence < next_){
                    // this packet is inside the skipped range
                    return false;
                }
                }
            } else {
                if (audioqueue_.write_available() && infoqueue_.write_available()){
                    auto ptr = audioqueue_.write_data();
                    auto nsamples = audioqueue_.blocksize();
                    decoder_->decode(nullptr, 0, ptr, nsamples);
                    audioqueue_.write_commit();
                    // push nominal samplerate + current channel
                    block_info i;
                    i.sr = decoder_->samplerate();
                    i.channel = channel_;
                    infoqueue_.write(i);
                }
                // record dropped block
                streamstate_.add_lost(1);
                g_sbLostSite[4].fetch_add((uint64_t)(1), std::memory_order_relaxed);   // Per-reason lost counter (SB-DROPS)
                // remove block from acklist
                ack_list_.remove(old);
                // update 'next'!
                if (next_ <= old){
                    next_ = old + 1;
                }
                LOG_VERBOSE("dropped block " << old << " (queue full)");
            }
        }
        // add new block
        double srate = d.samplerate > 0 ? d.samplerate : samplerate_;
        int chan = d.channel >= 0 ? d.channel : channel_;
        block = blockqueue_.insert(d.sequence, srate,
                                   chan, d.totalsize, d.nframes);
    } else if (block->has_frame(d.framenum)){
        LOG_VERBOSE("frame " << d.framenum << " of block " << d.sequence << " already received!");
        return false;
    }

    // add frame to block
    block->add_frame(d.framenum, (const char *)d.data, d.size);

#if 0
    if (block->complete()){
        // remove block from acklist as early as possible
        ack_list_.remove(block->sequence);
    }
#endif
    return true;
}

// True if any block after 'next' in the queue is complete (frames of the head block that are
// still missing at that point are lost, not in flight). blockqueue_ is sorted by sequence; it holds a handful of blocks.
template <typename It>
static bool sb_newer_block_complete_impl(It from, It end, int32_t next){
    for (auto it = from; it != end; ++it){
        if (it->sequence > next && it->complete()) return true;
    }
    return false;
}

// Sum of a[i] * b[i], kept in several running sums so the compiler can use vector registers.
static float ro_dot(const float* a, const float* b, int n){
    enum { K = 32 };
    float acc[K] = {0};
    int i = 0;
    for (; i + K <= n; i += K){
        for (int k = 0; k < K; ++k) acc[k] += a[i + k] * b[i + k];
    }
    for (; i < n; ++i) acc[0] += a[i] * b[i];
    for (int w = K / 2; w > 0; w /= 2){
        for (int k = 0; k < w; ++k) acc[k] += acc[k + w];
    }
    return acc[0];
}

// n interleaved frames, each summed to mono.
static void ro_mono(const aoo_sample* f, int nch, int n, float* out){
    if (nch == 1){
        for (int j = 0; j < n; ++j) out[j] = (float) f[j];
    } else if (nch == 2){
        for (int j = 0; j < n; ++j) out[j] = (float) f[2 * j] + (float) f[2 * j + 1];
    } else {
        for (int j = 0; j < n; ++j, f += nch){
            float v = (float) f[0];
            for (int c = 1; c < nch; ++c) v += (float) f[c];
            out[j] = v;
        }
    }
}

// Audio thread, once at the start of a dry spell: the period of the sound just played, in frames, or 0 when it has
// no clear pitch. Autocorrelation of the last 40 ms (mono, every fourth frame) over periods of 2 to 25 ms, then one
// pass at full rate around the best one. The history is copied once to a mono run, so every sum runs over plain
// arrays; the energy of the moving window is updated per lag, not summed again.
int32_t source_desc::ro_find_period(int32_t nchannels, int32_t samplerate) const {
    if (hist_frames_ <= 0 || nchannels <= 0 || samplerate <= 0) return 0;
    if (!ro_fast()) return ro_find_period_ref(nchannels, samplerate);
    const int stride = 4;
    const int N = std::min<int>(800, std::min<int>(hist_nf_, samplerate * 65 / 1000) / stride);
    if (N < 240) return 0;
    const int minLag = std::max<int>(4, samplerate * 2 / 1000 / stride);
    const int maxLag = std::min<int>(N / 2, samplerate * 25 / 1000 / stride);
    const int win = std::min<int>(N - maxLag, samplerate * 40 / 1000 / stride);
    if (maxLag <= minLag || win < 60) return 0;
    // the newest frames as one mono run in time order; 'now' is one past the newest
    enum { kSpan = 4096 };
    const int span = std::min<int>(hist_nf_, std::max<int>(N * stride, samplerate * 20 / 1000 + (maxLag + 1) * stride));
    if (span > kSpan) return ro_find_period_ref(nchannels, samplerate);
    float fm[kSpan];
    {
        int32_t start = (ro_base_ - span) % hist_frames_;
        if (start < 0) start += hist_frames_;
        const int first = std::min<int>(span, hist_frames_ - start);
        ro_mono(hist_.data() + (size_t) start * nchannels, nchannels, first, fm);
        if (first < span) ro_mono(hist_.data(), nchannels, span - first, fm + first);
    }
    const float* now = fm + span;
    // every fourth frame, oldest first
    float dm[800];
    for (int i = 0; i < N; ++i) dm[i] = now[-1 - (N - 1 - i) * stride];
    const float* cur = dm + (N - win);
    double e0 = 0;
    for (int i = 0; i < win; ++i) e0 += (double) cur[i] * (double) cur[i];
    if (e0 <= 0) return 0;   // silence
    // energy of the window one lag back; it moves by one frame per lag
    double el = 0;
    for (int j = N - win - minLag; j < N - minLag; ++j) el += (double) dm[j] * (double) dm[j];
    float best = 0; int bestLag = 0;
    float sc[512];
    for (int lag = minLag; lag <= maxLag && lag < 512; ++lag){
        const float num = ro_dot(cur, cur - lag, win);
        const float den = (float) (e0 + el);
        sc[lag] = den > 1e-9f ? 2.0f * num / den : 0.0f;   // 1 = the same shape one period back
        if (sc[lag] > best){ best = sc[lag]; bestLag = lag; }
        const int in = N - win - lag - 1, out = N - 1 - lag;
        if (in >= 0) el += (double) dm[in] * (double) dm[in] - (double) dm[out] * (double) dm[out];
    }
    if (best < 0.6f || bestLag == 0) return 0;
    // the shortest period that fits nearly as well (a note, not two or three of its periods)
    sc[minLag - 1] = 0.0f;   // below the range: no fit
    for (int lag = minLag; lag < bestLag; ++lag){
        if (sc[lag] >= 0.92f * best && sc[lag] >= sc[lag - 1] && sc[lag] >= sc[lag + 1]){ bestLag = lag; break; }
    }
    // full rate around it
    int P = bestLag * stride; float pbest = -1;
    const int fwin = std::min<int>(samplerate * 20 / 1000, hist_nf_ - (bestLag * stride + stride + 1));
    if (fwin < 64) return 0;
    const float* a = now - fwin;
    const float ea = ro_dot(a, a, fwin);
    for (int cand = bestLag * stride - (stride - 1); cand <= bestLag * stride + (stride - 1); ++cand){
        const float num = ro_dot(a, a - cand, fwin);
        const float den = ea + ro_dot(a - cand, a - cand, fwin);
        const float sc2 = den > 1e-9f ? 2.0f * num / den : 0.0f;
        if (sc2 > pbest){ pbest = sc2; P = cand; }
    }
    // needs two periods of history behind the start for the ease at each turn
    if (P < 16 || hist_nf_ < 2 * P + 8) return 0;
    return P;
}

// The same search straight from the history ring, one frame at a time (SB_AOO_RO_FAST=0, and rates whose mono run
// would not fit above).
int32_t source_desc::ro_find_period_ref(int32_t nchannels, int32_t samplerate) const {
    if (hist_frames_ <= 0 || nchannels <= 0 || samplerate <= 0) return 0;
    const int stride = 4;
    const int N = std::min<int>(800, std::min<int>(hist_nf_, samplerate * 65 / 1000) / stride);
    if (N < 240) return 0;
    auto frame = [&](int32_t back) -> const aoo_sample* {
        int32_t idx = (ro_base_ - 1 - back) % hist_frames_;
        if (idx < 0) idx += hist_frames_;
        return hist_.data() + (size_t) idx * nchannels;
    };
    float mono[800];
    for (int i = 0; i < N; ++i){
        const aoo_sample* f = frame((N - 1 - i) * stride);
        float v = 0; for (int c = 0; c < nchannels; ++c) v += (float) f[c];
        mono[i] = v;
    }
    const int minLag = std::max<int>(4, samplerate * 2 / 1000 / stride);
    const int maxLag = std::min<int>(N / 2, samplerate * 25 / 1000 / stride);
    const int win = std::min<int>(N - maxLag, samplerate * 40 / 1000 / stride);
    if (maxLag <= minLag || win < 60) return 0;
    float best = 0; int bestLag = 0;
    float sc[512];
    for (int lag = minLag; lag <= maxLag && lag < 512; ++lag){
        float num = 0, den = 0;
        for (int i = N - 1; i >= N - win; --i){
            num += mono[i] * mono[i - lag];
            den += mono[i] * mono[i] + mono[i - lag] * mono[i - lag];
        }
        sc[lag] = den > 1e-9f ? 2.0f * num / den : 0.0f;   // 1 = the same shape one period back
        if (sc[lag] > best){ best = sc[lag]; bestLag = lag; }
    }
    if (best < 0.6f || bestLag == 0) return 0;
    // the shortest period that fits nearly as well (a note, not two or three of its periods)
    for (int lag = minLag; lag < bestLag; ++lag){
        if (sc[lag] >= 0.92f * best && sc[lag] >= sc[lag - 1] && sc[lag] >= sc[lag + 1]){ bestLag = lag; break; }
    }
    // full rate around it
    int P = bestLag * stride; float pbest = -1;
    const int fwin = std::min<int>(samplerate * 20 / 1000, hist_nf_ - (bestLag * stride + stride + 1));
    if (fwin < 64) return 0;
    for (int cand = bestLag * stride - (stride - 1); cand <= bestLag * stride + (stride - 1); ++cand){
        float num = 0, den = 0;
        for (int i = 0; i < fwin; ++i){
            const aoo_sample* a = frame(i); const aoo_sample* b = frame(i + cand);
            float va = 0, vb = 0; for (int c = 0; c < nchannels; ++c){ va += (float) a[c]; vb += (float) b[c]; }
            num += va * vb; den += va * va + vb * vb;
        }
        const float sc2 = den > 1e-9f ? 2.0f * num / den : 0.0f;
        if (sc2 > pbest){ pbest = sc2; P = cand; }
    }
    // needs two periods of history behind the start for the ease at each turn
    if (P < 16 || hist_nf_ < 2 * P + 8) return 0;
    return P;
}

void source_desc::governor_thresholds(int32_t T){
    governor_arm_blocks_ = gov_arm_for(T, governor_v4_, adapt_on_);
    const int32_t room = adapt_on_ ? (int32_t) blockqueue_.capacity() : T + std::max<int32_t>(gov_bq_extra_, governor_arm_blocks_ + 3);
    governor_emerg_lead_ = governor_v4_ ? std::max<int32_t>(governor_arm_blocks_ + 1, room - 2) : 5;
}

// An iso sink's queue is sized for its largest depth; the limits follow the depth in use, as they did when the
// queue was sized for it.
int32_t source_desc::gap_limit() const {
    return iso_cap_blocks_ > 0 ? governor_target_blocks_ + std::max<int32_t>(gov_bq_extra_, governor_arm_blocks_ + 3)
                               : (int32_t) blockqueue_.capacity();
}

// A block that is missing while newer ones are here may only be out of order. SB_AOO_LATE_WAIT_BLOCKS=<n> waits for
// it while fewer than n newer blocks have come and its place in the audio queue is not needed yet. Off by default:
// the blocks held behind it are only handed on at the next arrival, so while the wait lasts the buffer is that much
// shallower against a gap in the arrivals.
bool source_desc::late_can_wait(const sink& s, int32_t missing, int32_t next) const {
    if (!aoo_sb_loss_fill_on() || s.resend_limit() > 0 || missing < 1) return false;
    if (gated_.load(std::memory_order_relaxed)) return false;
    static const int32_t cap = std::max<int32_t>(0, sink_tap_int("SB_AOO_LATE_WAIT_BLOCKS", 0, nullptr));
    const int32_t floor = percb_pub_.load(std::memory_order_relaxed) + 1;
    const int32_t room = std::min<int32_t>(cap, governor_target_blocks_ - floor);
    if (room < 1) return false;
    if ((int32_t) audioqueue_.read_available() <= floor) return false;
    return newest_ - next < room;
}

void source_desc::process_blocks(const sink& s){
    g_sbEvSink = s.id(); g_sbEvSrc = id_;   // Evlog stream identity
    // Transfer all consecutive complete blocks as long as
    // no previous (expected) blocks are missing.
    if (blockqueue_.empty()){
        gate_lead_pub_.store(0, std::memory_order_relaxed);
        return;
    }

    auto b = blockqueue_.begin();
    int32_t next = next_;
    while (b != blockqueue_.end() && audioqueue_.write_available())
    {
        const char *data;
        int32_t size;
        block_info i;
        const bool dofadein = (splice_xfade_ ? next : b->sequence) == nextneedsfadein_;
        
        if (b->sequence == next && b->complete()){
            // block is ready
            LOG_DEBUG("write samples (" << b->sequence << ")");
            data = b->data();
            size = b->size();
            i.sr = b->samplerate;
            i.channel = b->channel;

            b++;
        } else if (!ack_list_.get(next).remaining()
                   && (s.resend_limit() > 0 || sb_newer_block_complete_impl(b, blockqueue_.end(), next))
                   && !late_can_wait(s, b->sequence - next, next)){
            // block won't be resent, just drop it
            // With resend off, remaining is 0 from the start, so the first frame of a multi-frame block would
            // make the still-incomplete head block "unresent". Instead, with resend off, an incomplete head
            // block is given up only once a newer block has been fully received: its missing frames are then
            // really lost. A missing single-frame block is unaffected (the newer block is already there).
            data = nullptr;
            size = 0;
            i.sr = decoder_->samplerate();
            i.channel = channel_;

            if (b->sequence == next){
                b++;
            }

            sink_evlog("drop_unresent", next);
            LOG_VERBOSE("dropped block " << next);
            streamstate_.add_lost(1);
            g_sbLostSite[5].fetch_add((uint64_t)(1), std::memory_order_relaxed);   // Per-reason lost counter (SB-DROPS)
        } else {
            // wait for block
            break;
        }

        next++;

        // decode data and push samples
        auto ptr = audioqueue_.write_data();
        auto nsamples = audioqueue_.blocksize();
        // decode audio data
        // Masked stream → expand the blob first (PLC path with data == nullptr unchanged)
        const int32_t decres = (data && (protocol_flags_ & AOO_PROTOCOL_FLAG_IDLE_MASK))
            ? decode_masked(data, size, ptr, nsamples)
            : decoder_->decode(data, size, ptr, nsamples);
        if (decres < 0){
            LOG_WARNING("aoo_sink: couldn't decode block!");
            // decoder failed - fill with zeros
            std::fill(ptr, ptr + nsamples, 0);
        }
        else if (dofadein && splice_xfade_) {
            i.splice = 1;   // crossed over on the audio side
            nextneedsfadein_ = -1;
        }
        else if (dofadein) {
            // fade the samples in
            LOG_VERBOSE("fading in block");
            auto nchannels = decoder_->nchannels();
            const int sframes = nsamples/nchannels;
            for (int i = 0; i < nchannels; ++i){
                float gain = 0.0f;
                const float gaindelta = 1.0f / sframes;
                for (int j = 0; j < sframes; ++j){
                    ptr[j*nchannels+i] *= gain;
                    gain += gaindelta;
                }
            }                   
            
            nextneedsfadein_ = -1;
        }
        audioqueue_.write_commit();

        // push info
        infoqueue_.write(i);
    }
    next_ = next;
    // pop blocks
    auto count = b - blockqueue_.begin();
    while (count--){
    #if 1
        // remove block from acklist
        ack_list_.remove(blockqueue_.front().sequence);
    #endif
        // pop block
        LOG_DEBUG("pop block " << blockqueue_.front().sequence);
        blockqueue_.pop_front();
    }
    LOG_DEBUG("next: " << next_);
    // finished blocks the audio queue had no room for: the audio side keeps holding while there are any
    gate_lead_pub_.store((!audioqueue_.write_available() && !blockqueue_.empty()) ? (int32_t) blockqueue_.size() : 0, std::memory_order_relaxed);

    // ─── DEPTH GOVERNOR (SB_AOO_DRAIN, default on) ───
    // ~44 ppm producer/consumer clock skew deposits one complete block per minute behind a full
    // audioqueue; left alone, that is an RTT sawtooth. The governor bleeds the skew on the network
    // thread, with thresholds scaled to the target (computed in do_update, see there):
    //   * HYSTERESIS: arm when total completed depth exceeds target + H, H = max(2, ceil(target/2));
    //     once armed, bleed down and disarm at depth <= target. Target = committed/manual buffer size
    //     in blocks (governor_target_blocks_, captured in do_update from s.buffersize()).
    //   * DWELL: a non-emergency drain needs the armed state to have persisted >= 250 ms. Jitter
    //     un-arms within one callback period and never splices; skew / recovery excess is permanent
    //     and drains.
    //   * RATE LIMIT: at most 1 non-emergency drain per 5 s.
    //   * EMERGENCY only when completed lead >= E = max(H+1, bqcap-2), i.e. the blockqueue is about
    //     to hit the mass-clear overflow path; rate-limited to >= 250 ms apart unless one block from
    //     overflow.
    //   * ONE SPLICE PER DRAIN: pop the whole excess (down to target) with a single fade, using the
    //     sink's own splice softening (nextneedsfadein_).
    // SB_AOO_GOV_V4=0 selects fixed thresholds: H = 2, emergency at lead > 4, one block per drain,
    // no dwell.
    {
        static int drain_enabled = -1;
        if (drain_enabled < 0){
            const char* e = getenv("SB_AOO_DRAIN");
            if (e && *e){ drain_enabled = atoi(e) != 0; }
            else {
                // Default on: a player with no taps file must get the governor.
                // SB_AOO_DRAIN=0 (env or taps) disables it.
                drain_enabled = 1;
                FILE* cf = sb_taps_fopen();
                if (cf){
                    char line[256];
                    while (fgets(line, sizeof(line), cf)){
                        if (!strncmp(line, "SB_AOO_DRAIN=", 13)){
                            drain_enabled = atoi(line + 13) != 0;
                            break;
                        }
                    }
                    fclose(cf);
                }
            }
            fprintf(stderr, "aoo_sink: depth governor = %d\n", drain_enabled);
        }
        // ─── LEAD HAND-OFF: the governor's "lead" is EXCESS ───
        // With audioqueue capacity = target + bqcap (do_update), completed
        // consecutive blocks never wait in the blockqueue: the decode loop
        // above hands every one of them to the audio thread at completion.
        // So the quantity to trim is the completed depth above the target:
        //   excess = qblocks + lead - pending - target.
        //   * qblocks  audioqueue blocks (what the consumer can reach)
        //   * lead     completed consecutive blocks still in the blockqueue:
        //              only ever > 0 when the audioqueue is physically full
        //              (governor off / burst beyond capacity)
        //   * pending  sequences already skipped by a previous drain that have
        //              not arrived yet (next_ - newest_ - 1, clipped at 0): a
        //              skip-ahead drain takes effect one block per period as
        //              the skipped sequences arrive and are discarded, so the
        //              depth it already committed to remove is subtracted here;
        //              otherwise the emergency bypass would re-fire on every
        //              packet of the window and chain-splice.
        // DRAIN: the excess cannot be popped from the blockqueue (it is in the
        // SPSC ring, owned by its consumer). npop blocks are removed as the
        // CONTIGUOUS sequences next_ .. next_+npop-1: whatever of them is
        // physically queued (lead) is popped, the remainder is skipped ahead
        // (skip_ahead) and discarded on arrival, with a single fade splice at
        // next_+npop. The latency drop is realised over npop block periods.
        static const int32_t depth_trace_tap = sink_tap_int("SB_AOO_DEPTH_TRACE", 0, nullptr);   // Trace/ASRC run with the governor off too
        if (drain_enabled || depth_trace_tap > 0 || drift_on_){
            int32_t lead = 0;
            if (!blockqueue_.empty() && blockqueue_.front().sequence > next_ && late_can_wait(s, blockqueue_.front().sequence - next_, next_)){
                // held behind a block that is waited for: they are depth all the same
                lead = blockqueue_.front().sequence - next_;
                int32_t seq = blockqueue_.front().sequence;
                for (auto it = blockqueue_.begin();
                     it != blockqueue_.end() && it->sequence == seq && it->complete();
                     ++it, ++seq) ++lead;
            } else
            if (!blockqueue_.empty() && blockqueue_.front().sequence == next_){
                int32_t seq = next_;
                for (auto it = blockqueue_.begin();
                     it != blockqueue_.end() && it->sequence == seq && it->complete();
                     ++it, ++seq) ++lead;
            }
            const int32_t qblocks = audioqueue_.read_available();
            const int32_t target = governor_target_blocks_ > 0 ? governor_target_blocks_ : qblocks;
            const int32_t pending = std::max<int32_t>(0, next_ - newest_ - 1);
            const int32_t depth = qblocks + lead - pending;
            const int32_t excess = depth - target;
            // Once-per-second depth trace (SB_AOO_DEPTH_TRACE=1) —
            // qblocks / lead / pending / target, to see the SHAPE of the excess the governor trims
            // (sawtooth = rate mismatch, steps = bursts or insertions). Network thread, rate-limited.
            {
                static const int32_t depth_trace = sink_tap_int("SB_AOO_DEPTH_TRACE", 0, nullptr);
                if (depth_trace > 0){
                    const double nowt = s.elapsed_time();
                    if (nowt - governor_last_depth_log_ >= 1.0){
                        governor_last_depth_log_ = nowt;
                        // detail = (source id mod 90) * 1000 + value: tells the feeds apart in the shared evlog
                        const int32_t tag = (int32_t)(((id_ % 90) + 90) % 90) * 1000;
                        sink_evlog("aq_depth", tag + std::min<int32_t>(999, std::max<int32_t>(0, depth)));
                        sink_evlog("aq_lead", tag + std::min<int32_t>(999, lead));
                        sink_evlog("aq_pending", tag + std::min<int32_t>(999, pending));
                        sink_evlog("aq_target", tag + std::min<int32_t>(999, target));
                        // feed tag (id mod 90) * 10^7 + sequence (fits int32 for ~1.8 h of stream); counters: tag*100000 + count
                        const int32_t ftag = (int32_t)(((id_ % 90) + 90) % 90);
                        sink_evlog("aq_seq", ftag * 10000000 + (newest_ % 10000000));
                        sink_evlog("aq_calls", ftag * 100000 + (int32_t) std::min<uint32_t>(99999u, trace_calls_.exchange(0, std::memory_order_relaxed)));
                        sink_evlog("aq_reads", ftag * 100000 + (int32_t) std::min<uint32_t>(99999u, trace_reads_.exchange(0, std::memory_order_relaxed)));
                        sink_evlog("aq_moves", ftag * 100000 + (int32_t) std::min<uint32_t>(99999u, trace_moves_.exchange(0, std::memory_order_relaxed)));
                        sink_evlog("aq_dry",   ftag * 100000 + (int32_t) std::min<uint32_t>(99999u, trace_dry_.exchange(0, std::memory_order_relaxed)));
                        // The resampler ratio actually in force (ppm), the source's stamped rate and the sink's real rate (mHz offsets from 48000)
                        sink_evlog("aq_ratio_ppm", (int32_t) std::lround((resampler_.ratio() - 1.0) * 1e6));
                        sink_evlog("aq_srfrom_mhz", (int32_t) std::lround((samplerate_ - (double) s.samplerate()) * 1000.0));
                        sink_evlog("aq_srto_mhz", (int32_t) std::lround((s.real_samplerate() - (double) s.samplerate()) * 1000.0));
                        sink_evlog("aq_dyn", s.dynamic_resampling_on() ? 1 : 0);
                    }
                }
            }
            if (adapt_shrink_pending_ && excess <= 0) adapt_shrink_pending_ = false;   // Nothing to drain
            if (excess <= 0 && adapt_glide_active_.load(std::memory_order_relaxed)){ adapt_glide_active_.store(false, std::memory_order_relaxed); sink_evlog("adapt_glide_done", depth); }
            if (adapt_grow_open_ && adapt_grow_pub_.load(std::memory_order_relaxed) <= 0){ adapt_grow_open_ = false; sink_evlog("adapt_grow_done", depth); }
            if (drift_on_) drift_tick(s, s.elapsed_time(), depth, target);   
            // While the audio side holds after a dry spell it trims the queue itself, from the front.
            const bool gated = gated_.load(std::memory_order_relaxed);
            if (gated) governor_armed_ = false;
            // Back at or under the target: what armed the governor was a clump of arrivals, not surplus. Without
            // this a clump stays armed through the dip and is drained at the next clump.
            // SB_AOO_GOV_DISARM=0: the armed state survives the dip.
            {
                static const int32_t disarm = sink_tap_int("SB_AOO_GOV_DISARM", 1, nullptr);
                if (disarm && excess <= 0) governor_armed_ = false;
            }
            if (drain_enabled && excess > 0 && !gated){
                const bool v4 = governor_v4_;
                // Fixed thresholds (+2 band, emergency at excess > 4) unless v4, which uses the
                // target-scaled thresholds computed once per rebuild in do_update().
                const int32_t arm_band = v4 ? governor_arm_blocks_ : 2;
                const int32_t emerg_lead = v4 ? governor_emerg_lead_ : 5;
                const int32_t bqcap = (int32_t) blockqueue_.capacity();
                const bool hardfull = excess >= emerg_lead; // overflow emergency
                const double now = s.elapsed_time(); // relaxed atomic load

                if (v4 && !governor_v4_logged_){
                    // first governed call after a rebuild: publish the thresholds
                    governor_v4_logged_ = true;
                    sink_evlog("governor_v4", target);
                    sink_evlog("governor_v4_slack", governor_slack_blocks_);
                    sink_evlog("governor_v4_arm", arm_band);
                    sink_evlog("governor_v4_emerg", emerg_lead);
                    sink_evlog("governor_v4_bqcap", bqcap);
                }

                if (depth > target + arm_band){
                    if (!governor_armed_){
                        governor_armed_ = true;
                        governor_armed_since_ = now;
                    }
                } else if (depth <= target){
                    governor_armed_ = false;
                }

                bool drain = false;
                const bool gliding = adapt_glide_active_.load(std::memory_order_relaxed);
                if (adapt_shrink_pending_){
                    // Adaptive retarget DOWN — one splice, now
                    drain = true;
                } else if (gliding){
                    // The excess is being played out; splice only when the audio queue is one block from full.
                    drain = qblocks >= (int32_t)(audioqueue_.capacity() / std::max<int32_t>(1, (int32_t) audioqueue_.blocksize())) - 1;
                    if (drain){ adapt_glide_active_.store(false, std::memory_order_relaxed); sink_evlog("adapt_glide_overflow", excess); }
                } else if (hardfull){
                    // Without v4 the emergency bypasses every limit. With v4, >= 250 ms between
                    // emergency drains (a 2-3 block burst can never chain), except when the depth
                    // is ONE block from the mass-clear overflow path in add_packet(), which is
                    // strictly worse than a splice.
                    drain = !v4 || excess >= bqcap - 1
                            || (now - governor_last_emerg_time_) >= 0.25;
                } else if (drift_on_ && drift_no_drain_){
                    // SB_AOO_DRIFT_NO_DRAIN: with the drift ASRC on, skip non-emergency drains, which
                    // would only splice jitter clumps. Emergency (near overflow) still drains.
                    drain = false;
                } else if (governor_armed_ && (now - governor_last_drain_time_) >= 5.0){
                    // v4 DWELL: the excess must have persisted >= 250 ms. A late
                    // audio callback or an arrival clump un-arms within one
                    // callback period (depth <= target at the next arrival) and
                    // never reaches here; skew / recovery excess is permanent.
                    drain = !v4 || (now - governor_armed_since_) >= 0.25;
                }
                // Excess that appears within 2 s of a silence refill is the delayed burst landing behind the
                // silence: refill overshoot, not skew. Drain it at once instead of parking the extra latency
                // for the 5-s rate limit.
                if (refill_pending_.exchange(0, std::memory_order_relaxed)){ refill_seen_t_ = now; refill_drained_ = false; }
                // One drain per refill, after a 100-ms settle so the delayed burst has fully landed.
                if (!drain && !gliding && !refill_drained_ && excess > 0 && (now - refill_seen_t_) >= 0.1 && (now - refill_seen_t_) < 2.0){
                    drain = true; refill_drained_ = true; sink_evlog("governor_refill_overshoot", excess);
                }
                if (!refill_drained_ && (now - refill_seen_t_) >= 2.0) refill_drained_ = true;

                if (drain){
                    // One block per call, or with v4 the whole excess (down to target) in ONE splice:
                    // one fade instead of a chain of them. Bounded by excess <= bqcap (the audioqueue
                    // holds at most target + bqcap). Physically queued lead is popped (move-only
                    // pop_front + ack mark-deleted); the rest of the contiguous range is skipped ahead.
                    int32_t npop = 1;
                    if (v4){
                        npop = excess;
                        if (npop < 1) npop = 1;
                    }
                    const int32_t nphys = std::min<int32_t>(npop, lead);
                    // Only level drains are excluded from the rate estimate; rate drains stay in
                    if (adapt_shrink_pending_) drift_skipped_blocks_ += npop;
                    int32_t lastseq = next_ - 1;
                    for (int32_t k = 0; k < nphys; ++k){
                        lastseq = blockqueue_.front().sequence;
                        ack_list_.remove(lastseq);
                        blockqueue_.pop_front();
                    }
                    next_ = lastseq + 1;
                    // skip_ahead() sets next_ += (npop - nphys), pops anything
                    // queued below it and arms the fade at the new next_. When
                    // npop == nphys it still arms the fade (n == 0 short-circuits,
                    // so arm explicitly for that case).
                    if (npop > nphys){
                        skip_ahead(npop - nphys);
                    } else {
                        nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);
                    }
                    // Do NOT book the drain as a lost block. A governor drain is clock-skew maintenance:
                    // its rate is set by ppm skew, not buffer size, so reporting it via add_lost() would
                    // feed the auto-buffer loop a grow signal it can never satisfy. Real starvation still
                    // reports through the recovery paths; drains remain observable via the governor_drain
                    // evlog tag.
                    sink_evlog("governor_drain", excess);
                    // A governor drain is a known-size splice (npop blocks), tallied per window.
                    // The rate estimate does not read this tally.
                    drift_win_drained_ += npop;
                    { static const int32_t dtr = sink_tap_int("SB_AOO_DEPTH_TRACE", 0, nullptr);
                      if (dtr > 0) sink_evlog("aq_drain_tag", (int32_t)(((id_ % 90) + 90) % 90) * 1000 + std::min<int32_t>(999, npop)); }
                    if (v4){
                        sink_evlog("governor_pop", npop);            // blocks removed in this ONE splice
                        rx_pops_pub_.fetch_add(1, std::memory_order_relaxed);   // Receive-health counter
                        if (hardfull) sink_evlog("governor_emergency", excess);
                    }
                    if (npop > nphys){
                        sink_evlog("governor_skip", npop - nphys);   // of which skipped ahead (in flight)
                    }
                    LOG_VERBOSE("depth governor: drained " << npop << " block(s), " << nphys
                                << " popped, " << (npop - nphys) << " skipped (excess=" << excess
                                << " depth=" << depth << " target=" << target
                                << (v4 ? " v4" : " v3")
                                << (hardfull ? " EMERGENCY" : "") << ")");
                    governor_last_drain_time_ = now;
                    if (adapt_shrink_pending_){ adapt_shrink_pending_ = false; sink_evlog("adapt_shrink", npop); }
                    if (hardfull){
                        governor_last_emerg_time_ = now;
                    }
                    if (excess - npop <= 0){
                        governor_armed_ = false;
                    }
                }
            }
        }
    }
}

// ─── DRIFT ASRC controller (network thread, checked once per second) ───
//   Every SB_AOO_DRIFT_WIN_S (180) seconds the measured rate residual applies one step of
//   SB_AOO_DRIFT_GAIN_PCT (60) to the ratio. A step is limited by SB_AOO_DRIFT_SLEW_PPM_S (5 ppm/s)
//   and SB_AOO_DRIFT_STEP_MAX_PPM (15); the ratio clamps at +/-SB_AOO_DRIFT_MAX_PPM (500).
//   ppm > 0 = we consume the source faster.
static const float kRegNone = 1e30f;   // a second without a value

static float reg_median(float* v, int32_t n){ std::nth_element(v, v + n / 2, v + n); return v[n / 2]; }

// Slope of the per-second offsets [first, first + nb) in ppm: the median over pairs a quarter window apart.
// Where the level changes for good (the path changed, callbacks of ours never ran, the sender skipped blocks) the
// median of the five seconds after a boundary differs from the five before it: that is a break, and a pair that
// straddles one is left out. A second or two of late arrivals moves neither median and is one stray pair among
// many. Nothing is taken out of the data. The uncertainty is the spread of the pairs, counted as the few
// independent ones they are; it is never below an eighth of a block over the window, nor below what a path that
// wanders by a quarter block in 40 s leaves. No result when too much of the window is missing or broken up.
bool source_desc::reg_estimate(int32_t first, int32_t nb, double sink_sr, double block_frames, double& ppm, double& se) const {
    if (nb < 20 || first < 0 || first + nb > reg_nb_) return false;
    const float* raw = reg_bin_ + first;
    float d[kRegBins], sl[kRegBins];
    int16_t seg[kRegBins];
    int32_t nd = 0, last = -1;
    for (int32_t i = 0; i < nb; ++i){
        if (raw[i] >= kRegNone) continue;
        if (last >= 0) d[nd++] = (raw[i] - raw[last]) / (float) (i - last);
        last = i;
    }
    if (nd < nb * 6 / 10) return false;
    const float md = reg_median(d, nd);
    for (int32_t i = 0; i < nd; ++i) d[i] = std::fabs(d[i] - md);
    const float thr = std::max(0.25f * (float) block_frames, 6.0f * 1.4826f * reg_median(d, nd));
    int32_t breaks = 0; int16_t cum = 0; bool in_run = false, run_up = false;
    seg[0] = 0;
    for (int32_t i = 1; i < nb; ++i){
        float bv[5], av[5]; int32_t nbv = 0, nav = 0; double bi = 0, ai = 0;
        for (int32_t j = i - 1; j >= 0 && nbv < 5; --j) if (raw[j] < kRegNone){ bv[nbv++] = raw[j]; bi += j; }
        for (int32_t j = i; j < nb && nav < 5; ++j) if (raw[j] < kRegNone){ av[nav++] = raw[j]; ai += j; }
        bool hit = false, up = false;
        if (nbv >= 3 && nav >= 3){
            const float jump = reg_median(av, nav) - reg_median(bv, nbv) - md * (float) (ai / nav - bi / nbv);
            hit = std::fabs(jump) > thr; up = jump > 0;
        }
        if (hit){ if (!in_run || up != run_up) breaks++; cum++; }   // the change lies somewhere in the run
        in_run = hit; run_up = up;
        seg[i] = cum;
    }
    if (breaks > nb / 4) return false;
    const int32_t L = std::max<int32_t>(5, nb / 4);
    int32_t n = 0;
    for (int32_t i = 0; i + L < nb; ++i)
        if (raw[i] < kRegNone && raw[i + L] < kRegNone && seg[i + L] == seg[i]) sl[n++] = (raw[i + L] - raw[i]) / (float) L;
    if (n < 8 || (breaks == 0 && n < (nb - L) * 6 / 10)) return false;
    const double med = reg_median(sl, n);
    for (int32_t i = 0; i < n; ++i) sl[i] = std::fabs(sl[i] - (float) med);
    const double mad = reg_median(sl, n);
    const double k = 1e6 / sink_sr;                            // frames per second -> ppm
    const double groups = std::max(1.0, (double) n / (double) L);
    ppm = med * k;
    se = std::max(1.4826 * mad / std::sqrt(groups) * k, 0.125 * block_frames / (double) nb * k);
    se = std::max(se, 25.0 / std::sqrt((double) nb));
    return true;
}

void source_desc::reg_restart(double now){
    reg_t0_ = now; reg_last_ = now; reg_bin_end_ = now + 1.0; reg_nb_ = 0; reg_ns_ = 0; reg_next_cp_ = 20;
    reg_x0_ = drift_frames_entry_; reg_xseen_ = reg_x0_; reg_y0_ = newest_pub_.load(std::memory_order_relaxed);
    reg_prev_se_ = -1;
}

// One value for the second that just ended: the median of its points. Test tap SB_AOO_DRIFT_BIN_PCT=<50..99>
// takes a higher point of the second instead (toward the packets that came with the least delay).
void source_desc::reg_close_bin(){
    float v = kRegNone;
    if (reg_ns_ >= 20){
        static const int32_t pct = std::max<int32_t>(50, std::min<int32_t>(99, sink_tap_int("SB_AOO_DRIFT_BIN_PCT", 50, nullptr)));
        const int32_t k = std::min<int32_t>(reg_ns_ - 1, reg_ns_ * pct / 100);
        std::nth_element(reg_smp_, reg_smp_ + k, reg_smp_ + reg_ns_);
        v = reg_smp_[k];
        static const int32_t trace = sink_tap_int("SB_AOO_DEPTH_TRACE", 0, nullptr);
        if (trace > 0) sink_evlog("asrc_off10", (int32_t) std::lround(std::max(-1e8f, std::min(1e8f, v)) * 10.0f));
    }
    if (reg_nb_ < kRegBins) reg_bin_[reg_nb_++] = v;
    reg_ns_ = 0; reg_bin_end_ += 1.0;
}

// Network thread, per packet (SB_AOO_DRIFT_FAST=0 turns it off and leaves the 180-s windows below). One point per
// callback of ours: how far the sender's sequence is ahead of our position at that moment. Neither moves with the
// buffer level, so dry spells, cuts and refills do not enter. It runs for the life of the stream.
// Windows grow from 20 to 320 s and start again; a result is applied when it differs from the correction in force
// by clearly more than its own uncertainty AND confirms the window's previous result, so nothing is applied before
// 40 s and a single disturbed window applies nothing. A short stretch never overrules a longer one by itself.
// Returns true while it owns the rate.
bool source_desc::drift_fast_tick(const sink& s, double now){
    static const int32_t on = sink_tap_int("SB_AOO_DRIFT_FAST", 1, nullptr);
    if (!on) return false;
    const double sink_sr = (double) std::max<int32_t>(1, s.samplerate());
    const double block_frames = (double) decoder_->blocksize() * sink_sr / (double) std::max<int32_t>(1, decoder_->samplerate());
    if (reg_t0_ < 0){
        // start 3 s after the stream (re)started: the join is not the clock
        if (reg_last_ < 0){ reg_last_ = now; return true; }
        if (now - reg_last_ < 3.0) return true;
        reg_restart(now);
        reg_k_ = block_frames; reg_dirty_seen_ = drift_dirty_sec_; reg_block_until_ = -1;
        return true;
    }
    // One point per callback of ours, at most 100 a second: the sender's position minus ours, ours carried forward
    // from the start of the callback to this moment, so the offset is fine-grained and not in whole blocks.
    const int64_t x = drift_frames_entry_;
    if (x != reg_xseen_ && now - reg_last_ >= 0.01){
        reg_xseen_ = x; reg_last_ = now;
        // a recovery brings a clump of arrivals: leave half a second out
        if (drift_dirty_sec_ != reg_dirty_seen_){ reg_dirty_seen_ = drift_dirty_sec_; reg_block_until_ = now + 0.5; }
        const double te = drift_entry_wall_;
        const double since = sb_wall_seconds() - te;
        if (now >= reg_block_until_ && !gated_.load(std::memory_order_relaxed) && reg_ns_ < kRegSmp
            && drift_frames_entry_ == x && since >= 0 && since < 0.1){
            const double o = (double) (newest_pub_.load(std::memory_order_relaxed) - reg_y0_) * reg_k_
                           - ((double) (x - reg_x0_) + since * sink_sr);
            reg_smp_[reg_ns_++] = (float) std::max(-1e9, std::min(1e9, o));
        }
    }
    if (now < reg_bin_end_) return true;
    while (now >= reg_bin_end_ && reg_nb_ < kRegBins) reg_close_bin();
    static const int32_t max_ppm = std::max<int32_t>(10, sink_tap_int("SB_AOO_DRIFT_MAX_PPM", 500, nullptr));
    auto apply = [&](double ppm){
        drift_ppm_ = std::max(-(double) max_ppm, std::min((double) max_ppm, ppm));
        reg_learned_ = true;
        drift_publish();
        sink_evlog("asrc_ppm10", (int32_t) std::lround(drift_ppm_ * 10.0));
    };
    double ppm = 0, se = 0;
    if (reg_nb_ >= reg_next_cp_){
        if (reg_estimate(0, reg_nb_, sink_sr, block_frames, ppm, se) && std::fabs(ppm) < 2000.0){
            sink_evlog("asrc_lock_s", reg_nb_);
            sink_evlog("asrc_lock_ppm10", (int32_t) std::lround(ppm * 10.0));
            sink_evlog("asrc_lock_se10", (int32_t) std::lround(se * 10.0));
            // short windows need a wider margin: a slow move of the path looks like drift for a few seconds
            const double margin = reg_nb_ < 80 ? 3.0 : 2.0;
            const bool confirmed = reg_prev_se_ >= 0 && std::fabs(ppm - reg_prev_ppm_) <= 3.0 * (se + reg_prev_se_);
            if (confirmed && std::fabs(ppm - drift_ppm_) > margin * se) apply(ppm);
            else {
                // A long window knows the rate better than the short one that set the correction, but its result
                // rarely clears the margin above, so a first lock that is 2 ppm off stayed 2 ppm off. From 160 s
                // on a confirmed result moves the correction half of the way, 3 ppm at most (hub sinks; SB_AOO_DRIFT_REFINE=0/1 decides).
                static const int32_t refine = sink_tap_int("SB_AOO_DRIFT_REFINE", sink_hub_default(), nullptr);
                if (refine && confirmed && reg_nb_ >= 160 && std::fabs(ppm - drift_ppm_) > 0.5)
                    apply(drift_ppm_ + std::max(-3.0, std::min(3.0, 0.5 * (ppm - drift_ppm_))));
            }
            reg_prev_ppm_ = ppm; reg_prev_se_ = se;
        }
        reg_next_cp_ *= 2;
        if (reg_nb_ >= kRegBins){ reg_restart(now); return true; }   // the window is full: the next one starts here, the correction stays
    }
    return true;
}

// Network thread, per packet, with the clock lock. The lock leaves a remainder it cannot resolve, and any remainder
// walks the buffer empty or full in time. A few ppm (SB_AOO_DRIFT_LEVEL_PPM, 0 = off) hold the level where the
// buffer is worth its depth in time: the depth read on arrival half a block above the target on average, which is
// where the next block may be late by exactly the depth. Lower and the buffer is shallower than its depth; a whole
// block higher and the governor sees a surplus. A callback of several blocks reads higher by half of the extra
// blocks. The clock lock does not see the trim, its inputs do not move with the ratio.
void source_desc::drift_level_tick(double now, int32_t depth, int32_t target){
    static const double max_ppm = std::max(0.0, std::min(20.0, (double) sink_tap_int("SB_AOO_DRIFT_LEVEL_PPM", 5, nullptr)));
    if (max_ppm <= 0) return;
    if (lvl_t_ < 0){ lvl_t_ = now; lvl_sum_ = 0; lvl_n_ = 0; lvl_dirty_seen_ = drift_dirty_sec_; return; }
    lvl_sum_ += (double) (depth - target); lvl_n_++;
    if (now - lvl_t_ < 1.0) return;
    const bool clean = lvl_dirty_seen_ == drift_dirty_sec_ && !gated_.load(std::memory_order_relaxed) && lvl_n_ >= 20;
    // test taps: the band's edges in tenths of a block, and the pull beyond them in tenths of a ppm per block
    static const double lo = 0.1 * sink_tap_int("SB_AOO_DRIFT_LEVEL_LO10", 3, nullptr);
    static const double hi = std::max(lo, 0.1 * sink_tap_int("SB_AOO_DRIFT_LEVEL_HI10", 7, nullptr));
    level_restore_tick(now, clean, clean ? lvl_sum_ / lvl_n_ - 0.5 * (cb_blocks_pub_.load(std::memory_order_relaxed) - 1) : 0.0, lo, target);
    if (clean){
        const double err = lvl_sum_ / lvl_n_;                  // depth on arrival against the target, as the governor reads it
        if (!lvl_init_){ lvl_ewma_ = err; lvl_init_ = true; }
        else lvl_ewma_ += (err - lvl_ewma_) / 20.0;           // about 20 s
        static const double gain = std::max(0.0, 0.1 * sink_tap_int("SB_AOO_DRIFT_LEVEL_GAIN10", 100, nullptr));
        const double lvl = lvl_ewma_ - 0.5 * (cb_blocks_pub_.load(std::memory_order_relaxed) - 1);
        const double over = lvl > hi ? lvl - hi : (lvl < lo ? lvl - lo : 0.0);
        const double trim = std::max(-max_ppm, std::min(max_ppm, gain * over));
        if (std::fabs(trim - drift_trim_ppm_) >= 0.05){ drift_trim_ppm_ = trim; drift_publish(); }
        static const int32_t trace = sink_tap_int("SB_AOO_DEPTH_TRACE", 0, nullptr);
        if (trace > 0 && ++lvl_log_ >= 10){ lvl_log_ = 0; sink_evlog("asrc_trim_ppm10", (int32_t) std::lround(drift_trim_ppm_ * 10.0)); sink_evlog("asrc_lvl10", (int32_t) std::lround(lvl * 10.0)); }
    }
    lvl_t_ = now; lvl_sum_ = 0; lvl_n_ = 0; lvl_dirty_seen_ = drift_dirty_sec_;
}

// Network thread, once a second, from the level trim. sec_lvl is this second's depth on arrival against the target
// (the band lo..hi is where it belongs). A sender whose host skipped audio cycles has sent that many blocks fewer
// than its clock ran: the level is short by them from then on. The clock lock leaves such a step out (it is not a
// rate), the governor only removes surplus, and the trim's few ppm need minutes per block, so the skips added up
// until the buffer ran dry. Here a level that sits a block or more under the band is brought back by playing
// slightly slower (SB_AOO_LEVEL_RESTORE_PPM, 2000 = 0.2 %) until the missing blocks are gained: no splice and
// nothing inserted.
// The level is judged on the median of the last clean seconds at this target, so a reading that wobbles from
// second to second does not decide. A stream may be restored three times; it earns that again whenever its median
// shows the level is less than a block short, which is where a restore leaves it. A stream whose level never gets
// there is left alone.
// On for the hub's sinks; SB_AOO_LEVEL_RESTORE=0/1 decides.
void source_desc::level_restore_tick(double now, bool clean, double sec_lvl, double lo, int32_t target){
    static const int32_t on = sink_tap_int("SB_AOO_LEVEL_RESTORE", sink_hub_default(), nullptr);
    static const int32_t cap_ppm = std::max<int32_t>(100, std::min<int32_t>(10000, sink_tap_int("SB_AOO_LEVEL_RESTORE_PPM", 2000, nullptr)));
    static const int32_t trace = sink_tap_int("SB_AOO_DEPTH_TRACE", 0, nullptr);
    if (!on || !decoder_) return;
    const int32_t hist_max = (int32_t) (sizeof(lvl_hist_) / sizeof(lvl_hist_[0]));
    const int32_t credit_was = lvl_credit_;
    auto median = [this](int32_t from, int32_t n){   // the lower middle value of n seconds starting at 'from'
        float v[sizeof(lvl_hist_) / sizeof(lvl_hist_[0])];
        std::copy(lvl_hist_ + from, lvl_hist_ + from + n, v);
        std::sort(v, v + n);
        return (double) v[(n - 1) / 2];
    };
    if (target != lvl_target_seen_){   // a new target moves the level by itself
        lvl_target_seen_ = target; lvl_hist_n_ = 0;
        return;
    }
    if (!clean) lvl_hist_n_ = 0;
    else {
        if (trace > 0) sink_evlog("lvl_sec10", (int32_t) std::lround(sec_lvl * 10.0));
        if (lvl_hist_n_ == hist_max){ std::copy(lvl_hist_ + 1, lvl_hist_ + hist_max, lvl_hist_); lvl_hist_n_--; }
        lvl_hist_[lvl_hist_n_++] = (float) sec_lvl;
        if (lvl_hist_n_ >= 5){
            if (median(0, lvl_hist_n_) > lo - 1.0) lvl_credit_ = 3;   // the level holds at this target
            // a block or more under the band in four of the last five seconds, the newest among them
            const int32_t from = lvl_hist_n_ - 5;
            int32_t low = 0;
            for (int32_t i = from; i < lvl_hist_n_; i++) if (lvl_hist_[i] <= lo - 1.0) low++;
            if (low >= 4 && sec_lvl <= lo - 1.0 && lvl_credit_ > 0 && now - lvl_restore_t_ >= 10.0
                && adapt_glide_max() > 0 && adapt_grow_pub_.load(std::memory_order_relaxed) <= 0
                && !adapt_glide_active_.load(std::memory_order_relaxed) && !adapt_shrink_pending_){
                const int32_t bs = std::max<int32_t>(1, decoder_->blocksize());
                const int32_t max_blocks = std::max<int32_t>(1, (int32_t) (0.010 * decoder_->samplerate()) / bs);   // 10 ms at most in one go
                // whole blocks short of the band's lower edge, rounded down: a restore never overshoots
                const int32_t blocks = std::max<int32_t>(1, std::min<int32_t>(max_blocks, (int32_t) std::floor(lo - median(from, 5))));
                adapt_grow_cap_ppm_pub_.store(cap_ppm, std::memory_order_relaxed);
                adapt_grow_pub_.store(blocks * bs, std::memory_order_relaxed);
                adapt_grow_open_ = true;
                drift_silence_frames_ += (int64_t) blocks * audioqueue_.blocksize();   // a level move, as with the refill
                sink_evlog("level_restore", blocks);
                sink_evlog("level_restore_lvl10", (int32_t) std::lround(sec_lvl * 10.0));
                lvl_restore_t_ = now; lvl_credit_--; lvl_hist_n_ = 0;
            }
        }
    }
    if (trace > 0 && lvl_credit_ != credit_was) sink_evlog("lvl_credit", lvl_credit_);
}

void source_desc::drift_tick(const sink& s, double now, int32_t depth, int32_t target){
    // Same method as the hub clock lock:
    //   source audio-time delivered (newest sequence advance × source block period)
    //   vs sink audio-time consumed (frames consumed / sink rate), over a WIN_S window, under the CURRENT ratio.
    //   residual = src_time / (sink_time × ratio) - 1 -> one gained step per window. No depth, no events:
    //   drains, PLC refills and jitter bursts cannot fool it.
    static const int32_t win_s    = std::max<int32_t>(20, sink_tap_int("SB_AOO_DRIFT_WIN_S", 180, nullptr));
    static const int32_t gain_pct = std::max<int32_t>(0, std::min<int32_t>(100, sink_tap_int("SB_AOO_DRIFT_GAIN_PCT", 60, nullptr)));   // 0 = MEASURE ONLY (log asrc_win_ppm, apply nothing)
    static const int32_t slew     = std::max<int32_t>(1, sink_tap_int("SB_AOO_DRIFT_SLEW_PPM_S", 5, nullptr));
    static const int32_t max_ppm  = std::max<int32_t>(10, sink_tap_int("SB_AOO_DRIFT_MAX_PPM", 500, nullptr));
    static const int32_t trace    = sink_tap_int("SB_AOO_DEPTH_TRACE", 0, nullptr);
    if (!decoder_) return;
    if (drift_fast_tick(s, now)){ drift_last_t_ = -1; drift_level_tick(now, depth, target); return; }   // the clock lock owns the rate
    const double src_block_s = (double) decoder_->blocksize() / (double) std::max<int32_t>(1, decoder_->samplerate());
    const double sink_sr = (double) std::max<int32_t>(1, s.samplerate());
    auto reset_win = [&](){ drift_win_t0_ = now; drift_seq0_ = newest_pub_.load(std::memory_order_relaxed); drift_frames0_ = drift_frames_; drift_fentry0_ = drift_frames_entry_; drift_silence0_ = drift_silence_frames_; drift_skipped0_ = drift_skipped_blocks_; drift_win_drained_ = 0; drift_dirty_sec_ = 0; };
    if (drift_last_t_ < 0){ drift_last_t_ = now; reset_win(); return; }
    if (now - drift_last_t_ < 1.0) return;
    drift_last_t_ = now;
    if (now - drift_win_t0_ < (double) win_s) return;
    if (trace > 0){   // Raw per-window deltas for offline analysis
        sink_evlog("win_dseq",   (int32_t)(newest_pub_.load(std::memory_order_relaxed) - drift_seq0_));
        sink_evlog("win_fread",  (int32_t)((drift_frames_ - drift_frames0_) / std::max<int32_t>(1, audioqueue_.blocksize())));
        sink_evlog("win_fentry", (int32_t)((drift_frames_entry_ - drift_fentry0_) / std::max<int32_t>(1, audioqueue_.blocksize())));
        sink_evlog("win_sil",    (int32_t)((drift_silence_frames_ - drift_silence0_) / std::max<int32_t>(1, audioqueue_.blocksize())));
        sink_evlog("win_skip",   (int32_t)(drift_skipped_blocks_ - drift_skipped0_));
    }
    // The sink clock is the callback count at process() entry: starved callbacks are sink time too.
    // Counting only resampler reads would under-count every stall while the late burst still advances
    // the sequence, a positive bias proportional to the stall rate.
    // Source time and sink time are two independent clocks and neither moves when the queue level does,
    // so level moves are not subtracted: that would bias the estimate into a refill/drain feedback loop.
    const int64_t dseq = (int64_t)(newest_pub_.load(std::memory_order_relaxed) - drift_seq0_);
    const int64_t dframes = drift_frames_entry_ - drift_fentry0_;
    if (dseq > 0 && dframes > 0){
        const double src_time  = (double) dseq * src_block_s;
        const double sink_time = (double) dframes / sink_sr;
        const double ratio_now = 1.0 + drift_ppm_ * 1e-6;
        const double residual_ppm = (src_time / (sink_time * ratio_now) - 1.0) * 1e6;   // + = source faster → consume faster
        if (std::fabs(residual_ppm) < 2000.0){   // sanity: a re-sync / format change inside the window is not skew
            // The first window after a (re)start is discarded (it holds the join transient), every applied
            // window uses the gain, and one window may move the ratio by at most SB_AOO_DRIFT_STEP_MAX_PPM,
            // so a bad window cannot do lasting damage.
            static const int32_t step_max_ppm = std::max<int32_t>(1, sink_tap_int("SB_AOO_DRIFT_STEP_MAX_PPM", 15, nullptr));   // 15: a 44-ppm crystal lands in ~3 windows (9 min)
            if (drift_applied_windows_++ == 0){ reset_win(); return; }
            double want = drift_ppm_ + residual_ppm * (gain_pct / 100.0);
            want = std::max(-(double) max_ppm, std::min((double) max_ppm, want));
            const double lim = std::min((double) slew * (double) win_s, (double) step_max_ppm);
            drift_ppm_ += std::max(-lim, std::min(lim, want - drift_ppm_));
            drift_ratio_.store(1.0 + drift_ppm_ * 1e-6, std::memory_order_relaxed);
            if (trace > 0){ sink_evlog("asrc_ppm", (int32_t) std::lround(drift_ppm_)); sink_evlog("asrc_win_ppm", (int32_t) std::lround(residual_ppm)); }
        }
    }
    reset_win();
}

// ─── Lateness against schedule ───
// Network thread. A block is due at anchor + sequence x block period; the anchor follows the earliest arrivals of
// the last 3 s, so a clock difference or a lasting change of the path delay moves the schedule and is not read
// as lateness. One rise and fall is one event, counted at its peak when it has fallen to half.
void source_desc::late_track(const data_packet& d, double now){
    lt_event_ms_ = -1;
    if (lt_block_s_ <= 0){
        if (!decoder_ || decoder_->blocksize() <= 0 || decoder_->samplerate() <= 0) return;
        lt_block_s_ = (double) decoder_->blocksize() / (double) decoder_->samplerate();
    }
    if (lt_slice_t0_ < 0) lt_slice_t0_ = now;
    if (now - lt_slice_t0_ >= 10.0){
        const int32_t n = (lt_slice_ + 1) % kLtSlices;
        for (auto& a : lt_hist_[n]) a.store(0, std::memory_order_relaxed);
        for (auto& a : lt_fine_[n]) a.store(0, std::memory_order_relaxed);
        lt_total_[n].store(0, std::memory_order_relaxed);
        lt_slice_ = n; lt_slice_t0_ = now;
    }
    auto anchor = [&](){
        lt_t0_ = now; lt_seq0_ = d.sequence; lt_env_t0_ = now; lt_env_idx_ = 0;
        for (auto& m : lt_env_min_) m = 1e9;
        lt_env_min_[0] = 0; lt_in_ = false; lt_wait_ = false; lt_peak_ = 0;
    };
    if (lt_t0_ < 0) anchor();
    double raw = (now - lt_t0_) - (double) (d.sequence - lt_seq0_) * lt_block_s_;
    if (now - lt_env_t0_ > 0.5 * kLtEnv){ for (auto& m : lt_env_min_) m = 1e9; lt_env_t0_ = now; }   // a pause: a new schedule
    while (now - lt_env_t0_ >= 0.5){
        lt_env_idx_ = (lt_env_idx_ + 1) % kLtEnv; lt_env_min_[lt_env_idx_] = 1e9; lt_env_t0_ += 0.5;
    }
    double env = raw;
    for (double m : lt_env_min_) if (m < env) env = m;
    if (raw - env > 1.0){ anchor(); raw = 0; env = 0; }   // a second late is a new stream, not lateness
    if (raw < lt_env_min_[lt_env_idx_]) lt_env_min_[lt_env_idx_] = raw;
    const double ms = (raw - env) * 1e3;
    lt_total_[lt_slice_].fetch_add(1, std::memory_order_relaxed);
    if (lt_wait_){
        // the tail of a counted event is not a new one: wait until the stream is back on schedule
        if (ms <= 0.5) lt_wait_ = false;
        else if (ms > lt_last_peak_){ lt_wait_ = false; lt_in_ = true; lt_peak_ = ms; }
    } else if (!lt_in_){
        if (ms > 0.5){ lt_in_ = true; lt_peak_ = ms; }
    } else if (ms > lt_peak_){
        lt_peak_ = ms;
    } else if (ms <= std::max(0.5, 0.5 * lt_peak_)){
        const int32_t b = std::min<int32_t>(AOO_LATE_BUCKETS - 1, std::max<int32_t>(0, (int32_t) std::ceil(lt_peak_)));
        const int32_t f = std::min<int32_t>(AOO_LATE_FINE - 1, std::max<int32_t>(0, (int32_t) std::ceil(lt_peak_ * 4.0)));
        lt_hist_[lt_slice_][b].fetch_add(1, std::memory_order_relaxed);
        lt_fine_[lt_slice_][f].fetch_add(1, std::memory_order_relaxed);
        lt_event_ms_ = lt_peak_;
        if (lt_peak_ > 3.0) sink_evlog("late_ev_ms10", (int32_t) (lt_peak_ * 10.0));
        lt_last_peak_ = lt_peak_; lt_wait_ = ms > 0.5;
        lt_in_ = false; lt_peak_ = 0;
    }
}

// Any thread: counts of late events longer than b ms over the window, as the gap window of the hub reads.
void source_desc::late_window(aoo_late_window& out){
    uint32_t cum = 0; out.max_ms = 0; out.total = 0;
    for (int32_t b = AOO_LATE_BUCKETS - 1; b >= 0; --b){
        uint32_t c = 0; for (int32_t sl = 0; sl < kLtSlices; ++sl) c += lt_hist_[sl][b].load(std::memory_order_relaxed);
        if (c && out.max_ms == 0) out.max_ms = (float) b;
        out.above[b] = cum; cum += c;
    }
    uint32_t cumf = 0;
    for (int32_t b = AOO_LATE_FINE - 1; b >= 0; --b){
        uint32_t c = 0; for (int32_t sl = 0; sl < kLtSlices; ++sl) c += lt_fine_[sl][b].load(std::memory_order_relaxed);
        out.above_fine[b] = cumf; cumf += c;
    }
    for (int32_t sl = 0; sl < kLtSlices; ++sl) out.total += lt_total_[sl].load(std::memory_order_relaxed);
    if (out.clear){
        for (int32_t sl = 0; sl < kLtSlices; ++sl){
            for (auto& a : lt_hist_[sl]) a.store(0, std::memory_order_relaxed);
            for (auto& a : lt_fine_[sl]) a.store(0, std::memory_order_relaxed);
            lt_total_[sl].store(0, std::memory_order_relaxed);
        }
    }
}

// ─── Fast learning around a line storm (WAN profile) ───
// SB_AOO_ADAPT_FASTLEARN=0: the depth follows a storm a step per strike, with the slow way back.
static bool adapt_fastlearn(){
    static const bool on = sink_tap_int("SB_AOO_ADAPT_FASTLEARN", 1, nullptr) != 0;
    return on;
}
// SB_AOO_ADAPT_FASTLEARN_PROVE_S: calm seconds before the step back (15).
static int32_t fl_prove_base(){
    static const int32_t v = std::max<int32_t>(5, std::min<int32_t>(120, sink_tap_int("SB_AOO_ADAPT_FASTLEARN_PROVE_S", 15, nullptr)));
    return v;
}
// SB_AOO_ADAPT_FASTLEARN_RANK=1: a step up covers the largest uncovered gap, not the second largest.
static int32_t fl_rank(){
    static const int32_t v = sink_tap_int("SB_AOO_ADAPT_FASTLEARN_RANK", 2, nullptr);
    return v;
}
static double fl_margin_ms(double blk_ms){
    static const double wan_margin_ms = std::max<int32_t>(0, std::min<int32_t>(10000, sink_tap_int("SB_AOO_ADAPT_WAN_MARGIN_US", 2000, nullptr))) / 1000.0;
    return blk_ms + wan_margin_ms;
}
// Two largest values kept per half window: the largest and the second largest of both halves.
static void fl_push(float h[2], float g){
    if (g > h[0]){ h[1] = h[0]; h[0] = g; } else if (g > h[1]) h[1] = g;
}
static float fl_second(const float a[2], const float b[2], float& top1){
    const bool at = a[0] >= b[0];
    top1 = at ? a[0] : b[0];
    return at ? std::max(b[0], a[1]) : std::max(a[0], b[1]);
}
void source_desc::fl_reset(){
    (void) adapt_fastlearn(); (void) fl_rank(); (void) fl_margin_ms(1.0);   // read the switches at setup
    fl_state_ = 0; fl_pre_blocks_ = 0; fl_blocks_ = 0;
    fl_top_[0][0] = fl_top_[0][1] = fl_top_[1][0] = fl_top_[1][1] = 0;
    fl_long_[0][0] = fl_long_[0][1] = fl_long_[1][0] = fl_long_[1][1] = 0;
    fl_win_t0_ = fl_long_t0_ = fl_ev_t_ = fl_jump_t_ = fl_rough_t_ = fl_over_t_ = fl_down_t_ = fl_ease_t_ = -1e9;
    fl_prove_s_ = fl_prove_base();
}
// Network thread, per arrival gap. An uncovered gap is longer than the depth and shorter than the ceiling. The
// second one within 10 s raises the depth in one step to cover the second largest of the last seconds plus the
// margin, so one lone late packet sets nothing and a step never exceeds what was measured.
void source_desc::fl_gap(double now, double gap_ms, double raw_gap_ms){
    const double blk_ms = adapt_block_s_ * 1e3;
    const double depth_ms = governor_target_blocks_ * blk_ms;
    const double ceil_ms = adapt_max_blocks_ * blk_ms;
    if (std::max(gap_ms, raw_gap_ms) > depth_ms) fl_over_t_ = now;
    if (fl_state_ != 0 && gap_ms > (fl_pre_blocks_ - 1) * blk_ms) fl_rough_t_ = now;
    const float g = (float) gap_ms;
    if (now - fl_long_t0_ >= 30.0){
        const bool stale = (now - fl_long_t0_) >= 60.0;
        fl_long_[1][0] = stale ? 0 : fl_long_[0][0]; fl_long_[1][1] = stale ? 0 : fl_long_[0][1];
        fl_long_[0][0] = fl_long_[0][1] = 0; fl_long_t0_ = now;
    }
    if (gap_ms >= ceil_ms) return;                // no depth covers it: never sets one
    if (g > fl_long_[0][1]) fl_push(fl_long_[0], g);
    if (gap_ms <= depth_ms) return;
    if (now - fl_win_t0_ >= 5.0){
        const bool stale = (now - fl_win_t0_) >= 10.0;
        fl_top_[1][0] = stale ? 0 : fl_top_[0][0]; fl_top_[1][1] = stale ? 0 : fl_top_[0][1];
        fl_top_[0][0] = fl_top_[0][1] = 0; fl_win_t0_ = now;
    }
    fl_push(fl_top_[0], g);
    const bool second = fl_ev_t_ > fl_jump_t_ && (now - fl_ev_t_) <= 10.0;
    fl_ev_t_ = now;
    if (!second) return;
    float top1 = 0;
    const float top2 = fl_second(fl_top_[0], fl_top_[1], top1);
    const float need = (fl_rank() <= 1 || top2 <= 0) ? top1 : top2;
    const int32_t E = std::min<int32_t>(adapt_max_blocks_, (int32_t) std::ceil((need + fl_margin_ms(blk_ms)) / blk_ms));
    if (E <= governor_target_blocks_) return;
    if (fl_state_ == 0){
        if ((now - fl_down_t_) <= 60.0){ fl_prove_s_ = std::min<int32_t>(240, fl_prove_s_ * 2); sink_evlog("fastlearn_prove_s", fl_prove_s_); }
        else if (now - fl_down_t_ > 300.0) fl_prove_s_ = fl_prove_base();
        fl_pre_blocks_ = governor_target_blocks_; fl_state_ = 1;
    }
    fl_blocks_ = E; fl_jump_t_ = now; fl_rough_t_ = now;
    adapt_last_up_ = now; adapt_clean_secs_ = 0; adapt_stall_clean_secs_ = 0;
    sink_evlog("fastlearn_gap10", (int32_t) (need * 10.0f));
    adapt_apply_target(E);
    sink_evlog("fastlearn_up", E);
    adapt_note(4, E, need);
}
// Network thread, once a second while raised. Calm = no gap the depth before the storm would not have covered.
// After the proving time the depth returns there in one step; a storm that comes back within a minute of that
// doubles the proving time (up to 4 min, back to the start after 5 quiet minutes). A line that stays rougher than
// before never proves calm: a minute without a step up brings the depth down to what that minute needed, sized
// like a step up.
void source_desc::fl_prove(double now){
    const double blk_ms = adapt_block_s_ * 1e3;
    const int32_t cur = governor_target_blocks_;
    const int32_t pre = std::max<int32_t>(adapt_floor_blocks_, fl_pre_blocks_);
    const bool proven = (now - fl_rough_t_) >= (double) fl_prove_s_;
    int32_t R = pre;
    double since = fl_rough_t_, need_ms = 0;
    if (!proven){
        if ((now - fl_jump_t_) < 60.0 || (now - fl_ease_t_) < 60.0) return;
        float top1 = 0;
        const float top2 = fl_second(fl_long_[0], fl_long_[1], top1);
        need_ms = (fl_rank() <= 1) ? top1 : top2;
        R = std::max<int32_t>(pre, std::min<int32_t>(adapt_max_blocks_, (int32_t) std::ceil((need_ms + fl_margin_ms(blk_ms)) / blk_ms)));
        if (R > cur - std::max<int32_t>(2, cur / 8)) return;   // not worth a splice
        fl_ease_t_ = now; since = fl_long_t0_ - 30.0;
    }
    if (proven || R <= pre){
        fl_state_ = 0; fl_blocks_ = 0; fl_ev_t_ = -1e9;
        fl_top_[0][0] = fl_top_[0][1] = fl_top_[1][0] = fl_top_[1][1] = 0;
    } else {
        fl_blocks_ = R;
    }
    if (R >= cur) return;
    for (int32_t k = 0; k < kAdaptHistSlices; ++k){            // forget the slices that hold the storm
        if (adapt_hist_slice_t0_ - 10.0 * k < since)
            memset(adapt_hist_[(adapt_hist_slice_ - k + kAdaptHistSlices) % kAdaptHistSlices], 0, sizeof(adapt_hist_[0]));
    }
    adapt_headroom_blocks_ = 0; adapt_headroom_prev_ = 0;
    adapt_hist_blocks_ = std::min<int32_t>(adapt_hist_blocks_, R); adapt_base_blocks_ = std::min<int32_t>(adapt_base_blocks_, R);
    adapt_last_shrink_ = now;
    if (proven) fl_down_t_ = now;
    adapt_apply_target(R);                                     // one splice
    sink_evlog(proven ? "fastlearn_down" : "fastlearn_ease", R);
    adapt_note(5, R, (float) need_ms);
}

// ─── WAN ADAPTIVE receive depth ───
// Network thread only (called from handle_data under the shared lock, i.e.
// never concurrently with do_update). No allocation, no audio-thread state.
//
// adapt_track(): per fresh block (first frame of a sequence we have not seen)
// lateness = arrival - (t0 + (seq - seq0) * block period). A 125 ms window
// collects min/max/sd; at the window end the running minimum re-anchors DOWN
// immediately and creeps UP at SB_AOO_ADAPT_CREEP_US_PER_S (source-clock drift
// follower); window jitter = max - running min. EWMA: up-moves at
// SB_AOO_ADAPT_UP_PCT per window (bursts are captured fast), down-moves with
// tau = SB_AOO_ADAPT_TAU_S (slow release).
void source_desc::adapt_track(const sink& s, const data_packet& d, bool fresh){
    if (!fresh || d.framenum != 0 || d.totalsize == 0) return;
    const double now = s.elapsed_time();
    static const bool wallclock = sink_tap_int("SB_AOO_ADAPT_WALLCLOCK", 1, nullptr) != 0;
    const double anow = wallclock ? sb_wall_seconds() : now;   // arrival clock for the gap histogram
    {   // Arrival-gap histogram (hub hold model). Runs from the first packet, warm-up or not;
        // the slice rotation drops anything older than 60 s, so the launch storm ages out by itself.
        if (adapt_hist_slice_t0_ < 0) adapt_hist_slice_t0_ = now;
        if (now - adapt_hist_slice_t0_ >= 10.0){
            adapt_hist_slice_ = (adapt_hist_slice_ + 1) % kAdaptHistSlices;
            memset(adapt_hist_[adapt_hist_slice_], 0, sizeof(adapt_hist_[0]));
            adapt_hist_slice_t0_ = now;
            adapt_hist_filled_ = std::min<int32_t>(kAdaptHistSlices, adapt_hist_filled_ + 1);
        }
        if (adapt_last_arrival_ >= 0){
            const double raw_gap_ms = (anow - adapt_last_arrival_) * 1e3;
            if (raw_gap_ms > 3.0){   // Every big arrival gap with its sequence jump
                sink_evlog("adapt_gap_ms10", (int32_t) (raw_gap_ms * 10.0));
                sink_evlog("adapt_gap_seqjump", adapt_last_seq_ >= 0 ? (int32_t) (d.sequence - adapt_last_seq_) : -1);
            }
            // Lateness is measured against the block's own schedule: late = gap - (jump - 1) x period.
            // Skipped or lost sequences are discarded on arrival and never reach this tracker, so the next
            // fresh block would otherwise show a gap of (jump x period) although it arrived on time, and one
            // underrun would count as two gaps. SB_AOO_ADAPT_SEQNORM=0 bins the raw gap.
            double gap_ms = raw_gap_ms;
            static const bool seqnorm = sink_tap_int("SB_AOO_ADAPT_SEQNORM", 1, nullptr) != 0;
            if (seqnorm && adapt_last_seq_ >= 0 && adapt_block_s_ > 0){
                const int32_t jump = d.sequence - adapt_last_seq_;
                if (jump > 1){
                    gap_ms = std::max(0.0, raw_gap_ms - (double) (jump - 1) * adapt_block_s_ * 1e3);
                    if (raw_gap_ms > 3.0) sink_evlog("adapt_gap_late10", (int32_t) (gap_ms * 10.0));   // what is binned instead
                }
            }
            // On the LAN profile log every gap of
            // two block periods or more (the ones the 3-ms instrument above never shows), so a 2-block need can be traced
            // to its arrivals. evlog-gated; off when SB_SINK_EVLOG is not set.
            if (adapt_lan_profile_ && adapt_block_s_ > 0 && raw_gap_ms <= 3.0 && gap_ms >= 2.0 * adapt_block_s_ * 1e3){
                sink_evlog("adapt_gap_lan10", (int32_t) (gap_ms * 10.0));
                sink_evlog("adapt_gap_lan_seqjump", adapt_last_seq_ >= 0 ? (int32_t) (d.sequence - adapt_last_seq_) : -1);
            }
            // With lateness sizing the histogram takes late events (their peak), not arrival gaps.
            const bool lt_on = hold_lateness_on();
            if (lt_on && lt_event_ms_ >= 0){ gap_ms = lt_event_ms_; sink_evlog("adapt_late_ev10", (int32_t) (gap_ms * 10.0)); }
            if (!lt_on || lt_event_ms_ >= 0){
            const int32_t b = gap_ms < 0 ? 0 : std::min<int32_t>(kAdaptHistBuckets - 1, (int32_t) gap_ms);
            // A gap longer than max(2 x hold, hold + 10 ms) is a STALL, not lateness (the hub's rule). Stalls
            // stay OUT of the need histogram unless they RECUR (> 2/min averaged over 2 min = more than 4 in the
            // last 120 s), so isolated stalls cannot walk the depth to the ceiling; gaps the ceiling could never
            // cover are always out. The emergency measured step still sees every stall through
            // adapt_emerg_late_ms_ (capped per window), so an isolated stall costs at most the cap. During the
            // QUICK window (first 10 s after warm-up) every gap counts, as the hub's QUICK covers every gap seen.
            // WAN profile only.
            bool count_it = true;
            // Under ARMED LAN zero tolerance a gap more than SB_AOO_ADAPT_LAN_STALL_MS (5) beyond the hold is a
            // host STALL: excluded from the need unless stalls recur (> 2/min over 2 min), the same rule as WAN.
            if (adapt_lan_profile_ && adapt_zero_armed_ && adapt_block_s_ > 0 && adapt_warm_){
                static const double lan_stall_extra_ms = std::max(0.0, sink_tap_int("SB_AOO_ADAPT_LAN_STALL_MS", 5, nullptr) * 1.0);
                const double depth_ms = governor_target_blocks_ * adapt_block_s_ * 1e3;
                if (gap_ms > depth_ms + lan_stall_extra_ms){
                    adapt_stall_clean_secs_ = 0;   // a stall also restarts the wait of the fast recovery
                    adapt_stall_ts_[adapt_stall_idx_] = now; adapt_stall_idx_ = (adapt_stall_idx_ + 1) % kAdaptStallRing;
                    adapt_stall_n_ = std::min<int32_t>(kAdaptStallRing, adapt_stall_n_ + 1);
                    int32_t recent = 0; for (int32_t k = 0; k < adapt_stall_n_; ++k) if (now - adapt_stall_ts_[k] <= 120.0) recent++;
                    count_it = recent > 4;   // recurring (> 2/min over 2 min) → it is the link, cover it
                    if (!count_it){ adapt_stalls_excluded_++; sink_evlog("adapt_stall_excluded", (int32_t) gap_ms); }
                    else sink_evlog("adapt_stall_counted", (int32_t) gap_ms);
                }
            }
            if (!adapt_lan_profile_ && adapt_block_s_ > 0 && adapt_warm_){
                static const double stall_extra_ms = std::max(0.0, sink_tap_int("SB_AOO_ADAPT_STALL_EXTRA_MS", 10, nullptr) * 1.0);
                static const double stall_recur_per_min = std::max(0.0, sink_tap_int("SB_AOO_ADAPT_STALL_RECUR_PER_MIN", sink_tap_int("SB_HOLD_ALLOW_PER_MIN", 2, nullptr), nullptr) * 1.0);
                static const int32_t quick_s2 = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_QUICK_S", 10, nullptr));
                const double depth_ms = governor_target_blocks_ * adapt_block_s_ * 1e3;
                const double stall_ms = std::max(2.0 * depth_ms, depth_ms + stall_extra_ms);
                const double ceil_ms  = adapt_max_blocks_ * adapt_block_s_ * 1e3;
                const bool quick_win  = adapt_warm_at_ >= 0 && (now - adapt_warm_at_) < (double) quick_s2;
                if (gap_ms > stall_ms){
                    adapt_stall_clean_secs_ = 0;   // A stall-class event restarts the decay wait; a plain pop does not
                    adapt_stall_ts_[adapt_stall_idx_] = now; adapt_stall_idx_ = (adapt_stall_idx_ + 1) % kAdaptStallRing;
                    adapt_stall_n_ = std::min<int32_t>(kAdaptStallRing, adapt_stall_n_ + 1);
                    int32_t recent = 0; for (int32_t k = 0; k < adapt_stall_n_; ++k) if (now - adapt_stall_ts_[k] <= 120.0) recent++;
                    const bool recurring = (double) recent > stall_recur_per_min * 2.0;   // > 2/min over 2 min
                    if (gap_ms >= ceil_ms) count_it = false;                              // uncoverable: never sets the need
                    else count_it = recurring || quick_win;
                    if (!count_it){ adapt_stalls_excluded_++; sink_evlog("adapt_stall_excluded", (int32_t) gap_ms); }
                    else sink_evlog("adapt_stall_counted", (int32_t) gap_ms);
                }
            }
            if (count_it && adapt_hist_[adapt_hist_slice_][b] < 65535) adapt_hist_[adapt_hist_slice_][b]++;
            // Remember the worst gap that exceeded the depth in force — this is the
            // lateness a GROW-EMERGENCY has to cover (the block arrived gap_ms after its predecessor; the buffer held
            // depth_ms of it). Reset with the 10-s emergency window.
            if (adapt_block_s_ > 0){
                const double depth_ms = governor_target_blocks_ * adapt_block_s_ * 1e3;
                if (gap_ms > depth_ms && gap_ms > adapt_emerg_late_ms_) adapt_emerg_late_ms_ = gap_ms;
            }
            if (adapt_warm_ && !adapt_lan_profile_ && adapt_block_s_ > 0 && adapt_fastlearn()) fl_gap(now, gap_ms, raw_gap_ms);
            }
        }
        adapt_last_arrival_ = anow; adapt_last_seq_ = d.sequence;
    }
    if (adapt_t0_ < 0){
        adapt_t0_ = now; adapt_seq0_ = d.sequence; adapt_run_min_ = 0;
        adapt_win_start_ = now; adapt_win_n_ = 0; adapt_win_min_ = 1e9; adapt_win_max_ = -1e9;
        adapt_win_sum_ = adapt_win_sumsq_ = 0; adapt_last_retarget_ = now;
        return;
    }
    // A freshly launched client clumps its receive thread, giving lateness that is NOT the link.
    // Ignore the first SB_AOO_ADAPT_WARMUP_S (5, WAN) or SB_AOO_ADAPT_LAN_WARMUP_S (15) seconds
    // (depth stays at init, no strikes), then re-anchor the schedule and start the stats fresh.
    // The WAN warm-up covers the join transient only, as the hub clears its gap histogram; a launch
    // storm that inflates the depth is trimmed by the commit.
    static const int32_t warmup_s_wan = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_WARMUP_S", 5, nullptr) /* seconds */);
    static const int32_t warmup_s_lan = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_LAN_WARMUP_S", 15, nullptr));
    const int32_t warmup_s = adapt_lan_profile_ ? warmup_s_lan : warmup_s_wan;
    if (!adapt_warm_ && now - adapt_t0_ < (double) warmup_s){
        adapt_underruns_sec_ = 0;
        return;
    }
    if (!adapt_warm_){
        adapt_warm_ = true;
        adapt_warm_at_ = now;      // Settle window starts
        adapt_t0_ = -1;            // re-anchor on the next fresh block
        adapt_ewma_max_ = -1; adapt_ewma_sd_ = 0; adapt_headroom_blocks_ = 0; adapt_headroom_prev_ = 0;
        adapt_strike_secs_ = 0; adapt_clean_secs_ = 0; adapt_underruns_sec_ = 0;
        sink_evlog("adapt_warm", warmup_s);
        return;
    }
    const double late = now - (adapt_t0_ + (double)(d.sequence - adapt_seq0_) * adapt_block_s_);
    if (late < adapt_win_min_) adapt_win_min_ = late;
    if (late > adapt_win_max_) adapt_win_max_ = late;
    adapt_win_sum_ += late; adapt_win_sumsq_ += late * late; adapt_win_n_++;
    static const int32_t win_ms   = sink_tap_int("SB_AOO_ADAPT_WIN_MS", 125, nullptr);
    static const int32_t tau_s    = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_TAU_S", 30, nullptr));
    static const int32_t up_pct   = sink_tap_int("SB_AOO_ADAPT_UP_PCT", 25, nullptr);
    static const int32_t creep_us = sink_tap_int("SB_AOO_ADAPT_CREEP_US_PER_S", 200, nullptr);
    static const int32_t trace    = sink_tap_int("SB_AOO_ADAPT_TRACE", 0, nullptr);
    const double elapsed = now - adapt_win_start_;
    if (elapsed >= win_ms * 1e-3 && adapt_win_n_ >= 2){
        adapt_run_min_ = std::min(adapt_win_min_, adapt_run_min_ + creep_us * 1e-6 * elapsed);
        const double jit  = std::max(0.0, adapt_win_max_ - adapt_run_min_);
        const double mean = adapt_win_sum_ / adapt_win_n_;
        const double sd   = std::sqrt(std::max(0.0, adapt_win_sumsq_ / adapt_win_n_ - mean * mean));
        if (adapt_ewma_max_ < 0){
            adapt_ewma_max_ = jit; adapt_ewma_sd_ = sd;
        } else {
            const double a_dn = std::min(1.0, elapsed / (double) tau_s);
            const double a_up = std::min(1.0, std::max(0.0, up_pct / 100.0));
            adapt_ewma_max_ += (jit > adapt_ewma_max_ ? a_up : a_dn) * (jit - adapt_ewma_max_);
            adapt_ewma_sd_  += a_dn * (sd - adapt_ewma_sd_);
        }
        if (trace >= 2) sink_evlog("adapt_wjit_us", (int32_t) (jit * 1e6));
        adapt_win_start_ = now; adapt_win_n_ = 0; adapt_win_min_ = 1e9; adapt_win_max_ = -1e9;
        adapt_win_sum_ = adapt_win_sumsq_ = 0;
    }
    if (now - adapt_last_retarget_ >= 1.0) adapt_retarget(s, now);
}

// adapt_retarget(): once per second.
//   base     = ceil((ewma_max + SD_PCT/100 * ewma_sd) / block) + 1
//   headroom = glitch budget: a second with >= SB_AOO_ADAPT_BUDGET_PER_S (1)
//              underrun recoveries is a strike; two consecutive strikes (or
//              >= 3x budget in one second) grow headroom by
//              SB_AOO_ADAPT_GROW_BLOCKS (3); after SB_AOO_ADAPT_DECAY_S (30)
//              clean seconds it decays one block every SB_AOO_ADAPT_DECAY_STEP_S (5).
//   target   = clamp(base + headroom, floor, max)
//   UP applies immediately (PLC refill, one seam); DOWN needs >= 2 blocks of
//   excess and >= SB_AOO_ADAPT_SHRINK_HOLD_S (5) since the last shrink.
// LAN zero tolerance switch (default ON). Read once per process; never on the audio thread's hot path.
static bool adapt_lan_zero(){
    static const bool on = sink_tap_int("SB_AOO_ADAPT_LAN_ZERO", 1, nullptr) != 0;   // Default on for the LAN profile (player LAN legs + hub LAN sinks); SB_AOO_ADAPT_LAN_ZERO=0 = the 2/min budget
    return on;
}
void source_desc::adapt_retarget(const sink& s, double now){
    (void) s;
    adapt_last_retarget_ = now;
    static const int32_t sd_pct        = sink_tap_int("SB_AOO_ADAPT_SD_PCT", 100, nullptr);
    static const int32_t grow_blocks   = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_GROW_BLOCKS", 3, nullptr));
    static const int32_t budget        = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_BUDGET_PER_S", 1, nullptr));
    static const int32_t decay_s_wan   = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_DECAY_S", 30, nullptr));
    static const int32_t decay_step_wan= std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_DECAY_STEP_S", 5, nullptr));
    // Release slowly: 90 s clean before the first step, one block per 15 s after, so a stall
    // every ~50-100 s keeps the depth where it was needed.
    static const int32_t decay_s_lan   = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_LAN_DECAY_S", 90, nullptr));
    static const int32_t decay_step_lan= std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_LAN_DECAY_STEP_S", 15, nullptr));
    const int32_t decay_s      = adapt_lan_profile_ ? decay_s_lan : decay_s_wan;
    const int32_t decay_step_s = adapt_lan_profile_ ? decay_step_lan : decay_step_wan;
    static const int32_t shrink_hold_s = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_SHRINK_HOLD_S", 5, nullptr));
    static const int32_t trace         = sink_tap_int("SB_AOO_ADAPT_TRACE", 0, nullptr);

    const int32_t u = adapt_underruns_sec_; adapt_underruns_sec_ = 0;
    if (u >= budget){ adapt_strike_secs_++; adapt_clean_secs_ = 0; }
    else            { adapt_strike_secs_ = 0; adapt_clean_secs_++; }
    // On WAN the decay clocks run on STALL-free seconds, not pop-free seconds, so a link with one pop
    // every minute or two does not just ratchet up. The clock restarts on a stall-class gap (arrival
    // path) and on any grow (below); an isolated underrun only feeds the need.
    adapt_stall_clean_secs_++;
    {   // The queue's fill once a second — drains slowly (drift) or falls off a cliff?
        sink_evlog("aq_fill", (int32_t) audioqueue_.read_available());
        sink_evlog("bq_size", (int32_t) blockqueue_.size());
        sink_evlog("aq_target", governor_target_blocks_);
    }
    const int32_t clean_for_decay = adapt_lan_profile_ ? adapt_clean_secs_ : adapt_stall_clean_secs_;
    // A loaded LAN host stalls every few seconds, never two seconds in a row:
    // count strikes in a rolling 30-s window and grow on the SECOND one.
    if (adapt_lan_profile_){
        if (now - adapt_strike_win_t0_ >= 30.0){ adapt_strike_win_t0_ = now; adapt_strike_win_n_ = 0; }
        if (u >= budget) adapt_strike_win_n_++;
    }
    // Under ARMED zero tolerance every strike second grows one block at once: the first pop
    // is the last one at that depth, and the clean-time recovery below brings the hold back down.
    const bool lan_grow = adapt_lan_profile_ && ((adapt_zero_armed_ && adapt_lan_zero()) ? (u >= budget) : adapt_strike_win_n_ >= 2);
    if (lan_grow) adapt_strike_win_n_ = 0;
    // JOIN GUARD — no strike-driven grow within
    // SB_AOO_ADAPT_JOIN_GUARD_S (60) of a source add / feed rebuild in this sink; the hub's churn at a join is a transient.
    static const double join_guard_s = std::max(0.0, sink_tap_int("SB_AOO_ADAPT_JOIN_GUARD_S", 60, nullptr) * 1.0);
    const bool join_guard = (now - s.last_source_change()) < join_guard_s;
    // Fast learning: dry spells behind a pause in arrivals move the depth by the gaps measured (fl_gap), not by a
    // step per strike.
    const bool fl_on = adapt_fastlearn() && !adapt_lan_profile_;
    if (fl_on && (now - fl_over_t_) < 2.0 && (adapt_strike_secs_ >= 2 || u >= 3 * budget)){
        adapt_strike_secs_ = 0; adapt_stall_clean_secs_ = 0;
    } else
    if (join_guard && (adapt_strike_secs_ >= 2 || u >= 3 * budget || lan_grow)){
        adapt_strike_secs_ = 0; adapt_strike_win_n_ = 0; sink_evlog("adapt_grow_join_guarded", u);
    } else
    if (adapt_strike_secs_ >= 2 || u >= 3 * budget || lan_grow){
        adapt_headroom_blocks_ += (adapt_lan_profile_ && adapt_zero_armed_) ? 1 : grow_blocks;   // Armed LAN zero tolerance grows ONE block per strike window (converges to the minimal cover)
        adapt_strike_secs_ = 0; adapt_stall_clean_secs_ = 0;
        sink_evlog("adapt_grow", adapt_headroom_blocks_);
    } else if (adapt_lan_profile_ && adapt_lan_zero() && adapt_zero_armed_){
        // FAST RECOVERY: after SB_AOO_ADAPT_LAN_ZERO_RECOVER_S (120) clean seconds drop in ONE step to what
        // the histogram says the link needs now (headroom 0, floor released); the risk of that step is exactly
        // the risk the histogram's own need already accepts. Repeats every further 120 clean s if still above
        // need. A bad minute cannot pin the session; a chronic host keeps what it needs.
        static const int32_t zrecover_s = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_LAN_ZERO_RECOVER_S", 120, nullptr));
        if (clean_for_decay >= zrecover_s && (clean_for_decay % zrecover_s) == 0 && (adapt_headroom_blocks_ > 0 || adapt_zero_floor_ > 0)){
            adapt_headroom_blocks_ = 0; adapt_zero_floor_ = 0; sink_evlog("adapt_zero_recover", adapt_hist_blocks_);
        }
    } else if (adapt_headroom_blocks_ > 0 && clean_for_decay >= decay_s
               && ((clean_for_decay - decay_s) % decay_step_s) == 0){
        adapt_headroom_blocks_--;
        sink_evlog("adapt_decay", adapt_headroom_blocks_);
    }
    {   // Need from the arrival-gap histogram, the hub's per-player hold rule — the smallest
        // Need = the smallest gap H (ms) with at most SB_AOO_ADAPT_LATE_PER_MIN (2, the hub's budget) gaps per
        // minute above it, plus one block of margin (+2 ms on WAN, as the hub does). One burst does not move
        // the need; two a minute do.
        static const double late_per_min = std::max(0.0, sink_tap_int("SB_AOO_ADAPT_LATE_PER_MIN", sink_tap_int("SB_HOLD_ALLOW_PER_MIN", 2, nullptr), nullptr) * 1.0);
        const double window_s = 10.0 * adapt_hist_filled_ + std::max(0.0, now - adapt_hist_slice_t0_);
        // The histogram drives the target only once it holds >= 30 s, and always tolerates at least one gap,
        // so one launch gap in a short window cannot park the buffer at the ceiling.
        if (window_s >= 30.0 && adapt_block_s_ > 0){
            // LAN ZERO TOLERANCE. On the LAN profile the allowance is 0 late arrivals: the hold covers the worst
            // gap in the window + 1 block, and the need is grow-only for the session (the 60-s histogram forgets,
            // the need does not). SB_AOO_ADAPT_LAN_ZERO=0 selects the 2/min budget.
            // The join transient (launch clump) must never set a zero-tolerance need. Zero tolerance ARMS only
            // once the sink is warm and the 60-s histogram has rotated the transient out (warm-up +
            // SB_AOO_ADAPT_LAN_ZERO_ARM_S); the grow-only floor starts from the first need computed after arming,
            // not from anything seen before.
            static const double zero_arm_s = std::max(0.0, sink_tap_int("SB_AOO_ADAPT_LAN_ZERO_ARM_S", 60, nullptr) * 1.0);
            const bool lan_zero = adapt_lan_profile_ && adapt_lan_zero() && adapt_warm_ && adapt_warm_at_ >= 0
                                  && (now - adapt_warm_at_) >= zero_arm_s;
            if (lan_zero && !adapt_zero_armed_){
                // Arming is a fresh start: the histogram still holds the join transient's gaps, and pre-arming
                // strike grows (+3) sit in the headroom; both would be inherited by the zero-tolerance floor.
                adapt_zero_armed_ = true; adapt_zero_floor_ = 0; adapt_headroom_blocks_ = 0;
                adapt_fast_wait_s_ = 0; adapt_fast_last_t_ = -1e9;   // the join's churn does not count against the fast recovery
                for (int32_t sl = 0; sl < kAdaptHistSlices; ++sl) memset(adapt_hist_[sl], 0, sizeof(adapt_hist_[0]));
                adapt_hist_filled_ = 0; adapt_hist_slice_t0_ = now; adapt_hist_blocks_ = adapt_floor_blocks_;
                sink_evlog("adapt_lan_zero_armed", governor_target_blocks_);
            }
            const double allow = lan_zero ? 0.0 : std::max(1.0, late_per_min * window_s / 60.0);
            int32_t above[kAdaptHistBuckets + 1]; above[kAdaptHistBuckets] = 0;
            for (int32_t b = kAdaptHistBuckets - 1; b >= 0; --b){
                int32_t c = 0; for (int32_t sl = 0; sl < kAdaptHistSlices; ++sl) c += adapt_hist_[sl][b];
                above[b] = above[b + 1] + c;              // gaps of >= b ms
            }
            int32_t H = kAdaptHistBuckets - 1;            // gaps > H ms are the ones the buffer cannot cover
            for (int32_t h = 0; h < kAdaptHistBuckets - 1; ++h){ if (above[h + 1] <= allow){ H = h; break; } }
            // SB_AOO_ADAPT_WAN_MARGIN_US: WAN safety margin on top of one block (default 2 ms).
            static const double wan_margin_ms = std::max<int32_t>(0, std::min<int32_t>(10000, sink_tap_int("SB_AOO_ADAPT_WAN_MARGIN_US", 2000, nullptr))) / 1000.0;
            const double margin_ms = adapt_block_s_ * 1e3 + (adapt_lan_profile_ ? 0.0 : wan_margin_ms);
            int32_t nb = (int32_t) std::ceil((H + margin_ms) / (adapt_block_s_ * 1e3));
            if (lan_zero){ nb = std::max<int32_t>(nb, adapt_zero_floor_); adapt_zero_floor_ = nb; }   // grow-only from the arming point
            if (nb != adapt_hist_blocks_){ adapt_hist_blocks_ = nb; sink_evlog("adapt_need", nb); }   // logged on change only
            adapt_base_blocks_ = std::max<int32_t>(adapt_floor_blocks_, adapt_hist_blocks_);
        } else if (adapt_ewma_max_ >= 0 && adapt_block_s_ > 0){   // first seconds only
            const double need_s = adapt_ewma_max_ + adapt_ewma_sd_ * (sd_pct / 100.0);
            adapt_base_blocks_ = (int32_t) std::ceil(need_s / adapt_block_s_) + 1;
        }
    }
    if (fl_on && fl_state_ != 0) fl_prove(now);
    // headroom can never push past the max (else decay would be invisible for minutes)
    adapt_headroom_blocks_ = std::max<int32_t>(0, std::min<int32_t>(adapt_headroom_blocks_, adapt_max_blocks_ - adapt_base_blocks_));
    int32_t T = adapt_base_blocks_ + adapt_headroom_blocks_;
    T = std::max<int32_t>(adapt_floor_blocks_, std::min<int32_t>(T, adapt_max_blocks_));
    if (fl_on && fl_state_ != 0) T = std::max<int32_t>(T, std::min<int32_t>(fl_blocks_, adapt_max_blocks_));   // the storm's depth stands until the way back
    const int32_t cur = governor_target_blocks_;
    // Underrun-driven emergency grow, mirror of the hub's GROW-EMERGENCY. The strike rule needs two
    // CONSECUTIVE strike seconds (or 3 underruns in one second), but WAN stalls land one underrun every
    // few seconds. Once the sink's own underruns in a rolling 10-s window reach
    // SB_AOO_ADAPT_EMERG_UNDERRUNS_10S (2), grow AT ONCE, capped at the ceiling, at most one step per
    // SB_AOO_ADAPT_EMERG_GAP_S (10).
    // The step is MEASURED: grow to cover the worst late gap seen in the window + 1 block (new depth =
    // ceil(late/block) + 1); a pop with no measurable late gap (the block never arrived = loss) grows
    // exactly ONE block; the growth per 10-s window is capped at SB_AOO_ADAPT_EMERG_CAP_BLOCKS (4) so a
    // burst cannot run away. Sustained roughness is still the histogram grow's job.
    // The headroom is raised with it so the commit/decay logic sees the new depth as needed, and the
    // clean-minute count restarts here (decay only counts clean minutes after the last grow). WAN only;
    // the LAN profile keeps its 30-s rule.
    bool emerg_done = false;
    {
        // TWO underruns in the rolling 10 s, not one: one pop in a window is noise and would ratchet the
        // depth on a path with occasional pops; two means the depth really is short.
        static const int32_t emerg_thr   = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_EMERG_UNDERRUNS_10S", 2, nullptr));
        static const int32_t emerg_gap_s = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_EMERG_GAP_S", 10, nullptr));
        static const int32_t emerg_cap   = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_EMERG_CAP_BLOCKS", 4, nullptr));
        if (!adapt_lan_profile_){
            if (now - adapt_emerg_win_t0_ >= 10.0){ adapt_emerg_win_t0_ = now; adapt_emerg_win_n_ = 0; adapt_emerg_win_grown_ = 0; adapt_emerg_late_ms_ = 0; }
            adapt_emerg_win_n_ += u;
            if (adapt_warm_ && adapt_emerg_win_n_ >= emerg_thr && (now - adapt_last_emerg_) >= (double) emerg_gap_s
                && cur < adapt_max_blocks_ && adapt_emerg_win_grown_ < emerg_cap
                && !(fl_on && (adapt_emerg_late_ms_ > 0 || (now - fl_over_t_) < 10.0))){   // measured gaps are fl_gap's
                const double late_ms = adapt_emerg_late_ms_;
                int32_t want = cur + 1;                                   // unmeasured (loss): exactly one block
                if (late_ms > 0 && adapt_block_s_ > 0)
                    want = std::max<int32_t>(cur + 1, (int32_t) std::ceil(late_ms / (adapt_block_s_ * 1e3)) + 1);   // cover the gap + 1 block
                const int32_t room = emerg_cap - adapt_emerg_win_grown_;
                const int32_t E = std::min<int32_t>(adapt_max_blocks_, std::min<int32_t>(want, cur + room));
                adapt_emerg_win_grown_ += (E - cur);
                adapt_last_emerg_ = now; adapt_last_up_ = now;
                adapt_emerg_win_n_ = 0; adapt_emerg_late_ms_ = 0;         // the window itself keeps running (per-window cap)
                adapt_clean_secs_ = 0; adapt_stall_clean_secs_ = 0;
                adapt_headroom_blocks_ = std::max<int32_t>(adapt_headroom_blocks_, E - adapt_base_blocks_);
                adapt_headroom_prev_ = adapt_headroom_blocks_;   // not a 'budget grow' on top of this step
                T = std::max<int32_t>(adapt_floor_blocks_, std::min<int32_t>(adapt_base_blocks_ + adapt_headroom_blocks_, adapt_max_blocks_));
                adapt_apply_target(E);
                sink_evlog("adapt_grow_emergency", E);
                adapt_note(4, E, (float) late_ms);
                emerg_done = true;
            }
        }
    }
    // Stats-driven growth needs SB_AOO_ADAPT_UP_HYST_BLOCKS (2) of deficit, so it cannot flip-flop
    // against the 2-block shrink rule; a glitch-budget grow (headroom step) still applies immediately.
    static const int32_t up_hyst = std::max<int32_t>(1, sink_tap_int("SB_AOO_ADAPT_UP_HYST_BLOCKS", 2, nullptr));
    const bool budget_grow = adapt_headroom_blocks_ > adapt_headroom_prev_;
    adapt_headroom_prev_ = adapt_headroom_blocks_;
    static const int32_t grow_only = sink_tap_int("SB_AOO_ADAPT_GROW_ONLY", 1, nullptr);
    {   // Settle window (both directions) after warm-up, then grow-only.
        // Commit at the measured need + 1 block, not at whatever the launch period inflated the depth to.
        // One splice at the commit, before anyone is playing.
        static const int32_t settle_s_lan = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_SETTLE_S", 30, nullptr));
        static const int32_t settle_s_wan = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_WAN_SETTLE_S", 70, nullptr));   // WAN commits at ~75 s like the hub (5 s warm-up + 70 s)
        const int32_t settle_s = adapt_lan_profile_ ? settle_s_lan : settle_s_wan;
        if (!adapt_committed_ && adapt_warm_ && adapt_warm_at_ >= 0 && now - adapt_warm_at_ >= (double) settle_s){
            adapt_committed_ = true;
            const int32_t C = std::max<int32_t>(adapt_floor_blocks_, std::min<int32_t>(cur, T + 1));
            if (grow_only && C < cur){ adapt_last_shrink_ = now; adapt_apply_target(C); sink_evlog("adapt_commit_shrink", C); }
            adapt_commit_blocks_ = governor_target_blocks_;
            sink_evlog("adapt_commit", adapt_commit_blocks_);
            adapt_note(2, adapt_commit_blocks_);
        }
    }
    // Stats-driven growth is persistent and stepped, like the hub's hold: the need must sit above
    // cur + hysteresis for 3 consecutive seconds, then the depth grows at most ×1.33 (min +1 block) per 10 s.
    // A glitch-budget grow (headroom step after real underruns) still applies immediately.
    adapt_up_secs_ = (T >= cur + up_hyst) ? adapt_up_secs_ + 1 : 0;
    // For the first SB_AOO_ADAPT_QUICK_S (10) seconds after the warm-up a WAN
    // stream jumps straight to the measured need (no hysteresis, no stepping) — the fast climb from the 4-ms start.
    static const int32_t quick_s = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_QUICK_S", 10, nullptr));
    const bool quick = !adapt_lan_profile_ && adapt_warm_ && adapt_warm_at_ >= 0 && (now - adapt_warm_at_) < (double) quick_s;
    if (emerg_done){
        // handled above this second
    } else if (T > cur && (budget_grow || quick)){
        if (quick && !budget_grow) sink_evlog("adapt_quick", T);
        adapt_stall_clean_secs_ = 0;
        adapt_apply_target(T);
        adapt_note(quick && !budget_grow ? 1 : 3, T);
    } else if (T > cur && adapt_up_secs_ >= 3 && (now - adapt_last_up_) >= 10.0){
        const int32_t step = std::max<int32_t>(cur + 1, (int32_t) std::ceil(cur * 1.33));
        adapt_last_up_ = now; adapt_stall_clean_secs_ = 0;
        adapt_apply_target(std::min<int32_t>(T, step));
        adapt_note(3, std::min<int32_t>(T, step));
    } else if (T <= cur - 2 && (now - adapt_last_shrink_) >= (double) shrink_hold_s && !(grow_only && adapt_committed_)){
        adapt_last_shrink_ = now;
        adapt_apply_target(T);   // Regular shrink (grow-only off, or still in the settle window)
    } else if (grow_only && adapt_committed_){
        // No automatic shrink after the commit: every shrink is an audible splice.
        // The regular shrink's target is logged instead (adapt_shadow_shrink).
        if (T <= cur - 2 && (now - adapt_last_shadow_) >= (double) shrink_hold_s){ adapt_last_shadow_ = now; sink_evlog("adapt_shadow_shrink", T); }   // Own clock, so it cannot starve the decay
        // FAST RECOVERY after a rough patch (SB_AOO_ADAPT_FAST_RECOVER, default on). The need is sized from the most recent
        // adapt_fast_wait_s_ seconds only (the full minute still remembers the storm). When that need sits well
        // below the depth and nothing grew in that time, the older slices and the headroom are dropped and the
        // depth goes there in one decision, played out without a splice. A depth that has to grow again within
        // a minute raises the wait, and with it the look-back, to twice the calm that did not last (at least
        // double, at most 120 s); five clean minutes reset it, so a line that stays rough keeps what it needs.
        // On the LAN profile the wait is short and the depth returns all the way to the need: a local link that
        // stumbled once is back within seconds, and one that keeps stumbling backs off the same way.
        bool fast_done = fl_on && fl_state_ != 0;   // raised for a storm: fl_prove() owns the way back
        if (!fast_done && adapt_fast_recover() && adapt_block_s_ > 0 && (!adapt_lan_profile_ || adapt_lan_fast())){
            static const int32_t fast_base_wan = std::max<int32_t>(5, sink_tap_int("SB_AOO_ADAPT_FAST_WAIT_S", 10, nullptr));
            static const int32_t fast_base_lan = std::max<int32_t>(3, sink_tap_int("SB_AOO_ADAPT_LAN_FAST_WAIT_S", 5, nullptr));
            static const int32_t fast_marg_wan = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_FAST_MARGIN_BLOCKS", 2, nullptr));
            static const int32_t fast_marg_lan = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_LAN_FAST_MARGIN_BLOCKS", 0, nullptr));
            static const double  late_pm     = std::max(0.0, sink_tap_int("SB_AOO_ADAPT_LATE_PER_MIN", 2, nullptr) * 1.0);
            static const double  wan_margin  = std::max<int32_t>(0, std::min<int32_t>(10000, sink_tap_int("SB_AOO_ADAPT_WAN_MARGIN_US", 2000, nullptr))) / 1000.0;
            const bool lan = adapt_lan_profile_;
            const bool zero = lan && adapt_lan_zero() && adapt_zero_armed_;
            const int32_t fast_base_s = lan ? fast_base_lan : fast_base_wan;
            const int32_t fast_margin = lan ? fast_marg_lan : fast_marg_wan;
            if (adapt_fast_wait_s_ <= 0) adapt_fast_wait_s_ = fast_base_s;
            // Calm = no stall and no grow (and on LAN no dropout second either) for the whole wait.
            const int32_t clean_s = lan ? std::min<int32_t>(adapt_clean_secs_, adapt_stall_clean_secs_) : adapt_stall_clean_secs_;
            if (adapt_fast_last_t_ > 0 && (now - adapt_fast_last_t_) <= 60.0 && cur > adapt_fast_depth_){
                // Wait at least twice as long as the calm that turned out not to last.
                adapt_fast_wait_s_ = std::min<int32_t>(120, std::max<int32_t>(adapt_fast_wait_s_ * 2, (int32_t) std::ceil(2.0 * (now - adapt_fast_last_t_))));
                adapt_fast_last_t_ = -1e9;
                sink_evlog("adapt_fast_backoff", adapt_fast_wait_s_);
            } else if (clean_s >= 300 && adapt_fast_wait_s_ != fast_base_s){
                adapt_fast_wait_s_ = fast_base_s; sink_evlog("adapt_fast_backoff", adapt_fast_wait_s_);
            }
            const double age_cur = std::max(0.0, now - adapt_hist_slice_t0_);        // seconds in the current 10-s slice
            if (cur > adapt_floor_blocks_ + fast_margin && clean_s >= adapt_fast_wait_s_
                && (now - adapt_last_shrink_) >= (double) shrink_hold_s && adapt_hist_slice_t0_ >= 0){
                // Whole 10-s slices, newest first, until they cover the wait: between wait and wait + 10 s of history.
                const int32_t ncalm = std::min<int32_t>(kAdaptHistSlices, 1 + (int32_t) std::ceil(std::max(0.0, (double) adapt_fast_wait_s_ - age_cur) / 10.0));
                const double calm_s = age_cur + 10.0 * (ncalm - 1);
                if (calm_s >= 8.0){
                    const double allow = zero ? 0.0 : std::max(1.0, late_pm * calm_s / 60.0);
                    int32_t above[kAdaptHistBuckets + 1]; above[kAdaptHistBuckets] = 0;
                    for (int32_t b = kAdaptHistBuckets - 1; b >= 0; --b){
                        int32_t c = 0;
                        for (int32_t k = 0; k < ncalm; ++k) c += adapt_hist_[(adapt_hist_slice_ - k + kAdaptHistSlices) % kAdaptHistSlices][b];
                        above[b] = above[b + 1] + c;
                    }
                    int32_t H = kAdaptHistBuckets - 1;
                    for (int32_t h = 0; h < kAdaptHistBuckets - 1; ++h){ if (above[h + 1] <= allow){ H = h; break; } }
                    const double margin_ms = adapt_block_s_ * 1e3 + (lan ? 0.0 : wan_margin);
                    const int32_t need = std::max<int32_t>(adapt_floor_blocks_, (int32_t) std::ceil((H + margin_ms) / (adapt_block_s_ * 1e3)));
                    const int32_t D = std::min<int32_t>(adapt_max_blocks_, need + fast_margin);
                    if (D <= cur - (lan ? 2 : std::max<int32_t>(2, cur / 8))){   // worth a move: at least 2 blocks (WAN also an eighth of the depth), so it does not hunt one block above the need
                        for (int32_t k = ncalm; k < kAdaptHistSlices; ++k)       // forget the slices that hold the storm
                            memset(adapt_hist_[(adapt_hist_slice_ - k + kAdaptHistSlices) % kAdaptHistSlices], 0, sizeof(adapt_hist_[0]));
                        adapt_headroom_blocks_ = 0; adapt_headroom_prev_ = 0;
                        adapt_hist_blocks_ = need; adapt_base_blocks_ = need;
                        if (zero) adapt_zero_floor_ = need;                      // the grow-only floor restarts from here
                        adapt_last_shrink_ = now; adapt_fast_last_t_ = now; adapt_fast_depth_ = D;
                        adapt_glide_request_ = adapt_glide_max() > 0;
                        adapt_apply_target(D);
                        sink_evlog("adapt_fast_recover", D);
                        adapt_note(5, D, (float) (need * adapt_block_s_ * 1e3));
                        fast_done = true;
                    }
                }
            }
        }
        // Decay toward the MEASURED need. "Clean" = no STALL-class gap and no grow for
        // SB_AOO_ADAPT_DECAY_CLEAN_S (120 s; 0 turns decay off, pure grow-only); isolated pops do not reset
        // the wait, they only feed the histogram need. Never below need + SB_AOO_ADAPT_DECAY_MARGIN_BLOCKS (2).
        // A shrink is a splice, which is the reason for any wait at all.
        static const int32_t decay_clean_s = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_DECAY_CLEAN_S", 120, nullptr));
        static const int32_t decay_margin  = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_DECAY_MARGIN_BLOCKS", 2, nullptr));
        const int32_t Tfloor = std::min<int32_t>(adapt_max_blocks_, T + decay_margin);
        // One step of /1.33 (min one block) per SB_AOO_ADAPT_DECAY_MIN_GAP_S (120), never below
        // need + margin. WAN only; the LAN profile uses a 60-s halving rule.
        static const int32_t decay_gap_s = std::max<int32_t>(0, sink_tap_int("SB_AOO_ADAPT_DECAY_MIN_GAP_S", 120, nullptr));
        const double min_gap = adapt_lan_profile_ ? 60.0 : (double) decay_gap_s;
        const int32_t clean_now = adapt_lan_profile_ ? adapt_clean_secs_ : adapt_stall_clean_secs_;   // WAN = stall-free seconds
        if (!fast_done && decay_clean_s > 0 && cur > Tfloor && clean_now >= decay_clean_s && (now - adapt_last_shrink_) >= min_gap){
            const int32_t D = adapt_lan_profile_ ? std::max<int32_t>(Tfloor, cur - std::max<int32_t>(1, (cur - Tfloor) / 2))
                                                 : std::max<int32_t>(Tfloor, std::min<int32_t>(cur - 1, (int32_t) std::ceil(cur / 1.33)));
            adapt_last_shrink_ = now;
            adapt_apply_target(D);
            sink_evlog("adapt_guarded_decay", D);
            adapt_note(5, D, (float) (Tfloor * adapt_block_s_ * 1e3));   // The need (+margin) the step decayed toward
        }
    }
    if (trace >= 1){
        sink_evlog("adapt_jit_us", (int32_t) (std::max(0.0, adapt_ewma_max_) * 1e6));
        sink_evlog("adapt_sd_us", (int32_t) (adapt_ewma_sd_ * 1e6));
        sink_evlog("adapt_headroom", adapt_headroom_blocks_);
        sink_evlog("adapt_depth", governor_target_blocks_);
        sink_evlog("adapt_underruns", u);
    }
}

// adapt_apply_target(): change the committed depth WITHOUT a queue rebuild.
// UP: append PLC (concealment) blocks up to the new target — the same
// refill path an underrun recovery uses — and arm the fade at the seam.
// DOWN: lower the target and let the governor's v4 drain remove the excess in
// ONE splice on the next packet (adapt_shrink_pending_ bypasses dwell/rate).
// Decision ring for the client's universal auto log. Writer = the retarget (receive path), one
// slot per decision; the reader copies what it has not seen. Wall clock via system_clock (a vDSO read, decisions are rare).
void source_desc::adapt_note(int32_t kind, int32_t blocks, float late_ms){
    const uint32_t seq = adapt_ev_seq_.load(std::memory_order_relaxed) + 1;
    aoo_adapt_event& e = adapt_ev_[seq % 16];
    e.wall_s = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    e.kind = kind; e.blocks = blocks; e.block_ms = (float) (adapt_block_s_ * 1e3); e.late_ms = late_ms; e.seq = seq;
    adapt_ev_seq_.store(seq, std::memory_order_release);
}
void source_desc::adapt_events(aoo_adapt_events& out) const {
    const uint32_t latest = adapt_ev_seq_.load(std::memory_order_acquire);
    out.latest = latest; out.count = 0;
    uint32_t first = out.since + 1;
    if (latest - first >= 16) first = latest - 15;                 // older entries were overwritten
    for (uint32_t q = first; q <= latest && out.count < AOO_ADAPT_EVENTS_MAX; ++q){
        if (q == 0) continue;
        const aoo_adapt_event& e = adapt_ev_[q % 16];
        if (e.seq != q) continue;                                   // torn/overwritten slot: skip
        out.ev[out.count++] = e;
    }
}

// Network thread. blocks > 0: the target went up by that much; true when the glide takes it (the switch is on, the
// audio side is not holding after a dry spell, and no more than about 10 ms is owed in all). Otherwise nothing is
// owed any more: the refill or the hold sets the depth. blocks < 0: the target came down, that much less is owed.
bool source_desc::grow_glide(int32_t blocks){
    const int32_t bs = std::max<int32_t>(1, decoder_->blocksize());
    const int32_t owed = std::max<int32_t>(0, adapt_grow_pub_.load(std::memory_order_relaxed));
    if (blocks <= 0){
        if (owed > 0) adapt_grow_pub_.store(std::max<int32_t>(0, owed + blocks * bs), std::memory_order_relaxed);
        return false;
    }
    const int32_t want = owed + blocks * bs;
    const bool take = grow_glide_on() && adapt_glide_max() > 0 && !gated_.load(std::memory_order_relaxed)
                      && want <= (int32_t) (0.010 * decoder_->samplerate());
    if (take || owed > 0) adapt_grow_pub_.store(take ? want : 0, std::memory_order_relaxed);
    if (take){
        adapt_grow_cap_ppm_pub_.store(0, std::memory_order_relaxed);   // a grown target is reached at the glide's own speed
        adapt_grow_open_ = true;
        drift_silence_frames_ += (int64_t) blocks * audioqueue_.blocksize();   // a level move, as with the refill
        sink_evlog("adapt_grow_glide", blocks);
    }
    return take;
}

void source_desc::adapt_apply_target(int32_t T){
    const int32_t old = governor_target_blocks_;
    if (T == old || T <= 0) return;
    governor_target_blocks_ = T;
    depth_pub_.store(T, std::memory_order_relaxed);   
    audioqueue_target_samples_.store(T * (int32_t) audioqueue_.blocksize(), std::memory_order_relaxed);
    sink_evlog("adapt_target", T);
    const bool glide_up = grow_glide(T - old);
    if (T > old && gated_.load(std::memory_order_relaxed)){
        adapt_shrink_pending_ = false;   // the audio side is holding after a dry spell and fills to the new depth itself
    } else if (glide_up){
        adapt_shrink_pending_ = false;   // played slightly slower until the depth is there; nothing is inserted
    } else if (T > old){
        const int32_t n = refill_silence_to_target(0);
        drift_silence_frames_ += (int64_t) n * audioqueue_.blocksize();   // A level move, not the sink running ahead
        nextneedsfadein_ = next_; sink_evlog("fade_arm", next_);
        sink_evlog("adapt_refill", n);
        adapt_shrink_pending_ = false;
    } else if (adapt_glide_request_){
        adapt_glide_request_ = false; adapt_shrink_pending_ = false;
        adapt_glide_active_.store(true, std::memory_order_relaxed);
    } else {
        adapt_shrink_pending_ = true;
    }
}

void source_desc::check_outdated_blocks(){
    // pop outdated blocks (shouldn't really happen...)
    while (!blockqueue_.empty() &&
           (newest_ - blockqueue_.front().sequence) >= gap_limit())
    {
        auto old = blockqueue_.front().sequence;
        LOG_VERBOSE("pop outdated block " << old);
        // remove block from acklist
        ack_list_.remove(old);
        // pop block
        blockqueue_.pop_front();
        // update 'next'
        if (next_ <= old){
            next_ = old + 1;
            if (splice_xfade_) nextneedsfadein_ = next_;
        }
        // record dropped block
        streamstate_.add_lost(1);
        g_sbLostSite[6].fetch_add((uint64_t)(1), std::memory_order_relaxed);   // Per-reason lost counter (SB-DROPS)
    }
}

#define AOO_BLOCKQUEUE_CHECK_THRESHOLD 3

// deal with "holes" in block queue
void source_desc::check_missing_blocks(const sink& s){
    if (blockqueue_.empty()){
        if (!ack_list_.empty()){
            ack_list_.clear();   // left over after loss; nothing to report per block
        }
        return;
    }
    // don't check below a certain threshold,
    // because we might just experience packet reordering.
    // TODO find something better
    if (blockqueue_.size() < AOO_BLOCKQUEUE_CHECK_THRESHOLD){
        return;
    }
#if LOGLEVEL >= 4
    std::cerr << queue << std::endl;
#endif
    int32_t numframes = 0;

    // resend incomplete blocks except for the last block
    LOG_DEBUG("resend incomplete blocks");
    for (auto it = blockqueue_.begin(); it != (blockqueue_.end() - 1); ++it){
        if (!it->complete() && resendqueue_.write_available()){
            // insert ack (if needed)
            auto& ack = ack_list_.get(it->sequence);
            if (ack.update(s.elapsed_time(), s.resend_interval())){
                for (int i = 0; i < it->num_frames(); ++i){
                    if (!it->has_frame(i)){
                        if (numframes < s.resend_maxnumframes()){
                            resendqueue_.write(data_request { it->sequence, i });
                            numframes++;
                        } else {
                            goto resend_incomplete_done;
                        }
                    }
                }
            }
        }
    }
resend_incomplete_done:

    // resend missing blocks before any (half)completed blocks
    LOG_DEBUG("resend missing blocks");
    int32_t next = next_;
    for (auto it = blockqueue_.begin(); it != blockqueue_.end(); ++it){
        auto missing = it->sequence - next;
        if (missing > 0){
            for (int i = 0; i < missing && resendqueue_.write_available(); ++i){
                // insert ack (if necessary)
                auto& ack = ack_list_.get(next + i);
                if (ack.update(s.elapsed_time(), s.resend_interval())){
                    if (numframes + it->num_frames() <= s.resend_maxnumframes()){
                        resendqueue_.write(data_request { next + i, -1 }); // whole block
                        numframes += it->num_frames();
                    } else {
                        goto resend_missing_done;
                    }
                }
            }
        } else if (missing < 0){
            LOG_VERBOSE("bug: sequence = " << it->sequence << ", next = " << next);
            assert(false);
        }
        next = it->sequence + 1;
    }
resend_missing_done:

    assert(numframes <= s.resend_maxnumframes());
    if (numframes > 0){
        LOG_DEBUG("requested " << numframes << " frames");
    }

#if 1
    // clean ack list
    auto removed = ack_list_.remove_before(next_);
    if (removed > 0){
        LOG_DEBUG("block_ack_list: removed " << removed << " outdated items");
    }
#endif

#if LOGLEVEL >= 4
    std::cerr << acklist << std::endl;
#endif
}

// /aoo/src/<id>/format <version> <sink>

bool source_desc::send_format_request(const sink& s) {
    if (streamstate_.need_format()){
        LOG_VERBOSE("request format for source " << id_);
        char buf[AOO_MAXPACKETSIZE];
        osc::OutboundPacketStream msg(buf, sizeof(buf));

        // make OSC address pattern
        const int32_t max_addr_size = AOO_MSG_DOMAIN_LEN +
                AOO_MSG_SOURCE_LEN + 16 + AOO_MSG_FORMAT_LEN;
        char address[max_addr_size];
        snprintf(address, sizeof(address), "%s%s/%d%s",
                 AOO_MSG_DOMAIN, AOO_MSG_SOURCE, id_, AOO_MSG_FORMAT);

        msg << osc::BeginMessage(address) << s.id() << (int32_t)make_version(s.protocol_flags())
            << osc::EndMessage;

        dosend(msg.Data(), (int32_t)msg.Size());

        return true;
    } else {
        return false;
    }
}


// /aoo/src/<id>/codecchange <sink> <numchannels> <samplerate> <blocksize> <codec> <options...>

bool source_desc::send_codec_change_request(const sink& s) {
    if (streamstate_.need_codec_change()){
        LOG_VERBOSE("request change of codec for source " << id_);
        char buf[AOO_MAXPACKETSIZE];
        osc::OutboundPacketStream msg(buf, sizeof(buf));

        int32_t size = 0;
        const aoo_format_storage & f = streamstate_.get_codec_change_format(size);
        
        // make OSC address pattern
        const int32_t max_addr_size = AOO_MSG_DOMAIN_LEN +
                AOO_MSG_SOURCE_LEN + 16 + AOO_MSG_CODEC_CHANGE_LEN;
        char address[max_addr_size];
        snprintf(address, sizeof(address), "%s%s/%d%s",
                 AOO_MSG_DOMAIN, AOO_MSG_SOURCE, id_, AOO_MSG_CODEC_CHANGE);

        msg << osc::BeginMessage(address) << s.id() << f.header.nchannels << f.header.samplerate << f.header.blocksize << f.header.codec << osc::Blob(f.data, size)
            << osc::EndMessage;

        dosend(msg.Data(), (int32_t)msg.Size());

        return true;
    } else {
        return false;
    }
}

// /aoo/src/<id>/data <sink> <salt> <seq0> <frame0> <seq1> <frame1> ...

int32_t source_desc::send_data_request(const sink &s){
    // called without lock!
    shared_lock lock(mutex_);
    int32_t salt = salt_;
    lock.unlock();

    int32_t numrequests = 0;
    while ((numrequests = resendqueue_.read_available()) > 0){
        // send request messages
        char buf[AOO_MAXPACKETSIZE];
        osc::OutboundPacketStream msg(buf, sizeof(buf));

        // make OSC address pattern
        const int32_t maxaddrsize = AOO_MSG_DOMAIN_LEN +
                AOO_MSG_SOURCE_LEN + 16 + AOO_MSG_DATA_LEN;
        char address[maxaddrsize];
        snprintf(address, sizeof(address), "%s%s/%d%s",
                 AOO_MSG_DOMAIN, AOO_MSG_SOURCE, id_, AOO_MSG_DATA);

        const int32_t maxdatasize = s.packetsize() - maxaddrsize - 16; // id + salt + padding
        const int32_t maxrequests = maxdatasize / 10; // 2 * (int32_t + typetag)
        auto d = div(numrequests, maxrequests);

        auto dorequest = [&](int32_t n){
            msg << osc::BeginMessage(address) << s.id() << salt;
            while (n--){
                data_request request;
                resendqueue_.read(request);
                msg << request.sequence << request.frame;
            }
            msg << osc::EndMessage;

            dosend(msg.Data(), (int32_t)msg.Size());
        };

        for (int i = 0; i < d.quot; ++i){
            dorequest(maxrequests);
        }
        if (d.rem > 0){
            dorequest(d.rem);
        }
    }
    return numrequests;
}

// AoO/<id>/ping <sink>

bool source_desc::send_notifications(const sink& s){
    // called without lock!
    bool didsomething = false;

    time_tag pingtime1;
    time_tag pingtime2;
    if (streamstate_.need_ping(pingtime1, pingtime2)){
    #if 1
        // only send ping if source is active
        if (streamstate_.get_state() == AOO_SOURCE_STATE_PLAY){
    #else
        {
    #endif
            auto lost_blocks = streamstate_.get_lost_since_ping();

            char buffer[AOO_MAXPACKETSIZE];
            osc::OutboundPacketStream msg(buffer, sizeof(buffer));

            // make OSC address pattern
            const int32_t max_addr_size = AOO_MSG_DOMAIN_LEN
                    + AOO_MSG_SOURCE_LEN + 16 + AOO_MSG_PING_LEN;
            char address[max_addr_size];
            snprintf(address, sizeof(address), "%s%s/%d%s",
                     AOO_MSG_DOMAIN, AOO_MSG_SOURCE, id_, AOO_MSG_PING);

            msg << osc::BeginMessage(address) << s.id()
                << osc::TimeTag(pingtime1.to_uint64())
                << osc::TimeTag(pingtime2.to_uint64())
                << lost_blocks
                << osc::EndMessage;

            dosend(msg.Data(), (int32_t)msg.Size());

            LOG_DEBUG("send /ping to source " << id_);
            didsomething = true;
        }
    }

    auto invitation = streamstate_.get_invitation_state();
    if (invitation == stream_state::INVITE){
        char buffer[AOO_MAXPACKETSIZE];
        osc::OutboundPacketStream msg(buffer, sizeof(buffer));

        // make OSC address pattern
        const int32_t max_addr_size = AOO_MSG_DOMAIN_LEN
                + AOO_MSG_SOURCE_LEN + 16 + AOO_MSG_INVITE_LEN;
        char address[max_addr_size];
        snprintf(address, sizeof(address), "%s%s/%d%s",
                 AOO_MSG_DOMAIN, AOO_MSG_SOURCE, id_, AOO_MSG_INVITE);

        // The invite must carry OUR capabilities (the sink's flags), not the flags we last heard from
        // the remote source: echoing those back would undo the idle-mask handshake.
        msg << osc::BeginMessage(address) << s.id() << (int32_t) s.protocol_flags() << osc::EndMessage;

        dosend(msg.Data(), (int32_t)msg.Size());

        LOG_DEBUG("send /invite to source " << id_ << " flags: " << s.protocol_flags());

        didsomething = true;
    } else if (invitation == stream_state::UNINVITE){
        char buffer[AOO_MAXPACKETSIZE];
        osc::OutboundPacketStream msg(buffer, sizeof(buffer));

        // make OSC address pattern
        const int32_t max_addr_size = AOO_MSG_DOMAIN_LEN
                + AOO_MSG_SOURCE_LEN + 16 + AOO_MSG_UNINVITE_LEN;
        char address[max_addr_size];
        snprintf(address, sizeof(address), "%s%s/%d%s",
                 AOO_MSG_DOMAIN, AOO_MSG_SOURCE, id_, AOO_MSG_UNINVITE);

        msg << osc::BeginMessage(address) << s.id() << osc::EndMessage;

        dosend(msg.Data(), (int32_t)msg.Size());

        LOG_DEBUG("send /uninvite source " << id_);

        didsomething = true;
    }

    return didsomething;
}

} // aoo
