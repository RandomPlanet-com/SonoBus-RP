// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2026 Jason Buecker (Random Planet)
// SonoBus RP — Hub Server GUI implementation.

#include "SbLatencyColours.h"
#include "SbRateFormat.h"
#include "SonobusHubMainWindow.h"
#include "SonobusPlusVersion.h"   // About window (version + commit from Info.plist)
#include "SonobusHubGeo.h"        // HubBuildId
#include "SonobusHubSupport.h"
#include "HubBinaryData.h"        // hub icon for the About window (juce_add_binary_data SonoBusHubData)
#include "SbTextFit.h"

#include <algorithm>
#include <chrono>
#include <cmath>   // Std::lround in hubRateText
#include <climits>
#include <csignal>
#include <iostream>

#ifdef _WIN32
#include "SonobusHubCompat.h"   // windows.h after winsock2.h, ssize_t
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace sb_hub_gui {

// ─── Colour palette (dark, spiritually consistent with SonoBus client) ────────
namespace pal {
    static const juce::Colour bg              = juce::Colour::fromRGB(0x1c, 0x1d, 0x21);
    static const juce::Colour panel           = juce::Colour::fromRGB(0x25, 0x27, 0x2c);
    static const juce::Colour panelLight      = juce::Colour::fromRGB(0x32, 0x35, 0x3a);
    static const juce::Colour text            = juce::Colour::fromRGB(0xe0, 0xe2, 0xe6);
    static const juce::Colour textDim         = juce::Colour::fromRGB(0x9b, 0x9e, 0xa5);
    static const juce::Colour accent          = juce::Colour::fromRGB(0x3e, 0xb5, 0xa9);  // teal
    static const juce::Colour accentSoft      = juce::Colour::fromRGB(0x2d, 0x6f, 0x69);
    static const juce::Colour green           = juce::Colour::fromRGB(0x6a, 0xbe, 0x4f);
    static const juce::Colour yellow          = juce::Colour::fromRGB(0xd6, 0xb0, 0x3e);
    static const juce::Colour orange          = juce::Colour::fromRGB(0xe0, 0x8a, 0x3c);
    static const juce::Colour red             = juce::Colour::fromRGB(0xc7, 0x5a, 0x5a);
}

// Width a text button needs for its caption on one line, as the default look and feel draws it
// (side indent = min(0.6 x font height, 2 + a quarter of the corner size)).
static int hubButtonWidth(juce::TextButton& b, int height, const juce::String& text = {}) {
    const auto f = b.getLookAndFeel().getTextButtonFont(b, height);
    const int indent = std::min(juce::roundToInt(f.getHeight() * 0.6f), 2 + (height / 2) / 2);
    return SbTextFit::textWidth(f, text.isNotEmpty() ? text : b.getButtonText()) + 2 * indent + 2;
}
// Widest of several captions on the same button
static int hubButtonWidth(juce::TextButton& b, int height, std::initializer_list<juce::String> texts) {
    int w = 0;
    for (const auto& t : texts) w = std::max(w, hubButtonWidth(b, height, t));
    return w;
}
// One table cell: drawn shortened only when it does not fit, then remembered for the hover tooltip
static void hubCell(juce::Graphics& g, CutCells& cut, const juce::String& text, int x, int y, int w, int h) {
    g.drawText(text, x, y, w, h, juce::Justification::centredLeft);
    if (g.getCurrentFont().getStringWidthFloat(text) > (float) w) cut.push_back({ { x, y, w, h }, text });
}
static juce::String hubCutTextAt(const CutCells& cut, juce::Point<int> p) {
    for (const auto& c : cut) if (c.first.contains(p)) return c.second;
    return {};
}

// Padlock after the name of a stage that has a password. Drawn: the window's font has no such glyph.
static int hubLockWidth(float fontH) { return juce::roundToInt(fontH * 0.62f) + 6; }   // the gap before it and the lock
static void hubDrawPadlock(juce::Graphics& g, float x, float cy, float fontH) {
    juce::Graphics::ScopedSaveState keep(g);
    const float s = fontH * 0.82f, w = fontH * 0.62f, bodyH = s * 0.56f, t = std::max(1.2f, s * 0.13f);
    const float left = x + 4.0f, bodyTop = cy + s * 0.5f - bodyH;
    const float r = w * 0.27f, cx = left + w * 0.5f, arcY = cy - s * 0.5f + r + t * 0.5f;
    juce::Path shackle;
    shackle.startNewSubPath(cx - r, bodyTop + 1.0f);
    shackle.lineTo(cx - r, arcY);
    shackle.addCentredArc(cx, arcY, r, r, 0.0f, -juce::MathConstants<float>::halfPi, juce::MathConstants<float>::halfPi);
    shackle.lineTo(cx + r, bodyTop + 1.0f);
    g.setColour(juce::Colour::fromRGB(0xc9, 0xa9, 0x3a));
    g.strokePath(shackle, juce::PathStrokeType(t));
    g.fillRoundedRectangle(left, bodyTop, w, bodyH, 1.5f);
    g.setColour(pal::bg);
    const float k = std::max(0.8f, s * 0.08f);
    g.fillEllipse(cx - k, bodyTop + bodyH * 0.5f - k, 2.0f * k, 2.0f * k);
}
// Width a text takes in a line, its leading and trailing spaces included (drawText leaves those out)
static float hubTextAdvance(const juce::Font& f, const juce::String& s) {
    return s.isEmpty() ? 0.0f : f.getStringWidthFloat("." + s + ".") - f.getStringWidthFloat("..");
}
static juce::String hubLeadingSpaces(const juce::String& s) { return s.substring(0, s.length() - s.trimStart().length()); }
// A table cell "name, padlock, rest": the padlock stays joined to the name; a cut cell goes to the hover tooltip
static void hubCellLock(juce::Graphics& g, CutCells& cut, const juce::String& name, bool locked, const juce::String& rest, int x, int y, int w, int h) {
    const auto f = g.getCurrentFont();
    const int lockW = locked ? hubLockWidth(f.getHeight()) : 0;
    const int nameW = (int) std::ceil(f.getStringWidthFloat(name)) + 1, restW = (int) std::ceil(hubTextAdvance(f, rest));
    const int nameDraw = std::max(0, std::min(nameW, w - lockW));
    g.drawText(name, x, y, nameDraw, h, juce::Justification::centredLeft);
    if (locked) hubDrawPadlock(g, (float) (x + nameDraw), (float) y + (float) h * 0.5f, f.getHeight());
    const int lead = juce::roundToInt(hubTextAdvance(f, hubLeadingSpaces(rest)));
    const int left = w - nameDraw - lockW - lead;
    if (rest.isNotEmpty() && left > 0) g.drawText(rest, x + nameDraw + lockW + lead, y, left, h, juce::Justification::centredLeft);
    if (nameW + lockW + restW > w) cut.push_back({ { x, y, w, h }, name + rest });
}

// Logging stays plain stdout/stderr (tail -f hub.log or Console.app). A mutex-guarded tee would make the AOO
// receive thread contend with the GUI reader on every LOG_WARNING and drop /sb/hxfeedreq dispatch.

// ─── StatusHeader ─────────────────────────────────────────────────────────────
// The player's system field is a bare system ("Mac", "Windows", "Linux"): the app, or an older plugin.
// Newer plugins send platform + format there ("Mac AU").
static bool sbBareSystem(const std::string& os) {
    return os == "Mac" || os == "Windows" || os == "Linux" || os == "other";
}
// 12-hour clock text, e.g. "1:43:56 pm".
static juce::String hubClock12h(const juce::Time& t) {
    int h = t.getHours();
    const bool pm = h >= 12;
    h %= 12; if (h == 0) h = 12;
    return juce::String(h) + ":" + juce::String(t.getMinutes()).paddedLeft('0', 2)
         + ":" + juce::String(t.getSeconds()).paddedLeft('0', 2) + (pm ? " pm" : " am");
}
// Bytes/s as "228 KB/s" / "3.10 MB/s"; "-" when unknown.
static juce::String hubRateText(float bytesPerSec) {
    // BITS, one rule for hub + client (SbRateFormat.h): "328 kb/s", "2.6 Mb/s" — never "41.2138 K…"
    return sbplus::rateTextBytes(bytesPerSec);
}

// "9m 11s" / "1h 02m" for "Connected for" and uptime.
static juce::String hubDurText(int64_t secs) {
    if (secs < 0) secs = 0;
    const int64_t h = secs / 3600, m = (secs / 60) % 60, sec = secs % 60;
    if (h > 0) return juce::String(h) + "h " + juce::String(m).paddedLeft('0', 2) + "m";
    return juce::String(m) + "m " + juce::String(sec).paddedLeft('0', 2) + "s";
}
// The removal question shared by Kick (live table) and Remove (previous players): how long.
static void hubAskRemoval(juce::Component* parent, const juce::String& title, const juce::String& text,
                          std::function<void(SonobusHubServer::RemovalKind keep)> done) {
    auto* w = new juce::AlertWindow(title, text + "\n\nYou can allow them back at any time in the Previous players list.",
                                    juce::MessageBoxIconType::QuestionIcon, parent);
    w->addComboBox("keep", { "1 hour", "Until the hub restarts", "Permanently" }, "Keep them out:");
    w->addButton("Remove", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    w->enterModalState(true, juce::ModalCallbackFunction::create([w, done](int r) {
        if (r != 1 || !done) return;
        const auto* box = w->getComboBoxComponent("keep");
        const int pick = box ? box->getSelectedItemIndex() : 0;
        done(pick == 2 ? SonobusHubServer::RemovalKind::Permanent : pick == 1 ? SonobusHubServer::RemovalKind::UntilRestart
                                                                           : SonobusHubServer::RemovalKind::Timed);
    }), true);
}
// "1:43 pm" local time from epoch ms.
static juce::String hubClockShort(int64_t epochMs) {
    juce::Time t(epochMs);
    int h = t.getHours(); const bool pm = h >= 12; h %= 12; if (h == 0) h = 12;
    return juce::String(h) + ":" + juce::String(t.getMinutes()).paddedLeft('0', 2) + (pm ? " pm" : " am");
}

StatusHeader::StatusHeader() {
    mIcon = juce::ImageCache::getFromMemory(HubBinaryData::sonobus_hub_icon_mac_256_png, HubBinaryData::sonobus_hub_icon_mac_256_pngSize);
    mPlatform = juce::String::fromUTF8(hubPlatformString().c_str());
}

void StatusHeader::setSnapshot(const SonobusHubServer::UiSnapshot& s) {
    mSnap = s;
    repaint();
}

// The same header the Linux web page shows — icon, "SonoBus RP Hub — group",
// platform · location, the key/value line (uptime, players, audio, codec, CPU, server, UDP, version), then the
// two-tier port check (local + external, verified time in LOCAL time).
void StatusHeader::paint(juce::Graphics& g) {
    g.fillAll(pal::panel);
    int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    int64_t uptimeS = (mSnap.hubStartedAtMs > 0) ? (nowMs - mSnap.hubStartedAtMs) / 1000 : 0;

    auto bounds = getLocalBounds().reduced(14, 10);
    mCutLines.clear();
    mLines.clear();
    // One line of text; when it is drawn shortened its full text goes into the hover tooltip
    auto line = [&](const juce::String& t, juce::Rectangle<int> r) {
        mLines.add(t);   // screen readers read every line (Hub status list)
        g.drawText(t, r, juce::Justification::centredLeft);
        if (g.getCurrentFont().getStringWidthFloat(t) > (float) r.getWidth()) mCutLines.add(t);
    };
    // icon top-left, title + platform line beside it
    const int iconSz = 56;
    if (mIcon.isValid()) g.drawImage(mIcon, juce::Rectangle<float>((float) bounds.getX(), (float) bounds.getY(), (float) iconSz, (float) iconSz), juce::RectanglePlacement::centred);
    auto titleArea = bounds.removeFromTop(iconSz).withTrimmedLeft(iconSz + 12);
    g.setFont(juce::Font(24.0f, juce::Font::bold));
    g.setColour(pal::accent);
    {
        const juce::String title = juce::String::fromUTF8("SonoBus RP Hub \xe2\x80\x94 ") + juce::String::fromUTF8(mSnap.groupName.c_str());
        auto tr = titleArea.removeFromTop(30);
        if (!mSnap.groupPassword.empty()) {   // the padlock right after the stage name
            const int lockW = hubLockWidth(24.0f);
            const int tw = std::min((int) std::ceil(g.getCurrentFont().getStringWidthFloat(title)) + 1, tr.getWidth() - lockW);
            hubDrawPadlock(g, (float) (tr.getX() + tw), (float) tr.getCentreY(), 24.0f);
            tr.setWidth(std::max(0, tw));
        }
        line(title, tr);
        if (!mSnap.groupPassword.empty()) mLines.set(mLines.size() - 1, title + ", has a password");
    }
    g.setFont(juce::Font(16.0f));
    g.setColour(pal::textDim);
    line(mPlatform + (mLocation.isNotEmpty() ? juce::String::fromUTF8("  \xc2\xb7  ") + mLocation : juce::String()), titleArea.removeFromTop(22));

    bounds.removeFromTop(6);
    // key/value line
    juce::String host = !mSnap.publicAddressHost.empty() ? juce::String(mSnap.publicAddressHost)
                      : !mSnap.advertisedPublicHost.empty() ? juce::String(mSnap.advertisedPublicHost) : juce::String("(auto)");
    // `widest` = the value's realistic widest text: each value keeps that width so nothing to its right moves
    struct KV { juce::String k, v; const char* widest; };
    const KV kvs[] = {
        { "uptime", hubDurText(uptimeS), "999h 59m" }, { "players", juce::String((int) mSnap.peers.size()), "999" },
        { "audio", juce::String(mSnap.sampleRate) + " Hz / " + juce::String(mSnap.blockSize) + " samples", "48000 Hz / 128 samples" },
        { "codec", "PCM 16-bit", "" }, { "hub CPU", juce::String(mSnap.hubCpuPct, 1) + "%", "100.0%" },
        { "server", host + (mSnap.aooServerPort > 0 ? ":" + juce::String(mSnap.aooServerPort) : juce::String()), "" },
        { "audio UDP", juce::String(mSnap.localUdpPort), "65535" },
        { "version", juce::String("Hub ") + SONOBUS_HUB_VERSION + "  (build " + juce::String(hubBuildId()) + ", " + juce::String(hubCommitId()) + ")", "" } };   // Date build id
    // The pairs flow onto a second row when the window is narrower than the line (the header keeps room for it)
    auto kvRow = bounds.removeFromTop(24);
    int x = kvRow.getX();
    const juce::Font fk(15.0f), fv(15.0f, juce::Font::bold);
    for (auto& kv : kvs) {
        const int kw = (int) fk.getStringWidthFloat(kv.k) + 6;
        const int vw = (int) std::max(fv.getStringWidthFloat(kv.v), fv.getStringWidthFloat(kv.widest)) + 22;
        if (x > kvRow.getX() && x + kw + (vw - 22) > kvRow.getRight()) { kvRow = bounds.removeFromTop(24); x = kvRow.getX(); }
        mLines.add(kv.k.substring(0, 1).toUpperCase() + kv.k.substring(1) + ": " + kv.v);
        g.setFont(fk); g.setColour(pal::textDim);
        g.drawText(kv.k, x, kvRow.getY(), kw, kvRow.getHeight(), juce::Justification::centredLeft); x += kw;
        g.setFont(fv); g.setColour(pal::text);
        g.drawText(kv.v, x, kvRow.getY(), vw, kvRow.getHeight(), juce::Justification::centredLeft); x += vw;
    }
    // Port check: local tier (dim) + external tier (coloured)
    g.setFont(juce::Font(15.0f));
    if (!mSnap.portLocalText.empty()) {
        g.setColour(pal::textDim);
        line(juce::String(mSnap.portLocalText), bounds.removeFromTop(20));
    }
    if (!mSnap.portCheckText.empty()) {
        juce::String t(mSnap.portCheckText);
        if (mSnap.portCheckVerifiedAtMs > 0) t = t.replaceFirstOccurrenceOf(")", " at " + hubClockShort(mSnap.portCheckVerifiedAtMs) + ")");
        const int pcs = mSnap.portCheckState;
        const juce::Colour pcc = pcs == 1 ? pal::green : pcs == 2 ? pal::red : pcs == 4 ? pal::yellow : pal::textDim;
        auto pr = bounds.removeFromTop(20);
        const int cut = pcs == 4 ? t.indexOf("BLOCKED") : -1;
        if (cut < 0) { g.setColour(pcc); line(t, pr); }
        else {   // only the audio port is closed: amber, the word itself in red
            const juce::Font f = g.getCurrentFont();
            mLines.add(t);
            if (f.getStringWidthFloat(t) > (float) pr.getWidth()) mCutLines.add(t);
            const juce::String parts[] = { t.substring(0, cut), "BLOCKED", t.substring(cut + 7) };
            for (int i = 0; i < 3 && pr.getWidth() > 0; ++i) {
                g.setColour(i == 1 ? pal::red : pcc);
                g.drawText(parts[i], pr, juce::Justification::centredLeft);
                pr.removeFromLeft(juce::jmin(pr.getWidth(), (int) std::ceil(f.getStringWidthFloat(parts[i]))));
            }
        }
    }
    {   // Stage directory listing
        const int st = mSnap.stageListingState;
        juce::String t("Stage directory: ");
        if (st == 0) t << "not listed (turn on List this stage in Settings)";
        else t << (!mSnap.stageListingText.empty() ? juce::String::fromUTF8(mSnap.stageListingText.c_str())
                                                     : juce::String(st == 4 ? "checking" : st == 1 ? "listed" : "not listed"));
        g.setColour(st == 1 ? pal::green : (st == 2 || st == 4) ? pal::yellow : st == 3 ? pal::red : pal::textDim);
        line(t, bounds.removeFromTop(20));
    }
    {   // Limits, the upload a full stage needs (every player gets every other player's stream) and the upload now
        const int mp = mSnap.stageMaxPlayers, mc = mSnap.stageMaxChannels;
        juce::String t("Limits: ");
        t << (mp > 0 ? juce::String(mp) + (mp == 1 ? " player" : " players") : juce::String("no player limit")) << ", "
          << (mc > 0 ? juce::String(mc) + (mc == 1 ? " channel each" : " channels each") : juce::String("no channel limit")) << ".";
        const bool haveNow = mOutBytesPerSec >= 0.0f;
        if (mp > 0) {
            const double mbit = (double) mp * (double) (mp - 1) * 2.4;   // about 2.4 Mbit/s per 2-channel stream
            const juce::String need = mbit < 1000.0 ? juce::String((int) std::lround(mbit)) + " Mbit/s" : juce::String(mbit / 1000.0, 1) + " Gbit/s";
            t << " A full stage needs about " << need << " upload (2 channels each)";
            t << (haveNow ? "; now " + hubRateText(mOutBytesPerSec) + "." : juce::String("."));
        } else if (haveNow) {
            t << " Upload now " << hubRateText(mOutBytesPerSec) << ".";
        }
        g.setColour(pal::textDim);
        line(t, bounds.removeFromTop(20));
    }
}

juce::String StatusHeader::getTooltip() {
    return mCutLines.joinIntoString("\n");   // only the lines drawn shortened: no hover text over the whole block
}

// ─── UpdateBanner ─────────────────────────────────────────────────────────────
namespace updcol {
    static const juce::Colour bar    = juce::Colour::fromRGB(0xe3, 0xc1, 0x41);
    static const juce::Colour edge   = juce::Colour::fromRGB(0x8a, 0x74, 0x20);
    static const juce::Colour ink    = juce::Colour::fromRGB(0x17, 0x13, 0x0a);
    static const juce::Colour button = juce::Colour::fromRGB(0x2c, 0x25, 0x10);
    static const juce::Colour label  = juce::Colour::fromRGB(0xf3, 0xd6, 0x57);
}

UpdateBanner::UpdateBanner() {
    mButton.setColour(juce::TextButton::buttonColourId, updcol::ink);
    mButton.setColour(juce::TextButton::buttonOnColourId, updcol::button);
    mButton.setColour(juce::TextButton::textColourOffId, updcol::label);
    mButton.setColour(juce::TextButton::textColourOnId, updcol::label);
    mButton.setColour(juce::ComboBox::outlineColourId, updcol::ink);
    mButton.onClick = [this]() {
        if (mCanInstall) { if (onInstall) onInstall(); }
        else if (mInfo.url.isNotEmpty()) juce::URL(mInfo.url).launchInDefaultBrowser();
    };
    mNotes.setColour(juce::HyperlinkButton::textColourId, updcol::ink);
    mNotes.setTooltip("Opens the list of changes on the website");
    addAndMakeVisible(mButton);
    addAndMakeVisible(mNotes);
}

static bool updateNamed(const HubUpdateInfo& i) { return i.build.isNotEmpty() && i.version != i.build; }

void UpdateBanner::setInfo(const HubUpdateInfo& info, const juce::String& runningVersion, bool canInstall, const juce::String& state) {
    if (info.available == mInfo.available && info.version == mInfo.version && info.build == mInfo.build && info.notesUrl == mInfo.notesUrl
        && info.url == mInfo.url && runningVersion == mRunning && canInstall == mCanInstall && state == mState) return;
    mInfo = info; mRunning = runningVersion; mCanInstall = canInstall; mState = state;
    mButton.setButtonText(mCanInstall ? "Install and restart" : "Download");
    mButton.setTitle(mButton.getButtonText() + ", SonoBus RP Hub " + mInfo.version + " (this hub runs " + mRunning + ")");
    mButton.setTooltip(mCanInstall ? "Download and install the new hub, then restart it." : "Open the download page for the new hub.");
    mButton.setEnabled(mCanInstall || mInfo.url.isNotEmpty());
    mNotes.setButtonText(updateNamed(mInfo) ? "What's new in " + mInfo.version : juce::String("What's new"));
    mNotes.setURL(juce::URL(mInfo.notesUrl));
    resized();
    repaint();
}

static juce::String updateLine2(const juce::String& state) {
    return state.isNotEmpty() ? state : juce::String("Players on the stage will be disconnected for a few seconds.");
}

// The link follows the second line but never runs under the button; a long second line is shortened instead
// and shown whole in the hover tooltip.
void UpdateBanner::layoutLink() {
    const juce::Font lf(14.0f, juce::Font::bold);
    const int linkW = SbTextFit::textWidth(lf, mNotes.getButtonText()) + 6;
    const int need = SbTextFit::textWidth(juce::Font(14.0f, juce::Font::plain), updateLine2(mState));
    mLine2W = std::max(0, std::min(need, getWidth() - 236 - 24 - 12 - linkW));
    mNotes.setFont(lf, false, juce::Justification::centredLeft);
    mNotes.setBounds(24 + mLine2W + 12, 42, linkW, 20);
}

void UpdateBanner::resized() {
    const int bw = std::max(220, 48 + hubButtonWidth(mButton, 44, { "Install and restart", "Download" }));
    mButton.setBounds(getLocalBounds().removeFromRight(bw).reduced(24, 15));
    layoutLink();
}

void UpdateBanner::paint(juce::Graphics& g) {
    g.fillAll(updcol::bar);
    g.setColour(updcol::edge);
    g.fillRect(0, getHeight() - 2, getWidth(), 2);
    g.setColour(updcol::ink);
    const juce::Font tf(21.0f, juce::Font::bold), sf(13.0f, juce::Font::plain);
    const juce::String title = "Update available: SonoBus RP Hub " + mInfo.version;
    const juce::String run = "this hub runs " + mRunning;
    const juce::String small = updateNamed(mInfo) ? "build " + mInfo.build + juce::String::fromUTF8(" \xc2\xb7 ") + run : run;
    juce::StringArray cut;
    g.setFont(tf);
    g.drawText(title, 24, 12, getWidth() - 260, 28, juce::Justification::centredLeft);
    if (tf.getStringWidthFloat(title) > (float) (getWidth() - 260)) cut.add(title);
    const int tx = 24 + (int) tf.getStringWidthFloat(title) + 10;
    g.setFont(sf);
    g.setColour(updcol::ink.withAlpha(0.8f));
    g.drawText(small, tx, 16, std::max(0, getWidth() - 260 - tx), 24, juce::Justification::centredLeft);
    if (sf.getStringWidthFloat(small) > (float) (getWidth() - 260 - tx)) cut.add(small);
    g.setColour(updcol::ink);
    const juce::Font lf(14.0f, juce::Font::plain);
    g.setFont(lf);
    g.drawText(updateLine2(mState), 24, 42, mLine2W, 20, juce::Justification::centredLeft);
    if (lf.getStringWidthFloat(updateLine2(mState)) > (float) mLine2W) cut.add(updateLine2(mState));
    setTooltip(cut.joinIntoString("\n"));
}

// ─── PeerTable ────────────────────────────────────────────────────────────────
void PeerTable::setSnapshot(std::vector<SonobusHubServer::UiPeerSnapshot> peers) {
    mPeers = std::move(peers);
    applySort();   // The chosen column order survives the 1-s refresh
    layoutColumns();
    repaint();
}

// Sort keys per column (indexes follow colName[] in paint). Numeric columns sort by the value behind the cell
// (a pair sorts by its first value); unknown / "-" = -1 = lowest. Text columns sort case-insensitively.
static bool peerSortIsText(int col) { return col == 0 || col == 1 || col == 2 || col == 4 || col == 15; }
static double peerSortNumber(const SonobusHubServer::UiPeerSnapshot& p, int col, int64_t nowMs) {
    switch (col) {
        case 3: return p.recvChannels;
        case 5: return p.inBytesPerSec;
        case 6: return (double) p.lostBlocks;
        case 7: {
            float toHub = 0.0f, fromHub = 0.0f;
            const bool have = SonobusHubServer::computeHubLatency(p.smoothedRttUpMs, p.smoothedRttMs, p.sinkBufMs, toHub, fromHub, p.clientRecvBufMs);
            return have ? toHub : -1.0;
        }
        case 8: return p.jitterBufferFillPct;
        case 9: return p.jitP99Ms;
        case 10: return p.sinkBufMs;
        case 11: return p.clientRxUnderruns10s >= 0 ? (double) (p.clientRxUnderrunsTotal + p.clientRxPopsTotal) : -1.0;
        case 12: return p.clientLatFeedAgeS;
        case 13: return p.clientDevBuf;
        case 14: return p.joinedAtMs > 0 ? (double) (nowMs - p.joinedAtMs) : -1.0;
        default: return 0.0;
    }
}
static juce::String peerSortText(const SonobusHubServer::UiPeerSnapshot& p, int col) {
    switch (col) {
        case 0: return juce::String::fromUTF8(p.shown().c_str());
        case 1: return juce::String::fromUTF8(p.clientInstrument.c_str());
        case 2: return juce::String::fromUTF8(p.location.c_str());
        case 4: return p.isSendMuted ? "muted" : p.lastBlocksNonZero > 0 ? "sending" : "silent";
        case 15: return juce::String::fromUTF8(p.clientVersion.c_str());
        default: return {};
    }
}
void PeerTable::applySort() {
    if (mSortCol < 0) return;
    const int col = mSortCol; const bool desc = mSortDesc;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::stable_sort(mPeers.begin(), mPeers.end(), [col, desc, nowMs](const SonobusHubServer::UiPeerSnapshot& a, const SonobusHubServer::UiPeerSnapshot& b) {
        int r;
        if (peerSortIsText(col)) r = peerSortText(a, col).compareNatural(peerSortText(b, col), false);
        else { const double x = peerSortNumber(a, col, nowMs), y = peerSortNumber(b, col, nowMs); r = x < y ? -1 : x > y ? 1 : 0; }
        return desc ? r > 0 : r < 0;
    });
}
void PeerTable::mouseDown(const juce::MouseEvent& e) {
    if (e.mods.isPopupMenu()) {   // right-click on a player row: remove menu; on the header: nothing
        if (e.y < kHeaderH || !onKick) return;
        const int row = (e.y - kHeaderH) / kRowH;
        if (row < 0 || row >= (int) mPeers.size()) return;
        const std::string user = mPeers[(size_t) row].userName;   // by name: the rows refresh and re-sort under the menu
        if (user.empty()) return;
        juce::PopupMenu menu;
        menu.addItem(1, "Remove from stage...");
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this).withMousePosition(),
            [sp = juce::Component::SafePointer<PeerTable>(this), user](int result) {
                if (result != 1 || !sp) return;
                hubAskRemoval(sp.getComponent(), "Remove player", "Remove " + juce::String::fromUTF8(user.c_str()) + " from the stage?",
                    [sp, user](SonobusHubServer::RemovalKind keep) { if (sp && sp->onKick) sp->onKick(user, keep); });
            });
        return;
    }
    if (e.y >= kHeaderH) return;   // header row only
    int col = -1;
    for (size_t i = 0; i + 1 < mColX.size(); ++i) if (e.x >= mColX[i] && e.x < mColX[i + 1]) { col = (int) i; break; }
    if (col < 0) return;
    if (col != mSortCol) { mSortCol = col; mSortDesc = false; }
    else if (!mSortDesc) mSortDesc = true;
    else mSortCol = -1;   // third click: back to the hub's order
    applySort();
    repaint();
}

// The sort arrow is drawn, not a glyph
static void hubDrawSortArrow(juce::Graphics& g, float x, float cy, bool desc) {
    const float w = 4.0f, h = 3.5f, cx = x + w + 1.0f;
    juce::Path p;
    if (desc) p.addTriangle(cx - w, cy - h, cx + w, cy - h, cx, cy + h);
    else      p.addTriangle(cx - w, cy + h, cx + w, cy + h, cx, cy - h);
    g.fillPath(p);
}
// Same columns as the web page, all left-aligned: Player, Instrument, Location, Inputs, Signal, Up / Down,
// Lost (hub), To / From hub, JitBuf, Net jitter, Hub / Player buf (A/M), Dropouts (xN = overloads), Lat feed,
// Device, Connected, Version. The address is in the name's tooltip.
namespace peercols {
    constexpr int kNumCols = 16;
    constexpr int kPaddingX = 10, kCellInset = 6, kGap = 10, kArrowW = 14;
    static const char* const kName[kNumCols] = { "Player", "Instrument", "Location", "Inputs", "Signal", "Up / Down Mb/s", "Lost (hub)", "To / From hub",
                                                 "JitBuf", "Net jitter", "Hub / Player buf", "Dropouts", "Lat feed", "Device", "Connected", "Version" };
    static juce::Font rowFont()  { return juce::Font(16.0f); }
    static juce::Font unitFont() { return juce::Font(12.0f); }
    static juce::Font headFont() { return juce::Font(14.0f, juce::Font::bold); }
    // A cell made of pieces in the row font, " ms" pieces in the small unit font (as cellParts draws them)
    static int partsWidth(std::initializer_list<const char*> parts) {
        int w = 0;
        for (const char* p : parts) w += (std::string(p) == " ms" ? unitFont() : rowFont()).getStringWidth(p);
        return w;
    }
}

// Every column is as wide as its heading (with room for the sort arrow) or its widest realistic value, whichever is
// more, plus a gap. The text columns (Player, Instrument, Location, Version) follow what the players send.
void PeerTable::layoutColumns() {
    using namespace peercols;
    const auto rf = rowFont(), hf = headFont();
    auto textW = [&](const juce::String& t) { return SbTextFit::textWidth(rf, t); };
    int cell[kNumCols] = {
        0, 0, textW(juce::String::fromUTF8("\xe2\x80\xa6")), textW("99"),
        std::max({ textW(juce::String::fromUTF8("\xe2\x97\x8f sending")), textW(juce::String::fromUTF8("\xe2\x97\x8f silent")), textW(juce::String::fromUTF8("\xe2\x97\x8f muted")) }),
        partsWidth({ "999.9", " / ", "999.9" }), textW("999999"),
        partsWidth({ "999.9", " ms", " / ", "999.9", " ms" }), textW("100%"),
        partsWidth({ "99.9", " ms", " WAN" }),
        partsWidth({ "99.9", " ms", " !", " / ", "999.9", " ms", " A" }),
        partsWidth({ "9999", " (+99)", " x99" }), textW("999s"), textW("1024 @ 44.1k"), textW("999h 59m"), 0 };
    for (auto& p : mPeers) {
        cell[0] = std::max(cell[0], textW(juce::String::fromUTF8("\xe2\x97\x8f ") + juce::String::fromUTF8(p.shown().c_str())));   // with the record dot
        cell[1] = std::max(cell[1], textW(juce::String::fromUTF8(p.clientInstrument.c_str())));
        cell[2] = std::max(cell[2], textW(juce::String::fromUTF8(p.location.c_str())));
        const juce::String full = juce::String::fromUTF8(p.clientVersion.c_str());
        juce::String v = full.upToFirstOccurrenceOf(" (", false, false);
        if (full.contains("-dev")) v << " dev";
        if (v.isNotEmpty() && ! p.clientOs.empty()) v << juce::String::fromUTF8(" \xc2\xb7 ") << juce::String::fromUTF8(p.clientOs.c_str());
        if (v.isNotEmpty() && ! p.clientPlugin.empty() && sbBareSystem(p.clientOs)) v << juce::String::fromUTF8(" \xc2\xb7 ") << juce::String::fromUTF8(p.clientPlugin.c_str());
        cell[15] = std::max(cell[15], textW(v));
    }
    mColW.assign(kNumCols, 0);
    mColX.assign(kNumCols + 1, 0);
    int x = kPaddingX;
    for (int i = 0; i < kNumCols; ++i) {
        mColW[(size_t) i] = std::max(SbTextFit::textWidth(hf, kName[i]) + kArrowW, cell[i] + kCellInset) + kGap;
        mColX[(size_t) i] = x;
        x += mColW[(size_t) i];
    }
    mColX[kNumCols] = x;
    mRequiredWidth = x + kPaddingX;
}

void PeerTable::paint(juce::Graphics& g) {
    using namespace peercols;
    if (mColW.size() != (size_t) kNumCols) layoutColumns();
    mCut.clear();
    const auto rowFont = peercols::rowFont(), unitFont = peercols::unitFont(), headFont = peercols::headFont();
    const int* colW = mColW.data();
    const char* const* colName = kName;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    auto area = getLocalBounds();
    auto header = area.removeFromTop(kHeaderH);
    g.setColour(pal::panelLight);
    g.fillRect(header);
    g.setFont(headFont);
    for (int i = 0; i < kNumCols; ++i) {
        const juce::String label(colName[i]);
        g.setColour(pal::textDim);
        g.drawText(label, mColX[i], header.getY(), colW[i], header.getHeight(), juce::Justification::centredLeft);
        if (i == mSortCol) {   // The arrow sits right of the heading, in white
            g.setColour(juce::Colours::white);
            hubDrawSortArrow(g, (float) mColX[i] + headFont.getStringWidthFloat(label) + 4.0f, header.getCentreY(), mSortDesc);
        }
    }

    // A cell made of several pieces, each with its own colour; "unit" pieces use the small font.
    struct Part { juce::String text; juce::Colour colour; bool unit = false; };
    const juce::String dash("-");
    const Part slash { " / ", pal::textDim };
    auto msParts = [&](std::vector<Part>& out, bool have, float ms, juce::Colour col) {
        if (! have) { out.push_back({ dash, pal::textDim }); return; }
        out.push_back({ juce::String(ms, 1), col });
        out.push_back({ " ms", pal::textDim, true });
    };

    g.setFont(rowFont);
    int y = area.getY();
    for (size_t r = 0; r < mPeers.size(); ++r) {
        auto& p = mPeers[r];
        g.setColour((r % 2) == 0 ? pal::panel : pal::panel.brighter(0.06f));
        g.fillRect(area.getX(), y, area.getWidth(), kRowH);
        int c = 0;
        auto cell = [&](const juce::String& text, juce::Colour col) { g.setColour(col); hubCell(g, mCut, text, mColX[(size_t) c], y, colW[c] - kCellInset, kRowH); ++c; };
        auto cellParts = [&](const std::vector<Part>& parts) {
            int x = mColX[(size_t) c]; const int right = mColX[(size_t) c] + colW[c] - kCellInset;
            for (auto& pt : parts) {
                const juce::Font& f = pt.unit ? unitFont : rowFont;
                const juce::String t = pt.text.trimStart();   // spaces become plain gaps
                const int w = f.getStringWidth(pt.text), lead = w - f.getStringWidth(t);
                if (x + w > right) {   // a value wider than the column was measured for: the whole value in the hover
                    juce::String all; for (auto& q : parts) all << q.text;
                    mCut.push_back({ { mColX[(size_t) c], y, colW[c] - kCellInset, kRowH }, all.trim() });
                    break;
                }
                g.setFont(f); g.setColour(pt.colour);
                g.drawText(t.trimEnd(), x + lead, y + (pt.unit ? 2 : 0), w - lead + 2, kRowH, juce::Justification::centredLeft);
                x += w;
            }
            g.setFont(rowFont); ++c;
        };

        {
            juce::String name = (p.isRecording ? juce::String::fromUTF8("\xe2\x97\x8f ") : juce::String()) + juce::String::fromUTF8(p.shown().c_str());
            cell(name, p.isRecording ? juce::Colours::red : pal::text);
        }
        cell(juce::String::fromUTF8(p.clientInstrument.c_str()), pal::text);   // empty when the player has not set one
        cell(p.location.empty() ? juce::String::fromUTF8("\xe2\x80\xa6") : juce::String::fromUTF8(p.location.c_str()), p.location.empty() ? pal::textDim : pal::text);
        cell(juce::String(p.recvChannels), pal::text);
        const bool sending = p.lastBlocksNonZero > 0;
        if (p.isSendMuted) cell(juce::String::fromUTF8("\xe2\x97\x8f ") + "muted", pal::textDim);   // Player muted its send
        else cell(juce::String::fromUTF8("\xe2\x97\x8f ") + (sending ? "sending" : "silent"), sending ? pal::green : pal::textDim);
        {   // Up / Down in Mb/s (bits)
            auto mb = [&](float bytesPerSec) { return bytesPerSec >= 0.0f ? Part { juce::String(bytesPerSec * 8.0f / 1.0e6f, 1), pal::text } : Part { dash, pal::textDim }; };
            cellParts({ mb(p.inBytesPerSec), slash, mb(p.outBytesPerSec) });
        }
        cell(juce::String((juce::int64) p.lostBlocks), p.lostBlocks == 0 ? pal::textDim : p.lostBlocks < 100 ? pal::yellow : pal::red);
        {   // To / From hub
            float toHub = 0.0f, fromHub = 0.0f;
            const bool have = SonobusHubServer::computeHubLatency(p.smoothedRttUpMs, p.smoothedRttMs, p.sinkBufMs, toHub, fromHub, p.clientRecvBufMs);
            auto latColour = [](float ms){ return ms < sbplus::kLatOneWayGreenMs ? pal::green : ms < sbplus::kLatOneWayYellowMs ? pal::yellow : pal::red; };   // Shared thresholds (SbLatencyColours.h)
            std::vector<Part> parts;
            msParts(parts, have, toHub, latColour(toHub));
            parts.push_back(slash);
            msParts(parts, have, fromHub, latColour(fromHub));
            cellParts(parts);
        }
        if (p.jitterBufferFillPct >= 0.0f)   // JitBuf
            cell(juce::String((int) p.jitterBufferFillPct) + "%", p.jitterBufferFillPct < 15.0f ? pal::red : p.jitterBufferFillPct < 95.0f ? pal::yellow : pal::green);
        else cell(dash, pal::textDim);
        {   // Net jitter: the same thresholds as the web page (up to 1.5 green, up to 3 yellow, else red)
            std::vector<Part> parts;
            msParts(parts, p.jitP99Ms >= 0.0f, p.jitP99Ms, p.jitP99Ms <= 1.5f ? pal::green : p.jitP99Ms <= 3.0f ? pal::yellow : pal::red);
            if (p.jitP99Ms >= 0.0f) parts.push_back({ p.isLan ? " LAN" : " WAN", pal::textDim });
            cellParts(parts);
        }
        {   // Hub buf (the hold in force, "!" at its ceiling) / Player buf (as the player reports it, A = Auto, M = Manual)
            std::vector<Part> parts;
            msParts(parts, p.sinkBufMs > 0.0f, p.sinkBufMs, p.holdAtCeiling ? pal::red : p.sinkBufMs <= 12.0f ? pal::green : pal::text);
            if (p.sinkBufMs > 0.0f && p.holdAtCeiling) parts.push_back({ " !", pal::red });
            parts.push_back(slash);
            msParts(parts, p.clientRecvBufMs >= 0.0f, p.clientRecvBufMs, pal::text);
            if (p.clientRecvBufMs >= 0.0f && (p.clientRecvBufMode == 1 || p.clientRecvBufMode == 0)) parts.push_back({ p.clientRecvBufMode == 1 ? " A" : " M", pal::textDim });
            cellParts(parts);
        }
        // Dropouts: underruns + pops since joined; "+n" = the last 10 s; xN = CoreAudio overloads in the last 10 s
        if (p.clientRxUnderruns10s >= 0) {
            const int total = (int) (p.clientRxUnderrunsTotal + p.clientRxPopsTotal);
            const int recent = p.clientRxUnderruns10s + std::max(0, p.clientRxPops10s);
            std::vector<Part> parts { { juce::String(total), total == 0 ? pal::textDim : pal::text } };
            if (recent > 0) parts.push_back({ " (+" + juce::String(recent) + ")", pal::yellow });
            if (p.clientXruns10s > 0) parts.push_back({ " x" + juce::String(p.clientXruns10s), pal::red });
            cellParts(parts);
        } else cell(dash, pal::textDim);
        // Lat feed: age of the last hub latency report the player received
        if (p.clientLatFeedAgeS >= 0) cell(juce::String(p.clientLatFeedAgeS) + "s", p.clientLatFeedAgeS <= 35 ? pal::green : pal::red);
        else cell(dash, pal::textDim);
        // Device: the player's buffer @ sample rate
        if (p.clientDevBuf > 0 && p.clientDevSr > 0) {
            const juce::String sr = (p.clientDevSr % 1000 == 0) ? juce::String(p.clientDevSr / 1000) + "k" : juce::String(p.clientDevSr / 1000.0, 1) + "k";
            const bool off = p.clientDevBuf != 32 || p.clientDevSr != 48000;
            cell(juce::String(p.clientDevBuf) + " @ " + sr, off ? juce::Colours::orange : pal::text);
        } else cell(dash, pal::textDim);
        cell(p.joinedAtMs > 0 ? hubDurText((nowMs - p.joinedAtMs) / 1000) : dash, pal::textDim);
        {   // The player's version and system; older players do not report it
            const juce::String full = juce::String::fromUTF8(p.clientVersion.c_str());
            juce::String v = full.upToFirstOccurrenceOf(" (", false, false);   // marketing version; the build id stays in the log
            if (full.contains("-dev")) v << " dev";
            if (v.isNotEmpty() && ! p.clientOs.empty()) v << juce::String::fromUTF8(" \xc2\xb7 ") << juce::String::fromUTF8(p.clientOs.c_str());
            // "AU in Logic Pro" only from a plugin that sent a bare system ("Mac"); newer ones send "Mac AU" there
            // and keep the host in the version (hover)
            if (v.isNotEmpty() && ! p.clientPlugin.empty() && sbBareSystem(p.clientOs)) v << juce::String::fromUTF8(" \xc2\xb7 ") << juce::String::fromUTF8(p.clientPlugin.c_str());
            cell(v.isNotEmpty() ? v : dash, pal::textDim);
        }

        y += kRowH;
        if (y > area.getBottom()) break;
    }

    if (mPeers.empty()) {   // centred in the part of the table that is in view
        if (auto* vp = findParentComponentOfClass<juce::Viewport>()) area = area.withX(vp->getViewPositionX()).withWidth(vp->getViewWidth());
        g.setColour(pal::textDim);
        g.setFont(juce::Font(16.0f, juce::Font::italic));
        g.drawText("(no players connected)", area, juce::Justification::centred);
    }
}

// Tooltips follow the cell under the mouse
void PeerTable::mouseMove(const juce::MouseEvent& e) {
    const int row = (e.y - kHeaderH) >= 0 ? (e.y - kHeaderH) / kRowH : -1;
    int col = -1;
    for (size_t i = 0; i + 1 < mColX.size(); ++i) if (e.x >= mColX[i] && e.x < mColX[i + 1]) { col = (int) i; break; }
    mHoverRow = (row >= 0 && row < (int) mPeers.size()) ? row : -1;
    mHoverCol = col;
}

juce::String PeerTable::getTooltip() {
    if (mHoverRow < 0 || mHoverRow >= (int) mPeers.size()) return {};
    if (const auto t = hubCutTextAt(mCut, getMouseXYRelative()); t.isNotEmpty() && mHoverCol != 0 && mHoverCol != 7) return t;
    const auto& p = mPeers[(size_t) mHoverRow];
    if (mHoverCol == 0) {   // Player: the address, as on the web page (+ feed warning); the audio device has its own column
        juce::String t = juce::String(p.ipAddr) + ":" + juce::String(p.port);
        if (p.clientLatFeedAgeS > 35) t << "\n" << juce::String::fromUTF8("\xe2\x9a\xa0 the hub's latency report has not reached this player for ") << p.clientLatFeedAgeS << " s";
        return t;
    }
    if (mHoverCol == 7)   // To / From hub: the player's audio interface, as it reports it
        return p.clientIfaceMs >= 0.0f ? "Audio interface " + juce::String(p.clientIfaceMs, 1) + " ms" : juce::String("Audio interface: not known");
    if (mHoverCol == 15 && ! p.clientVersion.empty()) {   // Version: the build, and a plugin's format and host
        juce::String t = juce::String::fromUTF8(p.clientVersion.c_str());
        const juce::String plug = juce::String::fromUTF8(p.clientPlugin.c_str());
        if (plug.isNotEmpty() && ! t.contains(plug)) t << "\n" << plug;
        return t;
    }
    return {};
}

// ─── RecentTable ─────────────────────────────────────────
// A real juce::ScrollBar (shown only when the rows do not fit) + wheel, header click sorts (▲, ▼, hub order).
static int hubCiCompare(const std::string& a, const std::string& b) { return juce::String::fromUTF8(a.c_str()).compareIgnoreCase(juce::String::fromUTF8(b.c_str())); }

static constexpr int kRecentRemoveCol = 6;
RecentTable::RecentTable() {
    addChildComponent(mScroll);
    mScroll.setAutoHide(false);
    mScroll.setSingleStepSize(1.0);
    mScroll.setColour(juce::ScrollBar::thumbColourId, pal::accent);   
    mScroll.setColour(juce::ScrollBar::trackColourId, pal::panelLight.brighter(0.25f));
    mScroll.addListener(this);
}
void RecentTable::setRows(std::vector<SonobusHubServer::RecentPlayer> rows) {
    mRowsHubOrder = std::move(rows);
    applySort();
    layoutScroll();
    repaint();
}
void RecentTable::applySort() {
    mRows = mRowsHubOrder;
    if (mSortCol < 0) return;
    const int col = mSortCol; const bool desc = mSortDesc;
    std::stable_sort(mRows.begin(), mRows.end(), [col, desc](const SonobusHubServer::RecentPlayer& a, const SonobusHubServer::RecentPlayer& b) {
        int c = 0;
        switch (col) {
            case 0: c = hubCiCompare(a.user, b.user); break;
            case 1: c = hubCiCompare(a.location, b.location); break;
            case 2: c = (a.lastJoinMs < b.lastJoinMs) ? -1 : (a.lastJoinMs > b.lastJoinMs) ? 1 : 0; break;
            case 3: { const int64_t la = a.lastLeftMs < a.lastJoinMs ? INT64_MAX : a.lastLeftMs, lb = b.lastLeftMs < b.lastJoinMs ? INT64_MAX : b.lastLeftMs;   // connected sorts as "latest"
                      c = (la < lb) ? -1 : (la > lb) ? 1 : 0; break; }
            case 4: c = (a.joins < b.joins) ? -1 : (a.joins > b.joins) ? 1 : 0; break;
            case 5: c = (int) a.lan - (int) b.lan; break;
            default: break;
        }
        return desc ? c > 0 : c < 0;
    });
}
void RecentTable::layoutScroll() {
    const int rows = (int) mRows.size();
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    mFirstRow = std::max(0, std::min(mFirstRow, rows - visible));
    const bool need = rows > visible;
    mScroll.setBounds(getWidth() - kScrollW, kHeaderH, kScrollW, std::max(0, getHeight() - kHeaderH));
    mScroll.setRangeLimits(0.0, (double) rows, juce::dontSendNotification);
    mScroll.setCurrentRange((double) mFirstRow, (double) visible, juce::dontSendNotification);
    mScroll.setVisible(need);
}
void RecentTable::mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails& wheel) {
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    const int maxFirst = std::max(0, (int) mRows.size() - visible);
    const int step = wheel.deltaY > 0 ? -1 : wheel.deltaY < 0 ? 1 : 0;
    const int nf = std::max(0, std::min(maxFirst, mFirstRow + step));
    if (nf != mFirstRow) { mFirstRow = nf; mScroll.setCurrentRangeStart((double) nf, juce::dontSendNotification); repaint(); }
}
void RecentTable::mouseDown(const juce::MouseEvent& e) {
    if (e.mods.isPopupMenu()) return;
    int col = -1;
    for (size_t i = 0; i + 1 < mColX.size(); ++i) if (e.x >= mColX[i] && e.x < mColX[i + 1]) { col = (int) i; break; }
    if (col < 0) return;
    if (e.y >= kHeaderH) {   // the X column removes a player who is not connected
        const int row = mFirstRow + (e.y - kHeaderH) / kRowH;
        if (col != kRecentRemoveCol || row < 0 || row >= (int) mRows.size() || !onRemove) return;
        const auto& p = mRows[(size_t) row];
        if (p.lastLeftMs < p.lastJoinMs) return;
        const std::string user = p.user;
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Remove player",
            "Remove \"" + juce::String::fromUTF8(user.c_str()) + "\" from this stage's players?",
            "Remove", "Cancel", this,
            juce::ModalCallbackFunction::create([sp = juce::Component::SafePointer<RecentTable>(this), user](int result) {
                if (result == 1 && sp && sp->onRemove) sp->onRemove(user);
            }));
        return;
    }
    if (col == kRecentRemoveCol) return;
    if (col != mSortCol) { mSortCol = col; mSortDesc = false; }
    else if (!mSortDesc) mSortDesc = true;
    else mSortCol = -1;
    applySort(); repaint();
}
void RecentTable::paint(juce::Graphics& g) {
    constexpr int kNumCols = 7;
    int colW[kNumCols] = { 220, 150, 150, 150, 54, 46, 28 };   // The User column takes what is left (the table shares the strip with the sessions list)
    static const char* colName[kNumCols] = { "Player", "Location", "Last joined", "Last left", "Joins", "Net", "" };
    const int paddingX = 10;
    auto area = getLocalBounds();
    if (mScroll.isVisible()) { auto track = area.removeFromRight(kScrollW).withTrimmedTop(kHeaderH); g.setColour(pal::panelLight.brighter(0.25f)); g.fillRect(track); }
    {   // Location grows to the longest place shown (the Player column keeps at least 160), Player takes the rest
        const juce::Font cf(14.0f);
        int locNeed = 0; for (const auto& p : mRows) locNeed = std::max(locNeed, SbTextFit::textWidth(cf, juce::String::fromUTF8(p.location.c_str())) + 6 + 12);
        const int avail = area.getWidth() - 2 * paddingX;
        int others = 0; for (int i = 2; i < kNumCols; ++i) others += colW[i];
        colW[1] = std::max(colW[1], std::min(locNeed, avail - others - 160));
        colW[0] = std::max(110, avail - others - colW[1]);
    }
    mCut.clear();
    auto header = area.removeFromTop(kHeaderH);
    g.setColour(pal::panelLight); g.fillRect(header);
    g.setColour(pal::textDim); g.setFont(juce::Font(13.0f, juce::Font::bold));
    mColX.clear();
    { int x = paddingX; const juce::Font hf(13.0f, juce::Font::bold); for (int i = 0; i < kNumCols; ++i) { mColX.push_back(x); const juce::String label(colName[i]);
          g.drawText(label, x, header.getY(), colW[i], header.getHeight(), juce::Justification::centredLeft);
          if (i == mSortCol) hubDrawSortArrow(g, (float) x + hf.getStringWidthFloat(label) + 4.0f, (float) header.getCentreY(), mSortDesc);   // Drawn arrow
          x += colW[i]; } mColX.push_back(x); }
    g.setFont(juce::Font(14.0f));
    auto when = [](int64_t ms) { return ms > 0 ? juce::Time(ms).toString(true, true, false, false) : juce::String("-"); };
    int y = area.getY();
    for (size_t r = (size_t) std::max(0, mFirstRow); r < mRows.size(); ++r) {
        const auto& p = mRows[r];
        g.setColour((r % 2) == 0 ? pal::panel : pal::panel.brighter(0.06f));
        g.fillRect(area.getX(), y, area.getWidth(), kRowH);
        int x = paddingX, c = 0;
        auto cell = [&](const juce::String& text, juce::Colour col) { g.setColour(col); hubCell(g, mCut, text, x, y, colW[c] - 6, kRowH); x += colW[c]; ++c; };
        cell(juce::String::fromUTF8(p.user.c_str()), pal::text);
        cell(p.location.empty() ? juce::String("-") : juce::String::fromUTF8(p.location.c_str()), p.location.empty() ? pal::textDim : pal::text);
        cell(when(p.lastJoinMs), pal::text);
        const bool connected = p.lastLeftMs < p.lastJoinMs;
        cell(connected ? juce::String("connected") : when(p.lastLeftMs), connected ? pal::green : pal::text);
        cell(juce::String(p.joins), pal::text);
        cell(p.lan ? "LAN" : "WAN", pal::textDim);
        cell(connected ? juce::String() : juce::String(juce::CharPointer_UTF8("\xc3\x97")), pal::red);
        y += kRowH;
        if (y > area.getBottom()) break;
    }
    if (mRows.empty()) {
        g.setColour(pal::textDim); g.setFont(juce::Font(14.0f, juce::Font::italic));
        g.drawText("(no players yet)", area, juce::Justification::centred);
    }
}

juce::String RecentTable::getTooltip() {
    const auto t = hubCutTextAt(mCut, getMouseXYRelative());
    return t.isNotEmpty() ? t : juce::SettableTooltipClient::getTooltip();
}

// How long a removal lasts, as the previous players list words it
static juce::String hubRemovalText(const SonobusHubServer::RemovedPlayer& r, int64_t nowMs) {
    if (r.kind == SonobusHubServer::RemovalKind::Permanent) return "Removed for good";
    if (r.kind == SonobusHubServer::RemovalKind::UntilRestart) return "Removed until the hub restarts";
    return juce::String::fromUTF8("Removed \xc2\xb7 ") + juce::String((int) std::max<int64_t>(1, (r.untilMs - nowMs + 59999) / 60000)) + " min left";
}

// ─── PreviousTable ──────────────────────────────────────
PreviousTable::PreviousTable() {
    addChildComponent(mScroll);
    mScroll.setAutoHide(false);
    mScroll.setSingleStepSize(1.0);
    mScroll.setColour(juce::ScrollBar::thumbColourId, pal::accent);
    mScroll.setColour(juce::ScrollBar::trackColourId, pal::panelLight.brighter(0.25f));
    mScroll.addListener(this);
}
void PreviousTable::setRows(std::vector<SonobusHubServer::PreviousRow> rows) {
    mRows = std::move(rows);
    layoutScroll();
    repaint();
}
void PreviousTable::layoutScroll() {
    const int rows = (int) mRows.size();
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    mFirstRow = std::max(0, std::min(mFirstRow, rows - visible));
    mScroll.setBounds(getWidth() - kScrollW, kHeaderH, kScrollW, std::max(0, getHeight() - kHeaderH));
    mScroll.setRangeLimits(0.0, (double) rows, juce::dontSendNotification);
    mScroll.setCurrentRange((double) mFirstRow, (double) visible, juce::dontSendNotification);
    mScroll.setVisible(rows > visible);
}
void PreviousTable::mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails& wheel) {
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    const int maxFirst = std::max(0, (int) mRows.size() - visible);
    const int step = wheel.deltaY > 0 ? -1 : wheel.deltaY < 0 ? 1 : 0;
    const int nf = std::max(0, std::min(maxFirst, mFirstRow + step));
    if (nf != mFirstRow) { mFirstRow = nf; mScroll.setCurrentRangeStart((double) nf, juce::dontSendNotification); repaint(); }
}
bool PreviousTable::anyGone() const {
    for (const auto& r : mRows) if (!r.removed && r.player.lastLeftMs >= r.player.lastJoinMs) return true;
    return false;
}
void PreviousTable::mouseDown(const juce::MouseEvent& e) {
    if (e.mods.isPopupMenu() || e.y < kHeaderH) return;
    const int row = mFirstRow + (e.y - kHeaderH) / kRowH;
    if (row < 0 || row >= (int) mRows.size()) return;
    const auto& r = mRows[(size_t) row];
    const auto& p = r.player;
    if (e.x >= mForgetX && e.x < mForgetX + 28) {   // the X: off the list (not for a connected or a removed player)
        if (r.removed || p.lastLeftMs < p.lastJoinMs || !onForget) return;
        const std::string user = p.user;
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Previous players",
            "Take \"" + juce::String::fromUTF8(user.c_str()) + "\" off the previous players list?", "Take off", "Cancel", this,
            juce::ModalCallbackFunction::create([sp = juce::Component::SafePointer<PreviousTable>(this), user](int ok) { if (ok == 1 && sp && sp->onForget) sp->onForget(user); }));
        return;
    }
    if (e.x < mButtonX || e.x >= mButtonX + kButtonW) return;
    if (r.removed) {
        const std::string user = r.removal.user, ip = r.removal.ip;   // copies: the callback replaces the rows
        if (onAllowBack) onAllowBack(user, ip);
        return;
    }
    if (onRemove) { const std::string user = p.user; onRemove(user); }   // the rows refresh under the dialog
}
void PreviousTable::paint(juce::Graphics& g) {
    constexpr int kNumCols = 9;
    int colW[kNumCols] = { 220, 150, 170, 60, 50, 0, 0, kButtonW + 10, 30 };   // the Player column takes what is left
    static const char* colName[kNumCols] = { "Player", "Location", "Last seen", "Joins", "Net", "App", "Status", "", "" };
    auto appText = [](const SonobusHubServer::RecentPlayer& p, bool full) {
        return juce::String::fromUTF8(SonobusHubServer::playerAppText(p.appVersion, p.appSystem, p.appDaw, full).c_str()); };
    const int paddingX = 10;
    auto area = getLocalBounds();
    if (mScroll.isVisible()) { auto track = area.removeFromRight(kScrollW).withTrimmedTop(kHeaderH); g.setColour(pal::panelLight.brighter(0.25f)); g.fillRect(track); }
    const int64_t nowMs = juce::Time::currentTimeMillis();
    {   // Status is as wide as the longest removal text shown (no column while nobody is removed), App as the longest
        // app (no column while no player reported one, at most 260); Location grows to the longest place (the Player
        // column keeps at least 160), Player takes the rest
        const juce::Font cf(14.0f);
        int locNeed = 0;
        for (const auto& r : mRows) {
            locNeed = std::max(locNeed, SbTextFit::textWidth(cf, juce::String::fromUTF8(r.player.location.c_str())) + 6 + 12);
            if (r.removed) colW[6] = std::max(colW[6], SbTextFit::textWidth(cf, hubRemovalText(r.removal, nowMs)) + 6 + 14);
            if (!r.player.appVersion.empty()) colW[5] = std::max(colW[5], std::min(260, SbTextFit::textWidth(cf, appText(r.player, false)) + 6 + 14));
        }
        const int avail = area.getWidth() - 2 * paddingX;
        int others = 0; for (int i = 2; i < kNumCols; ++i) others += colW[i];
        colW[1] = std::max(colW[1], std::min(locNeed, avail - others - 160));
        colW[0] = std::max(110, avail - others - colW[1]);
    }
    mCut.clear();
    mButtonX = paddingX + colW[0] + colW[1] + colW[2] + colW[3] + colW[4] + colW[5] + colW[6];
    mForgetX = mButtonX + colW[7];
    auto header = area.removeFromTop(kHeaderH);
    g.setColour(pal::panelLight); g.fillRect(header);
    g.setColour(pal::textDim); g.setFont(juce::Font(13.0f, juce::Font::bold));
    { int x = paddingX; for (int i = 0; i < kNumCols; ++i) { if (colW[i] > 0) g.drawText(colName[i], x, header.getY(), colW[i], header.getHeight(), juce::Justification::centredLeft); x += colW[i]; } }
    g.setFont(juce::Font(14.0f));
    int y = area.getY();
    for (size_t r = (size_t) std::max(0, mFirstRow); r < mRows.size(); ++r) {
        if (y + kRowH > area.getBottom()) break;   // whole rows only; the scroll bar shows the rest
        const auto& row = mRows[r];
        const auto& p = row.player;
        g.setColour((r % 2) == 0 ? pal::panel : pal::panel.brighter(0.06f));
        g.fillRect(area.getX(), y, area.getWidth(), kRowH);
        int x = paddingX, c = 0;
        auto cell = [&](const juce::String& text, juce::Colour col) { g.setColour(col); hubCell(g, mCut, text, x, y, colW[c] - 6, kRowH); x += colW[c]; ++c; };
        const bool connected = p.lastLeftMs < p.lastJoinMs;
        const bool seen = p.joins > 0;   // false: a removed player whose name has left the list
        juce::String name = p.user.empty() ? juce::String("-") : juce::String::fromUTF8(p.user.c_str());
        if (!row.alsoSeenAs.empty()) name << "   (also seen as " << juce::String::fromUTF8(row.alsoSeenAs.c_str()) << ")";
        cell(name, pal::text);
        cell(p.location.empty() ? juce::String("-") : juce::String::fromUTF8(p.location.c_str()), p.location.empty() ? pal::textDim : pal::text);
        cell(connected ? juce::String("connected") : (p.lastLeftMs > 0 ? juce::Time(p.lastLeftMs).toString(true, true, false, false) : juce::String("-")), connected ? pal::green : (p.lastLeftMs > 0 ? pal::text : pal::textDim));
        cell(seen ? juce::String(p.joins) : juce::String("-"), seen ? pal::text : pal::textDim);
        cell(seen ? (p.lan ? "LAN" : "WAN") : "-", pal::textDim);
        if (colW[c] > 0) {   // the hover shows the build and the whole text
            const juce::String shortApp = appText(p, false), fullApp = appText(p, true);
            if (fullApp != shortApp) mCut.push_back({ { x, y, colW[c] - 6, kRowH }, fullApp });   // first match wins
            cell(shortApp, pal::text);
        } else { x += colW[c]; ++c; }
        if (row.removed) {   // how long; the hover adds the address
            const juce::String t = hubRemovalText(row.removal, nowMs);
            g.setColour(pal::yellow); g.drawText(t, x, y, colW[c] - 6, kRowH, juce::Justification::centredLeft);
            mCut.push_back({ { x, y, colW[c] - 6, kRowH }, row.removal.ip.empty() ? t : t + juce::String::fromUTF8(" \xc2\xb7 address ") + juce::String::fromUTF8(row.removal.ip.c_str()) });
        }
        x += colW[c]; ++c;
        {   // "Allow back" lifts the removal; "Remove" asks how long
            juce::Rectangle<int> btn(x, y + 2, kButtonW, kRowH - 4);
            g.setColour(row.removed ? pal::accentSoft.brighter(0.2f) : juce::Colour(0xff5a2a2a)); g.fillRoundedRectangle(btn.toFloat(), 4.0f);
            g.setColour(pal::text); g.setFont(juce::Font(12.0f, juce::Font::bold));
            g.drawText(row.removed ? "Allow back" : "Remove", btn, juce::Justification::centred);
            g.setFont(juce::Font(14.0f));
            x += colW[c]; ++c;
        }
        // the X is dim on a removed player's row (allow back first) and absent on a connected one
        cell(connected ? juce::String() : juce::String(juce::CharPointer_UTF8("\xc3\x97")), row.removed ? pal::textDim.withAlpha(0.45f) : pal::red);
        y += kRowH;
        if (y > area.getBottom()) break;
    }
    if (mRows.empty()) {
        g.setColour(pal::textDim); g.setFont(juce::Font(14.0f, juce::Font::italic));
        g.drawText("(nobody has joined yet)", area, juce::Justification::centred);
    }
}
juce::String PreviousTable::getTooltip() {
    const auto pos = getMouseXYRelative();
    if (pos.y >= kHeaderH && pos.x >= mForgetX && pos.x < mForgetX + 28) {
        const int row = mFirstRow + (pos.y - kHeaderH) / kRowH;
        if (row >= 0 && row < (int) mRows.size() && mRows[(size_t) row].removed) return "Allow back first";
    }
    const auto t = hubCutTextAt(mCut, pos);
    return t.isNotEmpty() ? t : juce::SettableTooltipClient::getTooltip();
}

// ─── SessionTable ───────────────────────────────────────
SessionTable::SessionTable() {
    addChildComponent(mScroll);
    mScroll.setAutoHide(false);
    mScroll.setSingleStepSize(1.0);
    mScroll.setColour(juce::ScrollBar::thumbColourId, pal::accent);   
    mScroll.setColour(juce::ScrollBar::trackColourId, pal::panelLight.brighter(0.25f));
    mScroll.addListener(this);
}
void SessionTable::setRows(std::vector<SonobusHubServer::SessionRecord> rows, const std::string& currentGroup) {
    mRowsHubOrder = std::move(rows); mCurrentGroup = currentGroup;
    applySort();
    if (!mSelectedGroup.empty()) {   // the selected group may have aged out of the list
        bool still = false; for (const auto& r : mRows) if (r.group == mSelectedGroup) { still = true; break; }
        if (!still) { mSelectedGroup.clear(); if (onSelectionChanged) onSelectionChanged(); }
    }
    layoutScroll();
    repaint();
}
void SessionTable::applySort() {
    mRows = mRowsHubOrder;   // newest (last used) first
    if (mSortCol < 0) return;
    const int col = mSortCol; const bool desc = mSortDesc;
    std::stable_sort(mRows.begin(), mRows.end(), [col, desc](const SonobusHubServer::SessionRecord& a, const SonobusHubServer::SessionRecord& b) {
        int c = 0;
        switch (col) {
            case 0: c = hubCiCompare(a.group, b.group); break;
            case 1: c = (a.firstUsedMs < b.firstUsedMs) ? -1 : (a.firstUsedMs > b.firstUsedMs) ? 1 : 0; break;
            case 2: c = (a.lastUsedMs < b.lastUsedMs) ? -1 : (a.lastUsedMs > b.lastUsedMs) ? 1 : 0; break;
            case 3: c = (a.players.size() < b.players.size()) ? -1 : (a.players.size() > b.players.size()) ? 1 : 0; break;
            default: break;   // link / X columns: no sort
        }
        return desc ? c > 0 : c < 0;
    });
}
void SessionTable::layoutScroll() {
    const int rows = (int) mRows.size();
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    mFirstRow = std::max(0, std::min(mFirstRow, rows - visible));
    mScroll.setBounds(getWidth() - kScrollW, kHeaderH, kScrollW, std::max(0, getHeight() - kHeaderH));
    mScroll.setRangeLimits(0.0, (double) rows, juce::dontSendNotification);
    mScroll.setCurrentRange((double) mFirstRow, (double) visible, juce::dontSendNotification);
    mScroll.setVisible(rows > visible);
}
const SonobusHubServer::SessionRecord* SessionTable::selected() const {
    if (mSelectedGroup.empty()) return nullptr;
    for (const auto& r : mRows) if (r.group == mSelectedGroup) return &r;
    return nullptr;
}
void SessionTable::mouseDown(const juce::MouseEvent& e) {
    if (e.mods.isPopupMenu()) return;
    if (e.y < kHeaderH) {   // Header click = sort (▲, ▼, newest-first)
        int col = -1;
        for (size_t i = 0; i + 1 < mColX.size(); ++i) if (e.x >= mColX[i] && e.x < mColX[i + 1]) { col = (int) i; break; }
        if (col < 0 || col > 3) return;
        if (col != mSortCol) { mSortCol = col; mSortDesc = false; }
        else if (!mSortDesc) mSortDesc = true;
        else mSortCol = -1;
        applySort(); repaint();
        return;
    }
    if (mScroll.isVisible() && e.x >= getWidth() - kScrollW) return;
    const int row = mFirstRow + (e.y - kHeaderH) / kRowH;
    // Click on the X = remove that session (asks first; never the current one)
    if (row >= 0 && row < (int) mRows.size() && e.x >= mRemoveColX) {
        const auto& sd = mRows[(size_t) row];
        if (sd.group == mCurrentGroup || !onRemove) return;
        const std::string group = sd.group;
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Remove stage",
            "Remove \"" + juce::String::fromUTF8(group.c_str()) + "\" from Recent stages?\n\nIts remembered players and settings go with it.",
            "Remove", "Cancel", this,
            juce::ModalCallbackFunction::create([sp = juce::Component::SafePointer<SessionTable>(this), group](int result) { if (result == 1 && sp && sp->onRemove) sp->onRemove(group); }));
        return;
    }
    // Click in the link column = copy that session's group link (does not change the selection)
    if (row >= 0 && row < (int) mRows.size() && e.x >= mLinkColX && e.x < mRemoveColX && linkFor) {
        const auto& sd = mRows[(size_t) row];
        juce::SystemClipboard::copyTextToClipboard(juce::String::fromUTF8(linkFor(sd).c_str()));
        mCopiedGroup = sd.group; repaint();
        juce::Timer::callAfterDelay(1500, [sp = juce::Component::SafePointer<SessionTable>(this)]() { if (sp) { sp->mCopiedGroup.clear(); sp->repaint(); } });
        return;
    }
    std::string pick = (row >= 0 && row < (int) mRows.size()) ? mRows[(size_t) row].group : std::string();
    if (pick == mSelectedGroup) pick.clear();   // click the selected row again = deselect
    if (pick == mSelectedGroup) return;
    mSelectedGroup = pick;
    repaint();
    if (onSelectionChanged) onSelectionChanged();
}
void SessionTable::mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails& wheel) {
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    const int maxFirst = std::max(0, (int) mRows.size() - visible);
    const int step = wheel.deltaY > 0 ? -1 : wheel.deltaY < 0 ? 1 : 0;
    const int nf = std::max(0, std::min(maxFirst, mFirstRow + step));
    if (nf != mFirstRow) { mFirstRow = nf; mScroll.setCurrentRangeStart((double) nf, juce::dontSendNotification); repaint(); }
}
void SessionTable::paint(juce::Graphics& g) {
    constexpr int kNumCols = 6;
    int colW[kNumCols] = { 262, 132, 132, 60, 200, 30 };   // + "X" column (remove)
    static const char* colName[kNumCols] = { "Stage", "First used", "Last used", "Players", "Stage link", "" };
    const int paddingX = 10;
    auto area = getLocalBounds();
    if (mScroll.isVisible()) { auto track = area.removeFromRight(kScrollW).withTrimmedTop(kHeaderH); g.setColour(pal::panelLight.brighter(0.25f)); g.fillRect(track); }
    auto when = [](int64_t ms) { return ms > 0 ? juce::Time(ms).toString(true, true, false, false) : juce::String("-"); };
    auto stageRest = [this](const SonobusHubServer::SessionRecord& sd) {   // what follows the name (and its padlock)
        juce::String rest;
        if (!sd.password.empty()) rest += "  pw: " + juce::String::fromUTF8(sd.password.c_str());   // Password in clear, plain text
        if (sd.group == mCurrentGroup) rest += "  (current)";
        return rest;
    };
    {   // Dates as wide as the widest date shown; Stage grows to its longest text while the link column keeps 300
        const juce::Font cf(14.0f);
        int dateNeed = SbTextFit::textWidth(cf, "28 May 2026 12:59pm"), stageNeed = 0;
        for (const auto& sd : mRows) {
            dateNeed = std::max({ dateNeed, SbTextFit::textWidth(cf, when(sd.firstUsedMs)), SbTextFit::textWidth(cf, when(sd.lastUsedMs)) });
            stageNeed = std::max(stageNeed, (int) std::ceil(hubTextAdvance(cf, juce::String::fromUTF8(sd.group.c_str()) + stageRest(sd))) + 2
                                            + (sd.password.empty() ? 0 : hubLockWidth(cf.getHeight())));
        }
        colW[1] = colW[2] = std::max(colW[1], dateNeed + 6 + 12);
        const int avail = area.getWidth() - 2 * paddingX;
        colW[0] = std::max(colW[0], std::min(stageNeed + 6 + 12, avail - colW[1] - colW[2] - colW[3] - colW[5] - 300));
    }
    mCut.clear();
    {   // the link column takes what the fixed columns (incl. the X column at the far right) leave
        int fixed = 0; for (int i = 0; i < kNumCols; ++i) if (i != kNumCols - 2) fixed += colW[i];
        colW[kNumCols - 2] = std::max(80, area.getWidth() - 2 * paddingX - fixed);
        mLinkColX = paddingX + colW[0] + colW[1] + colW[2] + colW[3];
        mRemoveColX = mLinkColX + colW[kNumCols - 2];
    }
    auto header = area.removeFromTop(kHeaderH);
    g.setColour(pal::panelLight); g.fillRect(header);
    g.setColour(pal::textDim); g.setFont(juce::Font(13.0f, juce::Font::bold));
    mColX.clear();
    { int x = paddingX; const juce::Font hf(13.0f, juce::Font::bold); for (int i = 0; i < kNumCols; ++i) { mColX.push_back(x); const juce::String label(colName[i]);
          g.drawText(label, x, header.getY(), colW[i], header.getHeight(), juce::Justification::centredLeft);
          if (i == mSortCol) hubDrawSortArrow(g, (float) x + hf.getStringWidthFloat(label) + 4.0f, (float) header.getCentreY(), mSortDesc);   // Drawn arrow
          x += colW[i]; } mColX.push_back(x); }
    g.setFont(juce::Font(14.0f));
    int y = area.getY();
    for (size_t r = (size_t) std::max(0, mFirstRow); r < mRows.size(); ++r) {
        const auto& sd = mRows[r];
        const bool sel = sd.group == mSelectedGroup;
        g.setColour(sel ? pal::accentSoft : (r % 2) == 0 ? pal::panel : pal::panel.brighter(0.06f));
        g.fillRect(area.getX(), y, area.getWidth(), kRowH);
        int x = paddingX, c = 0;
        auto cell = [&](const juce::String& text, juce::Colour col) { g.setColour(col); hubCell(g, mCut, text, x, y, colW[c] - 6, kRowH); x += colW[c]; ++c; };
        g.setColour(sd.group == mCurrentGroup ? pal::green : pal::text);
        hubCellLock(g, mCut, juce::String::fromUTF8(sd.group.c_str()), !sd.password.empty(), stageRest(sd), x, y, colW[c] - 6, kRowH);
        x += colW[c]; ++c;
        cell(when(sd.firstUsedMs), pal::text);
        cell(when(sd.lastUsedMs), pal::text);
        cell(juce::String((int) sd.players.size()), pal::text);
        {   // "Copy link" button-ish cell + the link itself (dim); click copies it
            const bool copied = sd.group == mCopiedGroup;
            juce::Rectangle<int> btn(x, y + 2, 84, kRowH - 4);
            g.setColour(copied ? pal::green : pal::accentSoft.brighter(0.2f)); g.fillRoundedRectangle(btn.toFloat(), 4.0f);
            g.setColour(pal::text); g.setFont(juce::Font(12.0f, juce::Font::bold));
            g.drawText(copied ? "Copied" : "Copy link", btn, juce::Justification::centred);
            g.setFont(juce::Font(14.0f));
            const juce::String link = linkFor ? juce::String::fromUTF8(linkFor(sd).c_str()) : juce::String();
            g.setColour(pal::textDim); hubCell(g, mCut, link, x + 92, y, colW[c] - 98, kRowH);
            x += colW[c]; ++c;
        }
        if (sd.group != mCurrentGroup) {   // "X" removes the session (drawn, not a glyph)
            const float cx = (float) x + 12.0f, cy = (float) y + kRowH * 0.5f, rr = 4.5f;
            g.setColour(pal::textDim);
            g.drawLine(cx - rr, cy - rr, cx + rr, cy + rr, 1.6f);
            g.drawLine(cx - rr, cy + rr, cx + rr, cy - rr, 1.6f);
        }
        y += kRowH;
        if (y > area.getBottom()) break;
    }
    if (mRows.empty()) {
        g.setColour(pal::textDim); g.setFont(juce::Font(14.0f, juce::Font::italic));
        g.drawText("(no stages yet)", area, juce::Justification::centred);
    }
}

juce::String SessionTable::getTooltip() {
    const auto t = hubCutTextAt(mCut, getMouseXYRelative());
    return t.isNotEmpty() ? t : juce::SettableTooltipClient::getTooltip();
}


// ─── LockText ─────────────────────────────────────────────────────────────────
void LockText::setParts(std::vector<Part> parts, float fontHeight) {
    mParts = std::move(parts);
    mFontH = fontHeight;
    repaint();
}
void LockText::paint(juce::Graphics& g) {
    float x = 0.0f;
    for (const auto& p : mParts) {
        const juce::Font f(mFontH, p.bold ? juce::Font::bold : juce::Font::plain);
        const int at = juce::roundToInt(x + hubTextAdvance(f, hubLeadingSpaces(p.text)));
        const int w = (int) std::ceil(f.getStringWidthFloat(p.text.trim())) + 1;
        g.setFont(f); g.setColour(p.colour);
        if (p.text.isNotEmpty()) g.drawText(p.text, at, 0, std::min(w, std::max(0, getWidth() - at)), getHeight(), juce::Justification::centredLeft);
        x += hubTextAdvance(f, p.text);
        if (p.lock) { hubDrawPadlock(g, x, (float) getHeight() * 0.5f, mFontH); x += (float) hubLockWidth(mFontH); }
    }
}
juce::String LockText::text() const {
    juce::String t;
    for (const auto& p : mParts) { t << p.text; if (p.lock) t << " (password)"; }
    return t.trim();
}
std::unique_ptr<juce::AccessibilityHandler> LockText::createAccessibilityHandler() {
    struct H : public juce::AccessibilityHandler {
        explicit H(LockText& l) : juce::AccessibilityHandler(l, juce::AccessibilityRole::staticText), lt(l) {}
        juce::String getTitle() const override { return lt.text(); }
        LockText& lt;
    };
    return std::make_unique<H>(*this);
}
juce::String LockText::getTooltip() {
    int w = 0;
    juce::String all;
    for (const auto& p : mParts) {
        w += (int) std::ceil(hubTextAdvance(juce::Font(mFontH, p.bold ? juce::Font::bold : juce::Font::plain), p.text)) + (p.lock ? hubLockWidth(mFontH) : 0);
        all += p.text;
    }
    const auto tip = juce::SettableTooltipClient::getTooltip();
    return w > getWidth() ? (tip.isNotEmpty() ? tip + "\n" + all : all) : tip;
}

// ─── OtherPlayersTable ────────────────────────────────────────────────────────
OtherPlayersTable::OtherPlayersTable() {
    addChildComponent(mScroll);
    mScroll.setAutoHide(false);
    mScroll.setSingleStepSize(1.0);
    mScroll.setColour(juce::ScrollBar::thumbColourId, pal::accent);
    mScroll.setColour(juce::ScrollBar::trackColourId, pal::panelLight.brighter(0.25f));
    mScroll.addListener(this);
}
void OtherPlayersTable::setRows(std::vector<Row> rows) {
    mRows = std::move(rows);
    layoutScroll();
    repaint();
}
void OtherPlayersTable::layoutScroll() {
    const int rows = (int) mRows.size();
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    mFirstRow = std::max(0, std::min(mFirstRow, rows - visible));
    mScroll.setBounds(getWidth() - kScrollW, kHeaderH, kScrollW, std::max(0, getHeight() - kHeaderH));
    mScroll.setRangeLimits(0.0, (double) rows, juce::dontSendNotification);
    mScroll.setCurrentRange((double) mFirstRow, (double) visible, juce::dontSendNotification);
    mScroll.setVisible(rows > visible);
}
void OtherPlayersTable::mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails& wheel) {
    const int visible = std::max(1, (getHeight() - kHeaderH) / kRowH);
    const int maxFirst = std::max(0, (int) mRows.size() - visible);
    const int step = wheel.deltaY > 0 ? -1 : wheel.deltaY < 0 ? 1 : 0;
    const int nf = std::max(0, std::min(maxFirst, mFirstRow + step));
    if (nf != mFirstRow) { mFirstRow = nf; mScroll.setCurrentRangeStart((double) nf, juce::dontSendNotification); repaint(); }
}
void OtherPlayersTable::paint(juce::Graphics& g) {
    constexpr int kNumCols = 5;
    const int colW[kNumCols] = { 220, 230, 160, 110, 60 };
    static const char* colName[kNumCols] = { "Player", "Stage", "Instrument", "Connected", "Net" };
    const int paddingX = 10;
    auto area = getLocalBounds();
    if (mScroll.isVisible()) { auto track = area.removeFromRight(kScrollW).withTrimmedTop(kHeaderH); g.setColour(pal::panelLight.brighter(0.25f)); g.fillRect(track); }
    mCut.clear();
    auto header = area.removeFromTop(kHeaderH);
    g.setColour(pal::panelLight); g.fillRect(header);
    g.setColour(pal::textDim); g.setFont(juce::Font(13.0f, juce::Font::bold));
    { int x = paddingX; for (int i = 0; i < kNumCols; ++i) { g.drawText(colName[i], x, header.getY(), colW[i], header.getHeight(), juce::Justification::centredLeft); x += colW[i]; } }
    if (mRows.empty()) {
        g.setColour(pal::textDim); g.setFont(juce::Font(14.0f, juce::Font::italic));
        g.drawText("nobody on the other stages right now", area.withTrimmedLeft(paddingX).withHeight(kRowH), juce::Justification::centredLeft);
        return;
    }
    const juce::int64 nowMs = juce::Time::currentTimeMillis();
    g.setFont(juce::Font(14.0f));
    int y = area.getY();
    for (size_t r = (size_t) std::max(0, mFirstRow); r < mRows.size(); ++r) {
        const auto& p = mRows[r];
        g.setColour((r % 2) == 0 ? pal::panel : pal::panel.brighter(0.06f));
        g.fillRect(area.getX(), y, area.getWidth(), kRowH);
        int x = paddingX, c = 0;
        auto cell = [&](const juce::String& text) { hubCell(g, mCut, text, x, y, colW[c] - 6, kRowH); x += colW[c]; ++c; };
        g.setColour(pal::text);
        cell(p.user);
        hubCellLock(g, mCut, p.stage, p.locked, {}, x, y, colW[c] - 6, kRowH); x += colW[c]; ++c;
        cell(p.instrument);
        cell(p.joinedMs > 0 ? hubDurText((nowMs - p.joinedMs) / 1000) : juce::String());
        cell(p.lan ? "LAN" : "WAN");
        y += kRowH;
        if (y > area.getBottom()) break;
    }
}
juce::String OtherPlayersTable::getTooltip() {
    const auto t = hubCutTextAt(mCut, getMouseXYRelative());
    return t.isNotEmpty() ? t : juce::SettableTooltipClient::getTooltip();
}

// ─── BackButton ───────────────────────────────────────────────────────────────
int BackButton::widthFor(int height) {
    const auto f = getLookAndFeel().getTextButtonFont(*this, height);
    return SbTextFit::textWidth(f, getButtonText()) + juce::roundToInt(f.getHeight()) + 6 + 36;
}
void BackButton::paintButton(juce::Graphics& g, bool over, bool down) {
    auto& lf = getLookAndFeel();
    lf.drawButtonBackground(g, *this, findColour(juce::TextButton::buttonColourId), over, down);
    const auto f = lf.getTextButtonFont(*this, getHeight());
    const float aw = f.getHeight(), cy = (float) getHeight() * 0.5f, hd = aw * 0.3f;
    const int tw = SbTextFit::textWidth(f, getButtonText()) + 1;
    const float x = ((float) getWidth() - (aw + 6.0f + (float) tw)) * 0.5f;
    g.setColour(findColour(juce::TextButton::textColourOffId));
    juce::Path a;
    a.startNewSubPath(x + aw, cy); a.lineTo(x + 1.0f, cy);
    a.startNewSubPath(x + 1.0f + hd, cy - hd); a.lineTo(x + 1.0f, cy); a.lineTo(x + 1.0f + hd, cy + hd);
    g.strokePath(a, juce::PathStrokeType(1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    g.setFont(f);
    g.drawText(getButtonText(), juce::roundToInt(x + aw + 6.0f), 0, tw, getHeight(), juce::Justification::centredLeft);
}

// ─── StatusPage ───────────────────────────────────────────────────────────────
StatusPage::StatusPage() {
    addAndMakeVisible(header);
    addAndMakeVisible(peerLabel);
    addAndMakeVisible(peerView);
    peerView.setViewedComponent(&peerTable, false);
    peerView.setScrollBarsShown(false, true);   // sideways only, and only while the table is wider than the page
    peerView.getHorizontalScrollBar().setColour(juce::ScrollBar::thumbColourId, pal::accent);
    peerView.getHorizontalScrollBar().setColour(juce::ScrollBar::trackColourId, pal::panelLight.brighter(0.25f));
    peerTable.setSnapshot({});   // measured columns before the first refresh
    peerLabel.setText("  Players", juce::dontSendNotification);
    peerLabel.setFont(juce::Font(16.0f, juce::Font::bold));
    peerLabel.setColour(juce::Label::textColourId, pal::accent);
    peerLabel.setColour(juce::Label::backgroundColourId, pal::bg);
    // Main hub with other stages: the server line under the heading, the other stages' players under the table
    addChildComponent(serverTotal);
    addChildComponent(otherLabel);
    addChildComponent(otherTable);
    serverTotal.setTooltip("Everyone on this hub server: this stage and its other stages");
    otherLabel.setText("  Players on other stages", juce::dontSendNotification);
    otherLabel.setFont(juce::Font(16.0f, juce::Font::bold));
    otherLabel.setColour(juce::Label::textColourId, pal::accent);
    otherLabel.setColour(juce::Label::backgroundColourId, pal::bg);
    otherLabel.setTooltip("Who is on the other stages of this hub server, as each stage reports it (a few seconds old)");
    otherLabel.setInterceptsMouseClicks(true, false);
    addChildComponent(groupLock);
    groupLock.setParts({ { juce::String(), pal::text, true } }, 16.0f);
    groupLock.setTooltip("This stage has a password");
    // Bottom strip — recent sessions (left) | selected session's personnel + password + Apply (right)
    addAndMakeVisible(sessionsLabel);
    addAndMakeVisible(sessionTable);
    sessionsLabel.setText("  Recent stages", juce::dontSendNotification);
    sessionsLabel.setFont(juce::Font(16.0f, juce::Font::bold));
    sessionsLabel.setColour(juce::Label::textColourId, pal::accent);
    sessionsLabel.setColour(juce::Label::backgroundColourId, pal::bg);
    sessionsLabel.setTooltip("Stages this hub has served, newest first. Click one to see who was on it; Apply & Restart switches the hub back to that stage with the settings it ran with.");
    addAndMakeVisible(recentLabel);
    addAndMakeVisible(recentTable);
    addChildComponent(previousTable);
    addChildComponent(clearPrevious);
    clearPrevious.setTooltip("Take everyone who is not connected off the previous players list. Removed players stay removed.");
    recentLabel.setText("  Players seen on this stage", juce::dontSendNotification);
    recentLabel.setFont(juce::Font(16.0f, juce::Font::bold));
    recentLabel.setColour(juce::Label::textColourId, pal::accent);
    recentLabel.setColour(juce::Label::backgroundColourId, pal::bg);
    recentLabel.setTooltip("The distinct players seen on the selected stage (from the hub's own join/leave events), newest first");
    // A label that cannot be edited takes no mouse events, so it would never show its hover text: the section headings do.
    for (auto* l : { &peerLabel, &sessionsLabel, &recentLabel }) l->setInterceptsMouseClicks(true, false);
    addAndMakeVisible(sessionPwLabel);
    addAndMakeVisible(sessionPwEditor);
    addAndMakeVisible(sessionApply);
    sessionPwLabel.setText("Password", juce::dontSendNotification);
    sessionPwLabel.setFont(juce::Font(15.0f));
    sessionPwLabel.setColour(juce::Label::textColourId, pal::text);
    sessionPwEditor.setFont(juce::Font(15.0f));
    // The session password is shown in clear (no password character)
    sessionPwEditor.setColour(juce::TextEditor::backgroundColourId, pal::panelLight);
    sessionPwEditor.setColour(juce::TextEditor::textColourId, pal::text);
    sessionPwEditor.setColour(juce::TextEditor::outlineColourId, pal::panelLight.brighter(0.2f));
    sessionPwEditor.setColour(juce::TextEditor::focusedOutlineColourId, pal::accent);
    sessionPwEditor.setSelectAllWhenFocused(false);
    sessionPwEditor.setTextToShowWhenEmpty("select a stage", pal::textDim);
    sessionPwEditor.setTooltip("The password the hub will use for this stage - edit it, or clear it for no password");
    sessionPwEditor.setEnabled(false);
    sessionApply.setTooltip("Write this stage's name, password and hub settings to hub_settings.json and restart the hub (players must rejoin)");
    sessionApply.setEnabled(false);
    sessionApply.onClick = [this]() { if (const auto* sd = sessionTable.selected(); sd && onApplySession) onApplySession(sd->group, sessionPwEditor.getText().toStdString()); };

    // Group name on the front page.
    addAndMakeVisible(groupLabel);
    addAndMakeVisible(groupEditor);
    addAndMakeVisible(groupApply);
    addAndMakeVisible(messageEditor);
    addAndMakeVisible(messageSend);
    messageEditor.setFont(juce::Font(15.0f));
    messageEditor.setColour(juce::TextEditor::backgroundColourId, pal::panelLight);
    messageEditor.setColour(juce::TextEditor::textColourId, pal::text);
    messageEditor.setColour(juce::TextEditor::outlineColourId, pal::panelLight.brighter(0.2f));
    messageEditor.setColour(juce::TextEditor::focusedOutlineColourId, pal::accent);
    messageEditor.setTextToShowWhenEmpty("Message to the stage", pal::textDim);
    messageEditor.setTooltip("Sends a chat message to every player, from the Stage Admin.");
    messageSend.setTooltip("Send this message to every player.");
    auto send = [this]() {
        const auto text = messageEditor.getText().trim();
        if (text.isEmpty()) return;
        if (onSendMessage) onSendMessage(text);
        messageEditor.clear();
    };
    messageEditor.onReturnKey = send;
    messageSend.onClick = send;
    groupLabel.setText("Stage", juce::dontSendNotification);
    groupLabel.setFont(juce::Font(16.0f, juce::Font::bold));
    groupLabel.setColour(juce::Label::textColourId, pal::accent);
    groupEditor.setFont(juce::Font(16.0f));
    groupEditor.setColour(juce::TextEditor::backgroundColourId, pal::panelLight);
    groupEditor.setColour(juce::TextEditor::textColourId, pal::text);
    groupEditor.setColour(juce::TextEditor::outlineColourId, pal::panelLight.brighter(0.2f));
    groupEditor.setColour(juce::TextEditor::focusedOutlineColourId, pal::accent);
    groupEditor.setSelectAllWhenFocused(false);
    groupEditor.onReturnKey = [this]() { if (onApplyGroup) onApplyGroup(groupEditor.getText().trim()); };
    groupApply.onClick = [this]() { if (onApplyGroup) onApplyGroup(groupEditor.getText().trim()); };
    groupLabel.setTooltip("The stage this hub is hosting. Players join by this name.");
    groupEditor.setTooltip("Type a new stage name, then click Apply.");
    groupApply.setTooltip("Switch the hub to this stage. The hub restarts and players must rejoin.");
    peerLabel.setTooltip("Everyone connected to this hub right now. The heading counts the players connected now and the different players who have joined since the hub started. Hover a column for details.");
    sessionPwLabel.setTooltip("The password for the selected stage.");
    // Copy Stage Link + link text + Re-run port check, like the web page header.
    addAndMakeVisible(copyLinkButton);
    addAndMakeVisible(linkLabel);
    addAndMakeVisible(portCheckButton);
    linkLabel.setFont(juce::Font(juce::Font::getDefaultMonospacedFontName(), 14.0f, juce::Font::plain));
    linkLabel.setColour(juce::Label::textColourId, pal::textDim);
    linkLabel.setMinimumHorizontalScale(1.0f);
    copyLinkButton.onClick = [this]() {
        if (onCopyLink) onCopyLink();
        copyLinkButton.setButtonText("Copied");
        juce::Component::SafePointer<StatusPage> sp(this);   // outside the inner lambda (MSVC)
        juce::Timer::callAfterDelay(1500, [sp]() { if (sp) sp->copyLinkButton.setButtonText("Copy Stage Link"); });
    };
    portCheckButton.onClick = [this]() { if (onRerunPortCheck) onRerunPortCheck(); };

    // Screen readers: a name for every field, and the drawn parts as lists read with the arrow keys
    groupEditor.setTitle("Stage name");
    groupApply.setTitle("Apply stage name, restarts hub");
    messageEditor.setTitle("Message to the stage");
    messageSend.setTitle("Send message");
    sessionPwEditor.setTitle("Password for the selected recent stage");
    sessionApply.setTitle("Apply and Restart with the selected recent stage");
    clearPrevious.setTitle("Clear previous players list");
    linkLabel.setWantsKeyboardFocus(true);   // the link itself is read
    serverTotal.setWantsKeyboardFocus(true);
    for (auto* e : { &groupEditor, &messageEditor, &sessionPwEditor }) e->setHelpText(e->getTooltip());
    copyLinkButton.onStateChange = nullptr;
    {
        auto prevClick = copyLinkButton.onClick;
        copyLinkButton.onClick = [this, prevClick]() { if (prevClick) prevClick(); hubSay(this, "Stage link copied"); };
        auto prevSend = messageSend.onClick;
        messageSend.onClick = [this, prevSend]() {
            const bool had = messageEditor.getText().trim().isNotEmpty();
            if (prevSend) prevSend();
            hubSay(this, had ? "Message sent" : "Type a message first");
        };
        auto prevReturn = messageEditor.onReturnKey;
        messageEditor.onReturnKey = [this, prevReturn]() {
            const bool had = messageEditor.getText().trim().isNotEmpty();
            if (prevReturn) prevReturn();
            if (had) hubSay(this, "Message sent");
        };
        portCheckButton.onClick = [this]() { if (onRerunPortCheck) onRerunPortCheck(); hubSay(this, "Checking ports. The result is in the Hub status list."); };
    }

    statusList.attachTo(header);
    statusList.count = [this]() { return header.lines().size(); };
    statusList.rowText = [this](int r) { return header.lines()[r]; };
    statusList.emptyText = "Hub status not ready yet";

    peerList.attachTo(peerTable);
    peerList.count = [this]() { return peerTable.numRows(); };
    peerList.rowText = [this](int r) { return peerTable.a11yRow(r); };
    peerList.actions = [this](int r) { return peerTable.a11yActions(r); };
    peerList.heading = [this]() { return peerLabel.getText().trim(); };
    peerList.emptyText = "No players connected";

    otherList.attachTo(otherTable);
    otherList.count = [this]() { return otherTable.numRows(); };
    otherList.rowText = [this](int r) { return otherTable.a11yRow(r); };
    otherList.heading = [this]() { return otherLabel.getText().trim(); };
    otherList.emptyText = "Nobody on the other stages right now";

    sessionList.attachTo(sessionTable);
    sessionList.count = [this]() { return sessionTable.numRows(); };
    sessionList.rowText = [this](int r) { return sessionTable.a11yRow(r); };
    sessionList.actions = [this](int r) { return sessionTable.a11yActions(r); };
    sessionList.enterRunsFirstAction = true;   // Enter selects the stage, as a click does
    sessionList.emptyText = "No recent stages yet";

    recentList.attachTo(recentTable);
    recentList.count = [this]() { return recentTable.numRows(); };
    recentList.rowText = [this](int r) { return recentTable.a11yRow(r); };
    recentList.actions = [this](int r) { return recentTable.a11yActions(r); };
    recentList.heading = [this]() { return recentLabel.getText().trim(); };
    recentList.emptyText = "No players yet";

    previousList.attachTo(previousTable);
    previousList.count = [this]() { return previousTable.numRows(); };
    previousList.rowText = [this](int r) { return previousTable.a11yRow(r); };
    previousList.actions = [this](int r) { return previousTable.a11yActions(r); };
    previousList.heading = [this]() { return recentLabel.getText().trim(); };
    previousList.emptyText = "Nobody has joined yet";
}

void StatusPage::resized() {
    auto bounds = getLocalBounds();
    header.setBounds(bounds.removeFromTop(210));   // Icon + title + platform + KV + local/external port check + stage directory + limits (+ update line)
    // Tool row — Copy Stage Link, the link, Re-run port check (right).
    // Fixed captions keep their width at least as wide as their measured text.
    auto trow = bounds.removeFromTop(40).reduced(14, 4);
    portCheckButton.setBounds(trow.removeFromRight(std::max(170, hubButtonWidth(portCheckButton, trow.getHeight()))));
    copyLinkButton.setBounds(trow.removeFromLeft(std::max(160, hubButtonWidth(copyLinkButton, trow.getHeight(), { "Copy Stage Link", "Copied" }))));
    trow.removeFromLeft(10);
    linkLabel.setBounds(trow);
    // Group row under the header.
    auto grow = bounds.removeFromTop(44).reduced(14, 6);
    groupLabel.setBounds(grow.removeFromLeft(std::max(64, SbTextFit::labelWidth(groupLabel))));
    groupEditor.setBounds(grow.removeFromLeft(260));
    if (groupLock.isVisible()) groupLock.setBounds(grow.removeFromLeft(hubLockWidth(16.0f) + 2));
    grow.removeFromLeft(10);
    groupApply.setBounds(grow.removeFromLeft(std::max(200, hubButtonWidth(groupApply, grow.getHeight()))));
    grow.removeFromLeft(24);
    messageSend.setBounds(grow.removeFromRight(std::max(80, hubButtonWidth(messageSend, grow.getHeight()))));
    grow.removeFromRight(8);
    messageEditor.setBounds(grow);
    // A fixed strip at the bottom: recent sessions (left 55 %) | the selected session's players with the password
    // field + Apply & Restart under them (right). The live table takes only the rows it has (min 3), the sessions
    // strip gets everything else (min 214).
    const int tableH = 28 + PeerTable::kHeaderH + std::max(3, peerTable.numRows()) * PeerTable::kRowH + 16;
    // Recent sessions on top (sized to its rows, 3..6 visible, more scroll),
    // the selected session's players UNDER it, the password + Apply & Restart row at the very bottom.
    int sessionRows = std::max(3, std::min(6, sessionTable.numRows()));
    const int playersMinH = 28 + 24 + 3 * 22 + 6;
    const bool stageRow = !previousTable.isVisible();   // the password row belongs to a selected stage
    // Other stages' players (main hub): the server line and a table of 1..4 rows (more scroll). When the page is
    // too low for everything, the recent stages give up rows first (down to 3), then this table (down to 1).
    const bool others = otherLabel.isVisible();
    int otherRows = std::max(1, std::min(4, otherTable.numRows()));
    auto otherH = [&]() { return others ? 22 + 28 + OtherPlayersTable::kHeaderH + otherRows * OtherPlayersTable::kRowH + 6 : 0; };
    auto sessionsNeed = [&]() { return 28 + SessionTable::kHeaderH + sessionRows * SessionTable::kRowH + 6; };
    auto over = [&]() { return tableH + otherH() + sessionsNeed() + playersMinH + (stageRow ? 38 : 0) > bounds.getHeight(); };
    if (others) {
        while (sessionRows > 3 && over()) --sessionRows;
        while (otherRows > 1 && over()) --otherRows;
    }
    const int sessionsH = sessionsNeed();
    const int minStrip = sessionsH + playersMinH + (stageRow ? 38 : 0);
    auto strip = bounds.removeFromBottom(std::max(minStrip, bounds.getHeight() - tableH - otherH()));
    auto srow = strip.removeFromTop(sessionsH);
    sessionsLabel.setBounds(srow.removeFromTop(28));
    sessionTable.setBounds(srow.withTrimmedBottom(6));
    sessionApply.setVisible(stageRow);
    sessionPwLabel.setVisible(stageRow);
    sessionPwEditor.setVisible(stageRow);
    if (stageRow) {
        auto arow = strip.removeFromBottom(38).reduced(0, 4);
        sessionApply.setBounds(arow.removeFromRight(std::max(170, hubButtonWidth(sessionApply, arow.getHeight()))));
        arow.removeFromRight(10);
        sessionPwLabel.setBounds(arow.removeFromLeft(std::max(78, SbTextFit::labelWidth(sessionPwLabel))));
        sessionPwEditor.setBounds(arow.removeFromLeft(std::min(260, arow.getWidth())));
    }
    {
        auto lrow = strip.removeFromTop(28);
        recentLabel.setBounds(lrow);
        lrow.removeFromRight(14);
        clearPrevious.setBounds(lrow.removeFromRight(std::max(110, hubButtonWidth(clearPrevious, 22))).reduced(0, 3));
    }
    recentTable.setBounds(strip);
    previousTable.setBounds(strip);
    peerLabel.setBounds(bounds.removeFromTop(28));
    if (others) {
        serverTotal.setBounds(bounds.removeFromTop(22).withTrimmedLeft(10).withTrimmedRight(10));
        auto orow = bounds.removeFromBottom(std::min(bounds.getHeight(), otherH() - 22));
        otherLabel.setBounds(orow.removeFromTop(28));
        otherTable.setBounds(orow.withTrimmedBottom(6));
    }
    // The table keeps every column whole; a window narrower than the table scrolls it sideways
    peerView.setBounds(bounds);
    const bool sideways = peerTable.requiredWidth() > bounds.getWidth();
    peerTable.setBounds(0, 0, std::max(bounds.getWidth(), peerTable.requiredWidth()),
                        std::max(0, bounds.getHeight() - (sideways ? peerView.getScrollBarThickness() : 0)));
}

void StatusPage::setStageLocked(bool locked) {
    if (groupLock.isVisible() == locked) return;
    groupLock.setVisible(locked);
    resized();
}
void StatusPage::setPlayersHere(int n) {
    if (n == mPlayersHere) return;
    mPlayersHere = n;
    rebuildOther();
}
void StatusPage::setOtherStages(const std::vector<hub_settings::OtherStage>& stages) {
    mStages = stages;
    rebuildOther();
}
void StatusPage::rebuildOther() {
    const bool have = !mStages.empty();
    std::vector<OtherPlayersTable::Row> rows;
    std::vector<LockText::Part> parts;
    const juce::String dot = juce::String::fromUTF8("  \xc2\xb7  ");
    int total = 0;
    for (const auto& st : mStages) {
        const juce::String stage = st.group.empty() ? juce::String("-") : juce::String::fromUTF8(st.group.c_str());
        const int n = st.running ? (int) st.who.size() : 0;
        total += n;
        parts.push_back({ dot + stage, pal::textDim, st.locked });
        parts.push_back({ " " + juce::String(n), pal::textDim });
        if (st.running)
            for (const auto& p : st.who)
                rows.push_back({ juce::String::fromUTF8(p.user.c_str()), stage, juce::String::fromUTF8(p.instrument.c_str()), st.locked, p.lan, (juce::int64) p.joinedMs });
    }
    std::vector<LockText::Part> line = { { "On this server: ", pal::textDim }, { juce::String(mPlayersHere + total), pal::text, false, true },
                                         { " players" + dot + "this stage " + juce::String(mPlayersHere), pal::textDim } };
    line.insert(line.end(), parts.begin(), parts.end());
    serverTotal.setParts(std::move(line), 15.0f);
    otherLabel.setText("  Players on other stages     " + juce::String(total) + " now", juce::dontSendNotification);
    const int before = otherTable.numRows();
    otherTable.setRows(std::move(rows));
    if (have != otherLabel.isVisible() || before != otherTable.numRows()) {
        serverTotal.setVisible(have);
        otherLabel.setVisible(have);
        otherTable.setVisible(have);
        resized();
    }
}

// ─── Screen readers: the tables' rows as sentences, and what can be done with them ─────
static juce::String hubWhen(int64_t ms) { return ms > 0 ? juce::Time(ms).toString(true, true, false, false) : juce::String("not known"); }
static juce::String u8(const std::string& s) { return juce::String::fromUTF8(s.c_str()); }

juce::String PeerTable::a11yRow(int row) const {
    if (row < 0 || row >= (int) mPeers.size()) return {};
    const auto& p = mPeers[(size_t) row];
    juce::StringArray t;
    t.add(u8(p.shown()) + (p.isRecording ? ", recording" : ""));
    if (!p.clientInstrument.empty()) t.add(u8(p.clientInstrument));
    if (!p.location.empty()) t.add(u8(p.location));
    t.add(p.isSendMuted ? "muted" : p.lastBlocksNonZero > 0 ? "sending" : "silent");
    t.add(juce::String(p.recvChannels) + (p.recvChannels == 1 ? " input" : " inputs"));
    {
        float toHub = 0.0f, fromHub = 0.0f;
        if (SonobusHubServer::computeHubLatency(p.smoothedRttUpMs, p.smoothedRttMs, p.sinkBufMs, toHub, fromHub, p.clientRecvBufMs))
            t.add("to hub " + juce::String(toHub, 1) + " ms, from hub " + juce::String(fromHub, 1) + " ms");
    }
    if (p.jitP99Ms >= 0.0f) t.add("net jitter " + juce::String(p.jitP99Ms, 1) + " ms " + (p.isLan ? "LAN" : "WAN"));
    if (p.jitterBufferFillPct >= 0.0f) t.add("jitter buffer " + juce::String((int) p.jitterBufferFillPct) + "%");
    if (p.sinkBufMs > 0.0f) t.add("hub buffer " + juce::String(p.sinkBufMs, 1) + " ms" + (p.holdAtCeiling ? " at its limit" : ""));
    if (p.clientRecvBufMs >= 0.0f) t.add("player buffer " + juce::String(p.clientRecvBufMs, 1) + " ms" + (p.clientRecvBufMode == 1 ? " auto" : p.clientRecvBufMode == 0 ? " manual" : ""));
    t.add("lost " + juce::String((juce::int64) p.lostBlocks));
    if (p.clientRxUnderruns10s >= 0) {
        t.add("dropouts " + juce::String((int) (p.clientRxUnderrunsTotal + p.clientRxPopsTotal)));
        const int recent = p.clientRxUnderruns10s + std::max(0, p.clientRxPops10s);
        if (recent > 0) t.add(juce::String(recent) + " in the last 10 seconds");
    }
    if (p.clientDevBuf > 0 && p.clientDevSr > 0) t.add("device " + juce::String(p.clientDevBuf) + " samples at " + juce::String(p.clientDevSr) + " Hz");
    if (p.joinedAtMs > 0) {
        const int64_t nowMs = juce::Time::currentTimeMillis();
        t.add("connected " + hubDurText((nowMs - p.joinedAtMs) / 1000));
    }
    if (!p.clientVersion.empty()) t.add("version " + u8(p.clientVersion).upToFirstOccurrenceOf(" (", false, false) + (p.clientOs.empty() ? juce::String() : " " + u8(p.clientOs)));
    t.add("address " + juce::String(p.ipAddr) + ":" + juce::String(p.port));
    return t.joinIntoString(", ");
}
std::vector<HubRowAction> PeerTable::a11yActions(int row) {
    if (row < 0 || row >= (int) mPeers.size() || !onKick) return {};
    const std::string user = mPeers[(size_t) row].userName;
    if (user.empty()) return {};
    auto sp = juce::Component::SafePointer<PeerTable>(this);
    return { { "Remove " + u8(user) + " from the stage...", [sp, user]() {
        if (!sp) return;
        hubAskRemoval(sp.getComponent(), "Remove player", "Remove " + u8(user) + " from the stage?",
            [sp, user](SonobusHubServer::RemovalKind keep) { if (sp && sp->onKick) sp->onKick(user, keep); });
    } } };
}

juce::String RecentTable::a11yRow(int row) const {
    if (row < 0 || row >= (int) mRows.size()) return {};
    const auto& p = mRows[(size_t) row];
    const bool connected = p.lastLeftMs < p.lastJoinMs;
    juce::StringArray t;
    t.add(u8(p.user));
    if (!p.location.empty()) t.add(u8(p.location));
    t.add(connected ? juce::String("connected") : "last left " + hubWhen(p.lastLeftMs));
    t.add("last joined " + hubWhen(p.lastJoinMs));
    t.add(juce::String(p.joins) + (p.joins == 1 ? " join" : " joins"));
    t.add(p.lan ? "LAN" : "WAN");
    return t.joinIntoString(", ");
}
std::vector<HubRowAction> RecentTable::a11yActions(int row) {
    if (row < 0 || row >= (int) mRows.size() || !onRemove) return {};
    const auto& p = mRows[(size_t) row];
    if (p.lastLeftMs < p.lastJoinMs) return {};   // connected: not removable here
    const std::string user = p.user;
    auto sp = juce::Component::SafePointer<RecentTable>(this);
    return { { "Remove " + u8(user) + " from this stage's players...", [sp, user]() {
        if (!sp) return;
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Remove player",
            "Remove \"" + u8(user) + "\" from this stage's players?", "Remove", "Cancel", sp.getComponent(),
            juce::ModalCallbackFunction::create([sp, user](int result) { if (result == 1 && sp && sp->onRemove) sp->onRemove(user); }));
    } } };
}

juce::String PreviousTable::a11yRow(int row) const {
    if (row < 0 || row >= (int) mRows.size()) return {};
    const auto& r = mRows[(size_t) row];
    const auto& p = r.player;
    const bool connected = p.lastLeftMs < p.lastJoinMs;
    juce::StringArray t;
    t.add((p.user.empty() ? u8(r.removal.user) : u8(p.user)) + (r.alsoSeenAs.empty() ? juce::String() : " (also seen as " + u8(r.alsoSeenAs) + ")"));
    if (r.removed) t.add(hubRemovalText(r.removal, juce::Time::currentTimeMillis()) + (r.removal.ip.empty() ? juce::String() : ", address " + u8(r.removal.ip)));
    if (!p.location.empty()) t.add(u8(p.location));
    if (p.joins > 0) {
        t.add(connected ? juce::String("connected") : "last seen " + hubWhen(p.lastLeftMs));
        t.add(juce::String(p.joins) + (p.joins == 1 ? " join" : " joins"));
        t.add(p.lan ? "LAN" : "WAN");
    }
    const auto app = u8(SonobusHubServer::playerAppText(p.appVersion, p.appSystem, p.appDaw, false));
    if (app.isNotEmpty()) t.add(app);
    return t.joinIntoString(", ");
}
std::vector<HubRowAction> PreviousTable::a11yActions(int row) {
    if (row < 0 || row >= (int) mRows.size()) return {};
    const auto& r = mRows[(size_t) row];
    const auto& p = r.player;
    std::vector<HubRowAction> list;
    if (r.removed) {
        const std::string user = r.removal.user, ip = r.removal.ip;
        if (onAllowBack) list.push_back({ "Allow " + u8(user) + " back", [this, user, ip]() { if (onAllowBack) onAllowBack(user, ip); } });
    } else {
        const std::string user = p.user;
        if (onRemove && !user.empty()) list.push_back({ "Remove " + u8(user) + "...", [this, user]() { if (onRemove) onRemove(user); } });
        if (onForget && !(p.lastLeftMs < p.lastJoinMs) && !user.empty()) {
            auto sp = juce::Component::SafePointer<PreviousTable>(this);
            list.push_back({ "Take " + u8(user) + " off the list...", [sp, user]() {
                if (!sp) return;
                juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Previous players",
                    "Take \"" + u8(user) + "\" off the previous players list?", "Take off", "Cancel", sp.getComponent(),
                    juce::ModalCallbackFunction::create([sp, user](int ok) { if (ok == 1 && sp && sp->onForget) sp->onForget(user); }));
            } });
        }
    }
    return list;
}

juce::String SessionTable::a11yRow(int row) const {
    if (row < 0 || row >= (int) mRows.size()) return {};
    const auto& sd = mRows[(size_t) row];
    juce::StringArray t;
    t.add(u8(sd.group) + (sd.group == mSelectedGroup ? ", selected" : "") + (sd.group == mCurrentGroup ? ", current stage" : ""));
    t.add(sd.password.empty() ? juce::String("no password") : "password " + u8(sd.password));
    t.add(juce::String((int) sd.players.size()) + (sd.players.size() == 1 ? " player" : " players"));
    t.add("last used " + hubWhen(sd.lastUsedMs));
    t.add("first used " + hubWhen(sd.firstUsedMs));
    return t.joinIntoString(", ");
}
void SessionTable::selectGroup(const std::string& group) {
    if (group == mSelectedGroup) return;
    mSelectedGroup = group;
    repaint();
    if (onSelectionChanged) onSelectionChanged();
}
std::vector<HubRowAction> SessionTable::a11yActions(int row) {
    if (row < 0 || row >= (int) mRows.size()) return {};
    const auto sd = mRows[(size_t) row];
    const juce::String name = u8(sd.group);
    std::vector<HubRowAction> list;
    if (sd.group != mSelectedGroup)
        list.push_back({ "Select " + name + ": show its players, password and Apply and Restart", [this, sd, name]() {
            selectGroup(sd.group);
            hubSay(this, "Selected " + name + ". Its players are in the next list, then its password and Apply and Restart.");
        } });
    else
        list.push_back({ "Unselect " + name, [this]() { selectGroup({}); hubSay(this, "Nothing selected. The next list shows the previous players."); } });
    if (linkFor)
        list.push_back({ "Copy " + name + " stage link", [this, sd]() {
            juce::SystemClipboard::copyTextToClipboard(u8(linkFor(sd)));
            hubSay(this, "Stage link copied");
        } });
    if (sd.group != mCurrentGroup && onRemove) {
        auto sp = juce::Component::SafePointer<SessionTable>(this);
        const std::string group = sd.group;
        list.push_back({ "Remove " + name + " from Recent stages...", [sp, group]() {
            if (!sp) return;
            juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Remove stage",
                "Remove \"" + u8(group) + "\" from Recent stages?\n\nIts remembered players and settings go with it.", "Remove", "Cancel", sp.getComponent(),
                juce::ModalCallbackFunction::create([sp, group](int result) { if (result == 1 && sp && sp->onRemove) sp->onRemove(group); }));
        } });
    }
    return list;
}

juce::String OtherPlayersTable::a11yRow(int row) const {
    if (row < 0 || row >= (int) mRows.size()) return {};
    const auto& p = mRows[(size_t) row];
    juce::StringArray t;
    t.add(p.user);
    t.add("on " + p.stage + (p.locked ? " (password)" : ""));
    if (p.instrument.isNotEmpty()) t.add(p.instrument);
    if (p.joinedMs > 0) t.add("connected " + hubDurText((juce::Time::currentTimeMillis() - p.joinedMs) / 1000));
    t.add(p.lan ? "LAN" : "WAN");
    return t.joinIntoString(", ");
}

// ─── OtherStagesPage ──────────────────────────────────
namespace { void styleButton(juce::TextButton& b, juce::Colour bg, juce::Colour fg); }
// A label a screen reader reads with more than it shows (the whole stage row on its name)
struct HubSpokenLabel : public juce::Label {
    juce::String spoken;
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override {
        struct H : public juce::AccessibilityHandler {
            explicit H(HubSpokenLabel& l) : juce::AccessibilityHandler(l, juce::AccessibilityRole::staticText), lab(l) {}
            juce::String getTitle() const override { return lab.spoken.isNotEmpty() ? lab.spoken : lab.getText(); }
            HubSpokenLabel& lab;
        };
        return std::make_unique<H>(*this);
    }
};
struct OtherStagesPage::Row : public juce::Component {
    HubSpokenLabel name;
    juce::Label file, ports, traffic, state;
    juce::TextButton startStop, forget{"Forget"}, open{"Open"}, move{"Move ports"}, check{"Check ports"};
    Row() {
        addChildComponent(move);
        addChildComponent(check);
        check.setTooltip("Test now whether players outside this network can reach this stage.");
        for (juce::Label* l : { (juce::Label*) &name, &file, &ports, &traffic, &state }) { addAndMakeVisible(*l); l->setFont(juce::Font(15.0f)); l->setColour(juce::Label::textColourId, pal::text); l->setMinimumHorizontalScale(1.0f); }
        file.setFont(juce::Font(juce::Font::getDefaultMonospacedFontName(), 13.0f, juce::Font::plain));
        file.setColour(juce::Label::textColourId, pal::textDim);
        traffic.setColour(juce::Label::textColourId, pal::textDim);
        addAndMakeVisible(startStop);
        addChildComponent(forget);
        styleButton(forget, pal::panelLight, pal::textDim);
        addChildComponent(open);
        styleButton(open, pal::panelLight, pal::text);
        styleButton(move, pal::panelLight, pal::text);
        styleButton(check, pal::panelLight, pal::text);
       #if JUCE_MAC
        open.setTooltip("Open this stage's own window: its Status, Settings and Log. Close it again and the stage keeps running in the background.");
       #else
        open.setTooltip("Bring this stage's own window forward: its Status, Settings and Log.");
       #endif
        traffic.setTooltip("Players on that stage, and what it receives and sends now.");
        for (juce::Label* l : { (juce::Label*) &name, &file, &ports, &traffic }) l->setInterceptsMouseClicks(true, false);   // labels show a hover text only when they take the mouse
    }
    bool locked = false;   // padlock after the name
    int lockX = 0;
    void paint(juce::Graphics& g) override {
        g.setColour(pal::panelLight.withAlpha(0.6f)); g.fillRect(0, getHeight() - 1, getWidth(), 1);
        if (locked) hubDrawPadlock(g, (float) lockX, (float) name.getBounds().getCentreY(), 15.0f);
    }
    void resized() override {
        auto b = getLocalBounds().reduced(4, 6);
        forget.setBounds(b.removeFromRight(std::max(90, hubButtonWidth(forget, b.getHeight(), { "Forget", "Delete" }))));
        b.removeFromRight(8);
        if (open.isVisible()) { open.setBounds(b.removeFromRight(std::max(96, hubButtonWidth(open, b.getHeight())))); b.removeFromRight(8); }
        if (check.isVisible()) { check.setBounds(b.removeFromRight(std::max(110, hubButtonWidth(check, b.getHeight())))); b.removeFromRight(8); }
        if (move.isVisible()) { move.setBounds(b.removeFromRight(std::max(110, hubButtonWidth(move, b.getHeight())))); b.removeFromRight(8); }
        startStop.setBounds(b.removeFromRight(std::max(90, hubButtonWidth(startStop, b.getHeight(), { "Start", "Stop" }))));
        b.removeFromRight(12);
        state.setBounds(b.removeFromRight(std::max(100, SbTextFit::labelWidth(state) + 8)));
        traffic.setBounds(b.removeFromRight(std::max(250, SbTextFit::labelWidth(traffic) + 8)));
        ports.setBounds(b.removeFromRight(std::max(250, SbTextFit::labelWidth(ports) + 8)));
        {   // the padlock sits right after the name, inside the name's column
            auto nb = b.removeFromLeft(std::min(240, b.getWidth() / 3));
            const int lockW = locked ? hubLockWidth(15.0f) : 0;
            name.setBounds(nb.withWidth(std::max(0, std::min(nb.getWidth() - lockW, locked ? SbTextFit::labelWidth(name) : nb.getWidth()))));
            lockX = name.getRight() - 3;
        }
        file.setBounds(b);
        SbTextFit::tooltipIfCut(file, file.getText(), SbTextFit::labelWidth(file));
        SbTextFit::tooltipIfCut(name, name.getText(), SbTextFit::labelWidth(name));
    }
};

OtherStagesPage::OtherStagesPage() {
    mTitle.setText("Other stages on this computer", juce::dontSendNotification);
    mTitle.setFont(juce::Font(16.0f, juce::Font::bold));
    mTitle.setColour(juce::Label::textColourId, pal::accent);
    mHint.setText("Each stage runs as its own instance on this hub server, with its own settings folder, ports, log and web page. Players join each stage by its own link.", juce::dontSendNotification);
    mHint.setFont(juce::Font(14.0f));
    mHint.setColour(juce::Label::textColourId, pal::textDim);
    mHint.setJustificationType(juce::Justification::topLeft);
    mEmpty.setText("No other stages yet. New stage... makes one with this hub's audio settings and its own ports.", juce::dontSendNotification);
    mEmpty.setFont(juce::Font(14.0f, juce::Font::italic));
    mEmpty.setColour(juce::Label::textColourId, pal::textDim);
    mMsg.setFont(juce::Font(14.0f));
    mMsg.setColour(juce::Label::textColourId, pal::textDim);
    mMsg.setMinimumHorizontalScale(1.0f);
    mTitle.setTooltip("Other stages this computer hosts. New stage makes one with this hub's audio settings and the next ports; Delete moves its folder to stages-deleted; a stage added by its path can only be taken off the list.");
    mForward.setFont(juce::Font(15.0f, juce::Font::bold));
    mForward.setColour(juce::Label::textColourId, pal::text);
    mForward.setJustificationType(juce::Justification::topLeft);
    mForward.setTooltip("Open these ports for players outside this network: the main stage and every stage in this list.");
    addAndMakeVisible(mForward);
    for (auto* l : { &mTitle, &mForward }) l->setInterceptsMouseClicks(true, false);   // labels show a hover text only when they take the mouse
    mWarn.setFont(juce::Font(14.0f));
    mWarn.setColour(juce::Label::textColourId, pal::yellow);
    mWarn.setJustificationType(juce::Justification::topLeft);
    for (auto* c : { (juce::Component*) &mTitle, (juce::Component*) &mHint, (juce::Component*) &mMsg, (juce::Component*) &mNew }) addAndMakeVisible(*c);
    addChildComponent(mEmpty);
    addChildComponent(mWarn);
    styleButton(mNew, pal::accentSoft, pal::text);
    mNew.setTooltip("Make a new stage with this hub's audio settings, its own name, password and the next free ports, and start it.");
    mNew.setVisible(hub_settings::canStartOtherStages());
    mNew.onClick = [this]() { askNewStage(); };
    startTimer(1000);
}
OtherStagesPage::~OtherStagesPage() { stopTimer(); }
void OtherStagesPage::paint(juce::Graphics& g) { g.fillAll(pal::panel); }

void OtherStagesPage::askNewStage() {
    auto* w = new juce::AlertWindow("New stage", "The new stage gets this hub's audio settings, the next free ports and its own folder, and starts in the background.",
                                    juce::MessageBoxIconType::NoIcon, this);
    w->addTextEditor("name", "", "Stage name");
    w->addTextEditor("password", "", "Stage password for players (optional)");
    w->addComboBox("listed", { "Not listed", "Listed, once its ports are open to players" }, "Stages Directory");
    std::string city0, region0;   // this hub's own place to start from
    {
        HubLaunchArgs mine; std::string ignored;
        hub_settings::load(hub_settings::defaultFile(), mine, ignored);
        hub_settings::splitLocation(mine.location, city0, region0);
    }
    w->addTextEditor("city", juce::String::fromUTF8(city0.c_str()), "City");
    w->addTextEditor("region", juce::String::fromUTF8(region0.c_str()), "State / Province / Region (US and Canada: two letters)");
    w->addTextEditor("webpw", "", "Web page password (empty = same as this hub)");
    w->addButton("Create stage", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<OtherStagesPage> sp(this);   // outside the inner lambdas (MSVC)
    w->enterModalState(true, juce::ModalCallbackFunction::create([w, sp](int r) {
        if (r != 1 || !sp) return;
        hub_settings::NewStage in;
        in.name = w->getTextEditorContents("name").trim().toStdString();
        in.password = w->getTextEditorContents("password").trim().toStdString();
        in.city = w->getTextEditorContents("city").trim().toStdString();
        in.region = w->getTextEditorContents("region").trim().toStdString();
        in.webPassword = w->getTextEditorContents("webpw").toStdString();
        const auto* box = w->getComboBoxComponent("listed");
        in.listed = box && box->getSelectedItemIndex() == 1;
        auto make = [sp, in]() {
            if (!sp) return;
            hub_settings::OtherStage made;
            std::string err;
            if (!hub_settings::createStage(in, made, err)) {
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "New stage", juce::String::fromUTF8(err.c_str()), "OK", sp.getComponent());
                return;
            }
            const juce::String name = juce::String::fromUTF8(made.group.c_str());
            juce::String text = "\"" + name + "\" is made" + (made.problem.empty() ? juce::String(" and starting") : " (" + juce::String::fromUTF8(made.problem.c_str()) + ")") + ".\n\n"
                              + juce::String::fromUTF8(hub_settings::stagesForwardHelp().c_str()) + "\n\n"
                              + (made.webPort > 0 ? "Its web page is on port " + juce::String(made.webPort) + ". Web page password: " + (in.webPassword.empty() ? "same as this hub's." : "the one you typed.")
                                                  : juce::String("It has no web page (this hub has no web page password)."));
            if (in.listed) text << "\nIt shows in the Stages Directory once its port check passes.";
            sp->say("\"" + name + "\" made: ports " + juce::String(made.serverPort) + " / " + juce::String(made.udpPort), 1);
            sp->mLast.clear();
            sp->refresh();
            juce::Timer::callAfterDelay(2500, [sp]() { if (sp) sp->refresh(); });
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::InfoIcon, "New stage", text, "OK", sp.getComponent());
        };
        const std::string warn = hub_settings::stageLoadWarning(1);
        if (warn.empty()) { juce::MessageManager::callAsync(make); return; }
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::WarningIcon, "New stage", juce::String::fromUTF8(warn.c_str()) + "\n\nCreate and start it anyway?", "Create stage", "Cancel", sp.getComponent(),
            juce::ModalCallbackFunction::create([make](int ok) { if (ok == 1) make(); }));
    }), true);
}

void OtherStagesPage::say(const juce::String& text, int kind) {
    mMsg.setColour(juce::Label::textColourId, kind == 2 ? pal::yellow : kind == 1 ? pal::text : pal::textDim);
    if (mMsg.getText() != text) {
        mMsg.setText(text, juce::dontSendNotification);
        if (onMessage) onMessage(text);
        if (text.isNotEmpty()) hubSay(this, text, kind == 2);   // screen readers hear what Start, Stop, ... did
    }
    mMsgClearAt = kind == 1 ? juce::Time::currentTimeMillis() + 5000 : 0;
}

void OtherStagesPage::timerCallback() {
    if (mMsgClearAt != 0 && juce::Time::currentTimeMillis() >= mMsgClearAt) { mMsgClearAt = 0; mMsg.setText({}, juce::dontSendNotification); if (onMessage) onMessage({}); }
    ++mTicks;
    if (isShowing() && (mPending.action.isNotEmpty() || (mTicks % 2) == 0)) refresh();
    else if (mPending.action.isNotEmpty()) checkPending(hub_settings::otherStages());   // the answer is not lost on another tab
}

void OtherStagesPage::act(juce::File file, juce::String action) {
    juce::String name = file.getParentDirectory().getFileName();
    int target = 0;
    for (const auto& st : hub_settings::otherStages())
        if (st.file == file) { if (!st.group.empty()) name = juce::String::fromUTF8(st.group.c_str()); target = action == "checkports" ? st.portRuns : st.moveServerPort; }
    std::string err;
    const bool ok = action == "start" ? hub_settings::startOtherStage(file, err)
                  : action == "stop" ? hub_settings::stopOtherStage(file, err)
                  : action == "show" ? hub_settings::showOtherStage(file, err)
                  : action == "delete" ? hub_settings::deleteStage(file, err)
                  : action == "moveports" ? hub_settings::moveStagePorts(file, err)
                  : action == "checkports" ? hub_settings::checkStagePorts(file, err)
                  : hub_settings::forgetOtherStage(file, err);
    mPending = {};
    if (!ok) {
        const juce::String what = action == "start" ? "Could not start " : action == "stop" ? "Could not stop " : action == "show" ? "Could not open "
                                : action == "delete" ? "Could not delete " : action == "moveports" ? "Could not move the ports of " : action == "checkports" ? "Could not check the ports of " : "Could not take off the list: ";
        say(what + name + ": " + juce::String::fromUTF8(err.c_str()), 2);
    } else if (action == "forget") {
        say(name + " taken off the list", 1);
    } else {
        mPending.file = file; mPending.action = action; mPending.name = name; mPending.at = juce::Time::currentTimeMillis(); mPending.target = target;
        say(action == "start" ? "Starting " + name + "..." : action == "stop" ? "Stopping " + name + "..." : action == "show" ? "Opening " + name + "..."
            : action == "delete" ? "Deleting " + name + "..." : action == "checkports" ? "Checking the ports of " + name + "..." : "Moving the ports of " + name + "...", 0);
    }
    mLast.clear();
    refresh();
}

// The pending action against what the list shows now: its result, or "No answer" after 15 s.
void OtherStagesPage::checkPending(const std::vector<hub_settings::OtherStage>& list) {
    if (mPending.action.isEmpty()) return;
    const hub_settings::OtherStage* st = nullptr;
    for (const auto& x : list) if (x.file == mPending.file) st = &x;
    const juce::String& a = mPending.action;
    const juce::String& n = mPending.name;
    juce::String done;
    if (a == "start" && st != nullptr && st->running && !st->stopping) done = n + " started";
    else if (a == "stop" && st != nullptr && !st->running) done = n + " stopped";
    else if (a == "show" && !mPending.file.getSiblingFile("SHOW").existsAsFile()) done = n + ": its window is open";
    else if (a == "delete" && st == nullptr) done = n + " deleted: its folder is kept in stages-deleted";
    else if (a == "moveports" && st != nullptr && st->serverPort == mPending.target && (st->running || juce::Time::currentTimeMillis() - mPending.at > 1500) && !st->stopping)
        done = n + " moved to ports " + juce::String(st->serverPort) + " / " + juce::String(st->udpPort);
    if (a == "checkports" && st != nullptr && st->portRuns != mPending.target) {   // that stage finished a check since the click
        const int state = st->portState;
        const juce::String text = state == 1 ? n + ": ports open" : n + ": " + (st->portText.empty() ? juce::String("ports closed") : juce::String::fromUTF8(st->portText.c_str()));
        mPending = {};
        say(text, state == 2 ? 2 : 1);
        return;
    }
    if (done.isNotEmpty()) { mPending = {}; say(done, 1); return; }
    if (juce::Time::currentTimeMillis() - mPending.at > (a == "checkports" ? 30000 : 15000)) { mPending = {}; say("No answer from " + n, 2); }
}

void OtherStagesPage::testAct(const juce::String& action) {
    for (const auto& st : hub_settings::otherStages()) {
        const bool fits = action == "start" ? !st.running : action == "moveports" ? st.moveServerPort > 0 : st.running;
        if (fits) { act(st.file, action); return; }
    }
    say("test aid: no stage for " + action, 2);
}

void OtherStagesPage::refresh() {
    const auto list = hub_settings::otherStages();
    checkPending(list);
    const bool control = hub_settings::canStartOtherStages();
    const juce::String warn = juce::String::fromUTF8(hub_settings::stageLoadWarning(0).c_str());
    const juce::String forward = juce::String::fromUTF8(hub_settings::stagesForwardHelp().c_str());
    juce::String key = warn + "\n" + forward + "\n";
    for (const auto& st : list) key << st.file.getFullPathName() << "|" << juce::String::fromUTF8(st.group.c_str()) << "|" << st.serverPort << "|" << st.udpPort << "|" << st.webPort
                                    << "|" << (int) st.running << (int) st.stopping << (int) st.managed << (int) st.locked << "|" << st.moveServerPort << "|" << st.portState << "|" << juce::String::fromUTF8(st.portText.c_str()) << "|" << st.players << "|" << (juce::int64) st.inBytesPerSec << "|" << (juce::int64) st.outBytesPerSec
                                    << "|" << juce::String::fromUTF8(st.problem.c_str()) << "\n";
    if (key == mLast && mRows.size() == list.size()) return;
    mLast = key;
    mForward.setText(forward, juce::dontSendNotification);
    mWarn.setText(warn, juce::dontSendNotification);
    mWarn.setVisible(warn.isNotEmpty());
    mRows.clear();
    for (const auto& st : list) {
        auto r = std::make_unique<Row>();
        r->name.setText(st.group.empty() ? juce::String("-") : juce::String::fromUTF8(st.group.c_str()), juce::dontSendNotification);
        r->locked = st.locked;
        r->file.setText(st.file.getParentDirectory().getFullPathName() + (st.managed ? juce::String() : juce::String("  (added by path)"))
                        + (st.problem.empty() ? juce::String() : "  (" + juce::String::fromUTF8(st.problem.c_str()) + ")"), juce::dontSendNotification);
        r->ports.setText("server " + juce::String(st.serverPort) + juce::String::fromUTF8("  \xc2\xb7  audio ") + juce::String(st.udpPort)
                         + juce::String::fromUTF8("  \xc2\xb7  web ") + (st.webPort > 0 ? juce::String(st.webPort) : juce::String("off")), juce::dontSendNotification);
        r->ports.setTooltip("Connection port (TCP and UDP), audio port (UDP) and web page port of this stage.");
        r->move.setVisible(control && st.moveServerPort > 0 && !st.stopping);
        r->move.setTooltip("Move this stage to the next free ports of the row, " + juce::String(st.moveServerPort) + " / " + juce::String(st.moveServerPort + 1)
                           + ", so one range is forwarded for all stages. Its name, players and directory identity stay.");
        r->traffic.setText(st.running && st.players >= 0 ? juce::String(st.players) + (st.players == 1 ? " player" : " players") + juce::String::fromUTF8("  \xc2\xb7  in ")
                               + hubRateText((float) st.inBytesPerSec) + juce::String::fromUTF8("  \xc2\xb7  out ") + hubRateText((float) st.outBytesPerSec) : juce::String(), juce::dontSendNotification);
        const bool up = st.running && !st.stopping;
        r->state.setText(st.stopping ? "stopping..." : !st.running ? "stopped" : st.portState == 1 ? "running, ports open" : st.portState == 2 ? "running, ports closed" : st.portState == 4 ? "running, audio port blocked" : "running", juce::dontSendNotification);
        r->state.setColour(juce::Label::textColourId, st.stopping ? pal::yellow : !st.running ? pal::textDim : st.portState == 2 ? pal::red : st.portState == 4 ? pal::yellow : pal::green);
        r->state.setTooltip(up ? juce::String::fromUTF8(st.portText.c_str()) : juce::String());
        r->state.setInterceptsMouseClicks(true, false);
        r->check.setVisible(control && up);
        r->startStop.setButtonText(st.running ? "Stop" : "Start");
        styleButton(r->startStop, st.running ? pal::panelLight : pal::accentSoft, pal::text);
        r->startStop.setVisible(control);
        r->startStop.setEnabled(!st.stopping);
        // A stage this hub made can be deleted at any time; one added by its path can only leave the list, when stopped.
        r->forget.setButtonText(st.managed ? "Delete" : "Forget");
        styleButton(r->forget, pal::panelLight, st.managed ? pal::text : pal::textDim);
        r->forget.setTooltip(st.managed ? "Stop this stage, take it out of the Stages Directory and move its folder to stages-deleted."
                                        : "Take it off this list. Its folder and files stay.");
        r->forget.setVisible(control && (st.managed ? !st.stopping : !st.running));
       #if JUCE_MAC || JUCE_WINDOWS
        r->open.setVisible(control && st.running && !st.stopping);
       #endif
        const juce::File f = st.file;
        const juce::String g = st.group.empty() ? f.getFullPathName() : juce::String::fromUTF8(st.group.c_str());
        const bool running = st.running, managed = st.managed;
        {   // Screen readers: Tab reaches the stage's name, which reads the whole row; each button names the stage
            r->name.setWantsKeyboardFocus(true);
            r->name.spoken = "Stage " + r->name.getText() + (st.locked ? " (password)" : "") + ", " + r->state.getText()
                           + (r->traffic.getText().isNotEmpty() ? ", " + r->traffic.getText() : juce::String())
                           + ", " + r->ports.getText() + ", folder " + r->file.getText();
            for (auto* b : { &r->startStop, &r->forget, &r->open, &r->move, &r->check })
                b->setTitle(b->getButtonText() + " " + g);
        }
        juce::Component::SafePointer<OtherStagesPage> sp(this);   // outside the inner lambdas (MSVC)
        r->startStop.onClick = [sp, f, g, running]() {
            if (!sp) return;
            if (!running) {   // after the click returns: the rows are rebuilt
                const std::string warn = hub_settings::stageLoadWarning(1);
                if (warn.empty()) { juce::MessageManager::callAsync([sp, f]() { if (sp) sp->act(f, "start"); }); return; }
                juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::WarningIcon, "Start stage", juce::String::fromUTF8(warn.c_str()) + "\n\nStart \"" + g + "\" anyway?", "Start", "Cancel", sp.getComponent(),
                    juce::ModalCallbackFunction::create([sp, f](int ok) { if (ok == 1 && sp) sp->act(f, "start"); }));
                return;
            }
            juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Stop stage", "Stop the stage \"" + g + "\"? Its players drop.", "Stop", "Cancel", sp.getComponent(),
                juce::ModalCallbackFunction::create([sp, f](int ok) { if (ok == 1 && sp) sp->act(f, "stop"); }));
        };
        const int moveTo = st.moveServerPort, serverPort = st.serverPort, udpPort = st.udpPort;
        r->move.onClick = [sp, f, g, running, moveTo, serverPort, udpPort]() {
            if (!sp) return;
            juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Move ports",
                "Move \"" + g + "\" from ports " + juce::String(serverPort) + " / " + juce::String(udpPort) + " to " + juce::String(moveTo) + " / " + juce::String(moveTo + 1) + "?\n\n"
                + (running ? "The stage restarts: its players drop and must join again with the new stage link. " : "Its stage link changes. ") + "Forward the new ports before players join.",
                "Move ports", "Cancel", sp.getComponent(),
                juce::ModalCallbackFunction::create([sp, f](int ok) { if (ok == 1 && sp) sp->act(f, "moveports"); }));
        };
        r->check.onClick = [sp, f]() { if (sp) juce::MessageManager::callAsync([sp, f]() { if (sp) sp->act(f, "checkports"); }); };
        r->open.onClick = [sp, f]() { if (sp) juce::MessageManager::callAsync([sp, f]() { if (sp) sp->act(f, "show"); }); };
        r->forget.onClick = [sp, f, g, running, managed]() {
            if (!sp) return;
            if (managed) {
                juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::WarningIcon, "Delete stage",
                    "Delete the stage \"" + g + "\"?\n\n" + (running ? "It stops now and its players drop. " : "")
                    + "It leaves the Stages Directory and this list. Its folder is kept in \"stages-deleted\" in this hub's data folder; moving it back to \"stages\" brings the stage back.",
                    "Delete", "Cancel", sp.getComponent(),
                    juce::ModalCallbackFunction::create([sp, f](int ok) { if (ok == 1 && sp) sp->act(f, "delete"); }));
                return;
            }
            juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Forget stage", "Take \"" + g + "\" off this list? Its folder and files stay.", "Forget", "Cancel", sp.getComponent(),
                juce::ModalCallbackFunction::create([sp, f](int ok) { if (ok == 1 && sp) sp->act(f, "forget"); }));
        };
        addAndMakeVisible(*r);
        mRows.push_back(std::move(r));
    }
    mEmpty.setVisible(list.empty());
    layoutRows();
}

void OtherStagesPage::layoutRows() {
    auto b = getLocalBounds().reduced(14, 10);
    mTitle.setBounds(b.removeFromTop(28));
    mHint.setBounds(b.removeFromTop(SbTextFit::labelWidth(mHint) > b.getWidth() ? 40 : 22));
    mForward.setBounds(b.removeFromTop(SbTextFit::labelWidth(mForward) > b.getWidth() ? 44 : 24));
    if (mWarn.isVisible()) mWarn.setBounds(b.removeFromTop(SbTextFit::labelWidth(mWarn) > b.getWidth() ? 40 : 22));
    b.removeFromTop(6);
    auto bottom = b.removeFromBottom(40).reduced(0, 4);
    mNew.setBounds(bottom.removeFromLeft(std::max(160, hubButtonWidth(mNew, bottom.getHeight()))));
    bottom.removeFromLeft(14);
    mMsg.setBounds(bottom);
    if (mRows.empty()) { mEmpty.setBounds(b.removeFromTop(30)); return; }
    for (auto& r : mRows) r->setBounds(b.removeFromTop(44));
}
void OtherStagesPage::resized() { layoutRows(); }

// ─── LogView / LogWindow ──────────────────────────────
LogView::LogView(juce::File logFile, bool connectionsOnly, bool showControls)
    : mLogFile(std::move(logFile)), mShowControls(showControls) {
    mConnOnly.setToggleState(connectionsOnly, juce::dontSendNotification);
    mConnOnly.setColour(juce::ToggleButton::textColourId, pal::text);
    mConnOnly.setColour(juce::ToggleButton::tickColourId, pal::accent);
    mConnOnly.onClick = [this]() { mLast.clear(); refresh(); };
    mViewLog.setColour(juce::TextButton::buttonColourId, pal::accentSoft);
    mViewLog.setColour(juce::TextButton::textColourOffId, pal::text);
    mViewLog.onClick = [this]() { if (onViewLog) onViewLog(); };
    mConnOnly.setTooltip("Show only players connecting, leaving and being refused.");
    mViewLog.setTooltip("Open the full log in its own window.");
    if (mShowControls) { addAndMakeVisible(mConnOnly); addAndMakeVisible(mViewLog); }
    mText.setMultiLine(true, false);
    mText.setReadOnly(true);
    mText.setCaretVisible(false);
    mText.setScrollbarsShown(true);
    mText.setFont(juce::Font(juce::Font::getDefaultMonospacedFontName(), 13.0f, juce::Font::plain));
    mText.setColour(juce::TextEditor::backgroundColourId, pal::bg);
    mText.setColour(juce::TextEditor::textColourId, pal::text);
    mText.setColour(juce::TextEditor::outlineColourId, pal::panelLight);
    addAndMakeVisible(mText);
    // Screen readers: the log is a read-only text the arrow keys move through
    mText.setTitle(connectionsOnly || showControls ? "Hub log" : "Full hub log");
    mText.setWantsKeyboardFocus(true);
    mText.setCaretVisible(true);
    mConnOnly.setTitle("Show connections only");
    refresh();
    startTimer(2000);
}
LogView::~LogView() { stopTimer(); }
void LogView::paint(juce::Graphics& g) { g.fillAll(pal::panel); }
void LogView::resized() {
    auto b = getLocalBounds().reduced(14, 10);
    if (mShowControls) {
        auto row = b.removeFromTop(32);
        mConnOnly.setBounds(row.removeFromLeft(std::max(190, SbTextFit::toggleWidth(mConnOnly, row.getHeight()))));
        mViewLog.setBounds(row.removeFromRight(std::max(120, hubButtonWidth(mViewLog, row.getHeight()))));
        b.removeFromTop(6);
    }
    mText.setBounds(b);
}
void LogView::timerCallback() { refresh(); }
void LogView::refresh() {
    juce::String text;
    if (mShowControls && mConnOnly.getToggleState()) {
        for (const auto& l : SonobusHubServer::connLogLines(500)) text << juce::String::fromUTF8(l.c_str()) << "\n";
        if (text.isEmpty()) text = "(no connection events yet)\n";
    } else if (mLogFile == juce::File() || !mLogFile.existsAsFile()) {
        text = "(no log file - set Log file path in Settings)\n";
    } else {
        // last 64 KB of hub.log, from its first full line
        juce::FileInputStream in(mLogFile);
        if (in.openedOk()) {
            const juce::int64 len = in.getTotalLength(), want = 64 * 1024;
            if (len > want) in.setPosition(len - want);
            juce::MemoryBlock mb; in.readIntoMemoryBlock(mb, (ssize_t) juce::jmin<juce::int64>(len, want));
            text = juce::String::fromUTF8((const char*) mb.getData(), (int) mb.getSize());
            if (len > want) text = text.fromFirstOccurrenceOf("\n", false, false);
        }
    }
    if (text == mLast) return;
    mLast = text;
    mText.setText(text, false);
    mText.moveCaretToEnd();
}

LogWindow::LogWindow(juce::File logFile)
    : juce::DocumentWindow(juce::String::fromUTF8("SonoBus RP Hub \xe2\x80\x94 hub.log"), pal::bg, juce::DocumentWindow::allButtons) {
    setUsingNativeTitleBar(true);
    setResizable(true, true);
    setContentOwned(new LogView(std::move(logFile), false, false), false);
    centreWithSize(1100, 700);
    setVisible(true);
}

// ─── SettingsPanel ────────────────────────────────────────────────────────────
namespace {
constexpr int kRowH = 28;
constexpr int kSectionH = 26;
constexpr int kNameW = 215;

// Form layout spec lives in hub_settings::formSpecs() (shared with the web page's
// Settings section). The stage password has its own block (never shown, Set and Remove actions);
// the web password is a plain text row here.
const auto& kSpecs = hub_settings::formSpecs();

void styleButton(juce::TextButton& b, juce::Colour bg, juce::Colour fg) {
    b.setColour(juce::TextButton::buttonColourId, bg);
    b.setColour(juce::TextButton::buttonOnColourId, bg.brighter(0.15f));
    b.setColour(juce::TextButton::textColourOffId, fg);
    b.setColour(juce::TextButton::textColourOnId, fg);
}
} // namespace

struct SettingsPanel::Row : public juce::Component {
    enum Kind { Text = 0, Bool = 1, Choice = 2, StagePassword = 3, MultiText = 4 };
    static constexpr int kMultiLines = 5;   // editor height of a text of several lines, in rows

    Row(const char* k, Kind kd, const juce::String& label, const char* choiceList, const char* hintText = nullptr)
        : key(k), kind(kd) {
        name.setText(label, juce::dontSendNotification);
        name.setFont(juce::Font(15.0f));
        name.setColour(juce::Label::textColourId, pal::text);
        name.setMinimumHorizontalScale(1.0f);
        addAndMakeVisible(name);

        tag.setFont(juce::Font(13.0f));
        tag.setColour(juce::Label::textColourId, pal::textDim);
        tag.setJustificationType(juce::Justification::centredLeft);
        tag.setMinimumHorizontalScale(1.0f);
        addAndMakeVisible(tag);

        switch (kind) {
        case Text:
        case MultiText:
            editor = std::make_unique<juce::TextEditor>();
            editor->setFont(juce::Font(15.0f));
            editor->setColour(juce::TextEditor::backgroundColourId, pal::panelLight);
            editor->setColour(juce::TextEditor::textColourId, pal::text);
            editor->setColour(juce::TextEditor::outlineColourId, pal::panelLight.brighter(0.2f));
            editor->setColour(juce::TextEditor::focusedOutlineColourId, pal::accent);
            editor->setSelectAllWhenFocused(false);
            if (kind == MultiText) {   // the whole text: word wrap, a scroll bar when it is longer than the box
                editor->setMultiLine(true, true);
                editor->setReturnKeyStartsNewLine(true);
                editor->setScrollbarsShown(true);
                editor->setInputRestrictions((int) hub_settings::kWelcomeMaxBytes);
                hint.setText(juce::String::fromUTF8(hintText ? hintText : ""), juce::dontSendNotification);
                hint.setFont(juce::Font(13.0f));
                hint.setColour(juce::Label::textColourId, pal::textDim);
                hint.setMinimumHorizontalScale(1.0f);
                addAndMakeVisible(hint);
            }
            editor->onTextChange = [this]() { if (onEdited) onEdited(*this); };
            addAndMakeVisible(*editor);
            break;
        case Bool:
            toggle = std::make_unique<juce::ToggleButton>();
            toggle->setColour(juce::ToggleButton::textColourId, pal::text);
            toggle->setColour(juce::ToggleButton::tickColourId, pal::accent);
            toggle->setColour(juce::ToggleButton::tickDisabledColourId, pal::textDim);
            toggle->onClick = [this]() { if (onEdited) onEdited(*this); };
            addAndMakeVisible(*toggle);
            break;
        case Choice:
            combo = std::make_unique<juce::ComboBox>();
            combo->setColour(juce::ComboBox::backgroundColourId, pal::panelLight);
            combo->setColour(juce::ComboBox::textColourId, pal::text);
            combo->setColour(juce::ComboBox::outlineColourId, pal::panelLight.brighter(0.2f));
            combo->setColour(juce::ComboBox::arrowColourId, pal::accent);
            if (choiceList) {
                choices.addTokens(juce::String(choiceList), ",", "");
                for (int i = 0; i < choices.size(); ++i) combo->addItem(choices[i], i + 1);
            }
            combo->onChange = [this]() { if (onEdited) onEdited(*this); };
            addAndMakeVisible(*combo);
            break;
        case StagePassword:
            // Three lines: the state (dots or "(no password)"), the new password with Set, then Remove and the hint.
            state.setFont(juce::Font(15.0f));
            state.setJustificationType(juce::Justification::centredLeft);
            addAndMakeVisible(state);
            name2.setText("New password", juce::dontSendNotification);
            name2.setFont(juce::Font(15.0f));
            name2.setColour(juce::Label::textColourId, pal::text);
            name2.setMinimumHorizontalScale(1.0f);
            addAndMakeVisible(name2);
            editor = std::make_unique<juce::TextEditor>();
            editor->setFont(juce::Font(15.0f));
            editor->setPasswordCharacter((juce::juce_wchar) 0x2022);
            editor->setColour(juce::TextEditor::backgroundColourId, pal::panelLight);
            editor->setColour(juce::TextEditor::textColourId, pal::text);
            editor->setColour(juce::TextEditor::outlineColourId, pal::panelLight.brighter(0.2f));
            editor->setColour(juce::TextEditor::focusedOutlineColourId, pal::accent);
            editor->setSelectAllWhenFocused(false);
            editor->onReturnKey = [this]() { if (onSetPassword) onSetPassword(editor->getText()); };
            addAndMakeVisible(*editor);
            styleButton(setButton, pal::accentSoft, pal::text);
            styleButton(removeButton, pal::panelLight, pal::text);
            setButton.onClick = [this]() { if (onSetPassword) onSetPassword(editor->getText()); };
            removeButton.onClick = [this]() { if (onRemovePassword) onRemovePassword(); };
            addAndMakeVisible(setButton);
            addChildComponent(removeButton);
            hint.setText("Applies after the hub restarts.", juce::dontSendNotification);
            hint.setFont(juce::Font(13.0f));
            hint.setColour(juce::Label::textColourId, pal::textDim);
            hint.setMinimumHorizontalScale(1.0f);
            addAndMakeVisible(hint);
            break;
        }
        const juce::String tip(juce::CharPointer_UTF8(hub_settings::tipFor(key)));
        tipText = tip;
        // Screen readers: each control is named after its row; the hover text is its help (JAWS: Insert+F1)
        if (editor) { editor->setTitle(kind == StagePassword ? "New stage password" : label); editor->setHelpText(tip); }
        if (toggle) { toggle->setTitle(label); toggle->setHelpText(tip); }
        if (combo)  { combo->setTitle(label); combo->setHelpText(tip); }
        if (kind == StagePassword) { setButton.setTitle("Set stage password"); removeButton.setTitle("Remove stage password"); }
        name.setTooltip(tip);
        if (editor) editor->setTooltip(tip);
        if (toggle) toggle->setTooltip(tip);
        if (combo)  combo->setTooltip(tip);
        if (kind == StagePassword) {
            editor->setTooltip("Type the new stage password, then click Set password.");
            setButton.setTooltip("Saves the new stage password. Applies after the hub restarts.");
            removeButton.setTooltip("Removes the stage password. Applies after the hub restarts.");
        }
    }

    int height() const { return kind == StagePassword ? 3 * kRowH : kind == MultiText ? (kMultiLines + 2) * kRowH : kRowH; }

    // Canonical text of the control's current value (matches getValueString()).
    juce::String value() const {
        switch (kind) {
        case Text:
        case MultiText: return editor->getText();
        case Bool:   return toggle->getToggleState() ? "1" : "0";
        case Choice: {
            const int idx = combo->getSelectedId() - 1;
            return (idx >= 0 && idx < choices.size()) ? choices[idx] : juce::String();
        }
        case StagePassword: break;   // never read back: Set and Remove carry it
        }
        return {};
    }

    // A new list for a choice. The current value stays, also when the list does not have it.
    void setChoices(const juce::StringArray& list) {
        if (kind != Choice || !combo || list == choices) return;
        const juce::String cur = value();
        choices = list;
        combo->clear(juce::dontSendNotification);
        for (int i = 0; i < choices.size(); ++i) combo->addItem(choices[i], i + 1);
        if (cur.isNotEmpty()) setValue(cur);
    }

    // Canonical text → control, without notifications.
    void setValue(const juce::String& v) {
        switch (kind) {
        case Text:
        case MultiText:
            editor->setText(v, false);
            break;
        case Bool: {
            bool on = false;
            auto t = v.trim().toLowerCase();
            on = (t == "true" || t == "yes" || t == "on" || t.getIntValue() != 0);
            toggle->setToggleState(on, juce::dontSendNotification);
            break;
        }
        case Choice: {
            int idx = choices.indexOf(v.trim());
            if (idx < 0) {   // value outside the preset list (e.g. blocksize 48): keep it selectable
                choices.add(v.trim());
                idx = choices.size() - 1;
                combo->addItem(choices[idx], idx + 1);
            }
            combo->setSelectedId(idx + 1, juce::dontSendNotification);
            break;
        }
        case StagePassword: {   // only whether one is set, never the text
            const bool has = v.isNotEmpty();
            state.setText(has ? juce::String(juce::CharPointer_UTF8("\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2"))
                              : juce::String("(no password)"), juce::dontSendNotification);
            state.setColour(juce::Label::textColourId, has ? pal::text : pal::textDim);
            state.setTooltip(has ? "A password is set. It is never shown here." : "");
            removeButton.setVisible(has);
            if (editor) editor->setTitle(has ? "New stage password. A password is set now" : "New stage password. No password now");
            break;
        }
        }
    }

    void setInvalid(bool bad) {
        invalid = bad;
        if (editor) editor->applyColourToAllText(bad ? pal::red : pal::text, true);
    }

    void resized() override {
        auto b = getLocalBounds();
        if (kind == StagePassword) {
            auto l1 = b.removeFromTop(kRowH);
            name.setBounds(l1.removeFromLeft(nameW));
            tag.setBounds(l1.removeFromRight(tagW));
            state.setBounds(l1.reduced(4, 3));
            auto l2 = b.removeFromTop(kRowH);
            name2.setBounds(l2.removeFromLeft(nameW));
            setButton.setBounds(l2.removeFromRight(tagW).reduced(4, 3));
            editor->setBounds(l2.reduced(4, 3));
            auto l3 = b.removeFromTop(kRowH);
            l3.removeFromLeft(nameW);
            if (removeButton.isVisible()) removeButton.setBounds(l3.removeFromLeft(hubButtonWidth(removeButton, kRowH - 6) + 8).reduced(4, 3));
            hint.setBounds(l3.reduced(4, 0));
            SbTextFit::tooltipIfCut(hint, hint.getText(), SbTextFit::labelWidth(hint));
            return;
        }
        if (kind == MultiText) {   // the name and its tag, the text over the full width, the hint
            auto l1 = b.removeFromTop(kRowH);
            name.setBounds(l1.removeFromLeft(nameW));
            tag.setBounds(l1.removeFromRight(tagW));
            auto l3 = b.removeFromBottom(kRowH);
            hint.setBounds(l3.reduced(4, 0));
            SbTextFit::tooltipIfCut(hint, hint.getText(), SbTextFit::labelWidth(hint));
            editor->setBounds(b.reduced(4, 3));
            return;
        }
        name.setBounds(b.removeFromLeft(nameW));
        tag.setBounds(b.removeFromRight(tagW));
        auto c = b.reduced(4, 3);
        if (editor) editor->setBounds(c);
        if (toggle) toggle->setBounds(c);
        if (combo)  combo->setBounds(c);
        if (editor && placeholder.isNotEmpty())   // the shown-when-empty text (indent 4 + border 1 each side)
            editor->setTooltip(SbTextFit::textWidth(editor->getFont(), placeholder) + 6 >= c.getWidth() ? tipText + "\n" + placeholder : tipText);
        if (combo) SbTextFit::tooltipIfCut(*combo, tipText + "\n" + combo->getText(), SbTextFit::comboWidth(*combo, c.getHeight(), combo->getText()), tipText);
    }

    std::string key;
    Kind kind;
    juce::Label name;
    juce::Label tag;
    std::unique_ptr<juce::TextEditor> editor;
    std::unique_ptr<juce::ToggleButton> toggle;
    std::unique_ptr<juce::ComboBox> combo;
    juce::StringArray choices;
    bool invalid = false;
    int nameW = kNameW;
    int tagW = 0;   // set by the panel: widest tag text, never narrower than the Set password button
    juce::String tipText, placeholder;
    std::function<void(Row&)> onEdited;
    // Stage password block
    juce::Label state, name2, hint;
    juce::TextButton setButton{"Set password"}, removeButton{"Remove password"};
    std::function<void(const juce::String&)> onSetPassword;
    std::function<void()> onRemovePassword;
};

SettingsPanel::SettingsPanel(const HubLaunchArgs& running, const HubSettingsMeta& meta, Callbacks cb)
    : mRunning(running), mSaved(running), mEdit(running), mMeta(meta), mCb(std::move(cb)) {
    // What the FILE holds may differ from what we're running (CLI/env pins),
    // so re-read it for an honest "unsaved changes" baseline.
    mHaveFile = mMeta.loadedFromFile;
    if (mHaveFile) {
        HubLaunchArgs fileModel;   // defaults + file = exactly what a bare launch would use
        std::string e;
        if (hub_settings::load(mMeta.file, fileModel, e)) { hub_settings::applyDefaults(fileModel); mSaved = fileModel; }
    }

    mPathLabel.setFont(juce::Font(14.0f));
    mPathLabel.setColour(juce::Label::textColourId, pal::textDim);
    juce::String pathText;
    if (mMeta.file == juce::File()) {
        pathText = "Settings file is turned off, so settings cannot be saved.";
    } else {
        pathText << "Settings file: " << mMeta.file.getFullPathName();
        if (!mMeta.loadedFromFile && !mMeta.loadError.empty())
            pathText << "  (could not be read, using defaults: " << juce::String::fromUTF8(mMeta.loadError.c_str()) << ")";
    }
    mPathLabel.setText(pathText, juce::dontSendNotification);
    addAndMakeVisible(mPathLabel);

    mStatus.setFont(juce::Font(14.0f));
    mStatus.setColour(juce::Label::textColourId, pal::text);
    mStatus.setJustificationType(juce::Justification::centredLeft);
    mStatus.setMinimumHorizontalScale(1.0f);
    addAndMakeVisible(mStatus);
    mStatus.setWantsKeyboardFocus(true);   // screen readers can Tab to what the settings' state is

    styleButton(mResetButton,       pal::panelLight, pal::textDim);
    styleButton(mRevertButton,      pal::panelLight, pal::textDim);
    styleButton(mSaveButton,        pal::accentSoft, pal::text);
    styleButton(mSaveRestartButton, pal::accent,     pal::bg);
    mRevertButton.onClick = [this]() { controlsFromModel(mHaveFile ? mSaved : mRunning); refreshStatus("Reverted"); };
    mResetButton.onClick = [this]() {
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Reset to Defaults",
            "Put every setting back to its default? Your stage name and password stay. Nothing changes until you click Save.",
            "Reset", "Cancel", this, juce::ModalCallbackFunction::create([this](int ok) {
                if (ok) resetToDefaults();
            }));
    };
    mResetButton.setTooltip("Put every setting back to its default, keeping your stage name and password.");
    mRevertButton.setTooltip("Undo your edits and go back to the last saved settings.");
    mSaveButton.setTooltip("Save these settings. Some take effect after Restart Hub.");
    mSaveRestartButton.setTooltip("Save these settings and restart the hub. Players reconnect automatically.");
    mSaveButton.onClick = [this]() { doSave(); };
    mSaveRestartButton.onClick = [this]() {
        if (!doSave()) return;
        std::string err;
        if (!mCb.relaunch || !mCb.relaunch(err)) refreshStatus("Relaunch FAILED: " + juce::String(err));
        else refreshStatus("Relaunching hub process...");
    };
    addAndMakeVisible(mResetButton);
    addAndMakeVisible(mRevertButton);
    addAndMakeVisible(mSaveButton);
    addAndMakeVisible(mSaveRestartButton);

    mViewport.setViewedComponent(&mForm, false);
    mViewport.setWantsKeyboardFocus(false);   // screen readers: the fields inside are the stops, not the scrolling area
    mViewport.setScrollBarsShown(true, false);
    addAndMakeVisible(mViewport);

    buildRows();
    controlsFromModel(mEdit);
    refreshStatus();
}

SettingsPanel::~SettingsPanel() = default;

void SettingsPanel::buildRows() {
    for (auto& sp : kSpecs) {
        if (!sp.key) {
            auto l = std::make_unique<juce::Label>();
            l->setText(sp.label, juce::dontSendNotification);
            l->setFont(juce::Font(15.0f, juce::Font::bold));
            l->setColour(juce::Label::textColourId, pal::accent);
            mForm.addAndMakeVisible(*l);
            mSectionLabels.push_back(std::move(l));
            std::unique_ptr<juce::Label> h;
            if (sp.hint) {
                h = std::make_unique<juce::Label>();
                h->setText(juce::String::fromUTF8(sp.hint), juce::dontSendNotification);
                h->setFont(juce::Font(13.0f));
                h->setColour(juce::Label::textColourId, pal::textDim);
                h->setJustificationType(juce::Justification::topLeft);
                h->setMinimumHorizontalScale(1.0f);
                mForm.addAndMakeVisible(*h);
            }
            mSectionHints.push_back(std::move(h));
            continue;
        }
        const bool stagePw = sp.kind == 3 && std::string(sp.key) == "group_password";
        auto r = std::make_unique<Row>(sp.key, stagePw ? Row::StagePassword : (Row::Kind)(sp.kind == 3 ? 0 : sp.kind), sp.label, sp.choices, sp.hint);
        r->onEdited = [this](Row& row) { onRowEdited(row); };
        if (stagePw) {
            r->onSetPassword = [this](const juce::String& pw) {
                if (pw.trim().isEmpty()) { refreshStatus("Type a new password first."); return; }
                applyStagePassword(pw);
            };
            r->onRemovePassword = [this]() {
                juce::Component::SafePointer<SettingsPanel> self(this);   // outside the inner lambda (MSVC)
                juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Remove password",
                    "Remove the password? Anyone with the stage name can then join.", "Remove password", "Cancel", this,
                    juce::ModalCallbackFunction::create([self](int ok) {
                        if (ok && self) self->applyStagePassword({});
                    }));
            };
            const bool canSave = mMeta.file != juce::File();
            r->setButton.setEnabled(canSave);
            r->removeButton.setEnabled(canSave);
        }
        mForm.addAndMakeVisible(*r);
        mRows.push_back(std::move(r));
    }
    // The name column fits the longest label, so no label is ever shortened.
    int nameW = kNameW;
    for (auto& r : mRows) nameW = std::max(nameW, r->name.getFont().getStringWidth(r->name.getText()) + 14);
    // The tag column is as wide as the longest tag it can show; the editors get the rest
    int tagW = 0;
    for (auto& r : mRows) {
        for (const char* t : { "\xe2\x97\x8f relaunch \xc2\xb7 CLI \xc2\xb7 env", "\xe2\x97\x8f restart \xc2\xb7 CLI \xc2\xb7 env",
                               "\xe2\x97\x8f live \xc2\xb7 CLI \xc2\xb7 env", "invalid" })
            tagW = std::max(tagW, SbTextFit::labelWidth(r->tag, juce::String::fromUTF8(t)));
        if (r->kind == Row::StagePassword) tagW = std::max(tagW, hubButtonWidth(r->setButton, kRowH - 6) + 8);
    }
    for (auto& r : mRows) { r->nameW = nameW; r->tagW = tagW; }
}

void SettingsPanel::setDetectedAddress(const juce::String& address) {
    if (address == mDetectedAddress && mDetectedShown) return;
    mDetectedAddress = address;
    mDetectedShown = true;
    for (auto& r : mRows) {
        if (r->key != "public_address" || !r->editor) continue;
        r->placeholder = address.isNotEmpty() ? address + " (auto-detected)" : juce::String("Not detected, enter your address");
        r->editor->setTextToShowWhenEmpty(r->placeholder, pal::text.withAlpha(0.65f));
        r->resized();   // tooltip follows whether the text fits
        r->editor->repaint();
    }
}

// The genre list as the stage directory has it (the built-in one until it is known).
void SettingsPanel::setGenreChoices(const juce::String& commaList) {
    if (commaList == mGenreChoices) return;
    mGenreChoices = commaList;
    juce::StringArray list;
    list.addTokens(commaList, ",", "");
    list.removeEmptyStrings();
    for (auto& r : mRows) if (r->key == "stage_genre") r->setChoices(list);   // a stored genre the list does not have is kept
}

void SettingsPanel::resetToDefaults() {
    HubLaunchArgs d;
    d.groupName = mEdit.groupName;
    d.groupPassword = mEdit.groupPassword;
    hub_settings::applyDefaults(d);
    controlsFromModel(d);
    refreshStatus("Defaults restored. Click Save to keep them.");
}

void SettingsPanel::layoutForm() {
    const int w = std::max(200, mViewport.getWidth() - mViewport.getScrollBarThickness());
    const int colGap = 24;
    const int colW = (w - colGap) / 2;
    int y[2] = { 6, 6 };
    size_t si = 0, ri = 0;
    for (auto& sp : kSpecs) {
        const int x = (sp.col == 0) ? 0 : colW + colGap;
        if (!sp.key) {
            if (si < mSectionLabels.size()) {
                if (y[sp.col] > 6) y[sp.col] += 10;
                mSectionLabels[si]->setBounds(x, y[sp.col], colW, kSectionH);
                y[sp.col] += kSectionH + 2;
                if (si < mSectionHints.size() && mSectionHints[si]) {
                    auto& h = *mSectionHints[si];
                    // As many lines as the text needs in this column (word wrap needs some room to spare).
                    const int textW = h.getFont().getStringWidth(h.getText());
                    const int lines = textW + 12 <= colW ? 1 : juce::jlimit(2, 6, (int) std::ceil(textW * 1.1 / (double) std::max(1, colW - 12)));
                    const int hintH = 6 + 16 * lines;
                    h.setBounds(x, y[sp.col] - 4, colW, hintH);
                    y[sp.col] += hintH;
                }
            }
            ++si;
        } else {
            if (ri < mRows.size()) {
                mRows[ri]->setBounds(x, y[sp.col], colW, mRows[ri]->height());
                y[sp.col] += mRows[ri]->height();
            }
            ++ri;
        }
    }
    mForm.setSize(w, std::max(y[0], y[1]) + 8);
}

void SettingsPanel::resized() {
    auto b = getLocalBounds().reduced(14, 10);
    auto bottom = b.removeFromBottom(40);
    const int bh = bottom.getHeight();
    mSaveRestartButton.setBounds(bottom.removeFromRight(std::max(200, hubButtonWidth(mSaveRestartButton, bh))));
    bottom.removeFromRight(10);
    mSaveButton.setBounds(bottom.removeFromRight(std::max(110, hubButtonWidth(mSaveButton, bh))));
    bottom.removeFromRight(10);
    mRevertButton.setBounds(bottom.removeFromRight(std::max(110, hubButtonWidth(mRevertButton, bh))));
    bottom.removeFromRight(10);
    mResetButton.setBounds(bottom.removeFromRight(std::max(150, hubButtonWidth(mResetButton, bh))));
    bottom.removeFromRight(14);
    mStatus.setBounds(bottom);
    b.removeFromBottom(8);
    mPathLabel.setBounds(b.removeFromTop(24));
    b.removeFromTop(4);
    mViewport.setBounds(b);
    layoutForm();
    updateCutTips();
}

// Status and path lines: the whole text in the hover once it no longer fits on one line
void SettingsPanel::updateCutTips() {
    SbTextFit::tooltipIfCut(mStatus, mStatus.getText(), SbTextFit::labelWidth(mStatus));
    SbTextFit::tooltipIfCut(mPathLabel, mPathLabel.getText(), SbTextFit::labelWidth(mPathLabel));
}

void SettingsPanel::paint(juce::Graphics& g) {
    g.fillAll(pal::bg);
}

void SettingsPanel::controlsFromModel(const HubLaunchArgs& a) {
    mEdit = a;
    mInvalid.clear();
    for (auto& r : mRows) {
        r->setValue(hub_settings::getValueString(a, r->key));
        r->setInvalid(false);
    }
}

// Saves only the stage password (empty = none). The other edits on the form stay as they are.
void SettingsPanel::applyStagePassword(const juce::String& password) {
    const std::string pw = password.trim().toStdString();
    std::string err;
    if (!mCb.setStagePassword || !mCb.setStagePassword(pw, err)) {
        refreshStatus("Save FAILED: " + juce::String(err.empty() ? "no save handler" : err));
        return;
    }
    mEdit.groupPassword = pw;
    mSaved.groupPassword = pw;
    mHaveFile = true;
    for (auto& r : mRows) {
        if (r->kind != Row::StagePassword) continue;
        r->setValue(juce::String::fromUTF8(pw.c_str()));
        r->editor->clear();
        r->resized();   // the Remove button comes and goes
    }
    const bool pending = pw != mRunning.groupPassword;
    refreshStatus(juce::String(pw.empty() ? "Password removed." : "Password set.") + (pending ? " Applies after the hub restarts." : ""));
}

void SettingsPanel::onRowEdited(Row& r) {
    if (hub_settings::setValueFromString(mEdit, r.key, r.value())) {
        mInvalid.erase(r.key);
        r.setInvalid(false);
    } else {
        mInvalid.insert(r.key);
        r.setInvalid(true);
    }
    refreshStatus();
}

void SettingsPanel::refreshStatus(const juce::String& transient) {
    using hub_settings::Tier;
    const auto unsaved = hub_settings::diffKeys(mEdit, mSaved);
    const auto pending = hub_settings::diffKeys(mSaved, mRunning);   // saved but not yet effective
    int needRestart = 0, needRelaunch = 0;
    for (auto& k : pending) {
        switch (hub_settings::tierForKey(k)) {
        case Tier::Relaunch: ++needRelaunch; break;
        case Tier::Restart:  ++needRestart;  break;
        case Tier::Live:     break;
        }
    }

    // Per-row tag: tier + pin + "changed vs running" marker.
    for (auto& r : mRows) {
        juce::String t;
        juce::Colour c = pal::textDim;
        switch (hub_settings::tierForKey(r->key)) {
        case Tier::Live:     t = "live";     c = pal::green;  r->tag.setTooltip("Takes effect as soon as you save.");            break;
        case Tier::Restart:  t = "restart";  c = pal::yellow; r->tag.setTooltip("Takes effect after Restart Hub.");                 break;
        case Tier::Relaunch: t = "relaunch"; c = pal::orange; r->tag.setTooltip("Takes effect after Save & Restart hub.");          break;
        }
        const bool differs = hub_settings::getValueString(mEdit, r->key)
                          != hub_settings::getValueString(mRunning, r->key);
        if (differs) t = juce::String(juce::CharPointer_UTF8("\xe2\x97\x8f ")) + t;   // ● = differs from the running hub
        if (mMeta.cliKeys.count(r->key)) t += juce::String(juce::CharPointer_UTF8(" \xc2\xb7 CLI"));
        if (mMeta.envKeys.count(r->key)) t += juce::String(juce::CharPointer_UTF8(" \xc2\xb7 env"));
        if (r->invalid) { t = "invalid"; c = pal::red; }
        bool needed = false;   // the stage's place: both parts are needed at the next save
        if (r->key == "location_city" || r->key == "location_region") {
            std::string city, region;
            hub_settings::splitLocation(mEdit.location, city, region);
            needed = r->key == "location_city" ? city.empty() : (region.empty() || (!city.empty() && !hub_settings::locationProblem(mEdit).empty()));
            if (needed) { t = region.empty() || r->key == "location_city" ? "needed" : "two letters"; c = pal::red; }
        }
        r->tag.setText(t, juce::dontSendNotification);
        r->tag.setColour(juce::Label::textColourId, (differs || r->invalid || needed) ? c : pal::textDim);
        {   // Screen readers: the row's name, and a problem with its value
            const juce::String title = r->name.getText() + (r->invalid ? ", invalid" : needed ? ", " + t : juce::String());
            if (r->kind != Row::StagePassword)
                for (juce::Component* ctl : { (juce::Component*) r->editor.get(), (juce::Component*) r->toggle.get(), (juce::Component*) r->combo.get() })
                    if (ctl != nullptr) ctl->setTitle(title);
        }
    }

    juce::String s;
    if (transient.isNotEmpty()) s << transient << "   ";
    if (!mInvalid.empty()) s << (int)mInvalid.size() << " invalid field(s) — fix before saving.   ";
    if (mMeta.file == juce::File()) {
        s << "Settings cannot be saved in this mode.   ";
    } else if (!mHaveFile) {
        s << "Not saved yet. Click Save to keep these settings.   ";
    }
    if (!unsaved.empty()) s << (int)unsaved.size() << " unsaved change(s).   ";
    if (needRestart || needRelaunch) {
        s << "Saved but not live: ";
        if (needRestart)  s << needRestart << " need Restart Hub";
        if (needRestart && needRelaunch) s << ", ";
        if (needRelaunch) s << needRelaunch << " need Save & Restart (process relaunch)";
        s << ".   ";
    }
    if (mHaveFile && unsaved.empty() && !needRestart && !needRelaunch && mInvalid.empty())
        s << "Settings match the running hub.   ";
    if (!mMeta.cliKeys.empty()) {
        s << "Pinned by launch args this run: ";
        bool first = true;
        for (auto& k : mMeta.cliKeys) { if (!first) s << ", "; s << k; first = false; }
        s << " (Save & Restart drops them so the file applies).";
    }
    mStatus.setText(s, juce::dontSendNotification);
    updateCutTips();
    if (transient.isNotEmpty()) hubSay(this, transient);   // what Save, Revert or Reset just did

    const bool canSave = mInvalid.empty() && mMeta.file != juce::File();
    mSaveButton.setEnabled(canSave);
    mSaveRestartButton.setEnabled(canSave);
}

bool SettingsPanel::doSave() {
    if (!mInvalid.empty()) { refreshStatus("Fix the invalid field(s) first"); return false; }
    if (auto problem = hub_settings::validate(mEdit); !problem.empty()) {
        refreshStatus("Invalid: " + juce::String(problem));
        return false;
    }
    hub_settings::normaliseLocation(mEdit);
    if (auto problem = hub_settings::locationProblem(mEdit); !problem.empty()) {
        refreshStatus("Not saved: " + juce::String(problem) + " (Stage directory section)");
        return false;
    }
    if (auto problem = hub_settings::publicAddressProblem(mEdit.publicAddressHost); !problem.empty()) {
        refreshStatus("Not saved");
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Public address", juce::String(problem));
        return false;
    }
    std::string err;
    if (!mCb.save || !mCb.save(mEdit, err)) {
        refreshStatus("Save FAILED: " + juce::String(err.empty() ? "no save handler" : err));
        return false;
    }
    mSaved = mEdit;
    mHaveFile = true;
    // Live-tier fields are effective as of this save.
    for (auto& f : hub_settings::fields())
        if (f.tier == hub_settings::Tier::Live)
            hub_settings::setValueFromString(mRunning, f.key, hub_settings::getValueString(mEdit, f.key));
    refreshStatus("Saved " + hubClock12h(juce::Time::getCurrentTime()));
    return true;
}

// ─── HubContent ───────────────────────────────────────────────────────────────
HubContent::HubContent(SonobusHubServer* hub,
                       const HubLaunchArgs& running,
                       const HubSettingsMeta& meta,
                       SettingsPanel::Callbacks settingsCb,
                       std::function<void()> restartFn,
                       std::function<void()> quitFn,
                       std::function<void(const std::string&)> applyGroupFn,
                       std::function<void(bool)> applyHoldFn,
                       std::function<void(const std::string&, const std::string&)> applySessionFn)
    : mHub(hub), mRelaunchFn(settingsCb.relaunch), mRestartFn(std::move(restartFn)), mQuitFn(std::move(quitFn)),
      mSettings(running, meta, std::move(settingsCb)) {
    (void) applyHoldFn;   // unused: the hold has one policy
    // Status-page group field.
    mStatusPage.groupEditor.setText(juce::String(running.groupName), juce::dontSendNotification);
    styleButton(mStatusPage.groupApply, pal::accentSoft, pal::text);
    styleButton(mStatusPage.messageSend, pal::accentSoft, pal::text);
    mStatusPage.onSendMessage = [this](const juce::String& text) { if (mHub) mHub->sendGroupMessage(text.toStdString()); };
    mStatusPage.onApplyGroup = [fn = std::move(applyGroupFn)](const juce::String& g) { if (fn) fn(g.toStdString()); };
    // Recent sessions — selection drives the personnel table; Apply & Restart goes to the app.
    styleButton(mStatusPage.sessionApply, pal::accentSoft, pal::text);
    mStatusPage.sessionTable.onSelectionChanged = [this]() { mStatusPage.sessionPwEditor.clear(); refreshSessionDetail(); };
    // The X on a row — remove that session from the hub's list (hub_sessions.json) and redraw at once
    mStatusPage.sessionTable.onRemove = [this](const std::string& group) {
        if (!mHub) return;
        std::string err;
        if (!mHub->removeSession(group, err)) { std::cout << "[HUB-SESSION] remove '" << group << "' refused: " << err << "\n"; return; }
        mStatusPage.sessionTable.setRows(mHub->sessions(), mHub->snapshotForUI().groupName);
        mStatusPage.resized();
        refreshSessionDetail();
    };
    mStatusPage.recentTable.onRemove = [this](const std::string& user) {
        if (!mHub) return;
        const auto* sel = mStatusPage.sessionTable.selected();
        const std::string group = sel ? sel->group : mHub->snapshotForUI().groupName;
        std::string err;
        if (!mHub->removeSessionPlayer(group, user, err)) { std::cout << "[HUB-SESSION] remove player '" << user << "' refused: " << err << "\n"; return; }
        mStatusPage.sessionTable.setRows(mHub->sessions(), mHub->snapshotForUI().groupName);
        refreshSessionDetail();
    };
    mStatusPage.onApplySession = std::move(applySessionFn);
    // Players table right-click: remove the player and keep them out for as long as the host chose
    mStatusPage.peerTable.onKick = [this](const std::string& user, SonobusHubServer::RemovalKind keep) {
        if (!mHub) return;
        if (!mHub->kickPlayer(user, 60, keep))
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::InfoIcon, "Remove player",
                                                   juce::String::fromUTF8(user.c_str()) + " is no longer on the stage.");
        refreshSessionDetail();
    };
    // Previous players: Remove keeps a player out by name (the hub knows the last address), whether or not they are here
    mStatusPage.previousTable.onRemove = [this](const std::string& user) {
        juce::Component::SafePointer<HubContent> sp(this);   // outside the inner lambda (MSVC)
        hubAskRemoval(&mStatusPage, "Remove player", "Keep " + juce::String::fromUTF8(user.c_str()) + " out of the stage?",
            [sp, user](SonobusHubServer::RemovalKind keep) {
                if (!sp || !sp->mHub) return;
                sp->mHub->kickPlayer(user, 60, keep);   // here or gone: the name and the last address are kept out
                sp->refreshSessionDetail();
            });
    };
    mStatusPage.previousTable.onForget = [this](const std::string& user) {
        std::string err;
        if (mHub && !mHub->forgetPreviousPlayer(user, err)) std::cout << "[HUB-SESSION] forget '" << user << "' refused: " << err << "\n";
        refreshSessionDetail();
    };
    styleButton(mStatusPage.clearPrevious, pal::panelLight, pal::text);
    mStatusPage.clearPrevious.onClick = [this]() {
        juce::Component::SafePointer<HubContent> sp(this);   // outside the inner lambda (MSVC)
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Clear list",
            "Clear the previous players list? Everyone who is not connected leaves it. Removed players stay removed.", "Clear", "Cancel", &mStatusPage,
            juce::ModalCallbackFunction::create([sp](int r) {
                if (r != 1 || !sp || !sp->mHub) return;
                sp->mHub->clearPreviousPlayers();
                sp->refreshSessionDetail();
            }));
    };
    mStatusPage.previousTable.onAllowBack = [this](const std::string& user, const std::string& ip) {
        if (!mHub) return;
        mHub->allowBack(user, ip);
        refreshSessionDetail();
    };
    // Tab pages are members; the TabbedComponent does NOT own them (deleteComponentWhenNotNeeded=false).
    mTabs.setTabBarDepth(32);
    mTabs.setOutline(0);
    mTabs.setColour(juce::TabbedComponent::backgroundColourId, pal::bg);
    mTabs.setColour(juce::TabbedButtonBar::tabTextColourId, pal::textDim);
    mTabs.setColour(juce::TabbedButtonBar::frontTextColourId, pal::text);
    // Log tab + header tools + player locations (the Linux web page's surface, natively).
    mGeoEnabled = running.geoip;
    mLogFile = running.logFile.empty() ? juce::File() : juce::File(juce::String::fromUTF8(running.logFile.c_str()));
    mGeo.start();
    mLogPage = std::make_unique<LogView>(mLogFile, true, true);
    mLogPage->onViewLog = [this]() {
        if (!mLogWindow) mLogWindow = std::make_unique<LogWindow>(mLogFile);
        mLogWindow->setVisible(true); mLogWindow->toFront(true);
    };
    mStatusPage.header.setLocation(juce::String::fromUTF8(running.location.c_str()));
    styleButton(mStatusPage.copyLinkButton, pal::accentSoft, pal::text);
    styleButton(mStatusPage.portCheckButton, pal::panelLight, pal::text);
    mStatusPage.onCopyLink = [this]() { if (mHub) juce::SystemClipboard::copyTextToClipboard(juce::String::fromUTF8(SonobusHubWeb::joinLink(mHub->snapshotForUI()).c_str())); };
    // Per-session group link in the Recent sessions table (this hub's address/port + that session's group/password)
    mStatusPage.sessionTable.linkFor = [this](const SonobusHubServer::SessionRecord& sd) {
        if (!mHub) return std::string();
        const auto snap = mHub->snapshotForUI();
        return SonobusHubWeb::joinLinkFor(snap.publicAddressHost.empty() ? snap.advertisedPublicHost : snap.publicAddressHost, snap.aooServerPort, sd.group, sd.password);
    };
    mStatusPage.onRerunPortCheck = [this]() { if (mHub) mHub->requestPortCheck(); };
    mTabs.addTab("Status",   pal::panel, &mStatusPage, false);
    mTabs.addTab("Settings", pal::panel, &mSettings,   false);
    mTabs.addTab("Log",      pal::panel, mLogPage.get(), false);
    if (hub_settings::canManageOtherStages()) {   // a stage with its own folder manages no others
        mStagesPage = std::make_unique<OtherStagesPage>();
        mTabs.addTab("Other stages", pal::panel, mStagesPage.get(), false);
        mStageRead = std::make_unique<juce::ThreadPool>(1);
    }
    if (hub_settings::isStage()) {   // a stage's own window: back to the main hub's window
        mMainHubButton.setButtonText("Main hub");
        styleButton(mMainHubButton, pal::accentSoft, pal::text);
        mMainHubButton.setTooltip("Back to the main hub's window: its stages, players and settings");
        mMainHubButton.onClick = [this]() {
            std::string err;
            const juce::String tip = mMainHubButton.getTooltip();
            if (!hub_settings::showMainHub(err)) { mMainHubButton.setTooltip(juce::String::fromUTF8(err.c_str())); return; }
            // A request nobody took within 3 s: the main hub is not running
            juce::Component::SafePointer<HubContent> sp(this);
            juce::Timer::callAfterDelay(3000, [sp, tip]() {
                const juce::File show = hub_settings::stageMainFolder().getChildFile("SHOW");
                const bool left = show.existsAsFile();
                if (left) show.deleteFile();
                if (!sp) return;
                sp->mMainHubButton.setButtonText(left ? "Main hub is not running" : "Main hub");
                sp->resized();
                if (left) juce::Timer::callAfterDelay(4000, [sp]() { if (sp) { sp->mMainHubButton.setButtonText("Main hub"); sp->resized(); } });
            });
        };
        addAndMakeVisible(mMainHubButton);
    }
    mTabs.setCurrentTabIndex(0, false);
    addAndMakeVisible(mTabs);

    // Control buttons — SonoBus-aesthetic dark with teal accent on action.
    styleButton(mRestartButton, pal::accentSoft, pal::text);
    styleButton(mQuitButton,    pal::panelLight, pal::textDim);
    mRestartButton.onClick = [this]() {
        if (mRestartFn) mRestartFn();
    };
    mQuitButton.onClick = [this]() {
        if (mQuitFn) mQuitFn();
    };
    styleButton(mSupportButton, pal::panelLight, pal::text);
    mSupportButton.onClick = [this]() { saveLogsForSupport(); };
    mSupportButton.setTooltip("Saves a zip of this hub's logs (and its crash reports) to your Desktop, to send for support. No passwords inside.");
    mWebPort = running.webPassword.empty() ? 0 : running.webPort;
    addAndMakeVisible(mRestartButton);
    addAndMakeVisible(mQuitButton);
    addAndMakeVisible(mSupportButton);
    mRestartButton.setTooltip("Restart the hub. Players reconnect automatically.");
    mQuitButton.setTooltip("Stop hosting and quit the hub.");
    mStatusPage.copyLinkButton.setTooltip("Copy a link that opens this stage in SonoBus RP.");
    mStatusPage.linkLabel.setTooltip("The link players use to join this stage.");
    mStatusPage.portCheckButton.setTooltip("Test whether players outside your network can reach this hub.");
    addChildComponent(mUpdateBanner);
    addChildComponent(mPortAlert);
    mPortAlert.setColour(juce::Label::backgroundColourId, pal::red);
    mPortAlert.setColour(juce::Label::textColourId, juce::Colours::white);
    mPortAlert.setFont(juce::Font(16.0f, juce::Font::bold));
    mPortAlert.setJustificationType(juce::Justification::centred);
    mPortAlert.setMinimumHorizontalScale(0.6f);
    mPortAlert.setTooltip("Closed port: forward it in your router to this computer, or open it in your cloud firewall. The hub checks again every 5 minutes; Re-run port check tests at once. Unknown public address: the hub looks for it when it starts.");
    mUpdateBanner.onInstall = [this]() { startInstallUpdate(); };
    setTooltip("Total audio traffic through the hub right now.");
    auto& tabBar = mTabs.getTabbedButtonBar();
    tabBar.getTabButton(0)->setTooltip("Players, stage link and recent stages.");
    tabBar.getTabButton(1)->setTooltip("Hub settings.");
    tabBar.getTabButton(2)->setTooltip("Connection history and the hub log.");
    if (mStagesPage) tabBar.getTabButton(3)->setTooltip("Other stages this computer hosts, each with its own settings folder and ports.");
    // Screen readers: Tab reaches the tabs too (Ctrl+Tab also changes tab), the red bar can be read, and the window
    // starts on the Hub status list
    hubAccessTabs(mTabs);
    hubInstallFocusScroller();
    mStatusPage.peerView.setWantsKeyboardFocus(false);   // a scrolling area, not a stop of its own
    mPortAlert.setWantsKeyboardFocus(true);
    mUpdateBanner.setTitle("Update available");
    setWantsKeyboardFocus(false);
    juce::Timer::callAfterDelay(800, [sp = juce::Component::SafePointer<HubContent>(this)]() {
        if (sp && sp->isShowing() && !sp->hasKeyboardFocus(true) && sp->mStatusPage.statusList.isShowing())
            sp->mStatusPage.statusList.grabKeyboardFocus();
    });
    {   // test aid: SB_HUB_FOCUSWALK=<file> writes every Tab stop with what screen readers are told about it
        const juce::String walk = juce::SystemStats::getEnvironmentVariable("SB_HUB_FOCUSWALK", {});
        if (walk.isNotEmpty())
            juce::Timer::callAfterDelay(6000, [sp = juce::Component::SafePointer<HubContent>(this), walk]() {
                if (!sp) return;
                hubFocusWalk(*sp, sp->mTabs, juce::File(walk));
                sp->mTabs.setCurrentTabIndex(0, false);
                std::cout << "[HUB] test aid: focus walk written to " << walk << std::endl;
            });
    }

    setSize(1500, 800);  // 16 columns like the web page
    // A slow refresh is enough for human-readable stats: each one costs per-peer quantile computes + a full repaint
    // on the same machine whose scheduler headroom the hub audio path depends on. Rates are dt-based, so still exact.
    startTimer(2000);   // 2 s, like the web page's feel without its 1 Hz cost
    {   // test aid: window pictures (see mSnapDir)
        auto tap = [](const char* key) -> juce::String {
            if (const char* e = std::getenv(key); e && e[0]) return juce::String::fromUTF8(e);
            if (const char* tf = std::getenv("SB_TAPS_FILE"); tf && tf[0])
                for (const auto& line : juce::StringArray::fromLines(juce::File(juce::String::fromUTF8(tf)).loadFileAsString()))
                    if (line.trim().startsWith(juce::String(key) + "=")) return line.trim().fromFirstOccurrenceOf("=", false, false).trim();
            return {};
        };
        const juce::String dir = tap("SB_HUB_SNAPSHOT");
        if (dir.isNotEmpty() && juce::File::isAbsolutePath(dir)) {
            mSnapDir = juce::File(dir);
            for (const auto& w : juce::StringArray::fromTokens(tap("SB_HUB_SNAPSHOT_WIDTHS"), ",", "")) if (w.getIntValue() >= 600) mSnapWidths.push_back(w.getIntValue());
            std::cout << "[HUB] test aid: window pictures to " << dir << "\n";
            if (const juce::String act = tap("SB_HUB_SNAPSHOT_STAGEACT"); mStagesPage && act.isNotEmpty()) {   // one action in the Other stages list, with a picture at every change of its status text
                juce::Component::SafePointer<HubContent> sp(this);
                mStagesPage->onMessage = [sp](const juce::String& text) {
                    static int n = 0;
                    const int k = ++n;
                    std::cout << "[HUB] test aid: other stages status text " << k << ": \"" << text << "\"\n";
                    juce::MessageManager::callAsync([sp, k]() { if (sp) { const int t0 = sp->mTabs.getCurrentTabIndex(); sp->saveSnapshots("msg" + juce::String(k)); sp->mTabs.setCurrentTabIndex(t0, false); } });
                };
                juce::Timer::callAfterDelay(7000, [sp, act]() { if (sp && sp->mStagesPage) { sp->mTabs.setCurrentTabIndex(sp->mTabs.getNumTabs() - 1, false); sp->mStagesPage->testAct(act); } });
            }
            if (mStagesPage && tap("SB_HUB_SNAPSHOT_NEWSTAGE").isNotEmpty())   // the New stage question in the pictures too
                juce::Timer::callAfterDelay(4000, [sp = juce::Component::SafePointer<HubContent>(this)]() { if (sp && sp->mStagesPage) sp->mStagesPage->askNewStage(); });
        }
    }
    mUpdateCheck = std::make_unique<HubUpdateCheck>();   // One check at start
    mUpdateCheck->startThread();
}

bool HubContent::keyPressed(const juce::KeyPress& key) {
    return hubAccessKey(key, &mTabs, this);
}

HubContent::~HubContent() {
    stopTimer();
    mStageRead.reset();
    mSupportRun.reset();
    mUpdateCheck.reset();
    mLogWindow.reset();
    mTabs.clearTabs();   // the Log and Other stages pages are owned here, destroyed next
    mLogPage.reset();
    mStagesPage.reset();
    mGeo.stop();
}

namespace {
class HubUpdateRun : public juce::ThreadWithProgressWindow {
public:
    HubUpdateRun(HubUpdateZip z, std::function<void(juce::Result)> done)
        : juce::ThreadWithProgressWindow("Installing SonoBus RP Hub update", true, true), mZip(std::move(z)), mDone(std::move(done)) {
        launchThread(juce::Thread::Priority::low);
    }
    void run() override {
        setProgress(-1.0);
        auto r = hubInstallUpdate(mZip, [this](const juce::String& s) { setStatusMessage(s); return !threadShouldExit(); });
        juce::MessageManager::callAsync([this, r]() { mDone(r); });
    }
private:
    HubUpdateZip mZip;
    std::function<void(juce::Result)> mDone;
};
} // namespace

namespace {
// Builds the support zip on the Desktop, then reports on the message thread: the file, or what failed.
class HubSupportRun : public juce::Thread {
public:
    HubSupportRun(hub_support::Info info, std::function<void(juce::File, juce::String)> done)
        : juce::Thread("hub support zip"), mInfo(std::move(info)), mDone(std::move(done)) {
        mInfo.cancel = &mCancel;
        startThread(juce::Thread::Priority::low);
    }
    ~HubSupportRun() override { mCancel = true; stopThread(30000); }
    void run() override {
        const juce::File desktop = juce::File::getSpecialLocation(juce::File::userDesktopDirectory);
        const juce::File target = desktop.getChildFile(hub_support::zipFileName(mInfo.stageName));
        const juce::File part = desktop.getChildFile(target.getFileName() + ".part");
        juce::String problem;
        part.deleteFile();
        {
            juce::FileOutputStream out(part);
            std::string err;
            if (!out.openedOk()) problem = "the file could not be made on your Desktop (" + desktop.getFullPathName() + ").";
            else if (!hub_support::writeLogsZip(mInfo, out, err)) problem = juce::String::fromUTF8(err.c_str()) + ".";
            else if (out.getStatus().failed()) problem = "the file could not be written to your Desktop (is the disk full?).";
        }
        if (problem.isEmpty()) {
            target.deleteFile();
            if (!part.moveFileTo(target)) problem = "the file could not be put on your Desktop (" + target.getFullPathName() + ").";
        }
        if (problem.isNotEmpty()) part.deleteFile();
        if (mCancel) return;
        juce::MessageManager::callAsync([done = mDone, target, problem]() { done(target, problem); });
    }
private:
    hub_support::Info mInfo;
    std::function<void(juce::File, juce::String)> mDone;
    std::atomic<bool> mCancel { false };
};
} // namespace

void HubContent::saveLogsForSupport() {
    if (mSupportRun != nullptr && mSupportRun->isThreadRunning()) return;
    hub_support::Info info;
    info.stageName = mStatusPage.groupEditor.getText().toStdString();
    info.logFile = mLogFile;
    info.webPort = mWebPort;
    if (mHub != nullptr) {
        const auto s = mHub->snapshotForUI();
        if (!s.groupName.empty()) info.stageName = s.groupName;
        info.serverPort = s.aooServerPort;
        info.udpPort = s.localUdpPort;
        if (s.hubStartedAtMs > 0) info.uptimeSec = (juce::Time::currentTimeMillis() - s.hubStartedAtMs) / 1000;
    }
    mSupportButton.setEnabled(false);
    mSupportButton.setButtonText("Saving Logs...");
    juce::Component::SafePointer<HubContent> sp(this);   // outside the inner lambda (MSVC)
    mSupportRun = std::make_unique<HubSupportRun>(info, [sp](juce::File file, juce::String problem) {
        if (!sp) return;
        sp->mSupportButton.setButtonText("Save Logs for Support");
        sp->mSupportButton.setEnabled(true);
        if (problem.isNotEmpty()) {
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Logs not saved", "The logs could not be saved: " + problem, "OK", sp.getComponent());
            return;
        }
        file.revealToUser();
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::InfoIcon, "Logs saved",
            "Saved to your Desktop: " + file.getFileName() + ".\nSend this file to your SonoBus RP contact (drag it into a text or email).", "OK", sp.getComponent());
    });
}

void HubContent::startInstallUpdate() {
    if (!mUpdateCheck || mUpdateRun) return;
    const auto zip = mUpdateCheck->zip();
    if (zip.url.isEmpty()) return;
    juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Install Update",
        "Install SonoBus RP Hub " + mUpdateCheck->info().version + "?\n\nThe hub restarts, so every player drops and rejoins.",
        "Install", "Cancel", this,
        juce::ModalCallbackFunction::create([this, zip](int result) {
            if (result != 1) return;
            mUpdateFailure.clear();
            mUpdateRun = std::make_unique<HubUpdateRun>(zip, [this](juce::Result r) {
                mUpdateRun.reset();
                if (r.failed() && r.getErrorMessage() != "Cancelled") mUpdateFailure = "Update failed: " + r.getErrorMessage();
                std::string err;
                if (r.wasOk() && mRelaunchFn && mRelaunchFn(err)) return;
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Update not installed",
                    r.failed() ? r.getErrorMessage() + "\n\nThis hub keeps running."
                               : juce::String("The update is installed, but the hub could not restart: ") + juce::String(err) + "\n\nQuit and open the hub again.");
            });
        }));
}

void HubContent::paint(juce::Graphics& g) {
    g.fillAll(pal::bg);

    // Bandwidth strip, drawn in the control bar, left of the buttons.
    // (Bounds set in resized(). Painted here for live update without flicker.)
    auto controlBar = getLocalBounds().removeFromBottom(58);
    g.setColour(pal::panel);
    g.fillRect(controlBar);

    auto bwArea = controlBar.reduced(14, 10);
    bwArea.setRight(mSupportButton.getX() - 10);
    g.setColour(pal::accent);
    g.setFont(juce::Font(17.0f, juce::Font::bold));
    auto kbps = [](float bps) { return hubRateText(bps); };   // Bits, shared rule
    juce::String bwText;
    bwText << "IN  " << kbps(mInBytesPerSec)
           << "    OUT " << kbps(mOutBytesPerSec);
    g.drawText(bwText, bwArea, juce::Justification::centredLeft);
}

void HubContent::resized() {
    auto bounds = getLocalBounds();

    // Bottom control bar (58 px): bandwidth on the left, Restart + Quit on right.
    auto controlBar = bounds.removeFromBottom(58).reduced(14, 10);
    mQuitButton.setBounds(controlBar.removeFromRight(std::max(130, hubButtonWidth(mQuitButton, controlBar.getHeight()))));
    controlBar.removeFromRight(10);
    mRestartButton.setBounds(controlBar.removeFromRight(std::max(160, hubButtonWidth(mRestartButton, controlBar.getHeight()))));
    controlBar.removeFromRight(10);
    mSupportButton.setBounds(controlBar.removeFromRight(std::max(200, hubButtonWidth(mSupportButton, controlBar.getHeight(), { "Save Logs for Support", "Saving Logs..." }))));

    // Update banner on top while one is available, so it shows on every tab.
    if (mUpdateBanner.isVisible()) mUpdateBanner.setBounds(bounds.removeFromTop(UpdateBanner::kHeight));
    if (mPortAlert.isVisible()) mPortAlert.setBounds(bounds.removeFromTop(34));
    if (mMainHubButton.getParentComponent() != nullptr) {   // a stage's window: "<- Main hub" above the tabs, left
        auto row = bounds.removeFromTop(46).reduced(14, 7);
        mMainHubButton.setBounds(row.removeFromLeft(std::max(140, mMainHubButton.widthFor(row.getHeight()))));
    }
    // Tabs take everything above the control bar.
    mTabs.setBounds(bounds);
}

void HubContent::timerCallback() {
    if (!mHub) return;
    auto snap = mHub->snapshotForUI();

    // Derive per-second bandwidth from successive cumulative counters.
    int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const bool haveRate = mLastSampleMs > 0;
    if (haveRate) {
        int64_t dt = nowMs - mLastSampleMs;
        if (dt > 0) {
            mInBytesPerSec  = (float)((snap.bytesInTotal  - mLastBytesIn)  * 1000.0 / dt);
            mOutBytesPerSec = (float)((snap.bytesOutTotal - mLastBytesOut) * 1000.0 / dt);
        }
    }
    mLastBytesIn = snap.bytesInTotal;
    mLastBytesOut = snap.bytesOutTotal;
    mLastSampleMs = nowMs;

    // Per-player Up/Down from successive per-peer counters.
    {
        std::set<int32_t> seen;
        for (auto& p : snap.peers) {
            seen.insert(p.id);
            auto& prev = mPeerBytes[p.id];
            if (prev.sampleMs > 0 && prev.joinedAtMs == p.joinedAtMs && nowMs > prev.sampleMs
                && p.bytesIn >= prev.in && p.bytesOut >= prev.out) {
                const double dt = (double)(nowMs - prev.sampleMs);
                p.inBytesPerSec  = (float)((double)(p.bytesIn  - prev.in)  * 1000.0 / dt);
                p.outBytesPerSec = (float)((double)(p.bytesOut - prev.out) * 1000.0 / dt);
            }
            prev = { p.bytesIn, p.bytesOut, nowMs, p.joinedAtMs };
        }
        for (auto it = mPeerBytes.begin(); it != mPeerBytes.end();)
            it = seen.count(it->first) ? std::next(it) : mPeerBytes.erase(it);
    }

    for (auto& p : snap.peers) p.location = mGeo.locationFor(p.ipAddr, p.isLan, mGeoEnabled);   
    {   // The full link in the hover when the window is too narrow for it
        const auto link = juce::String::fromUTF8(SonobusHubWeb::joinLink(snap).c_str());
        auto& ll = mStatusPage.linkLabel;
        ll.setText(link, juce::dontSendNotification);
        const juce::String tip("The link players use to join this stage.");
        SbTextFit::tooltipIfCut(ll, tip + "\n" + link, SbTextFit::labelWidth(ll, link), tip);
    }
    mStatusPage.header.setOutRate(haveRate ? mOutBytesPerSec : -1.0f);   // before setSnapshot, which repaints
    mStatusPage.header.setSnapshot(snap);
    mSettings.setDetectedAddress(juce::String::fromUTF8(snap.advertisedPublicHost.c_str()));
    mSettings.setGenreChoices(juce::String::fromUTF8(hub_settings::stageGenreChoices().c_str()));
    if (mLogFile != juce::File() && ++mLogCheckTicks >= 600) {
        mLogCheckTicks = 0;
        if (mLogFile.getSize() >= 50 * 1024 * 1024) hub_settings::redirectLogFile(mLogFile.getFullPathName().toStdString());
    }
    if (mUpdateCheck) {
        const auto info = mUpdateCheck->info();
        const bool canInstall = info.available && mUpdateCheck->zip().url.isNotEmpty() && hubCanUpdateInPlace();
        mUpdateBanner.setInfo(info, SONOBUS_HUB_VERSION, canInstall, mUpdateFailure);
        if (mUpdateBanner.isVisible() != info.available) {
            mUpdateBanner.setVisible(info.available);
            resized();
            if (info.available) hubSay(this, "Update available: SonoBus RP Hub " + info.version + ". The Install button is at the top of the window.", false);
        }
    }
    const bool alert = snap.portCheckBlocked || snap.publicAddressUnknown;
    if (snap.publicAddressUnknown)
        mPortAlert.setText("Players outside your network cannot join: the hub could not find its public address. Check the internet connection, then press Restart.",
                           juce::dontSendNotification);
    else if (snap.portCheckBlocked)
        mPortAlert.setText("Players outside your network cannot join: " + juce::String(snap.portCheckFailed)
                           + " is closed." + (snap.stageListingState != 0 ? " The stage is not listed until the port check passes." : ""),
                           juce::dontSendNotification);
    if (mPortAlert.isVisible() != alert) {
        mPortAlert.setVisible(alert);
        resized();
        if (alert) hubSay(this, mPortAlert.getText(), false);   // screen readers hear the red bar when it appears
    }
    mStatusPage.peerTable.setHubFormat(snap.sampleRate, snap.blockSize);   
    {   // Re-layout when the player count (table height) or the table's measured width changes
        const int before = mStatusPage.peerTable.numRows(), beforeW = mStatusPage.peerTable.requiredWidth();
        mStatusPage.peerTable.setSnapshot(snap.peers);
        if (mStatusPage.peerTable.numRows() != before || mStatusPage.peerTable.requiredWidth() != beforeW) mStatusPage.resized();
    }
    // Heading: connected now, and distinct players since the hub started
    mStatusPage.peerLabel.setText(juce::String("  Players     ") + juce::String((int) snap.peers.size()) + " now" + juce::String::fromUTF8("  \xc2\xb7  ")
                                  + juce::String(mHub->playersSinceStart()) + " since hub start", juce::dontSendNotification);
    mStatusPage.setStageLocked(!snap.groupPassword.empty());
    mStatusPage.setPlayersHere((int) snap.peers.size());
    if (mStageRead && !mStageReadBusy && mStatusPage.isShowing()) {   // main hub: who is on the other stages, read off this thread
        mStageReadBusy = true;
        juce::Component::SafePointer<HubContent> sp(this);
        mStageRead->addJob([sp]() {
            auto list = std::make_shared<std::vector<hub_settings::OtherStage>>(hub_settings::otherStages());
            juce::MessageManager::callAsync([sp, list]() { if (sp) { sp->mStageReadBusy = false; sp->mStatusPage.setOtherStages(*list); } });
        });
    }
    // Recent sessions (newest first) + the selected/current session's personnel
    {   // The sessions table is sized to its rows — re-layout when the count changes
        const int before = mStatusPage.sessionTable.numRows();
        mStatusPage.sessionTable.setRows(mHub->sessions(), snap.groupName);
        if (mStatusPage.sessionTable.numRows() != before) mStatusPage.resized();
    }
    refreshSessionDetail();
    repaint();  // for bandwidth strip
    if (mSnapDir != juce::File() && (++mSnapTicks % 5) == 0) saveSnapshots();
}

// Test aid: the window's own picture, every tab at each chosen width, then the window as it was.
void HubContent::saveSnapshots(const juce::String& tag) {
    auto* top = getTopLevelComponent();
    if (top == nullptr || !mSnapDir.createDirectory()) return;
    const int w0 = top->getWidth(), h0 = top->getHeight(), tab0 = mTabs.getCurrentTabIndex();
    std::vector<int> widths = mSnapWidths;
    if (widths.empty()) widths.push_back(w0);
    for (const int w : widths) {
        if (top->getWidth() != w) top->setSize(w, h0);
        for (int t = 0; t < mTabs.getNumTabs(); ++t) {
            if (mTabs.getTabNames()[t] == "Settings" || mTabs.getTabNames()[t] == "Log") continue;   // passwords and addresses stay out of pictures
            mTabs.setCurrentTabIndex(t, false);
            const auto img = createComponentSnapshot(getLocalBounds(), true, 1.0f);
            const juce::File f = mSnapDir.getChildFile("hub-" + juce::String(w) + "-" + mTabs.getTabNames()[t].removeCharacters(" ").toLowerCase() + (tag.isEmpty() ? juce::String() : "-" + tag) + ".png");
            juce::FileOutputStream out(f);
            if (out.openedOk()) { out.setPosition(0); out.truncate(); juce::PNGImageFormat().writeImageToStream(img, out); }
        }
    }
    mTabs.setCurrentTabIndex(tab0, false);
    if (top->getWidth() != w0) top->setSize(w0, h0);
    if (!mSnapHeadingsLogged) {   // each section heading's hover text, and what the pointer would find on the heading
        mSnapHeadingsLogged = true;
        std::vector<juce::Label*> heads = { &mStatusPage.peerLabel, &mStatusPage.sessionsLabel, &mStatusPage.recentLabel };
        if (mStagesPage) heads.push_back(&mStagesPage->heading());
        for (int t = 0; t < mTabs.getNumTabs(); ++t) {
            mTabs.setCurrentTabIndex(t, false);
            for (auto* l : heads) {
                if (!l->isShowing()) continue;
                auto* parent = l->getParentComponent();
                auto* at = parent != nullptr ? parent->getComponentAt(l->getBounds().getCentre()) : nullptr;
                auto* client = dynamic_cast<juce::TooltipClient*>(at);
                const juce::String found = client != nullptr ? client->getTooltip() : juce::String();
                std::cout << "[HUB] test aid: heading '" << l->getText().trim().upToFirstOccurrenceOf("   ", false, false) << "' " << l->getWidth() << "x" << l->getHeight()
                          << " hover text " << l->getTooltip().length() << " chars; the pointer on it finds " << (at == l ? "the heading" : at == nullptr ? "NOTHING" : typeid(*at).name())
                          << ", text " << (found == l->getTooltip() && found.isNotEmpty() ? "the same" : "DIFFERENT or empty") << ": \"" << found.substring(0, 60) << "...\"\n";
            }
        }
        mTabs.setCurrentTabIndex(tab0, false);
        std::cout << "[HUB] test aid: tooltip window " << (mTooltips.getParentComponent() == nullptr ? "present (desktop-wide, 500 ms)" : "present (inside a component)") << "\n";
    }
    if (auto* modal = juce::Component::getCurrentlyModalComponent()) {   // an open question
        const auto img = modal->createComponentSnapshot(modal->getLocalBounds(), true, 1.0f);
        juce::FileOutputStream out(mSnapDir.getChildFile("hub-question.png"));
        if (out.openedOk()) { out.setPosition(0); out.truncate(); juce::PNGImageFormat().writeImageToStream(img, out); }
    }
}

// The personnel table shows the SELECTED session's players (newest first) — or, with nothing
// selected, the current session's — with locations from the same resolver as the live table; the password field and
// Apply & Restart are enabled only with a selection.
void HubContent::refreshSessionDetail() {
    if (!mHub) return;
    const auto* sel = mStatusPage.sessionTable.selected();
    std::vector<SonobusHubServer::RecentPlayer> rows;
    std::vector<SonobusHubServer::PreviousRow> all;
    if (sel) rows.assign(sel->players.rbegin(), sel->players.rend());
    else all = mHub->previousRows();   // no stage selected: the removed players, then everyone who joined, with Remove
    for (auto& r : rows) r.location = mGeo.locationFor(r.ip, r.lan, mGeoEnabled);
    for (auto& r : all) if (r.player.joins > 0) r.player.location = mGeo.locationFor(r.player.ip, r.player.lan, mGeoEnabled);
    const int n = (int) (sel ? rows.size() : all.size());
    if (sel) mStatusPage.recentTable.setRows(std::move(rows));
    else mStatusPage.previousTable.setRows(std::move(all));
    const bool modeChanged = mStatusPage.previousTable.isVisible() != (sel == nullptr);
    mStatusPage.recentTable.setVisible(sel != nullptr);
    mStatusPage.previousTable.setVisible(sel == nullptr);
    if (modeChanged) mStatusPage.resized();
    mStatusPage.recentLabel.setText(sel ? "  Players seen on \"" + juce::String::fromUTF8(sel->group.c_str()) + "\""
                                        : "  Previous players     " + juce::String(n), juce::dontSendNotification);
    mStatusPage.clearPrevious.setVisible(sel == nullptr && mStatusPage.previousTable.anyGone());
    mStatusPage.recentLabel.setTooltip(sel ? "The distinct players seen on the selected stage (from the hub's own join/leave events), newest first"
                                           : "Everyone who joined this hub, newest first (the last 1000). Removed players stay at the top until you allow them back. Remove keeps a player out, like Kick; the X takes a name off this list. Click a stage above to see only its players.");
    mStatusPage.sessionApply.setEnabled(sel != nullptr);
    mStatusPage.sessionPwEditor.setEnabled(sel != nullptr);
    {   // Prefill only when the SELECTION changes
        const std::string g = sel ? sel->group : std::string();
        if (g != mPwPrefillGroup) {
            mStatusPage.sessionPwEditor.setText(sel ? juce::String::fromUTF8(sel->password.c_str()) : juce::String(), juce::dontSendNotification);
            mPwPrefillGroup = g;
        }
    }
    mStatusPage.sessionPwEditor.setTextToShowWhenEmpty(!sel ? "select a stage" : "(no password)", pal::textDim);
}

// ─── Background stages (Mac and Windows) ──────────────────────────────────────
// A stage with its own settings folder (an "other stage") runs in the background: no window at start (on a Mac no
// Dock icon either). The main hub's "Open" writes SHOW into the stage's folder; the window then shows until it is
// closed, and the stage keeps running. The main hub (default folder) keeps its window.
#if JUCE_MAC
extern "C" void* objc_getClass(const char*);
extern "C" void* sel_registerName(const char*);
extern "C" void* objc_msgSend(void*, void*, ...);
#endif
namespace {
bool g_backgroundStage = false;
#if JUCE_MAC
void setActivationPolicyRaw(long policy, bool activate) {
    void* app = ((void* (*)(void*, void*)) objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    ((void (*)(void*, void*, long)) objc_msgSend)(app, sel_registerName("setActivationPolicy:"), policy);   // 0 regular, 1 accessory
    if (activate) ((void (*)(void*, void*, char)) objc_msgSend)(app, sel_registerName("activateIgnoringOtherApps:"), 1);
}
#endif
}

// ─── HubMainWindow ────────────────────────────────────────────────────────────
HubMainWindow::HubMainWindow(const juce::String& title,
                             SonobusHubServer* hub,
                             const HubLaunchArgs& running,
                             const HubSettingsMeta& meta,
                             SettingsPanel::Callbacks settingsCb,
                             std::function<void()> restartFn,
                             std::function<void()> quitFn,
                             std::function<void(const std::string&)> applyGroupFn,
                             std::function<void(bool)> applyHoldFn,
                             std::function<void(const std::string&, const std::string&)> applySessionFn)   
    : juce::DocumentWindow(title,
                           pal::bg,
                           juce::DocumentWindow::minimiseButton | juce::DocumentWindow::closeButton)
{
    setUsingNativeTitleBar(true);
    setResizable(true, true);
    setResizeLimits(1180, 760, 8000, 8000);   // lower, the sessions strip would overlap the password row
    setContentOwned(new HubContent(hub, running, meta, std::move(settingsCb),
                                   std::move(restartFn), std::move(quitFn), std::move(applyGroupFn), std::move(applyHoldFn), std::move(applySessionFn)), true);
    {   // Wide enough for the whole Players table, never wider than the main display
        const auto* disp = juce::Desktop::getInstance().getDisplays().getPrimaryDisplay();
        const int avail = disp != nullptr ? disp->userArea.getWidth() - 40 : 1820;
        const int availH = disp != nullptr ? disp->userArea.getHeight() - 60 : 900;
        centreWithSize(std::max(1180, std::min(1820, avail)), std::max(760, std::min(900, availH)));   // room for the status lines and the table
    }
    if (!g_backgroundStage) {
        setVisible(true);
        toFront(true);
    }
}

void HubMainWindow::closeButtonPressed() {
    if (g_backgroundStage) { setVisible(false); return; }   // a background stage keeps running without its window
#if JUCE_WINDOWS
    if (auto* app = dynamic_cast<HubJuceApp*>(juce::JUCEApplication::getInstance())) { app->userRequestedStop(); return; }
#endif
    juce::JUCEApplication::getInstance()->systemRequestedQuit();
}

#if JUCE_WINDOWS
static const char* const kThisComputer = "this computer";
#else
static const char* const kThisComputer = "this Mac";
#endif

// ─── HubJuceApp ───────────────────────────────────────────────────────────────
HubJuceApp::HubJuceApp(const HubLaunchArgs& args, const HubSettingsMeta& meta, std::vector<std::string> argv)
    : mArgs(args), mMeta(meta), mArgv(std::move(argv)) {}

#if JUCE_MAC
extern "C" void* objc_getClass(const char*);
extern "C" void* sel_registerName(const char*);
extern "C" void* objc_msgSend(void*, void*, ...);
static void forceRegularActivationPolicy() {
    // When launched outside Finder (CLI, nohup, etc.), AppKit may keep
    // the process as NSApplicationActivationPolicyProhibited so the
    // window never appears in the Dock / AX tree even though JUCE thinks
    // it's visible. Force the regular foreground policy explicitly.
    void* NSApp_cls = objc_getClass("NSApplication");
    void* sharedSel = sel_registerName("sharedApplication");
    void* app = objc_msgSend(NSApp_cls, sharedSel);
    void* setPolicySel = sel_registerName("setActivationPolicy:");
    // NSApplicationActivationPolicyRegular = 0
    typedef void (*SetPolicyFn)(void*, void*, long);
    ((SetPolicyFn)objc_msgSend)(app, setPolicySel, 0);
    void* activateSel = sel_registerName("activateIgnoringOtherApps:");
    typedef void (*ActivateFn)(void*, void*, char);
    ((ActivateFn)objc_msgSend)(app, activateSel, 1);
}
#endif

#if JUCE_WINDOWS
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
// The Windows counterpart of the Mac's App Nap opt-out, plus the window thread's place below the audio threads.
static void windowsGuiSetup() {
    FreeConsole();   // the window needs no console (the log goes to hub.log); a console left attached would stay open
    // The window's thread stays below the hub's time-critical threads (and a player's audio thread on this PC),
    // also when Windows would boost it for input or painting.
    const BOOL pr = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const BOOL nb = SetThreadPriorityBoost(GetCurrentThread(), TRUE);
    // A minimised or covered window must not slow the process down or coarsen its timer (power throttling).
    auto optOut = [](ULONG what) {
        PROCESS_POWER_THROTTLING_STATE st;
        memset(&st, 0, sizeof(st));
        st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        st.ControlMask = what;
        st.StateMask = 0;
        return SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof(st)) != 0;
    };
    const bool speed = optOut(PROCESS_POWER_THROTTLING_EXECUTION_SPEED);
    const bool timer = optOut(PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION);   // Windows 11; refused on Windows 10
    std::cout << "[HUB] window thread: priority " << (pr ? "below normal" : "unchanged") << ", boost " << (nb ? "off" : "on")
              << "; power throttling off: speed " << (speed ? "yes" : "no") << ", timer " << (timer ? "yes" : "no") << "\n";
}

#endif

// The Stop file (Windows) and the main hub's Stop (other stages) write QUIT into the data folder; looked for once
// a second on the message thread.
namespace {
class QuitFileWatch : public juce::Timer {
public:
    QuitFileWatch(std::function<void()> fn, std::function<void(const juce::String&)> showFn = {}) : mFn(std::move(fn)), mShowFn(std::move(showFn)) { mFile.deleteFile(); mShow.deleteFile(); startTimer(1000); }
    void timerCallback() override {
        if (mShowFn && mShow.existsAsFile()) {
            const juce::String tab = mShow.loadFileAsString().trim();   // "settings", "stages" (a stage's Main hub button) or the Status tab
            mShow.deleteFile();
            std::cout << "[HUB] SHOW file found, bringing the window forward (" << tab << ")\n";
            mShowFn(tab);
        }
        if (!mFile.existsAsFile()) return;
        mFile.deleteFile();
        stopTimer();
        std::cout << "[HUB] QUIT file found, shutting down...\n";
        mFn();
    }
private:
    juce::File mFile = hub_settings::dataDir().getChildFile("QUIT");
    juce::File mShow = hub_settings::dataDir().getChildFile("SHOW");
    std::function<void()> mFn;
    std::function<void(const juce::String&)> mShowFn;
};
}

void HubJuceApp::initialise(const juce::String&) {
    // Text that does not fit elides instead of compressing the glyphs
    juce::Font::setDefaultMinimumHorizontalScaleFactor(1.0f);
    const bool firstLaunch = !mMeta.loadedFromFile && mMeta.loadError.empty()
                             && mMeta.file != juce::File() && mMeta.cliKeys.count("group") == 0;
    g_backgroundStage = hub_settings::isStage() && !firstLaunch;
#if JUCE_MAC
    if (g_backgroundStage) { setActivationPolicyRaw(1, false); std::cout << "[HUB] own settings folder: runs in the background (no Dock icon, no window; the main hub's Other stages tab opens it)\n"; }
    else forceRegularActivationPolicy();
#endif
#if JUCE_WINDOWS
    windowsGuiSetup();
    if (g_backgroundStage) std::cout << "[HUB] own settings folder: runs in the background (no window; the main hub's Other stages tab opens it)\n";
#endif
    // SHOW: a stage's window for the main hub's Open, the main hub's window for a stage's Main hub button
    mQuitWatch = std::make_unique<QuitFileWatch>([this]() { quit(); }, [this](const juce::String& tab) {
        if (!mWindow) return;
        if (auto* content = dynamic_cast<HubContent*>(mWindow->getContentComponent()))
            content->showTab(tab == "settings" ? "Settings" : tab == "stages" ? "Other stages" : "Status");
       #if JUCE_MAC
        setActivationPolicyRaw(g_backgroundStage ? 1 : 0, true);   // a background stage stays out of the Dock
       #endif
        if (mWindow->isMinimised()) mWindow->setMinimised(false);
        mWindow->setVisible(true);
        mWindow->toFront(true);
    });
    if (firstLaunch) askFirstLaunch();
    else startHubAndWindow();
}

// Nothing is hosted until the operator has named the group.
void HubJuceApp::askFirstLaunch() {
    auto* w = new juce::AlertWindow("Welcome to SonoBus RP Hub",
                                    "Choose a stage name. Players use it to join this hub.\n\n"
                                    "Web page password: protects the hub's web page (players list, settings). "
                                    "Leave empty to turn the web page off.",
                                    juce::MessageBoxIconType::NoIcon);
    const bool askWeb = mMeta.cliKeys.count("web_password") == 0 && mMeta.cliKeys.count("web_port") == 0;
    w->addTextEditor("group", "", "Stage name");
    w->addTextEditor("password", "", "Password (optional)");
    if (askWeb) w->addTextEditor("webpw", "", "Web page password (empty = web page off)", '*');
    w->addButton("Start Hub", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Quit", 0);
    juce::Process::makeForegroundProcess();
    w->enterModalState(true, juce::ModalCallbackFunction::create([this, w, askWeb](int result) {
        if (result == 0) { quit(); return; }
        const auto group = w->getTextEditorContents("group").trim();
        if (group.isEmpty()) { askFirstLaunch(); return; }
        mArgs.groupName = group.toStdString();
        mArgs.groupPassword = w->getTextEditorContents("password").toStdString();
        if (askWeb) {
            mArgs.webPassword = w->getTextEditorContents("webpw").toStdString();
            mArgs.webPort = mArgs.webPassword.empty() ? 0 : (mArgs.webPort > 0 ? mArgs.webPort : 18080);
        }
        std::string err;
        if (hub_settings::save(mMeta.file, mArgs, err)) mMeta.loadedFromFile = true;
        else std::cerr << "[HUB] first-launch settings save FAILED: " << err << "\n";
        startHubAndWindow();
    }), true);
}

void HubJuceApp::startHubAndWindow() {
    std::string serverHost;
    int serverPort = 0;
    hub_settings::resolveServerEndpoint(mArgs, serverHost, serverPort);

    std::cout << "=== SonoBus RP Hub Server (GUI) ===\n"
              << "Server: " << serverHost << ":" << serverPort << "\n"
              << "User:   " << mArgs.userName << "\n"
              << "Group:  " << mArgs.groupName << "\n"
              << "Audio:  " << mArgs.sampleRate << " Hz, " << mArgs.blockSize << " samples, "
              << mArgs.channels << " ch\n"
              << "Codec:  " << (mArgs.useOpus
                                  ? std::string("Opus ") + std::to_string(mArgs.opusBitrate / 1000)
                                        + " kbps/ch"
                                  : std::string("PCM 16-bit"))
              << "\n"
              << "Local:  " << (mArgs.localServer
                                  ? std::string("Built-in AOO server on port ")
                                        + std::to_string(mArgs.localServerPort)
                                  : std::string("External server"))
              << "\n"
              << "=====================================\n";

    mHub = std::make_unique<SonobusHubServer>();
    hub_settings::applyToHub(*mHub, mArgs);   // One shared setter path
    if (mMeta.file != juce::File()) mHub->setSessionsFile(mMeta.file.getSiblingFile("hub_sessions.json").getFullPathName().toStdString());   // Recent sessions (+ their players) persist next to hub_settings.json
    if (mMeta.file != juce::File()) mHub->setRemovedPlayersFile(mMeta.file.getSiblingFile("hub_removed_players.json").getFullPathName().toStdString());   // permanent removals, next to the settings
    if (mMeta.file != juce::File()) mHub->setPlayerHistoryFile(mMeta.file.getSiblingFile("hub_players.json").getFullPathName().toStdString());   // previous players (last 1000)

    if (!mHub->start(serverHost, serverPort, mArgs.userName, mArgs.groupName, mArgs.groupPassword,
                     mArgs.udpPort, mArgs.sampleRate, mArgs.blockSize, mArgs.channels)) {
        std::cerr << "[HUB] Failed to start hub server.\n";
        // Still show the window so the operator sees the log error.
        mStartFailed = true;
    }
    makeWindow();
    installAppMenu();   // About SonoBus RP Hub
    startWeb();   // After makeWindow so the page shares the window's geo resolver
    startStageDirectory();

    if (mStartFailed) {
        // Most likely a player launched before the hub on the same Mac (err 48).
        // Say it on screen, with the most likely cause, not only in the log.
        const std::string why = mHub ? mHub->startError() : std::string();
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::WarningIcon, "Hub failed to start",
            (why.empty() ? juce::String("The hub could not start. The log names the cause.") : juce::String::fromUTF8(why.c_str()))
                + "\n\nMost likely another SonoBus RP Hub (or an older hub) is already running on "
                + juce::String(kThisComputer) + ". Quit it, then press Restart.");
    }
}

void HubJuceApp::doRestart() {
    // Tear down + bring back the SonobusHubServer with the stored launch
    // args. Posted to the message thread so we don't tear the hub down
    // inside the button-click stack frame.
    juce::MessageManager::callAsync([this]() {
        // One restart at a time. A second click made while the first one runs is delivered right after it.
        if (mRestartQueued || juce::Time::currentTimeMillis() - mRestartDoneAtMs < 3000) {
            std::cout << "[HUB] GUI: Restart already running; second request ignored.\n";
            return;
        }
        mRestartQueued = true;
        std::cout << "[HUB] GUI: Restart requested.\n";
        mWeb.reset();   // References the hub we are about to replace
        if (mStageDirectory) { mStageDirectory->setLeaveOnStop(false); mStageDirectory.reset(); }   // the stage stays listed across a restart
        if (mHub) mHub->stop();
        // Recreate from scratch so atomic counters / state reset cleanly.
        // mArgs may have been updated by a Settings-tab Save, so this also
        // applies every Restart-tier setting (not the SB_AOO_* env ones —
        // those are process statics in sink.cpp; they need Save & Restart).
        mHub = std::make_unique<SonobusHubServer>();
        hub_settings::applyToHub(*mHub, mArgs);
        if (mMeta.file != juce::File()) mHub->setSessionsFile(mMeta.file.getSiblingFile("hub_sessions.json").getFullPathName().toStdString());   // Recent sessions
        if (mMeta.file != juce::File()) mHub->setRemovedPlayersFile(mMeta.file.getSiblingFile("hub_removed_players.json").getFullPathName().toStdString());   // permanent removals, next to the settings
        if (mMeta.file != juce::File()) mHub->setPlayerHistoryFile(mMeta.file.getSiblingFile("hub_players.json").getFullPathName().toStdString());   // previous players (last 1000)
        std::string serverHost;
        int serverPort = 0;
        hub_settings::resolveServerEndpoint(mArgs, serverHost, serverPort);
        if (!mHub->start(serverHost, serverPort, mArgs.userName, mArgs.groupName,
                         mArgs.groupPassword, mArgs.udpPort, mArgs.sampleRate,
                         mArgs.blockSize, mArgs.channels)) {
            std::cerr << "[HUB] GUI: Restart failed to bring server back up.\n";
            const std::string why = mHub->startError();
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Hub failed to start",
                (why.empty() ? juce::String("The hub could not start. The log names the cause.") : juce::String::fromUTF8(why.c_str()))
                    + "\n\nQuit any other SonoBus RP Hub on " + juce::String(kThisComputer) + ", then press Restart.");
        } else {
            std::cout << "[HUB] GUI: Restart complete.\n";
        }
        // Recreate the window pointed at the new hub instance.
        // Window FIRST, then the web server (see below)
        mWindow.reset();
        makeWindow();
        startWeb();   // After the new window: the page binds to that window's geo resolver
        startStageDirectory();
        mRestartQueued = false;
        mRestartDoneAtMs = juce::Time::currentTimeMillis();
    });
}

void HubJuceApp::makeWindow() {
    auto restartFn = [this]() { doRestart(); };
    auto quitFn = [this]() { userRequestedStop(); };
    SettingsPanel::Callbacks cb;
    cb.save = [this](const HubLaunchArgs& a, std::string& err) { return applySavedSettings(a, err); };
    cb.relaunch = [this](std::string& err) { return doRelaunch(err); };
    cb.setStagePassword = [this](const std::string& pw, std::string& err) {
        if (!hub_settings::saveStagePassword(mMeta.file, mArgs, pw, err)) {
            std::cerr << "[HUB] GUI: stage password save FAILED: " << err << "\n";
            return false;
        }
        mMeta.loadedFromFile = true;
        std::cout << "[HUB] GUI: stage password " << (mArgs.groupPassword.empty() ? "removed" : "set") << " (applies after the hub restarts)\n";
        return true;
    };
    auto applyGroupFn = [this](const std::string& g) { applyGroupAndRestart(g); };
    auto applyHoldFn = [this](bool print) { applyHoldMode(print); };
    auto applySessionFn = [this](const std::string& g, const std::string& pw) { applySessionAndRestart(g, pw); };   
    juce::String title("SonoBus RP Hub");
   #if JUCE_MAC
    {   // A renamed copy of the app (a second stage on the same Mac) keeps its own name in the title
        const auto bundle = juce::File::getSpecialLocation(juce::File::currentApplicationFile).getFileNameWithoutExtension();
        if (bundle.startsWith(title)) title = bundle;
    }
   #endif
    if (!mArgs.groupName.empty())   // Which stage this window serves; one of a main hub's other stages says so
        title << (hub_settings::isStage() ? " (other stage): " : ": ") << juce::String::fromUTF8(mArgs.groupName.c_str())
              << (mArgs.groupPassword.empty() ? juce::String() : juce::String::fromUTF8("\xc2\xa0\xf0\x9f\x94\x92"));   // padlock: the title bar is drawn by the system
    mWindow = std::make_unique<HubMainWindow>(
        title, mHub.get(), mArgs, mMeta, std::move(cb), restartFn, quitFn, applyGroupFn, applyHoldFn, applySessionFn);
#if JUCE_WINDOWS
    mWindow->setIcon(juce::ImageCache::getFromMemory(HubBinaryData::sonobus_hub_icon_mac_256_png, HubBinaryData::sonobus_hub_icon_mac_256_pngSize));
    attachWindowMenu();
#endif
}

// Close button and Quit. Windows asks first while players are on the stage; the Mac quits at once.
void HubJuceApp::userRequestedStop() {
#if JUCE_WINDOWS
    if (mHub && mHub->getNumConnectedPeers() > 0) {
        if (mStopAsked) return;
        mStopAsked = true;
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Stop the hub?",
            "Stop the hub? Players on the stage will be disconnected.", "Stop", "Cancel", nullptr,
            juce::ModalCallbackFunction::create([this](int result) {
                mStopAsked = false;
                if (result == 1) { hub_settings::stageQuitByOperator(); quit(); }
            }));
        return;
    }
#endif
    hub_settings::stageQuitByOperator();   // a stage quit in its own window stays stopped
    quit();
}

void HubJuceApp::anotherInstanceStarted(const juce::String&) {
#if JUCE_WINDOWS
    if (!mWindow) return;
    if (mWindow->isMinimised()) mWindow->setMinimised(false);
    mWindow->toFront(true);
#endif
}

// ─── "About SonoBus RP Hub" in the application menu ──────────────────
namespace {
// Third-party notices: inside the bundle on a Mac, next to the program on Windows.
juce::File noticesFile() {
#if JUCE_MAC
    return juce::File::getSpecialLocation(juce::File::currentApplicationFile).getChildFile("Contents/Resources/LICENSES-HUB.txt");
#else
    return juce::File::getSpecialLocation(juce::File::currentExecutableFile).getSiblingFile("LICENSES-HUB.txt");
#endif
}
juce::String noticesPath() {
#if JUCE_MAC
    return "Contents/Resources/LICENSES-HUB.txt";
#else
    return "LICENSES-HUB.txt next to sonobus-rp-hub.exe";
#endif
}

class HubAboutComponent : public juce::Component {
public:
    HubAboutComponent() {
        info = SonobusPlusVersion::get();
        logo = juce::ImageCache::getFromMemory(HubBinaryData::sonobus_hub_icon_mac_256_png,
                                               HubBinaryData::sonobus_hub_icon_mac_256_pngSize);
        // Third-party notices ship in the bundle (LICENSES-HUB.txt, copied by CMake POST_BUILD)
        addAndMakeVisible(noticesButton);
        noticesButton.setTooltip("Reveal " + noticesPath() + " (AOO, oscpack, Opus, MD5, JUCE notices)");
        noticesButton.onClick = [] {
            const juce::File f = noticesFile();
            if (f.existsAsFile()) f.revealToUser();
        };
        setSize(600, 360);
    }
    void resized() override { noticesButton.setBounds(getLocalBounds().reduced(28).removeFromBottom(26).removeFromRight(190)); }   
    void paint(juce::Graphics& g) override {
        g.fillAll(juce::Colour(0xff262626));
        auto area = getLocalBounds().reduced(28);
        auto left = area.removeFromLeft(170);
        if (logo.isValid())
            g.drawImageWithin(logo, left.getX(), left.getY() + 20, 140, 140, juce::RectanglePlacement::centred);
        auto r = area.withTrimmedLeft(10);
        g.setColour(juce::Colours::white);
        g.setFont(juce::Font(34.0f, juce::Font::bold));
        g.drawText("SonoBus RP Hub", r.removeFromTop(48), juce::Justification::centredLeft);
        g.setColour(juce::Colour(0xffb0b0b0));
        g.setFont(juce::Font(17.0f));
        // The hub's OWN version first; the dated release id stays as the build identity
        g.drawText(juce::String("Hub ") + SONOBUS_HUB_VERSION + juce::String::fromUTF8("   \xc2\xb7   ") + (info.version.isNotEmpty() ? ("release " + info.version) : juce::String("development build")),
                   r.removeFromTop(26), juce::Justification::centredLeft);
        g.setFont(juce::Font(13.0f));
        r.removeFromTop(10);
        if (info.commit.isNotEmpty())
            g.drawText("Build " + info.commit + juce::String::fromUTF8("  ·  compiled ") + info.buildDate,
                       r.removeFromTop(20), juce::Justification::centredLeft);
        g.drawFittedText("The relay hub for SonoBus RP players. Each player sends one stream to the hub and "
                         "receives everyone else's, each feed held and paced by the hub. Low-latency PCM 16-bit; "
                         "nothing is mixed.", r.removeFromTop(54), juce::Justification::topLeft, 3, 1.0f);
        r.removeFromTop(6);
        g.drawText("Developed by Jason Buecker (Random Planet), 2026.", r.removeFromTop(20), juce::Justification::centredLeft);
        r.removeFromTop(8);
        g.setColour(juce::Colour(0xff8a8a8a));
        g.setFont(juce::Font(12.0f));
        g.drawFittedText("Built on the AOO library by Winfried Ritsch, Christof Ressi and others (BSD), oscpack (MIT), "
                         "Opus (BSD) and JUCE. Companion to SonoBus RP, a modified SonoBus 1.7.2 by Jesse Chappell "
                         "(Sonosaurus). Free software under the GNU General Public License v3.",
                         r.removeFromTop(64), juce::Justification::topLeft, 4, 1.0f);
        r.removeFromTop(4);
        g.drawText("Third-party notices: " + noticesPath(), r.removeFromTop(18), juce::Justification::centredLeft);   
    }
private:
    SonobusPlusVersion::Info info;
    juce::Image logo;
    juce::TextButton noticesButton { "Third-party notices" };   
};

// Mac: a menu bar with no menus of its own: it exists so the Apple menu can carry our About item.
// Windows: one "Hub" menu inside the window with About and the data folder.
class HubMenuModel : public juce::MenuBarModel {
public:
    std::function<void()> onAbout;
#if JUCE_WINDOWS
    juce::StringArray getMenuBarNames() override { return { "Hub" }; }
    juce::PopupMenu getMenuForIndex(int, const juce::String&) override {
        juce::PopupMenu m;
        m.addItem(1, "About SonoBus RP Hub");
        m.addItem(2, "Open the Settings and Log Folder");
        return m;
    }
    void menuItemSelected(int id, int) override {
        if (id == 1 && onAbout) onAbout();
        if (id == 2) hub_settings::dataDir().startAsProcess();
    }
#else
    juce::StringArray getMenuBarNames() override { return {}; }
    juce::PopupMenu getMenuForIndex(int, const juce::String&) override { return {}; }
    void menuItemSelected(int, int) override {}
#endif
};
}

void HubJuceApp::showAbout() {
    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned(new HubAboutComponent());
    o.dialogTitle = "About SonoBus RP Hub";
    o.dialogBackgroundColour = juce::Colour(0xff262626);
    o.escapeKeyTriggersCloseButton = true;
    o.useNativeTitleBar = true;
    o.resizable = false;
    o.launchAsync();
}

void HubJuceApp::installAppMenu() {
#if JUCE_MAC
    mMenuModel = std::make_unique<HubMenuModel>();
    juce::PopupMenu extras;
    juce::PopupMenu::Item about("About SonoBus RP Hub");
    about.setAction([this]() { showAbout(); });
    extras.addItem(about);
    juce::MenuBarModel::setMacMainMenu(mMenuModel.get(), &extras);
#elif JUCE_WINDOWS
    auto model = std::make_unique<HubMenuModel>();
    model->onAbout = [this]() { showAbout(); };
    mMenuModel = std::move(model);
    attachWindowMenu();
#endif
}

void HubJuceApp::attachWindowMenu() {
#if JUCE_WINDOWS
    if (!mWindow || !mMenuModel) return;
    const int mh = mWindow->getLookAndFeel().getDefaultMenuBarHeight();
    mWindow->setMenuBar(mMenuModel.get(), mh);
    mWindow->setResizeLimits(1180, 760 + mh, 8000, 8000);   // the content keeps the Mac window's room
    if (mWindow->getHeight() < 760 + mh) mWindow->setSize(mWindow->getWidth(), 760 + mh);
#endif
}

// Jam/Print. Persist so an icon launch comes up the same way; apply live —
// the stats thread re-sizes every WAN player's hold within 10 s, both directions.
void HubJuceApp::applyHoldMode(bool print) {
    mArgs.holdMode = print ? "print" : "jam";
    if (mHub) mHub->setHoldMode(print ? 1 : 0);
    if (mMeta.file != juce::File()) {
        std::string err;
        if (!hub_settings::save(mMeta.file, mArgs, err)) std::cerr << "[HUB] GUI: hold mode save FAILED: " << err << "\n";
        else mMeta.loadedFromFile = true;
    }
    std::cout << "[HUB] GUI: hold mode -> " << mArgs.holdMode << " (live; WAN holds re-size on the next 10-s tick)\n";
}

// Status-page group field. Persist (so an icon launch
// comes up in the new group), then the same in-process restart as the button.
void HubJuceApp::applyGroupAndRestart(const std::string& group) {
    if (group.empty()) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Stage",
                                               "Stage name must not be empty.");
        return;
    }
    if (group == mArgs.groupName) {
        std::cout << "[HUB] GUI: group unchanged ('" << group << "') — nothing to do.\n";
        return;
    }
    mArgs.groupName = group;
    if (mMeta.file != juce::File()) {
        std::string err;
        if (!hub_settings::save(mMeta.file, mArgs, err))
            std::cerr << "[HUB] GUI: group save FAILED: " << err << " (restarting with the new group anyway)\n";
        else
            mMeta.loadedFromFile = true;
    }
    std::cout << "[HUB] GUI: group -> '" << group << "' — restarting hub; players must rejoin the new group.\n";
    doRestart();
}

// Status-page "Recent sessions" → Apply & Restart. The stored session's settings + group +
// password (override when typed) are overlaid onto a copy of the live model (hub_settings::applySession: formSpecs
// keys only, web page stays reachable, validate()), persisted through applySavedSettings (the Settings tab's Save
// path; adopts into mArgs), then the hub restarts — in-process like the Group field's Apply, or a full relaunch when
// a Relaunch-tier (SB_AOO_*) value differs, like the Settings tab's "Save & Restart hub".
void HubJuceApp::applySessionAndRestart(const std::string& group, const std::string& passwordOverride) {
    SonobusHubServer::SessionRecord rec;
    if (group.empty() || !mHub || !mHub->sessionFor(group, rec)) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Recent stages",
                                               "No remembered stage named '" + juce::String::fromUTF8(group.c_str()) + "'.");
        return;
    }
    HubLaunchArgs n = mArgs;
    int applied = 0; std::string err;
    if (!hub_settings::applySession(n, rec.group, passwordOverride, rec.settings, applied, err)) {   // The field is authoritative — empty = NO password
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Recent stages",
                                               "Cannot apply stage '" + juce::String::fromUTF8(rec.group.c_str()) + "': " + juce::String(err));
        return;
    }
    bool needRelaunch = false;
    for (const auto& k : hub_settings::diffKeys(mArgs, n)) if (hub_settings::tierForKey(k) == hub_settings::Tier::Relaunch) needRelaunch = true;
    if (mMeta.file != juce::File()) {
        if (!applySavedSettings(n, err)) {
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "Recent stages", "Save FAILED: " + juce::String(err));
            return;
        }
        mMeta.loadedFromFile = true;
    } else {
        n.dumpPeer = mArgs.dumpPeer; n.dumpSecs = mArgs.dumpSecs;
        mArgs = n;   // --no-settings: nothing to persist, restart with the session's values anyway
    }
    std::cout << "[HUB-SESSION] apply group='" << rec.group << "' (" << applied << " settings) -> restart" << (needRelaunch ? " (relaunch: SB_AOO_* changed)" : "") << "\n";
    if (needRelaunch) {
        if (!doRelaunch(err)) { std::cerr << "[HUB-SESSION] relaunch failed (" << err << ") — in-process restart instead\n"; doRestart(); }
        return;
    }
    doRestart();
}

bool HubJuceApp::applySavedSettings(const HubLaunchArgs& a, std::string& err) {
    if (!hub_settings::save(mMeta.file, a, err)) {
        std::cerr << "[HUB] GUI: settings save FAILED: " << err << "\n";
        return false;
    }
    // Live tier: log-file path. freopen on the message thread; the RT threads
    // never write stdout (they go through the SPSC log ring → statsWriter).
    if (!a.logFile.empty() && a.logFile != mArgs.logFile) {
        std::cout << "[HUB] GUI: log file -> " << a.logFile << " (live)\n";
        hub_settings::redirectLogFile(a.logFile);
    }
    // Adopt into the stored launch args so "Restart Hub" (in-process) applies
    // every Restart-tier value. Diagnostic CLI-only fields are kept as launched.
    HubLaunchArgs n = a;
    n.dumpPeer = mArgs.dumpPeer;
    n.dumpSecs = mArgs.dumpSecs;
    if (n.holdMode != mArgs.holdMode && mHub) mHub->setHoldMode(n.holdMode == "print" ? 1 : 0);   // Live
    if (mHub) hub_settings::applyStageToHub(*mHub, n);   // Live: stage limits and the directory listing
    mArgs = n;
    std::cout << "[HUB] GUI: settings saved to " << mMeta.file.getFullPathName() << "\n";
    return true;
}

bool HubJuceApp::doRelaunch(std::string& err) {
    if (mRelaunching) return true;   // a second Save & Restart click: the replacement is already on its way
    // The child must re-derive SB_AOO_* from the settings file, not inherit
    // whatever this process exported at its own startup.
    hub_settings::clearSinkEnv();
    auto argv = hub_settings::relaunchArgv(mArgv, (long)getpid());
    if (!hub_settings::relaunchProcess(argv, err)) {
        std::cerr << "[HUB] GUI: relaunch FAILED: " << err << "\n";
        return false;
    }
    // The child waits (--wait-for-pid) for us to be gone before it binds
    // ports or takes JUCE's single-instance lock — so quit cleanly now.
    mRelaunching = true;
    std::cout << "[HUB] GUI: Save & Restart — replacement spawned; quitting this instance.\n";
    juce::MessageManager::callAsync([this]() { systemRequestedQuit(); });
    return true;
}

void HubJuceApp::startStageDirectory() {
    if (!mHub) return;
    mStageDirectory = std::make_unique<HubStageDirectory>(*mHub, mArgs.stageDirectory, mArgs.stageHubId, mArgs.stageHubKey, hub_settings::dataDir());
    mStageDirectory->startThread();
}

void HubJuceApp::shutdown() {
#if JUCE_MAC
    juce::MenuBarModel::setMacMainMenu(nullptr);
#endif
#if JUCE_WINDOWS
    mQuitWatch.reset();
    if (mWindow) mWindow->setMenuBar(nullptr);   // the window's menu bar refers to the model
#endif
    mMenuModel.reset();
    mStageDirectory.reset();   // removes the listing while the hub still exists
    mWeb.reset();   // FIRST — the web thread uses the window's geo resolver (HubContent::mGeo) and the hub;
                    // Destroying the window first would pull the resolver out from under sessionsJson.
                    // stop() joins the thread, so nothing is in flight after this.
    mWindow.reset();
    if (mHub) mHub->stop();
    mHub.reset();
    hub_settings::stopStageWatchdog();
    hub_settings::noteStageStoppedInOrder();   // a stage: this end was in order, no crash
#if JUCE_WINDOWS
    std::cout << "[HUB] stopped\n";
    std::cout.flush();
#endif
}

// The Mac hub serves the same status/settings page as the Linux hub
// (http://<hub>:<web_port>/). Settings edits from the page land in mArgs (same object the Settings tab edits);
// "Save & Restart" on the page = the Settings tab's Save & Restart (relaunch), hopped onto the message thread.
void HubJuceApp::startWeb() {
    mWeb.reset();
    if (!mHub || mArgs.webPort <= 0) return;
    mWeb = std::make_unique<SonobusHubWeb>(*mHub, mArgs.webPort, mArgs.webPassword);
    if (mWindow) if (auto* content = dynamic_cast<HubContent*>(mWindow->getContentComponent())) { mWeb->setGeoResolver(&content->geoResolver()); mWeb->setUpdateCheck(content->updateCheck()); }   // One location cache
    mWeb->setLocation(mArgs.location);
    mWeb->setSettings(&mArgs, mMeta.file, [this]() {
        juce::MessageManager::callAsync([this]() {
            std::string err;
            if (!doRelaunch(err)) std::cerr << "[HUB-WEB] Save & Restart: relaunch failed: " << err << "\n";
        });
    });
    if (!mWeb->start()) mWeb.reset();
}

void HubJuceApp::systemRequestedQuit() {
    quit();
}

// Plumbing for our custom main(): JUCE provides JUCEApplicationBase::main() that
// runs the event loop, but it expects a createInstance global. We set that with
// a closure-captured args bundle.
static HubLaunchArgs gPendingArgs;
static HubSettingsMeta gPendingMeta;
static std::vector<std::string> gPendingArgv;
static juce::JUCEApplicationBase* createJuceAppInstance() {
    return new HubJuceApp(gPendingArgs, gPendingMeta, gPendingArgv);
}

int runGui(const HubLaunchArgs& args, const HubSettingsMeta& meta, int argc, char* argv[]) {
    gPendingArgs = args;
    gPendingMeta = meta;
    gPendingArgv.assign(argv, argv + argc);
    juce::JUCEApplicationBase::createInstance = createJuceAppInstance;
#if JUCE_WINDOWS
    return juce::JUCEApplicationBase::main();   // a windowed Windows program reads its command line itself
#else
    return juce::JUCEApplicationBase::main(argc, (const char**)argv);
#endif
}

} // namespace sb_hub_gui
