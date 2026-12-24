// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
// Copyright (C) 2026 Jason Buecker (Random Planet)
// SonobusHubUpdater: see SonobusHubUpdater.h
#include "SonobusHubUpdater.h"
#include "SonobusHubGeo.h"
#include "SonobusHubSettings.h"
#include <cstdio>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif
#include <iostream>

namespace sb_hub_gui {

#if JUCE_MAC || JUCE_LINUX || JUCE_WINDOWS
static juce::String runTool(const juce::StringArray& cmd, int& exitCode);
#endif

static bool buildIsNewer(const juce::String& current, const juce::String& candidate) {
    auto nums = [](const juce::String& v) {
        auto t = juce::StringArray::fromTokens(v.upToFirstOccurrenceOf("-", false, false), ".", {});
        juce::Array<int> out;
        for (int i = 0; i < 4; ++i) out.add(i < t.size() ? t[i].getIntValue() : 0);
        return out;
    };
    const auto a = nums(current), b = nums(candidate);
    for (int i = 0; i < 4; ++i) if (b[i] != a[i]) return b[i] > a[i];
    return false;
}

// Release name such as "1.3.3": the "version" field, else the first line of the notes ("SonoBus RP Hub 1.3.3").
static juce::String releaseVersionName(const juce::DynamicObject& obj) {
    auto looksLikeVersion = [](const juce::String& v) {
        return v.isNotEmpty() && v.length() <= 16 && v.containsOnly("0123456789.") && v.containsChar('.') && !v.startsWithChar('.');
    };
    const juce::String explicitName = obj.getProperty("version").toString().trim();
    if (looksLikeVersion(explicitName)) return explicitName;
    // "1.3.3 beta 4": a version followed by a short beta label
    if (explicitName.length() <= 24 && looksLikeVersion(explicitName.upToFirstOccurrenceOf(" ", false, false))
        && explicitName.fromFirstOccurrenceOf(" ", false, false).startsWith("beta "))
        return explicitName;
    const juce::String first = obj.getProperty("body").toString().upToFirstOccurrenceOf("\n", false, false).trim();
    if (first.startsWith("SonoBus RP Hub ")) {
        const juce::String v = first.fromLastOccurrenceOf(" ", false, false).trim();
        if (looksLikeVersion(v)) return v;
    }
    return {};
}

void HubUpdateCheck::run() {
    while (!threadShouldExit()) {
        checkOnce();
        wait(24 * 60 * 60 * 1000);
    }
}

void HubUpdateCheck::checkOnce() {
   #if JUCE_MAC
    const char* const app = "sbplus-hub";
    const char* const packageSuffix = ".zip";
   #elif JUCE_WINDOWS
    // Its own channel: never offered a package built for another system.
    const char* const app = "sbplus-hub-win";
    const char* const packageSuffix = ".zip";
   #else
    const char* const app = "sbplus-hub-linux";
    const char* const packageSuffix = ".tar.gz";
   #endif
    const juce::String me(hubBuildId());
    juce::URL u(juce::String("https://randomplanet.com/rp-update.php?app=") + app + "&v=" + juce::URL::addEscapeChars(me, true)
                + "&os=" + juce::URL::addEscapeChars(juce::SystemStats::getOperatingSystemName(), true)
               #if JUCE_ARM
                + "&arch=arm64");
               #else
                + "&arch=x86_64");
               #endif
    if (const char* test = std::getenv("SB_HUB_UPDATE_CHECK_URL"); test && test[0]) u = juce::URL(test);   // test only
   #if JUCE_LINUX
    // The Linux hub is built without an HTTPS library, so requests go through curl.
    int rc = 0;
    const auto reply = runTool({ "curl", "-fsSL", "--connect-timeout", "10", "--retry", "1", "--retry-delay", "2", "--max-time", "15", u.toString(true) }, rc);
    if (rc != 0 || threadShouldExit()) { std::cout << "[HUB-UPDATE] could not reach the update server\n"; return; }
   #else
    std::unique_ptr<juce::InputStream> in(u.createInputStream(juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress).withConnectionTimeoutMs(8000)));
    if (in == nullptr || threadShouldExit()) return;
    const auto reply = in->readEntireStreamAsString();
   #endif
    auto json = juce::JSON::parse(reply);
    auto* obj = json.getDynamicObject();
    if (obj == nullptr) return;
    const juce::String latest = obj->getProperty("tag_name").toString();
    if (latest.isEmpty()) return;
    juce::String url;
    HubUpdateZip zip;
    if (auto* assets = obj->getProperty("assets").getArray()) {
        if (assets->size() > 0) if (auto* a0 = (*assets)[0].getDynamicObject()) url = a0->getProperty("url").toString();
        for (const auto& a : *assets)
            if (auto* o = a.getDynamicObject(); o != nullptr && o->getProperty("name").toString().endsWith(packageSuffix)) {
                zip.url = o->getProperty("url").toString();
                zip.sha256 = o->getProperty("sha256").toString();
                zip.size = (juce::int64) o->getProperty("size");
            }
    }
    // Only https addresses from the update server are used: one is opened in the browser, one is downloaded and
    // installed. (A test feed, named by SB_HUB_UPDATE_CHECK_URL on this machine, may point at a local file.)
    const bool testFeed = std::getenv("SB_HUB_UPDATE_CHECK_URL") != nullptr;
    if (!url.startsWith("https://")) url = "https://randomplanet.com/#sonobus-rp-hub";
    if (!zip.url.startsWith("https://") && !testFeed) zip = HubUpdateZip();
    const bool available = me.isNotEmpty() && buildIsNewer(me, latest);
    HubUpdateInfo info;
    if (available) {
        info.available = true;
        info.build = latest;
        info.url = url;
        info.version = releaseVersionName(*obj);
        if (info.version.isEmpty()) info.version = latest;
        info.notesUrl = obj->getProperty("notes_url").toString().trim();
        if (!info.notesUrl.startsWith("https://")) info.notesUrl = "https://randomplanet.com/#sonobus-rp-hub";
    }
    {
        const juce::ScopedLock sl(mLock);
        if (available) { mLine = "Update available: SonoBus RP Hub " + latest + "  (click to download)"; mUrl = url; mLatest = latest; mZip = zip; }
        else { mLine = "Hub " + me + " is up to date"; mUrl.clear(); mLatest.clear(); mZip = {}; }
        mInfo = info;
    }
    std::cout << "[HUB-UPDATE] installed " << me << ", server latest " << latest << (available ? " -> update available" : " -> up to date") << "\n";
}

#if JUCE_MAC || JUCE_LINUX || JUCE_WINDOWS
static juce::String runTool(const juce::StringArray& cmd, int& exitCode) {
    juce::ChildProcess cp;
    if (!cp.start(cmd, juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr)) { exitCode = -1; return {}; }
    const auto out = cp.readAllProcessOutput();
    cp.waitForProcessToFinish(120000);
    exitCode = (int) cp.getExitCode();
    return out;
}

static juce::Result downloadAndCheck(const HubUpdateZip& zip, const juce::File& dest, juce::StringArray shaTool,
                                     const std::function<bool(const juce::String&)>& progress) {
    using R = juce::Result;
    if (!progress("Downloading...")) return R::fail("Cancelled");
   #if JUCE_LINUX
    {
        int rc = 0;
        // A dead server address must not hold the download: short connect timeout, then retry.
        runTool({ "curl", "-fsSL", "--connect-timeout", "10", "--retry", "2", "--retry-delay", "2", "--max-time", "600",
                  "-o", dest.getFullPathName(), zip.url }, rc);
        if (rc != 0) return R::fail("Download failed");
    }
   #else
    {
        int status = 0;
        auto in = juce::URL(zip.url).createInputStream(juce::URL::InputStreamOptions(juce::URL::ParameterHandling::inAddress)
                                                           .withConnectionTimeoutMs(15000).withStatusCode(&status));
        if (in == nullptr || (status != 200 && !zip.url.startsWith("file:"))) return R::fail("Download failed (" + juce::String(status) + ")");
        juce::FileOutputStream out(dest);
        if (!out.openedOk()) return R::fail("Could not write the download");
        juce::int64 total = 0;
        for (;;) {
            const auto n = out.writeFromInputStream(*in, 65536);
            if (n <= 0) break;
            total += n;
            if (!progress("Downloading... " + juce::File::descriptionOfSizeInBytes(total))) return R::fail("Cancelled");
        }
    }
   #endif
    if (zip.size > 0 && dest.getSize() != zip.size) return R::fail("Download size mismatch");
    if (zip.sha256.trim().isNotEmpty()) {
        if (!progress("Verifying download...")) return R::fail("Cancelled");
        // The whole checksum, computed here: 64 hex characters, compared in full.
        const juce::String want = zip.sha256.trim().toLowerCase();
        if (want.length() != 64 || !want.containsOnly("0123456789abcdef")) return R::fail("The update's checksum is not valid");
       #if JUCE_WINDOWS
        juce::ignoreUnused(shaTool);
        if (juce::SHA256(dest).toHexString().toLowerCase() != want) return R::fail("Download checksum mismatch");
       #else
        int rc = 0;
        shaTool.add(dest.getFullPathName());
        const auto line = runTool(shaTool, rc);   // "<64 hex>  <file>"
        if (rc != 0 || line.trim().upToFirstOccurrenceOf(" ", false, false).toLowerCase() != want) return R::fail("Download checksum mismatch");
       #endif
    }
    return R::ok();
}
#endif

#if JUCE_MAC
static const char* const kTeamId = "NJXTYJNUF5";

static juce::File currentBundle() { return juce::File::getSpecialLocation(juce::File::currentApplicationFile); }

static juce::String plistValue(const juce::File& app, const juce::String& key) {
    const auto xml = juce::parseXML(app.getChildFile("Contents/Info.plist"));
    if (xml == nullptr) return {};
    if (auto* dict = xml->getChildByName("dict"))
        for (auto* k = dict->getFirstChildElement(); k != nullptr; k = k->getNextElement())
            if (k->hasTagName("key") && k->getAllSubText() == key)
                if (auto* v = k->getNextElement()) return v->getAllSubText();
    return {};
}
#endif

bool hubCanUpdateInPlace() {
#if JUCE_MAC
    const auto app = currentBundle();
    if (!app.isDirectory() || !app.hasFileExtension(".app")) return false;
    const auto path = app.getFullPathName();
    if (path.startsWith("/private/var/folders") || path.startsWith("/Volumes/")) return false;   // translocated, or still on the DMG
    return app.getParentDirectory().hasWriteAccess() && app.hasWriteAccess();
#elif JUCE_LINUX
    const auto exe = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    return exe.existsAsFile() && exe.getParentDirectory().hasWriteAccess();
#elif JUCE_WINDOWS
    // Windows reports folders as writable either way, so a file is tried once (Program Files refuses it).
    static const bool writable = [] {
        const auto exe = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        if (!exe.existsAsFile() || !exe.hasFileExtension(".exe")) return false;
        const auto probe = exe.getParentDirectory().getChildFile(".sbrp-hub-write-test");
        probe.deleteFile();
        if (!probe.create().wasOk()) return false;
        probe.deleteFile();
        return true;
    }();
    return writable;
#else
    return false;
#endif
}

static juce::Result installUpdate(const HubUpdateZip& zip, const std::function<bool(const juce::String&)>& progress) {
    using R = juce::Result;
#if JUCE_MAC
    if (!hubCanUpdateInPlace()) return R::fail("This copy of the hub cannot update itself. Use the installer instead.");
    if (zip.sha256.trim().isEmpty()) return R::fail("The update has no checksum");
    const auto current = currentBundle();
    const auto parent = current.getParentDirectory();
    const auto work = parent.getChildFile(".sbrp-hub-update");
    work.deleteRecursively();
    if (!work.createDirectory()) return R::fail("Could not create " + work.getFullPathName());
    struct Cleanup { juce::File dir; ~Cleanup() { dir.deleteRecursively(); } } cleanup{ work };

    const auto zipFile = work.getChildFile("update.zip");
    if (auto r = downloadAndCheck(zip, zipFile, { "/usr/bin/shasum", "-a", "256" }, progress); r.failed()) return r;

    int rc = 0;
    if (!progress("Unpacking...")) return R::fail("Cancelled");
    const auto stage = work.getChildFile("stage");
    stage.createDirectory();
    runTool({ "/usr/bin/ditto", "-x", "-k", zipFile.getFullPathName(), stage.getFullPathName() }, rc);
    if (rc != 0) return R::fail("Unpack failed");
    juce::File staged;
    for (const auto& e : stage.findChildFiles(juce::File::findDirectories, false))
        if (e.hasFileExtension(".app")) { staged = e; break; }
    if (staged == juce::File()) return R::fail("No app in the download");

    // Everything is verified before the installed copy is touched.
    if (!progress("Verifying signature...")) return R::fail("Cancelled");
    runTool({ "/usr/bin/codesign", "--verify", "--deep", "--strict", staged.getFullPathName() }, rc);
    if (rc != 0) return R::fail("Signature check failed");
    // codesign itself decides whose signature it is (a Developer ID of this team); nothing is read from its text
    runTool({ "/usr/bin/codesign", "--verify", "--deep", "--strict",
              ("-R=anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.6] exists and certificate leaf[field.1.2.840.113635.100.6.1.13] exists and certificate leaf[subject.OU] = \"" + juce::String(kTeamId) + "\""),
              staged.getFullPathName() }, rc);
    if (rc != 0) return R::fail("Not signed by Random Planet");
    const auto gate = runTool({ "/usr/sbin/spctl", "-a", "-t", "exec", "-vv", staged.getFullPathName() }, rc);
    const char* allow = std::getenv("SB_UPDATE_ALLOW_UNNOTARIZED");   // test only: dev builds are signed but not notarized
    if ((rc != 0 || !gate.contains("accepted")) && !(allow && allow[0] == '1')) return R::fail("Notarization check failed");
    if (plistValue(staged, "CFBundleIdentifier") != plistValue(current, "CFBundleIdentifier")) return R::fail("This download is a different app");
    const auto newBuild = plistValue(staged, "CFBundleVersion"), curBuild = plistValue(current, "CFBundleVersion");
    if (!buildIsNewer(curBuild, newBuild)) return R::fail("The download (" + newBuild + ") is not newer than this hub (" + curBuild + ")");
    if (!progress("Installing...")) return R::fail("Cancelled");
    hub_settings::stopStagesForUpdate();   // the other stages run this same program: they stop now and start again with the new hub

    const auto previous = parent.getChildFile(current.getFileName() + ".previous");
    previous.deleteRecursively();
    if (!current.moveFileTo(previous)) return R::fail("Could not set the current app aside");
    if (!staged.moveFileTo(current)) {
        previous.moveFileTo(current);
        return R::fail("Could not move the new app into place. The current hub was restored.");
    }
    current.setLastModificationTime(juce::Time::getCurrentTime());
    return R::ok();
#elif JUCE_LINUX
    if (!hubCanUpdateInPlace()) return R::fail("This copy of the hub cannot update itself. Use the installer instead.");
    // Linux packages carry no signature, so the checksum from the update server is mandatory.
    if (zip.sha256.trim().isEmpty()) return R::fail("The update has no checksum");
    const auto current = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    const auto parent = current.getParentDirectory();
    const auto work = parent.getChildFile(".sbrp-hub-update");
    work.deleteRecursively();
    if (!work.createDirectory()) return R::fail("Could not create " + work.getFullPathName());
    struct Cleanup { juce::File dir; ~Cleanup() { dir.deleteRecursively(); } } cleanup{ work };

    const auto package = work.getChildFile("update.tar.gz");
    if (auto r = downloadAndCheck(zip, package, { "/usr/bin/sha256sum" }, progress); r.failed()) return r;

    int rc = 0;
    if (!progress("Unpacking...")) return R::fail("Cancelled");
    // Files belong to the user the hub runs as (root), whatever owner the package names.
    runTool({ "/bin/tar", "--no-same-owner", "--no-same-permissions", "-xzf", package.getFullPathName(), "-C", work.getFullPathName() }, rc);
    if (rc != 0) return R::fail("Unpack failed");
    // The package also carries the hub under its former name, for hubs that still look for it there.
    juce::File staged;
    for (const char* name : { "sonobus-rp-hub", "sonobus-hub" }) {
        staged = work.getChildFile(name).getChildFile(name);
       #if defined(__aarch64__) || defined(__arm64__)
        // A package for both processors carries the ARM hub under its own name.
        if (const auto arm = work.getChildFile(name).getChildFile(juce::String(name) + "-arm64"); arm.existsAsFile()) staged = arm;
       #endif
        if (staged.existsAsFile()) break;
    }
    if (!staged.existsAsFile()) return R::fail("No hub in the download");
    ::chmod(staged.getFullPathName().toRawUTF8(), 0755);   // the hub's user owns it (see the unpack), everyone may run it

    // The new binary must run here before the installed copy is touched.
    if (!progress("Checking the new hub...")) return R::fail("Cancelled");
    const auto version = runTool({ staged.getFullPathName(), "--version" }, rc).trim();
    if (rc != 0 || !version.startsWith("SonoBus RP Hub")) return R::fail("The new hub does not run on this system");
    const auto newBuild = version.fromLastOccurrenceOf(" ", false, false);
    const juce::String curBuild(hubBuildId());
    if (!buildIsNewer(curBuild, newBuild)) return R::fail("The download (" + newBuild + ") is not newer than this hub (" + curBuild + ")");
    if (!progress("Installing...")) return R::fail("Cancelled");
    hub_settings::stopStagesForUpdate();   // the other stages run this same program: they stop now and start again with the new hub

    const auto previous = parent.getChildFile(current.getFileName() + ".previous");
    previous.deleteFile();
    if (!current.copyFileTo(previous)) return R::fail("Could not keep a copy of the current hub");
    previous.setExecutePermission(true);   // the kept copy must be runnable for a rollback
    if (::rename(staged.getFullPathName().toRawUTF8(), current.getFullPathName().toRawUTF8()) != 0)
        return R::fail("Could not move the new hub into place");
    return R::ok();
#elif JUCE_WINDOWS
    if (!hubCanUpdateInPlace()) return R::fail("This copy of the hub cannot update itself (its folder is not writable). Download the new zip instead.");
    // The package carries no signature, so the checksum from the update server is mandatory.
    if (zip.sha256.trim().isEmpty()) return R::fail("The update has no checksum");
    const auto current = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    const auto parent = current.getParentDirectory();
    const auto work = parent.getChildFile(".sbrp-hub-update");
    work.deleteRecursively();
    if (!work.createDirectory()) return R::fail("Could not create " + work.getFullPathName());
    struct Cleanup { juce::File dir; ~Cleanup() { dir.deleteRecursively(); } } cleanup{ work };

    const auto package = work.getChildFile("update.zip");
    if (auto r = downloadAndCheck(zip, package, {}, progress); r.failed()) return r;

    if (!progress("Unpacking...")) return R::fail("Cancelled");
    const auto stage = work.getChildFile("stage");
    stage.createDirectory();
    {
        juce::ZipFile z(package);
        if (z.getNumEntries() == 0) return R::fail("The download is not a zip package");
        if (const auto u = z.uncompressTo(stage); u.failed()) return R::fail("Unpack failed: " + u.getErrorMessage());
    }
    juce::File staged;
    // The package also carries the hub under its former name, for hubs that still look for it there.
    for (const char* name : { "sonobus-rp-hub.exe", "sonobus-hub.exe" }) {
        for (const auto& f : stage.findChildFiles(juce::File::findFiles, true, name)) { staged = f; break; }
        if (staged != juce::File()) break;
    }
    if (staged == juce::File()) return R::fail("No hub in the download");

    // The new program must run here before the installed copy is touched.
    if (!progress("Checking the new hub...")) return R::fail("Cancelled");
    int rc = 0;
    const auto version = runTool({ staged.getFullPathName(), "--version" }, rc).trim();
    if (rc != 0 || !version.startsWith("SonoBus RP Hub")) return R::fail("The new hub does not run on this system");
    const auto newBuild = version.fromLastOccurrenceOf(" ", false, false);
    const juce::String curBuild(hubBuildId());
    if (!buildIsNewer(curBuild, newBuild)) return R::fail("The download (" + newBuild + ") is not newer than this hub (" + curBuild + ")");
    if (!progress("Installing...")) return R::fail("Cancelled");
    hub_settings::stopStagesForUpdate();   // the other stages run this same program: they stop now and start again with the new hub

    // A running program can be renamed but not overwritten: it steps aside as <name>.previous (one kept).
    const auto previous = parent.getChildFile(current.getFileName() + ".previous");
    previous.deleteFile();
    if (previous.exists()) return R::fail("Could not remove " + previous.getFileName());
    if (!current.moveFileTo(previous)) return R::fail("Could not set the current hub aside");
    if (!staged.moveFileTo(current)) {
        previous.moveFileTo(current);
        return R::fail("Could not move the new hub into place. The current hub was restored.");
    }
    // Licence and readme follow the program. Batch files stay: one of them may be running this hub.
    for (const auto& f : staged.getParentDirectory().findChildFiles(juce::File::findFiles, false))
        if (!f.hasFileExtension(".bat")) f.copyFileTo(parent.getChildFile(f.getFileName()));
    return R::ok();
#else
    juce::ignoreUnused(zip, progress);
    return R::fail("In-place update is not available on this system");
#endif
}

// The main hub's other stages stop just before the program is replaced and come back when the new hub starts. When
// the update fails, they are started again here, on the hub that keeps running.
juce::Result hubInstallUpdate(const HubUpdateZip& zip, const std::function<bool(const juce::String&)>& progress) {
    const auto r = installUpdate(zip, progress);
    if (r.failed()) hub_settings::restartStartedStages();
    return r;
}

} // namespace sb_hub_gui
