#include "app/sysmodule_manager.hpp"
#include "zip_fixture.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace pipensx;

namespace {

void writeLe32(std::string& dst, size_t off, uint32_t v) {
    dst[off + 0] = static_cast<char>(v & 0xFF);
    dst[off + 1] = static_cast<char>((v >> 8) & 0xFF);
    dst[off + 2] = static_cast<char>((v >> 16) & 0xFF);
    dst[off + 3] = static_cast<char>((v >> 24) & 0xFF);
}

void writeLe64(std::string& dst, size_t off, uint64_t v) {
    writeLe32(dst, off, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    writeLe32(dst, off + 4, static_cast<uint32_t>(v >> 32));
}

std::string buildFakeExefsNsp(uint32_t textSz, uint32_t roSz,
                              uint32_t dataSz, uint32_t bssSz,
                              uint32_t stackSz) {
    std::string npdm(0x30, '\0');
    npdm[0] = 'M'; npdm[1] = 'E'; npdm[2] = 'T'; npdm[3] = 'A';
    writeLe32(npdm, 0x1C, stackSz);

    std::string nso(0x60, '\0');
    nso[0] = 'N'; nso[1] = 'S'; nso[2] = 'O'; nso[3] = '0';
    writeLe32(nso, 0x18, textSz);
    writeLe32(nso, 0x28, roSz);
    writeLe32(nso, 0x38, dataSz);
    writeLe32(nso, 0x3C, bssSz);

    const std::string strTab = std::string("main.npdm", 10) + std::string("main", 5) + "\0";
    std::string pfs(16 + 2 * 24 + strTab.size(), '\0');
    pfs[0] = 'P'; pfs[1] = 'F'; pfs[2] = 'S'; pfs[3] = '0';
    writeLe32(pfs, 4, 2);
    writeLe32(pfs, 8, static_cast<uint32_t>(strTab.size()));

    // Entry 0: main.npdm
    writeLe64(pfs, 16 + 0, 0);
    writeLe64(pfs, 16 + 8, npdm.size());
    writeLe32(pfs, 16 + 16, 0);

    // Entry 1: main
    writeLe64(pfs, 16 + 24 + 0, npdm.size());
    writeLe64(pfs, 16 + 24 + 8, nso.size());
    writeLe32(pfs, 16 + 24 + 16, 10);

    std::memcpy(pfs.data() + 16 + 48, strTab.data(), strTab.size());
    pfs += npdm;
    pfs += nso;
    return pfs;
}

void writeTextFile(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    assert(out.good());
}

std::string readTextFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    assert(in.good());
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

void testCatalogSanity() {
    const auto& cat = builtinSysmoduleCatalog();
    assert(cat.size() >= 12);
    assert(cat.front().bundledNative);
    assert(normalizeSysmoduleTid(cat.front().titleId) ==
           normalizeSysmoduleTid(kNativeSysmoduleTitleId));

    std::set<std::string> ids;
    std::set<std::string> tids;
    for (const auto& entry : cat) {
        assert(!entry.id.empty());
        assert(ids.insert(entry.id).second);
        const std::string normTid = normalizeSysmoduleTid(entry.titleId);
        assert(normTid.size() == 16);
        assert(tids.insert(normTid).second);
        assert(!entry.name.empty());
        assert(!entry.descriptionEn.empty());
        assert(!entry.descriptionRu.empty());
        if (!entry.bundledNative) {
            assert(!entry.githubRepo.empty());
            assert(entry.fallbackUrl.rfind("https://github.com/", 0) == 0);
        }
    }
}

void testParseExefsRamFootprint(const fs::path& dir) {
    // 0x1234 -> 0x2000, 0x500 -> 0x1000, (0x100 + 0x1800000) -> 0x1801000, stack 0x20000 -> 0x20000
    const std::string nsp = buildFakeExefsNsp(0x1234, 0x500, 0x100, 0x1800000, 0x20000);
    const fs::path p = dir / "fake_exefs.nsp";
    writeTextFile(p, nsp);

    uint64_t ram = 0;
    assert(parseExefsRamFootprint(p.string(), ram));
    const uint64_t expected = 0x2000ULL + 0x1000ULL + 0x1801000ULL + 0x20000ULL;
    assert(ram == expected);

    // A readable NPDM alone would severely underestimate the module.
    writeTextFile(p, nsp.substr(0, nsp.size() - 0x60));
    assert(!parseExefsRamFootprint(p.string(), ram));
    writeTextFile(p, buildFakeExefsNsp(0x1000, 0, 0, 0, 0));
    assert(!parseExefsRamFootprint(p.string(), ram));

    // Invalid file returns false
    const fs::path bad = dir / "bad.nsp";
    writeTextFile(bad, "not-a-pfs0");
    assert(!parseExefsRamFootprint(bad.string(), ram));
}

void testNativeStart(const fs::path& dir) {
    auto root = dir / "guard";
    auto installed = root / "atmosphere/contents" / kNativeSysmoduleTitleId;
    auto bundled = root / "romfs/native-install/exefs.nsp";
    const auto binary = buildFakeExefsNsp(0x1000, 0x1000, 0, 16 << 20, 0x20000);
    writeTextFile(bundled, binary);
    writeTextFile(installed / "exefs.nsp", binary);
    bool started = false;
    SystemMemorySnapshot snapshot{};
    SysmoduleManager::Hooks hooks;
    hooks.queryMemory = [&] { return snapshot; };
    hooks.nativeHttp = [](const NativeHttpRequest&, NativeHttpResponse& resp, std::string&) {
        resp.status = 503;
        return true;
    };
    hooks.startProcess = [&](uint64_t, std::string&) { return started = true; };
    SysmoduleManager mgr(root.string(), root.string(), (root / "romfs").string(), hooks);
    std::string err;
    assert(!mgr.setBootEnabled(kNativeSysmoduleTitleId, true, err));
    assert(!mgr.startRunning(kNativeSysmoduleTitleId, nullptr, err) && !started);
    snapshot.available = snapshot.system.valid = true;
    snapshot.system.freeBytes = kNativeSysmoduleMinFreeRamBytes - 1;
    assert(!mgr.setBootEnabled(kNativeSysmoduleTitleId, true, err));
    ++snapshot.system.freeBytes;
    assert(mgr.setBootEnabled(kNativeSysmoduleTitleId, true, err));
    assert(mgr.startRunning(kNativeSysmoduleTitleId, nullptr, err) && started);
    // An oversized binary (> kNativeFootprintBytes) must be rejected.
    const auto oversized = buildFakeExefsNsp(0x1000, 0x1000, 0, 32 << 20, 0x20000);
    writeTextFile(bundled, oversized);
    writeTextFile(installed / "exefs.nsp", oversized);
    assert(mgr.setBootEnabled(kNativeSysmoduleTitleId, false, err));
    assert(!mgr.setBootEnabled(kNativeSysmoduleTitleId, true, err));
    writeTextFile(bundled, binary);
    writeTextFile(installed / "exefs.nsp", "old");
    assert(!mgr.setBootEnabled(kNativeSysmoduleTitleId, true, err));
    assert(!fs::exists(installed / "flags/boot2.flag"));
}

void testGithubReleaseParser() {
    SysmoduleCatalogEntry entry;
    entry.name = "SysDVR";
    entry.assetMustContain = "sysdvr.zip";
    entry.assetExclude = {"client", "usb-only", "debug"};

    const std::string json = R"({
        "tag_name": "v6.4",
        "assets": [
            {"name": "SysDVR-Client-Windows.zip", "size": 1000, "browser_download_url": "https://github.com/exelix11/SysDVR/releases/download/v6.4/SysDVR-Client-Windows.zip"},
            {"name": "SysDVR-USB-Only.zip", "size": 500, "browser_download_url": "https://github.com/exelix11/SysDVR/releases/download/v6.4/SysDVR-USB-Only.zip"},
            {"name": "SysDVR.zip", "size": 3100000, "browser_download_url": "https://github.com/exelix11/SysDVR/releases/download/v6.4/SysDVR.zip"}
        ]
    })";
    SysmoduleReleaseInfo rel;
    std::string err;
    assert(parseGithubLatestRelease(json, entry, rel, err));
    assert(rel.version == "v6.4");
    assert(rel.assetName == "SysDVR.zip");
    assert(rel.assetSize == 3100000);
}

void testOverlayHeapDetection(const fs::path& dir) {
    const fs::path sd = dir / "ovl_sd";
    // Default when no config files exist: 6 MiB
    assert(detectOverlayLoaderHeapBytes(sd.string()) == 6ULL * 1024 * 1024);

    // Ultrahand config.ini override
    writeTextFile(sd / "config/ultrahand/config.ini",
                  "[memory]\ncustom_overlay_memory_MB = 10\n");
    assert(detectOverlayLoaderHeapBytes(sd.string()) == 10ULL * 1024 * 1024);

    // heap_size.bin takes precedence
    std::string bin(4, '\0');
    writeLe32(bin, 0, 8 * 1024 * 1024);
    writeTextFile(sd / "config/nx-ovlloader/heap_size.bin", bin);
    assert(detectOverlayLoaderHeapBytes(sd.string()) == 8ULL * 1024 * 1024);
}

void testRamBreakdown() {
    constexpr uint64_t MiB = 1024ULL * 1024ULL;
    SystemMemorySnapshot mem;
    mem.available = true;
    mem.system.valid = true;
    mem.system.totalBytes = 40 * MiB;
    mem.system.usedBytes = 24 * MiB;
    mem.system.freeBytes = 16 * MiB;

    SysmoduleInfo modA;
    modA.titleId = "420000000007E51A";
    modA.name = "nx-ovlloader";
    modA.running = true;
    modA.estimatedRamBytes = 6 * MiB;

    SysmoduleInfo modB;
    modB.titleId = "00FF0000636C6BFF";
    modB.name = "sys-clk";
    modB.running = true;
    modB.estimatedRamBytes = 1 * MiB;

    SysmoduleInfo modStopped;
    modStopped.titleId = "010000000000BD00";
    modStopped.name = "MissionControl";
    modStopped.running = false;
    modStopped.estimatedRamBytes = 2 * MiB;

    const auto brk = buildSysmoduleRamBreakdown(mem, {modA, modB, modStopped});
    assert(brk.memoryAvailable);
    assert(brk.totalBytes == 40 * MiB);
    assert(brk.usedBytes == 24 * MiB);
    assert(brk.freeBytes == 16 * MiB);
    assert(brk.sysmodulesBytes == 7 * MiB);
    assert(brk.osBaseBytes == 17 * MiB);
    assert(brk.segments.size() == 3);
    assert(brk.segments[0].isOsBase);
    assert(brk.segments[1].titleId == "420000000007E51A");
    assert(brk.segments[2].titleId == "00FF0000636C6BFF");
}

void testEndToEndLifecycle(const fs::path& dir) {
    constexpr uint64_t MiB = 1024ULL * 1024ULL;
    const fs::path sd = dir / "sd";
    const fs::path app = dir / "app";
    const fs::path romfs = dir / "romfs";

    // Pre-populate a custom third-party sysmodule with toolbox.json
    const std::string customTid = "4200000000009999";
    writeTextFile(sd / "atmosphere/contents" / customTid / "exefs.nsp",
                  buildFakeExefsNsp(0x8000, 0x2000, 0x1000, 0x100000, 0x10000));
    writeTextFile(sd / "atmosphere/contents" / customTid / "toolbox.json",
                  R"({"name":"MyCustomMod","tid":"4200000000009999","requires_reboot":false,"version":"1.2.3"})");
    writeTextFile(sd / "atmosphere/contents" / customTid / "flags/boot2.flag", "");

    // Pre-populate a game LayeredFS mod folder (no exefs.nsp, no toolbox.json) — must be ignored!
    writeTextFile(sd / "atmosphere/contents/0100000000010000/romfs/mod.txt", "hello");

    // Pre-populate existing user config for emuiibo/sys-con to test preservation
    writeTextFile(sd / "config/sys-con/config.ini", "user_custom=1\n");

    // Prepare a synthetic ZIP for sys-con (wrapped in SdOut/ to test prefix stripping)
    const std::string sysconExefs =
        buildFakeExefsNsp(0x10000, 0x4000, 0x2000, 0x80000, 0x4000);
    const std::string sysconZip = zip_fixture::build({
        {"SdOut/atmosphere/contents/690000000000000D/exefs.nsp", sysconExefs, false},
        {"SdOut/atmosphere/contents/690000000000000D/flags/boot2.flag", "", false},
        {"SdOut/config/sys-con/config.ini", "default_config=1\n", false},
        {"SdOut/switch/sys-con.nro", "NRO0_FAKE", false},
    });

    std::set<uint64_t> runningPids = {0x4200000000009999ULL};
    uint64_t simulatedUsed = 18 * MiB;

    SysmoduleManager::Hooks hooks;
    hooks.queryMemory = [&] {
        SystemMemorySnapshot s;
        s.available = true;
        s.system.valid = true;
        s.system.totalBytes = 40 * MiB;
        s.system.usedBytes = simulatedUsed;
        s.system.freeBytes = 40 * MiB - simulatedUsed;
        return s;
    };
    hooks.isRunning = [&](uint64_t tid) { return runningPids.count(tid) > 0; };
    hooks.startProcess = [&](uint64_t tid, std::string&) {
        runningPids.insert(tid);
        simulatedUsed += 2 * MiB;
        return true;
    };
    hooks.stopProcess = [&](uint64_t tid, std::string&) {
        runningPids.erase(tid);
        if (simulatedUsed >= 2 * MiB)
            simulatedUsed -= 2 * MiB;
        return true;
    };
    hooks.fetchText = [&](const std::string&, std::string& body, std::string&) {
        body = R"({"tag_name":"2.1.4","assets":[{"name":"sys-con-2.1.4.zip","size":1234,"browser_download_url":"https://github.com/o0Zz/sys-con/releases/download/2.1.4/sys-con-2.1.4.zip"}]})";
        return true;
    };
    hooks.downloadFile = [&](const std::string&, const std::string& dest,
                             const std::atomic<bool>&,
                             const std::function<void(uint64_t, uint64_t)>& cb,
                             std::string&) {
        writeTextFile(dest, sysconZip);
        if (cb)
            cb(sysconZip.size(), sysconZip.size());
        return true;
    };

    SysmoduleManager mgr(app.string(), sd.string(), romfs.string(), hooks);

    // 1. Scan verifies custom sysmodule is found and LayeredFS game mod is skipped.
    auto list = mgr.scan(false);
    bool foundCustom = false;
    bool foundLayeredFs = false;
    for (const auto& m : list) {
        if (m.titleId == customTid) {
            foundCustom = true;
            assert(m.name == "MyCustomMod");
            assert(m.installed && m.bootEnabled && m.running);
            assert(!m.requiresReboot);
            assert(m.installedVersion == "1.2.3");
            assert(m.measuredExefsBytes > 1024 * 1024);
        }
        if (m.titleId == "0100000000010000")
            foundLayeredFs = true;
    }
    assert(foundCustom);
    assert(!foundLayeredFs);

    // 2. Install sys-con from GitHub ZIP (prefix stripped, user config preserved, toolbox.json auto-generated).
    std::atomic<bool> cancelled{false};
    auto inst = mgr.installFromCatalog("690000000000000D", "", cancelled);
    assert(inst.ok);
    assert(inst.needsReboot);
    assert(inst.installedVersion == "2.1.4");
    assert(fs::exists(sd / "atmosphere/contents/690000000000000D/exefs.nsp"));
    assert(fs::exists(sd / "atmosphere/contents/690000000000000D/toolbox.json"));
    assert(fs::exists(sd / "switch/sys-con.nro"));
    assert(readTextFile(sd / "config/sys-con/config.ini") == "user_custom=1\n");

    // 3. Toggle boot2.flag OFF and back ON.
    std::string err;
    assert(mgr.setBootEnabled("690000000000000D", false, err));
    assert(!fs::exists(sd / "atmosphere/contents/690000000000000D/flags/boot2.flag"));
    assert(mgr.setBootEnabled("690000000000000D", true, err));
    assert(fs::exists(sd / "atmosphere/contents/690000000000000D/flags/boot2.flag"));

    // 4. Live stop & start on custom hot-toggleable sysmodule measures RAM delta.
    uint64_t delta = 0;
    assert(mgr.stopRunning(customTid, &delta, err));
    assert(delta == 2 * MiB);
    assert(mgr.startRunning(customTid, &delta, err));
    assert(delta == 2 * MiB);

    // 5. Protected nx-ovlloader refuses live stop.
    assert(!mgr.stopRunning("420000000007E51A", nullptr, err));

    // 6. Uninstall sys-con cleanly removes tracked files & contents folder.
    assert(mgr.uninstall("690000000000000D", err));
    assert(!fs::exists(sd / "atmosphere/contents/690000000000000D"));
    assert(!fs::exists(sd / "switch/sys-con.nro"));
}

} // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "pipensx_test_sysmodule_manager";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);

    testCatalogSanity();
    testParseExefsRamFootprint(tmp);
    testNativeStart(tmp);
    testGithubReleaseParser();
    testOverlayHeapDetection(tmp);
    testRamBreakdown();
    testEndToEndLifecycle(tmp);

    fs::remove_all(tmp, ec);
    std::cout << "test_sysmodule_manager: OK\n";
    return 0;
}
