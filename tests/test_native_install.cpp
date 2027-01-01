#include "app/native_install_service.hpp"
#include "native_sysmodule/config.h"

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

    // HTTPS with Basic Auth and optional reverse-proxy path prefix.
    const std::string httpsCfg = mergeTorrserverConfig(
        "", "https://alice:s3cr3t@ts.example.com/torrserver/");
    assert(parseTorrserverConfigUrl(httpsCfg) ==
           "https://alice:s3cr3t@ts.example.com/torrserver");

    // Sysmodule config URL parsing for HTTP, HTTPS, Basic Auth, ports, and subpaths.
    {
        TsConfig cfg;
        ts_config_defaults(&cfg);
        assert(!cfg.is_https);
        assert(cfg.port == 80);
        assert(std::string(cfg.host) == "torrserver.home");
        assert(std::string(cfg.base_path).empty());
        assert(std::string(cfg.auth_b64).empty());

        std::snprintf(cfg.url, sizeof(cfg.url),
                      "https://alice:s3cr3t@ts.example.com");
        ts_config_parse_url(&cfg);
        assert(cfg.is_https);
        assert(cfg.port == 443);
        assert(std::string(cfg.host) == "ts.example.com");
        assert(std::string(cfg.base_path).empty());
        // base64("alice:s3cr3t") == "YWxpY2U6czNjcjN0"
        assert(std::string(cfg.auth_b64) == "YWxpY2U6czNjcjN0");

        ts_config_defaults(&cfg);
        std::snprintf(cfg.url, sizeof(cfg.url),
                      "https://user:p@ss@ts.example.com:8443/torrserver/");
        ts_config_parse_url(&cfg);
        assert(cfg.is_https);
        assert(cfg.port == 8443);
        assert(std::string(cfg.host) == "ts.example.com");
        assert(std::string(cfg.base_path) == "/torrserver");
        // base64("user:p@ss") == "dXNlcjpwQHNz"
        assert(std::string(cfg.auth_b64) == "dXNlcjpwQHNz");

        // Percent-encoded credentials from TorrserverProvider::composeUrl.
        ts_config_defaults(&cfg);
        std::snprintf(
            cfg.url, sizeof(cfg.url), "%s",
            "https://alice:p%40ss%3A1@ts.example.com:8443/torrserver");
        ts_config_parse_url(&cfg);
        assert(cfg.is_https);
        assert(cfg.port == 8443);
        assert(std::string(cfg.host) == "ts.example.com");
        assert(std::string(cfg.base_path) == "/torrserver");
        // base64("alice:p@ss:1") == "YWxpY2U6cEBzczox"
        assert(std::string(cfg.auth_b64) == "YWxpY2U6cEBzczox");

        ts_config_defaults(&cfg);
        std::snprintf(cfg.url, sizeof(cfg.url), "http://192.168.1.50:8090/");
        ts_config_parse_url(&cfg);
        assert(!cfg.is_https);
        assert(cfg.port == 8090);
        assert(std::string(cfg.host) == "192.168.1.50");
        assert(std::string(cfg.base_path).empty());
    }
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

    // Complete manual hosts setup (without markers) is preserved verbatim.
    const std::string manual =
        "# manual POC\n127.0.0.1 *nintendo*\n";
    assert(mergeManagedHostsBlock(manual, tpl) == manual);

    // Partial manual hosts setup (missing domains like pegasus/dragonst/tigers)
    // MUST receive the managed 25-host block.
    const std::string realTpl = readText("resources/native-install/hosts-emummc.txt");
    const std::string partialManual =
        "0.0.0.0 *nintendo*\n"
        "127.0.0.1 atum.hac.lp1.d4c.nintendo.net\n";
    assert(hostsContentHasNimRedirect(partialManual));
    assert(!simulateDnsMitmResolvesAllNimDomains(partialManual));
    const std::string repairedPartial = mergeManagedHostsBlock(partialManual, realTpl);
    assert(repairedPartial.find(kNativeHostsMarkerStart) != std::string::npos);
    assert(simulateDnsMitmResolvesAllNimDomains(repairedPartial));

    // Atmosphère dns_mitm is LAST-MATCH-WINS: catch-all `0.0.0.0 *nintendo*`
    // MUST come BEFORE our 127.0.0.1 block.
    const std::string withBlock = mergeManagedHostsBlock("0.0.0.0 *nintendo*\n", realTpl);
    assert(withBlock.find("0.0.0.0 *nintendo*") <
           withBlock.find("127.0.0.1 atum.hac.lp1.d4c.nintendo.net"));
    assert(hostsContentHasNimRedirect(withBlock));
    assert(simulateDnsMitmResolvesAllNimDomains(withBlock));

    // Reversed order (catch-all AFTER 127.0.0.1) MUST be detected as broken!
    const std::string brokenOrder = realTpl + "\n0.0.0.0 *nintendo*\n";
    assert(!hostsContentHasNimRedirect(brokenOrder));
    assert(!simulateDnsMitmResolvesAllNimDomains(brokenOrder));

    // Merging over an old prepended managed block upgrades it to appended order.
    const std::string oldPrepended =
        std::string(kNativeHostsMarkerStart) + "\n" + realTpl + "\n" +
        kNativeHostsMarkerEnd + "\n\n0.0.0.0 *nintendo*\n";
    assert(!hostsContentHasNimRedirect(oldPrepended));
    const std::string upgraded = mergeManagedHostsBlock(oldPrepended, realTpl);
    assert(hostsContentHasNimRedirect(upgraded));
    assert(simulateDnsMitmResolvesAllNimDomains(upgraded));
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
              readText("resources/native-install/hosts-emummc.txt"));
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
                "{\"ok\":true,\"version\":\"1.9.0\",\"protocol\":2,"
                "\"torrserver_url\":\"http://torrserver.home\","
                "\"torrserver_ok\":true,\"torrserver_version\":\"MatriX.147\","
                "\"indexed_titles\":2,\"pinned_tasks\":1,"
                "\"active_streams\":0,\"active_tid\":\"\","
                "\"active_bytes\":0,\"active_total\":0}";
            return true;
        }
        if (req.path == "/pipensx/task/check") {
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

static constexpr const char* kTestValidProdKeys =
    "# Lockpick_RCM test fixture\n"
    "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
    "key_area_key_application_00 = fedcba9876543210fedcba9876543210\n";

    writeText(sd / "switch/prod.keys", kTestValidProdKeys);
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

void testSysmmcHostsDefaultInheritanceAndBackupRestore() {
    const fs::path tmp =
        fs::temp_directory_path() / "pipensx_test_native_sysmmc_backup";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    const fs::path sd = tmp / "sd";
    const fs::path romfs = tmp / "romfs";

    writeText(romfs / "native-install/exefs.nsp", "FAKE_EXEFS_V1");
    writeText(romfs / "native-install/toolbox.json", "{\"name\":\"pipensx\"}\n");
    writeText(romfs / "native-install/hosts-emummc.txt",
              readText("resources/native-install/hosts-emummc.txt"));
    writeText(romfs / "native-install/patches/disable_ca_verification/TESTCA.ips",
              "PATCHEOF");
    writeText(romfs / "native-install/patches/ignore_blank_client_pki/TESTPKI1.ips",
              "PATCHEOF");

    // Pre-existing user default.txt (catch-all block) + UltraNX-style system_settings.ini.
    const std::string userDefaultHosts =
        "# user anti-ban block\n"
        "0.0.0.0 *nintendo*\n";
    writeText(sd / "atmosphere/hosts/default.txt", userDefaultHosts);

    const std::string ultraIni =
        "[atmosphere]\n"
        "enable_dns_mitm=u8!0x0\n"
        "dmnt_cheats_enabled_by_default=u8!0x0\n"
        "\n"
        "[bgtc]\n"
        "enable_halfawake=u32!0x0\n"
        "minimum_interval_normal=u32!0x7FFFFFFF\n"
        "\n"
        "[ns.notification]\n"
        "enable_network_update=u8!0x0\n"
        "enable_download_task_list=u8!0x0\n"
        "enable_download_ticket=u8!0x0\n"
        "retry_interval_min=u32!0x7FFFFFFF\n"
        "retry_interval_max=u32!0x7FFFFFFF\n"
        "\n"
        "[prepo]\n"
        "transmission_interval_min=u32!0x7FFFFFFF\n";
    writeText(sd / "atmosphere/config/system_settings.ini", ultraIni);

    assert(!systemSettingsHasDnsMitmEnabled(ultraIni));
    assert(!systemSettingsHasHalfAwakeEnabled(ultraIni));
    assert(!systemSettingsHasNotificationsEnabled(ultraIni));
    const std::string prepared = prepareNativeSystemSettings(ultraIni);
    assert(systemSettingsHasDnsMitmEnabled(prepared));
    assert(systemSettingsHasHalfAwakeEnabled(prepared));
    assert(systemSettingsHasNotificationsEnabled(prepared));
    assert(prepared.find("enable_network_update=u8!0x0\n") != std::string::npos);
    assert(prepared.find("enable_download_task_list=u8!0x1\n") != std::string::npos);
    assert(prepared.find("enable_download_ticket=u8!0x1\n") != std::string::npos);
    assert(prepared.find("retry_interval_min=u32!0x3c\n") != std::string::npos);
    assert(prepared.find("retry_interval_max=u32!0xe10\n") != std::string::npos);
    assert(prepared.find("[prepo]\ntransmission_interval_min=u32!0x7FFFFFFF\n") !=
           std::string::npos);
    assert(prepareNativeSystemSettings(prepared) == prepared);
    // Empty INI stays empty (uses factory defaults).
    assert(prepareNativeSystemSettings("").empty());

    NativeHttpTransport offlineHttp = [](const NativeHttpRequest&,
                                         NativeHttpResponse&,
                                         std::string& err) -> bool {
        err = "offline";
        return false;
    };

    writeText(sd / "switch/prod.keys",
              "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
              "key_area_key_application_00 = fedcba9876543210fedcba9876543210\n");
    NativeInstallService svc(sd.string(), romfs.string(), offlineHttp, {},
                             SwitchMmcTarget::SysMmc);

    const auto stBefore = svc.inspectInstallStatus();
    assert(stBefore.activeMmcIsSysmmc);
    assert(!stBefore.hostsConfigured);
    assert(!stBefore.sleepDownloadsEnabled);
    assert(!stBefore.notificationsEnabled);
    assert(!stBefore.dnsMitmEnabled);
    assert(!stBefore.systemSettingsBackupPresent);

    bool needsReboot = false;
    std::string err;
    assert(svc.installSysmodule("http://torrserver.home", needsReboot, err));
    assert(needsReboot);

    // Must write sysmmc.txt (NOT emummc.txt), preserve default.txt rules ABOVE
    // our 127.0.0.1 nim block because Atmosphère dns_mitm is LAST-MATCH-WINS.
    assert(!fs::exists(sd / "atmosphere/hosts/emummc.txt"));
    const std::string sysHosts = readText(sd / "atmosphere/hosts/sysmmc.txt");
    const size_t nimPos = sysHosts.find("127.0.0.1 atum.hac.lp1.d4c.nintendo.net");
    const size_t blockPos = sysHosts.find("0.0.0.0 *nintendo*");
    assert(nimPos != std::string::npos);
    assert(blockPos != std::string::npos);
    assert(blockPos < nimPos);

    // system_settings.ini patched automatically + one-time .bak saved!
    const auto stInstalled = svc.inspectInstallStatus();
    assert(stInstalled.fullyInstalled());
    assert(stInstalled.sleepDownloadsEnabled);
    assert(stInstalled.notificationsEnabled);
    assert(stInstalled.dnsMitmEnabled);
    assert(stInstalled.systemSettingsBackupPresent);
    assert(!stInstalled.updateAvailable);
    assert(readText(sd / "atmosphere/config/system_settings.ini.bak") == ultraIni);

    // Adding a new bundled IPS patch triggers updateAvailable even if exefs.nsp
    // did not change.
    writeText(romfs / "native-install/patches/ignore_blank_client_pki/TESTPKI2.ips",
              "PATCH2EOF");
    assert(svc.inspectInstallStatus().updateAvailable);
    assert(svc.installSysmodule("http://torrserver.home", needsReboot, err));
    assert(needsReboot);
    assert(!svc.inspectInstallStatus().updateAvailable);
    assert(fs::exists(sd / "atmosphere/exefs_patches/ignore_blank_client_pki/TESTPKI2.ips"));

    // Manual restore restores exact original INI and removes .bak.
    assert(svc.restoreSystemSettingsBackup(needsReboot, err));
    assert(needsReboot);
    assert(readText(sd / "atmosphere/config/system_settings.ini") == ultraIni);
    assert(!fs::exists(sd / "atmosphere/config/system_settings.ini.bak"));
    assert(!svc.inspectInstallStatus().systemSettingsBackupPresent);

    // ensureAtmosphereConfigs re-applies system_settings.ini with backup.
    assert(svc.ensureAtmosphereConfigs(needsReboot, err));
    assert(needsReboot);
    assert(svc.inspectInstallStatus().sleepDownloadsEnabled);
    assert(svc.inspectInstallStatus().dnsMitmEnabled);
    assert(svc.inspectInstallStatus().systemSettingsBackupPresent);

    // Uninstall removes seeded sysmmc.txt (so default.txt takes over again),
    // removes manifest-tracked IPS + cfg + cache, AND restores system_settings.ini.
    assert(svc.uninstallSysmodule(err));
    assert(!fs::exists(sd / "atmosphere/hosts/sysmmc.txt"));
    assert(!fs::exists(sd / "switch/torrserver-sys.cfg"));
    assert(!fs::exists(sd / "switch/pipensx/native_install_manifest.json"));
    assert(!fs::exists(sd / "atmosphere/exefs_patches/ignore_blank_client_pki/TESTPKI2.ips"));
    assert(readText(sd / "atmosphere/hosts/default.txt") == userDefaultHosts);
    assert(readText(sd / "atmosphere/config/system_settings.ini") == ultraIni);
    assert(!fs::exists(sd / "atmosphere/config/system_settings.ini.bak"));

    fs::remove_all(tmp, ec);
}

void testSslBuildIdAndOnDeviceGenerationManifestUninstall() {
    const fs::path tmp =
        fs::temp_directory_path() / "pipensx_test_native_ssl_dynamic";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    const fs::path sd = tmp / "sd";
    const fs::path romfs = tmp / "romfs";

    writeText(romfs / "native-install/exefs.nsp", "FAKE_EXEFS_V1");
    writeText(romfs / "native-install/hosts-emummc.txt",
              readText("resources/native-install/hosts-emummc.txt"));
    // Unrelated user IPS patch on SD that MUST survive uninstall!
    writeText(sd / "atmosphere/exefs_patches/disable_ca_verification/USEROTHER.ips",
              "KEEPME");

    // Build an uncompressed NSO0 with a brand-new Build ID not bundled in RomFS.
    const std::string fakeBid = "11223344556677889900AABBCCDDEEFF00112233";
    const uint8_t bidBytes[32] = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0x00, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF,
        0x00, 0x11, 0x22, 0x33,
    };
    std::vector<uint8_t> text(0x2000, 0);
    auto putW = [&](size_t off, uint32_t w) {
        text[off + 0] = static_cast<uint8_t>(w & 0xFFu);
        text[off + 1] = static_cast<uint8_t>((w >> 8) & 0xFFu);
        text[off + 2] = static_cast<uint8_t>((w >> 16) & 0xFFu);
        text[off + 3] = static_cast<uint8_t>((w >> 24) & 0xFFu);
    };
    for (size_t off = 0; off < text.size(); off += 4)
        putW(off, 0xD503201Fu);
    // CA#1 at 0x200
    putW(0x1F0, 0x12800008u); putW(0x1F4, 0x91051289u);
    putW(0x1F8, 0xF9001E9Fu); putW(0x1FC, 0xB9004288u);
    putW(0x200, 0xD2800068u); putW(0x204, 0x91066280u);
    putW(0x208, 0xF2C00028u); putW(0x20C, 0x2A1F03E1u);
    putW(0x210, 0xF900CA9Fu); putW(0x214, 0xF9000128u);
    // CA#2 at 0x400, CA#3 at 0x454
    putW(0x3F8, 0x12000688u); putW(0x3FC, 0x71000D1Fu); putW(0x400, 0x540000A0u);
    putW(0x414, 0x362001D4u); putW(0x418, 0x528002A8u);
    putW(0x41C, 0x0A080288u); putW(0x420, 0x7100551Fu);
    putW(0x44C, 0x12001688u); putW(0x450, 0xAA1303E0u); putW(0x454, 0xB9014668u);
    // PKI at 0x800
    putW(0x7EC, 0xB4000320u); putW(0x7F0, 0xAA0003E2u);
    putW(0x7F4, 0x910102A0u); putW(0x7F8, 0x910063A1u);
    putW(0x7FC, 0x94000100u); putW(0x800, 0x34000400u);
    putW(0x880, 0xF9400FA8u); putW(0x884, 0xAA1F03E0u); putW(0x888, 0xF9000268u);

    std::vector<uint8_t> nso(0x100 + text.size(), 0);
    std::memcpy(nso.data(), "NSO0", 4);
    auto putNsoW = [&](size_t off, uint32_t w) {
        nso[off + 0] = static_cast<uint8_t>(w & 0xFFu);
        nso[off + 1] = static_cast<uint8_t>((w >> 8) & 0xFFu);
        nso[off + 2] = static_cast<uint8_t>((w >> 16) & 0xFFu);
        nso[off + 3] = static_cast<uint8_t>((w >> 24) & 0xFFu);
    };
    putNsoW(0x10, 0x100u);
    putNsoW(0x18, static_cast<uint32_t>(text.size()));
    std::memcpy(nso.data() + 0x40, bidBytes, 32);
    putNsoW(0x60, static_cast<uint32_t>(text.size()));
    std::memcpy(nso.data() + 0x100, text.data(), text.size());

    NativeHttpTransport offlineHttp = [](const NativeHttpRequest&,
                                         NativeHttpResponse&,
                                         std::string& err) -> bool {
        err = "offline";
        return false;
    };
    SslBuildIdProvider bidProv = [&](std::string& out, std::string&) -> bool {
        out = fakeBid;
        return true;
    };
    SslNsoProvider nsoProv = [&](std::vector<uint8_t>& out, std::string&) -> bool {
        out = nso;
        return true;
    };

    writeText(sd / "switch/prod.keys",
              "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
              "key_area_key_application_00 = fedcba9876543210fedcba9876543210\n");
    NativeInstallService svc(sd.string(), romfs.string(), offlineHttp, {},
                             SwitchMmcTarget::EmuMmc, bidProv, nsoProv);

    // Before install: USEROTHER.ips on SD must NOT trick exact Build ID check!
    const auto st0 = svc.inspectInstallStatus();
    assert(st0.sslPatch.detectedBuildId == fakeBid);
    assert(!st0.sslPatchesInstalled);
    assert(!st0.sslPatch.bothBundled());
    assert(st0.sslPatch.canGenerateOnDevice);

    bool needsReboot = false;
    std::string err;
    assert(svc.installSysmodule("http://torrserver.home", needsReboot, err));
    assert(needsReboot);

    const auto st1 = svc.inspectInstallStatus();
    assert(st1.fullyInstalled());
    assert(st1.sslPatchesInstalled);
    assert(st1.sslPatch.generatedOnDevice);
    assert(fs::exists(sd / "atmosphere/exefs_patches/disable_ca_verification" / (fakeBid + ".ips")));
    assert(fs::exists(sd / "atmosphere/exefs_patches/ignore_blank_client_pki" / (fakeBid + ".ips")));

    // Uninstall removes generated patches, keeps USEROTHER.ips intact!
    assert(svc.uninstallSysmodule(err));
    assert(!fs::exists(sd / "atmosphere/exefs_patches/disable_ca_verification" / (fakeBid + ".ips")));
    assert(!fs::exists(sd / "atmosphere/exefs_patches/ignore_blank_client_pki" / (fakeBid + ".ips")));
    assert(fs::exists(sd / "atmosphere/exefs_patches/disable_ca_verification/USEROTHER.ips"));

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

    bool rejectUpdate = true;
    bool failReload = false;
    std::vector<NativeHttpRequest> posted;
    NativeHttpTransport mockNative =
        [&](const NativeHttpRequest& req, NativeHttpResponse& resp,
            std::string&) -> bool {
        if (failReload && req.path == "/pipensx/reload") {
            resp.status = 503;
            return true;
        }
        if (req.path == "/pipensx/status" || req.path == "/pipensx/reload") {
            resp.status = 200;
            resp.body =
                R"({"ok":true,"version":"0.1.0","protocol":2,"torrserver_url":"","torrserver_ok":false,"indexed_titles":0,"pinned_tasks":0,"active_streams":0})";
            return true;
        }
        if (req.path == "/pipensx/task/check") {
            posted.push_back(req);
            if (rejectUpdate && posted.size() == 2) {
                resp.status = 422;
                resp.body = R"({"error":"ncz_window_too_large"})";
                return true;
            }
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

    writeText(tmp / "switch/prod.keys",
              "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
              "key_area_key_application_00 = fedcba9876543210fedcba9876543210\n");
    NativeInstallService svc(tmp.string(), (tmp / "romfs").string(), mockNative);
    NativeUltraNxHandoffRequest req;
    req.creds.deviceToken = "device-token";
    req.creds.deviceSn = "APP-TEST0001";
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
    auto rejected = svc.handoffUltraNx(req, cancelled);
    assert(!rejected.ok && rejected.windowTooLarge);
    assert(!fs::exists(tmp / "switch/torrserver-cache/tasks.txt"));
    rejectUpdate = false;
    failReload = true;
    const auto path = tmp / "switch/torrserver-cache/tasks.txt";
    writeText(path, "previous task list\n");
    assert(!svc.handoffUltraNx(req, cancelled).ok);
    assert(readText(path) == "previous task list\n");
    failReload = false;
    posted.clear();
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
    testSysmmcHostsDefaultInheritanceAndBackupRestore();
    testSslBuildIdAndOnDeviceGenerationManifestUninstall();
    testSleepDownloadsSystemSettings();
    // System RAM safety guard tests:
    {
        assert(kNativeFootprintBytes == (23ULL << 20));
        assert(kNativeReserveBytes == (8ULL << 20));
        assert(kNativeSysmoduleMinFreeRamBytes == (31ULL << 20));
        assert(!supportsNativeBackground(0) && !supportsNativeBackground(22));
        assert(supportsNativeBackground(23) && supportsNativeBackground(24));
        for (bool same : {false, true}) {
            auto required = same ? kNativeReserveBytes : kNativeSysmoduleMinFreeRamBytes;
            const auto unknown = evaluateNativeSystemRam(false, UINT64_MAX, same);
            assert(!unknown.checked && !unknown.sufficient);
            assert(!evaluateNativeSystemRam(true, required - 1, same).sufficient);
            assert(evaluateNativeSystemRam(true, required, same).sufficient);
        }
        // Only an up-to-date protocol 2 binary may be credited as already running.
        NativeSysmoduleInstallStatus st{};
        NativeSysmoduleLiveStatus live{};
        st.exefsInstalled = true;
        st.updateAvailable = false;
        live.reachable = true;
        live.protocol = 2;
        assert(isSameNativeBinaryRunning(st, live));
        live.protocol = 1;
        assert(!isSameNativeBinaryRunning(st, live));
        live.protocol = 2;
        st.updateAvailable = true;
        assert(!isSameNativeBinaryRunning(st, live));
        st.updateAvailable = false;
        live.reachable = false;
        assert(!isSameNativeBinaryRunning(st, live));
    }
    // Exosphere enable_mem_mode=1 helper + backup/restore tests:
    {
        const std::string origExo =
            "# comment\n"
            "[exosphere]\n"
            "blank_prodinfo_sysmmc=1\n"
            "blank_prodinfo_emummc=1\n"
            "enable_mem_mode=0\n";
        assert(!exosphereHasMemModeEnabled(origExo));
        const std::string patched = setExosphereMemModeEnabled(origExo);
        assert(exosphereHasMemModeEnabled(patched));
        assert(patched.find("blank_prodinfo_sysmmc=1\n") != std::string::npos);
        assert(patched.find("blank_prodinfo_emummc=1\n") != std::string::npos);
        assert(patched.find("enable_mem_mode=1\n") != std::string::npos);
        assert(setExosphereMemModeEnabled(patched) == patched);

        const fs::path tmp =
            fs::temp_directory_path() / "pipensx_test_native_exosphere";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        writeText(tmp / "exosphere.ini", origExo);

        NativeInstallService svc(tmp.string(), (tmp / "romfs").string());
        assert(!svc.inspectInstallStatus().exosphereMemModeEnabled);
        assert(!svc.inspectInstallStatus().exosphereBackupPresent);

        bool needsReboot = false;
        std::string err;
        assert(svc.enableExosphereMemMode(needsReboot, err));
        assert(needsReboot);
        assert(svc.inspectInstallStatus().exosphereMemModeEnabled);
        assert(svc.inspectInstallStatus().exosphereBackupPresent);
        assert(svc.inspectInstallStatus().hasAnyConfigBackup());
        assert(readText(tmp / "exosphere.ini.bak") == origExo);

        // Idempotent second call.
        assert(svc.enableExosphereMemMode(needsReboot, err));
        assert(!needsReboot);

        // Unified backup restore restores exosphere.ini verbatim and cleans .bak.
        assert(svc.restoreConfigBackups(needsReboot, err));
        assert(needsReboot);
        assert(readText(tmp / "exosphere.ini") == origExo);
        assert(!fs::exists(tmp / "exosphere.ini.bak"));
        assert(!svc.inspectInstallStatus().exosphereBackupPresent);

        fs::remove_all(tmp, ec);
    }
    // Test mandatory prod.keys validation (Lockpick_RCM requirement).
    {
        assert(!prodKeysContentHasRequiredKeys(""));
        assert(!prodKeysContentHasRequiredKeys(
            "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"));
        assert(!prodKeysContentHasRequiredKeys(
            "key_area_key_application_00 = fedcba9876543210fedcba9876543210\n"));
        assert(!prodKeysContentHasRequiredKeys(
            "header_key = too_short\n"
            "key_area_key_application_00 = fedcba9876543210fedcba9876543210\n"));
        assert(prodKeysContentHasRequiredKeys(
            "# comment\n"
            "HEADER_KEY = 0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF # inline\n"
            "key_area_key_application_0a = fedcba9876543210fedcba9876543210\n"));

        const fs::path tmp =
            fs::temp_directory_path() / "pipensx_test_native_prod_keys";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        const fs::path sd = tmp / "sd";
        const fs::path romfs = tmp / "romfs";
        writeText(romfs / "native-install/exefs.nsp", "FAKE_EXEFS");
        writeText(romfs / "native-install/hosts-emummc.txt",
                  readText("resources/native-install/hosts-emummc.txt"));

        NativeInstallService svc(sd.string(), romfs.string());
        const auto stMissing = svc.inspectInstallStatus();
        assert(!stMissing.prodKeysPresent);
        assert(!stMissing.fullyInstalled());

        bool needsReboot = false;
        std::string err;
        assert(!svc.installSysmodule("http://torrserver.home", needsReboot, err));
        assert(err.find("Lockpick_RCM") != std::string::npos);

        std::atomic<bool> cancelled{false};
        NativeHandoffRequest tsReq;
        tsReq.torrserverUrl = "http://torrserver.home";
        tsReq.baseTitleId = "01009b90006dc000";
        auto tsRes = svc.handoff(tsReq, cancelled);
        assert(!tsRes.ok && tsRes.error.find("Lockpick_RCM") != std::string::npos);

        NativeUltraNxHandoffRequest unxReq;
        unxReq.creds.deviceToken = "tok";
        unxReq.baseTitleId = "01009b90006dc000";
        unxReq.game.hasBase = true;
        auto unxRes = svc.handoffUltraNx(unxReq, cancelled);
        assert(!unxRes.ok && unxRes.error.find("Lockpick_RCM") != std::string::npos);

        // Alternate fallback path sdmc:/prod.keys is also accepted.
        writeText(sd / "prod.keys",
                  "header_key = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
                  "key_area_key_application_00 = fedcba9876543210fedcba9876543210\n");
        const auto stPresent = svc.inspectInstallStatus();
        assert(stPresent.prodKeysPresent);
        assert(!stPresent.prodKeysPath.empty());

        fs::remove_all(tmp, ec);
    }
    testUltraNxHandoff();
    testLiveStatusProgressAndPinnedTasks();
    {
        // Verify transient connect/timeout retries vs immediate failure on non-transient curl rc.
        int transientCalls = 0;
        NativeHttpTransport flakyHttp = [&](const NativeHttpRequest& req,
                                            NativeHttpResponse& resp,
                                            std::string& err) -> bool {
            ++transientCalls;
            if (transientCalls < 3) {
                err = "Local sysmodule unreachable (" + req.method + " " +
                      req.path + ", curl rc=7): Couldn't connect to server";
                return false;
            }
            resp.status = 200;
            resp.body = "{\"tasks\":[]}";
            return true;
        };
        NativeInstallService flakySvc("/tmp/pipensx_unused_sd",
                                      "/tmp/pipensx_unused_romfs", flakyHttp);
        std::vector<NativePinnedTask> tasks;
        std::string err;
        assert(flakySvc.fetchPinnedTasks(tasks, err));
        assert(transientCalls == 3);

        int fatalCalls = 0;
        NativeHttpTransport fatalHttp = [&](const NativeHttpRequest& req,
                                            NativeHttpResponse&,
                                            std::string& errOut) -> bool {
            ++fatalCalls;
            errOut = "Local sysmodule unreachable (" + req.method + " " +
                     req.path + ", curl rc=3): URL using bad/illegal format";
            return false;
        };
        NativeInstallService fatalSvc("/tmp/pipensx_unused_sd",
                                      "/tmp/pipensx_unused_romfs", fatalHttp);
        assert(!fatalSvc.fetchPinnedTasks(tasks, err));
        assert(fatalCalls == 1);
        assert(err.find("GET /pipensx/tasks") != std::string::npos);
        assert(err.find("curl rc=3") != std::string::npos);
    }
    // Verify reloadSysmodule(..., tasksOnly=true) sends {"tasks_only":true}
    // and checkPackages adopts cnmt_version into tasks.txt.
    {
        const fs::path tmp = fs::temp_directory_path() / "pipensx_native_reload_cnmt_test";
        std::error_code ec;
        fs::remove_all(tmp, ec);
        const fs::path sd = tmp / "sd";
        const fs::path romfs = tmp / "romfs";
        writeText(sd / "switch/prod.keys",
                  "header_key = " + std::string(64, 'a') + "\n"
                  "key_area_key_application_00 = " + std::string(32, 'b') + "\n");
        writeText(sd / "atmosphere/hosts/emummc.txt",
                  "0.0.0.0 *nintendo*\n127.0.0.1 atum.hac.lp1.d4c.nintendo.net\n");

        std::string lastReloadBody;
        NativeHttpTransport mockHttp = [&](const NativeHttpRequest& req,
                                           NativeHttpResponse& resp,
                                           std::string&) -> bool {
            if (req.path == "/pipensx/status") {
                resp.status = 200;
                resp.body = "{\"ok\":true,\"protocol\":2,\"torrserver\":\"http://torrserver.home:80\"}";
                return true;
            }
            if (req.path == "/pipensx/reload") {
                lastReloadBody = req.body;
                resp.status = 200;
                resp.body = "{\"ok\":true,\"protocol\":2,\"torrserver\":\"http://torrserver.home:80\"}";
                return true;
            }
            if (req.path == "/pipensx/task/check") {
                resp.status = 200;
                if (req.body.find("\"is_patch\":true") != std::string::npos) {
                    resp.body = "{\"ok\":true,\"prepared\":true,\"cnmt_size\":4096,"
                                "\"has_tik\":false,\"cnmt_version\":196608,"
                                "\"required_system_version\":0,\"key_generation\":1}";
                } else {
                    resp.body = "{\"ok\":true,\"prepared\":true,\"cnmt_size\":4096,"
                                "\"has_tik\":false,\"cnmt_version\":65536,"
                                "\"required_system_version\":0,\"key_generation\":1}";
                }
                return true;
            }
            resp.status = 404;
            return true;
        };

        TsTransport tsMock = [](const TsHttpRequest& req,
                                TsHttpResponse& resp,
                                std::string&) -> bool {
            if (req.url.find("/torrents") != std::string::npos) {
                resp.status = 200;
                resp.body =
                    "{\"hash\":\"4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31\","
                    "\"file_stats\":["
                    "{\"id\":1,\"path\":\"Game [0100ABCD00000000][v0].nsp\",\"length\":1000},"
                    "{\"id\":2,\"path\":\"Game [0100ABCD00000800][v65536].nsp\",\"length\":500}"
                    "]}";
                return true;
            }
            resp.status = 404;
            return false;
        };

        NativeInstallService svc(sd.string(), romfs.string(), mockHttp, tsMock);
        const auto partialStatus = svc.inspectInstallStatus();
        assert(!partialStatus.hostsConfigured);

        NativeSysmoduleLiveStatus live;
        std::string err;
        assert(svc.reloadSysmodule(live, err, true));
        assert(lastReloadBody == "{\"tasks_only\":true}");
        assert(svc.reloadSysmodule(live, err, false));
        assert(lastReloadBody == "{}");

        NativeHandoffRequest hreq;
        hreq.torrserverUrl = "http://torrserver.home";
        hreq.infoHash = "4a6716fbc6c2f9d7c9323dcbdfef4eb5d1a5af31";
        hreq.baseTitleId = "0100ABCD00000000";
        hreq.updateOnly = false;
        std::atomic<bool> cancelled{false};
        lastReloadBody.clear();
        const auto hres = svc.handoff(hreq, cancelled);
        assert(hres.ok);
        assert(lastReloadBody == "{\"tasks_only\":true}");
        assert(hres.tasks.size() == 2);
        assert(!hres.tasks[0].isPatch && hres.tasks[0].version == 65536);
        assert(hres.tasks[1].isPatch && hres.tasks[1].version == 196608);
        const std::string tasksText = readText(sd / "switch/torrserver-cache/tasks.txt");
        assert(tasksText.find("0 0100abcd00000000 0100abcd00000000 65536 ") != std::string::npos);
        assert(tasksText.find("1 0100abcd00000000 0100abcd00000800 196608 ") != std::string::npos);
        fs::remove_all(tmp, ec);
    }
    std::cout << "test_native_install: OK\n";
    return 0;
}
