#include "app/native_install_service.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace pipensx;

namespace {

std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void writeText(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

void testConfigMerge() {
    const std::string fresh = mergeTorrserverConfig("", "torrserver.home");
    assert(parseTorrserverConfigUrl(fresh) == "http://torrserver.home");
    assert(fresh.find("tls_chunk=1408") != std::string::npos);
    assert(fresh.find("bsd_mode=system") != std::string::npos);

    const std::string custom =
        "# user comment\n"
        "url=http://old.local:8090\n"
        "tls_chunk=2048\n"
        "yield_us=50\n"
        "bsd_mode=system\n";
    const std::string updated =
        mergeTorrserverConfig(custom, "http://192.168.1.126:80/");
    assert(parseTorrserverConfigUrl(updated) == "http://192.168.1.126:80");
    assert(updated.find("tls_chunk=2048") != std::string::npos);
    assert(updated.find("yield_us=50") != std::string::npos);
    assert(updated.find("old.local") == std::string::npos);
}

void testHostsMergeAndRemove() {
    const std::string tpl =
        "127.0.0.1 atum.hac.lp1.d4c.nintendo.net\n"
        "127.0.0.1 superfly.hac.lp1.d4c.nintendo.net\n";

    // Preserves unrelated user entries and appends managed block.
    const std::string userExisting = "127.0.0.1 custom.example.com\n";
    const std::string merged = mergeManagedHostsBlock(userExisting, tpl);
    assert(merged.find("127.0.0.1 custom.example.com") != std::string::npos);
    assert(merged.find(kNativeHostsMarkerStart) != std::string::npos);
    assert(merged.find(kNativeHostsMarkerEnd) != std::string::npos);
    assert(hostsContentHasNimRedirect(merged));

    // Idempotent re-merge.
    const std::string remerged = mergeManagedHostsBlock(merged, tpl);
    assert(remerged == merged);

    // Uninstall removes only our managed block and keeps custom line.
    const std::string cleaned = removeManagedHostsBlock(merged);
    assert(cleaned.find("127.0.0.1 custom.example.com") != std::string::npos);
    assert(cleaned.find(kNativeHostsMarkerStart) == std::string::npos);
    assert(!hostsContentHasNimRedirect(cleaned));

    // Pre-existing manual hosts setup (without markers) is preserved verbatim.
    const std::string manual =
        "# manual POC\n127.0.0.1 atum.hac.lp1.d4c.nintendo.net\n";
    assert(mergeManagedHostsBlock(manual, tpl) == manual);
}

void testSelectNativePackages() {
    const std::string hash = "4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31";
    std::vector<DebridFile> files = {
        {"468", "SMM2/Super Mario Maker 2 [01009B90006DC000][v0].nsp", 3019070002ULL},
        {"469", "SMM2/Super Mario Maker 2 [01009B90006DC800][v458752].nsp", 251396680ULL},
        {"470", "SMM2/Super Mario Maker 2 [01009B90006DC800][v393216].nsp", 210000000ULL},
        {"471", "SMM2/Super Mario Maker 2 [01009B90006DC001][v0].nsp", 123456ULL},
        {"472", "SMM2/OtherGame [010080B00AD66000][v0].nsp", 173000000ULL},
        {"473", "SMM2/readme.txt", 1024ULL},
    };

    // Update-only picks ONLY the highest Patch (...800), never Base or DLC.
    const auto updOnly = selectNativePackages(
        files, hash, "01009B90006DC000", /*wantBase=*/false, /*wantPatch=*/true);
    assert(updOnly.size() == 1);
    assert(updOnly[0].isPatch);
    assert(updOnly[0].baseTitleId == "01009b90006dc000");
    assert(updOnly[0].titleId == "01009b90006dc800");
    assert(updOnly[0].version == 458752u);
    assert(updOnly[0].fileId == 469u);
    assert(!updOnly[0].isNsz);

    // Exact target patch version match overrides highest version.
    const auto exactUpd = selectNativePackages(
        files, hash, "01009B90006DC000", false, true, "393216");
    assert(exactUpd.size() == 1);
    assert(exactUpd[0].version == 393216u);
    assert(exactUpd[0].fileId == 470u);

    // Base + Update picks both Base (#468) and highest Patch (#469), skips DLC (#471).
    const auto both = selectNativePackages(
        files, hash, "01009B90006DC000", /*wantBase=*/true, /*wantPatch=*/true);
    assert(both.size() == 2);
    assert(!both[0].isPatch && both[0].fileId == 468u);
    assert(both[1].isPatch && both[1].fileId == 469u);
}

void testInstallLifecycleAndHandoff() {
    const fs::path tmp =
        fs::temp_directory_path() / "pipensx_test_native_install";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    const fs::path sd = tmp / "sd";
    const fs::path romfs = tmp / "romfs";

    writeText(romfs / "native-install/exefs.nsp", "FAKE_EXEFS_V1");
    writeText(romfs / "native-install/toolbox.json", "{\"name\":\"pipensx\"}\n");
    writeText(romfs / "native-install/hosts-emummc.txt",
              "127.0.0.1 atum.hac.lp1.d4c.nintendo.net\n");
    writeText(romfs / "native-install/patches/disable_ca_verification/TESTCA.ips",
              "PATCHEOF");
    writeText(romfs / "native-install/patches/ignore_blank_client_pki/TESTPKI.ips",
              "PATCHEOF");

    bool sysmoduleRunning = false;
    std::vector<std::string> seenHttpPaths;
    std::vector<std::string> seenTaskBodies;

    NativeHttpTransport mockHttp = [&](const NativeHttpRequest& req,
                                       NativeHttpResponse& resp,
                                       std::string& err) -> bool {
        seenHttpPaths.push_back(req.method + " " + req.path);
        if (!sysmoduleRunning) {
            err = "connection refused";
            return false;
        }
        if (req.path == "/pipensx/status" || req.path == "/pipensx/reload") {
            resp.status = 200;
            resp.body =
                "{\"ok\":true,\"version\":\"1.9.0\",\"protocol\":1,"
                "\"torrserver_url\":\"http://torrserver.home\","
                "\"torrserver_ok\":true,\"torrserver_version\":\"MatriX.147\","
                "\"indexed_titles\":2,\"pinned_tasks\":1,"
                "\"active_streams\":0,\"active_tid\":\"\","
                "\"active_bytes\":0,\"active_total\":0}";
            return true;
        }
        if (req.path == "/pipensx/task") {
            seenTaskBodies.push_back(req.body);
            resp.status = 200;
            resp.body = "{\"ok\":true,\"prepared\":true,\"cnmt_size\":6144,\"has_tik\":true}";
            return true;
        }
        resp.status = 404;
        return true;
    };

    TsTransport mockTs = [](const TsHttpRequest& req, TsHttpResponse& resp,
                            std::string&) -> bool {
        if (req.url.find("/torrents") != std::string::npos) {
            resp.status = 200;
            resp.body =
                "{\"hash\":\"4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31\","
                "\"name\":\"SMM2\",\"torrent_size\":3270466682,"
                "\"stat_string\":\"Torrent working\","
                "\"file_stats\":["
                "{\"id\":468,\"path\":\"SMM2 [01009B90006DC000][v0].nsp\",\"length\":3019070002},"
                "{\"id\":469,\"path\":\"SMM2 [01009B90006DC800][v458752].nsp\",\"length\":251396680}"
                "]}";
            return true;
        }
        resp.status = 404;
        return false;
    };

    NativeInstallService svc(sd.string(), romfs.string(), mockHttp, mockTs);

    // Before install
    auto st0 = svc.inspectInstallStatus();
    assert(st0.bundledAvailable);
    assert(!st0.exefsInstalled);
    assert(!st0.fullyInstalled());

    // Install while stopped -> needsReboot == true
    bool needsReboot = false;
    std::string err;
    assert(svc.installSysmodule("http://torrserver.home", needsReboot, err));
    assert(needsReboot);

    auto st1 = svc.inspectInstallStatus();
    assert(st1.fullyInstalled());
    assert(!st1.updateAvailable);
    assert(st1.configUrl == "http://torrserver.home");

    // Simulate reboot: sysmodule comes online!
    sysmoduleRunning = true;
    NativeSysmoduleLiveStatus live;
    assert(svc.probeLiveStatus(live, err));
    assert(live.reachable && live.version == "1.9.0" && live.torrserverOk);

    // Update bundled binary -> inspectInstallStatus detects updateAvailable
    writeText(romfs / "native-install/exefs.nsp", "FAKE_EXEFS_V2_NEWER");
    auto stUpd = svc.inspectInstallStatus();
    assert(stUpd.updateAvailable);
    assert(svc.installSysmodule("http://torrserver.home", needsReboot, err));
    assert(needsReboot);
    assert(!svc.inspectInstallStatus().updateAvailable);

    // Full end-to-end Update-only handoff (SMM2 cartridge update!)
    NativeHandoffRequest req;
    req.torrserverUrl = "http://torrserver.home";
    req.magnetUri = "magnet:?xt=urn:btih:4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31";
    req.infoHash = "4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31";
    req.baseTitleId = "01009B90006DC000";
    req.updateOnly = true;
    req.targetPatchVersion = "458752";
    std::atomic<bool> cancelled{false};
    std::vector<NativeHandoffStage> stages;
    NativeHandoffResult hres = svc.handoff(
        req, cancelled, [&](NativeHandoffStage s) { stages.push_back(s); });
    assert(hres.ok);
    assert(hres.updateOnly);
    assert(hres.tasks.size() == 1);
    assert(hres.tasks[0].isPatch && hres.tasks[0].fileId == 469u);
    assert(stages.size() == 4);
    assert(seenTaskBodies.size() == 1);
    assert(seenTaskBodies[0].find("\"clear_family\":true") != std::string::npos);
    assert(seenTaskBodies[0].find("\"prepare\":true") != std::string::npos);

    const std::string tasksFile =
        readText(sd / "switch/torrserver-cache/tasks.txt");
    assert(tasksFile.find("TASK 1 01009b90006dc000 01009b90006dc800 458752") !=
           std::string::npos);

    // Uninstall removes exefs, boot2.flag, tasks.txt, and managed hosts block.
    assert(svc.uninstallSysmodule(err));
    auto stAfter = svc.inspectInstallStatus();
    assert(!stAfter.exefsInstalled);
    assert(!stAfter.bootFlagEnabled);
    assert(!stAfter.hostsConfigured);

    fs::remove_all(tmp, ec);
}

void testSleepDownloadsSystemSettings() {
    // Missing or no-[bgtc] INI uses factory defaults -> enabled.
    assert(systemSettingsHasHalfAwakeEnabled(""));
    assert(systemSettingsHasHalfAwakeEnabled("[atmosphere]\nfoo=u8!0x1\n"));

    const std::string disabledIni =
        "[atmosphere]\n"
        "dmnt_cheats_enabled_by_default=u8!0x0\n"
        "\n"
        "[bgtc]\n"
        "enable_halfawake=u32!0x0\n"
        "minimum_interval_normal=u32!0x7FFFFFFF\n"
        "minimum_interval_save=u32!0x7FFFFFFF\n"
        "battery_threshold_save=u32!0x64\n"
        "battery_threshold_stop=u32!0x64\n"
        "\n"
        "[prepo]\n"
        "transmission_interval_min=u32!0x7FFFFFFF\n"
        "\n"
        "[systemupdate]\n"
        "bgnup_retry_seconds=u32!0x7FFFFFFF\n";

    assert(!systemSettingsHasHalfAwakeEnabled(disabledIni));

    const std::string enabledIni = enableHalfAwakeInSystemSettings(disabledIni);
    assert(systemSettingsHasHalfAwakeEnabled(enabledIni));
    assert(enabledIni.find("enable_halfawake=u32!0x1\n") != std::string::npos);
    assert(enabledIni.find("minimum_interval_normal=u32!0x4b0\n") != std::string::npos);
    assert(enabledIni.find("minimum_interval_save=u32!0x15180\n") != std::string::npos);
    assert(enabledIni.find("battery_threshold_save=u32!0x14\n") != std::string::npos);
    assert(enabledIni.find("battery_threshold_stop=u32!0x14\n") != std::string::npos);
    // Anti-telemetry sections must remain untouched.
    assert(enabledIni.find("[prepo]\ntransmission_interval_min=u32!0x7FFFFFFF\n") !=
           std::string::npos);
    assert(enabledIni.find("[systemupdate]\nbgnup_retry_seconds=u32!0x7FFFFFFF\n") !=
           std::string::npos);
    // Idempotent.
    assert(enableHalfAwakeInSystemSettings(enabledIni) == enabledIni);

    // End-to-end file write + one-time .bak creation.
    const fs::path tmp =
        fs::temp_directory_path() / "pipensx_test_native_sleep";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    writeText(tmp / "atmosphere/config/system_settings.ini", disabledIni);

    NativeInstallService svc(tmp.string(), (tmp / "romfs").string());
    assert(!svc.inspectInstallStatus().sleepDownloadsEnabled);

    bool needsReboot = false;
    std::string err;
    assert(svc.enableSleepDownloads(needsReboot, err));
    assert(needsReboot);
    assert(svc.inspectInstallStatus().sleepDownloadsEnabled);
    assert(readText(tmp / "atmosphere/config/system_settings.ini.bak") == disabledIni);

    // Second call is a no-op.
    assert(svc.enableSleepDownloads(needsReboot, err));
    assert(!needsReboot);

    fs::remove_all(tmp, ec);
}

void testUltraNxHandoff() {
    const fs::path tmp =
        fs::temp_directory_path() / "pipensx_native_unx_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);

    std::vector<NativeHttpRequest> posted;
    NativeHttpTransport mockNative =
        [&](const NativeHttpRequest& req, NativeHttpResponse& resp,
            std::string&) -> bool {
        if (req.path == "/pipensx/status") {
            resp.status = 200;
            resp.body =
                R"({"ok":true,"version":"0.1.0","protocol":1,"torrserver_url":"","torrserver_ok":false,"indexed_titles":0,"pinned_tasks":0,"active_streams":0})";
            return true;
        }
        if (req.path == "/pipensx/task") {
            posted.push_back(req);
            resp.status = 200;
            resp.body = R"({"ok":true,"prepared":true,"cnmt_size":512,"has_tik":true})";
            return true;
        }
        resp.status = 404;
        return true;
    };

    UltraNxTransport mockUnx =
        [](const UltraNxHttpRequest& req, UltraNxHttpResponse& resp,
           std::string&) -> bool {
        if (req.url.find("/games/download/01009B90006DC000/base") != std::string::npos) {
            resp.status = 302;
            resp.location = "https://cdn.ultranx.ru/files/base.nsz?sig=abc";
            return true;
        }
        if (req.url.find("/games/download/01009B90006DC000/update") != std::string::npos) {
            resp.status = 302;
            resp.location = "https://cdn.ultranx.ru/files/upd.nsp?sig=def";
            return true;
        }
        resp.status = 404;
        return true;
    };

    NativeInstallService svc(tmp.string(), (tmp / "romfs").string(), mockNative);
    NativeUltraNxHandoffRequest req;
    req.creds.accessToken = "jwt-token";
    req.baseTitleId = "01009B90006DC000";
    req.game.titleId = "01009B90006DC000";
    req.game.hasBase = true;
    req.game.baseSize = 123456;
    req.game.baseExtension = "nsz";
    req.game.hasUpdate = true;
    req.game.updateSize = 65432;
    req.game.updateVersion = "v131072";
    req.game.updateExtension = "nsp";
    req.transport = mockUnx;

    std::atomic<bool> cancelled{false};
    NativeHandoffResult res = svc.handoffUltraNx(req, cancelled);
    assert(res.ok);
    assert(res.tasks.size() == 2);
    assert(!res.tasks[0].isPatch);
    assert(res.tasks[0].isNsz);
    assert(res.tasks[0].directUrl == "https://cdn.ultranx.ru/files/base.nsz?sig=abc");
    assert(res.tasks[1].isPatch);
    assert(res.tasks[1].titleId == "01009b90006dc800");
    assert(res.tasks[1].version == 131072);
    assert(!res.tasks[1].isNsz);
    assert(res.tasks[1].directUrl == "https://cdn.ultranx.ru/files/upd.nsp?sig=def");

    assert(posted.size() == 2);
    assert(posted[0].body.find("\"direct_url\":\"https://cdn.ultranx.ru/files/base.nsz?sig=abc\"") != std::string::npos);
    assert(posted[1].body.find("\"direct_url\":\"https://cdn.ultranx.ru/files/upd.nsp?sig=def\"") != std::string::npos);

    const std::string tasksTxt =
        readText(tmp / "switch/torrserver-cache/tasks.txt");
    assert(tasksTxt.find("URLTASK 0 01009b90006dc000 01009b90006dc000 0 123456 1 https://cdn.ultranx.ru/files/base.nsz?sig=abc") != std::string::npos);
    assert(tasksTxt.find("URLTASK 1 01009b90006dc000 01009b90006dc800 131072 65432 0 https://cdn.ultranx.ru/files/upd.nsp?sig=def") != std::string::npos);

    fs::remove_all(tmp, ec);
}

void testLiveStatusProgressAndPinnedTasks() {
    // Extended status payload with fast-forward progress and speed
    NativeSysmoduleLiveStatus live;
    const std::string statusJson =
        R"({"ok":true,"version":"1.10.0","protocol":1,"torrserver_url":"http://ts.local","torrserver_ok":true,"indexed_titles":3,"pinned_tasks":2,"active_streams":1,"active_tid":"01002b30028f6000","active_bytes":999030784,"active_total":1177206784,"active_phase":"fast_forward","active_speed_bps":3500000,"ff_done":450000000,"ff_target":999030784,"retry_count":2})";
    assert(parseNativeLiveStatusJson(statusJson, live));
    assert(live.reachable);
    assert(live.activePhase == "fast_forward");
    assert(live.activeSpeedBps == 3500000ULL);
    assert(live.ffDone == 450000000ULL);
    assert(live.ffTarget == 999030784ULL);
    assert(live.retryCount == 2u);

    // Pinned tasks JSON parsing + fetch + remove
    const fs::path tmp =
        fs::temp_directory_path() / "pipensx_native_tasks_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    writeText(tmp / "switch/torrserver-cache/tasks.txt",
              "URLTASK 0 01002b30028f6000 01002b30028f6000 0 1177206784 1 https://cdn/celeste.nsz\n"
              "TASK 1 01009b90006dc000 01009b90006dc800 458752 4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31 469 251396680 0\n");

    std::string deletedBody;
    NativeHttpTransport mockHttp =
        [&](const NativeHttpRequest& req, NativeHttpResponse& resp,
            std::string&) -> bool {
        if (req.method == "GET" && req.path == "/pipensx/tasks") {
            resp.status = 200;
            resp.body =
                R"({"tasks":[{"base_tid":"01002b30028f6000","title_id":"01002b30028f6000","is_patch":false,"version":0,"hash":"","file_id":0,"file_size":1177206784,"is_nsz":true,"direct":true},{"base_tid":"01009b90006dc000","title_id":"01009b90006dc800","is_patch":true,"version":458752,"hash":"4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31","file_id":469,"file_size":251396680,"is_nsz":false,"direct":false}]})";
            return true;
        }
        if (req.method == "POST" && req.path == "/pipensx/task/delete") {
            deletedBody = req.body;
            resp.status = 200;
            resp.body = R"({"ok":true,"removed":true})";
            return true;
        }
        resp.status = 404;
        return true;
    };

    NativeInstallService svc(tmp.string(), (tmp / "romfs").string(), mockHttp);
    std::vector<NativePinnedTask> tasks;
    std::string err;
    assert(svc.fetchPinnedTasks(tasks, err));
    assert(tasks.size() == 2);
    assert(tasks[0].baseTitleId == "01002b30028f6000" && tasks[0].direct && tasks[0].isNsz);
    assert(tasks[1].baseTitleId == "01009b90006dc000" && tasks[1].isPatch && !tasks[1].direct);

    assert(svc.removePinnedTask("01002B30028F6000", err));
    assert(deletedBody.find("\"base_tid\":\"01002b30028f6000\"") != std::string::npos);
    const std::string afterTxt =
        readText(tmp / "switch/torrserver-cache/tasks.txt");
    assert(afterTxt.find("01002b30028f6000") == std::string::npos);
    assert(afterTxt.find("01009b90006dc000") != std::string::npos);

    fs::remove_all(tmp, ec);
}

} // namespace

int main() {
    testConfigMerge();
    testHostsMergeAndRemove();
    testSelectNativePackages();
    testInstallLifecycleAndHandoff();
    testSleepDownloadsSystemSettings();
    testUltraNxHandoff();
    testLiveStatusProgressAndPinnedTasks();
    std::cout << "test_native_install: OK\n";
    return 0;
}
