#pragma once

#include "app_settings.hpp"
#include "native_memory.hpp"
#include "ssl_patcher.hpp"
#include "debrid_provider.hpp"
#include "game_update_install.hpp"
#include "torrserver_provider.hpp"
#include "ultranx_client.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pipensx {

inline constexpr const char* kNativeSysmoduleTitleId = "4200000000004155";
inline constexpr const char* kNativeHostsMarkerStart =
    "# >>> pipensx-native-install >>>";
inline constexpr const char* kNativeHostsMarkerEnd =
    "# <<< pipensx-native-install <<<";

bool checkNativeHos(std::string& error);

enum class SwitchMmcTarget {
    Auto,
    EmuMmc,
    SysMmc,
};

struct NativeSysmoduleInstallStatus {
    bool bundledAvailable = false;
    bool exefsInstalled = false;
    bool updateAvailable = false;
    bool bootFlagEnabled = false;
    bool hostsConfigured = false;
    bool sslPatchesInstalled = false;
    SslPatchStatus sslPatch;
    bool sleepDownloadsEnabled = true;
    bool notificationsEnabled = true;
    bool dnsMitmEnabled = true;
    bool prodKeysPresent = false;
    std::string prodKeysPath;
    bool systemSettingsBackupPresent = false;
    bool exosphereMemModeEnabled = false;
    bool exosphereBackupPresent = false;
    bool activeMmcIsSysmmc = false;
    std::string configUrl;

    bool hasAnyConfigBackup() const {
        return systemSettingsBackupPresent || exosphereBackupPresent;
    }

    bool fullyInstalled() const {
        return exefsInstalled && bootFlagEnabled && hostsConfigured &&
               sslPatchesInstalled && dnsMitmEnabled && notificationsEnabled &&
               prodKeysPresent;
    }
};

struct NativeSysmoduleLiveStatus {
    bool reachable = false;
    std::string version;
    int protocol = 0;
    std::string torrserverUrl;
    bool torrserverOk = false;
    std::string torrserverVersion;
    size_t indexedTitles = 0;
    size_t pinnedTasks = 0;
    int activeStreams = 0;
    std::string activeTid;
    uint64_t activeBytes = 0;
    uint64_t activeTotal = 0;
    std::string activePhase; // "idle", "streaming", "fast_forward", "reconnecting"
    uint64_t activeSpeedBps = 0;
    uint64_t ffDone = 0;
    uint64_t ffTarget = 0;
    uint32_t retryCount = 0;
};

inline bool isSameNativeBinaryRunning(const NativeSysmoduleInstallStatus& st,
                                      const NativeSysmoduleLiveStatus& live) {
    return live.reachable && live.protocol == 2 &&
           st.exefsInstalled && !st.updateAvailable;
}

struct NativePinnedTask {
    std::string baseTitleId;
    std::string titleId;
    bool isPatch = false;
    uint32_t version = 0;
    std::string hash;
    uint32_t fileId = 0;
    uint64_t fileSize = 0;
    bool isNsz = false;
    bool direct = false; // true = notUltraNX / direct URL, false = TorrServer
};

struct NativeInstallTaskSpec {
    bool isPatch = false;
    std::string baseTitleId; // 16 lowercase hex, e.g. 01009b90006dc000
    std::string titleId;     // 16 lowercase hex, e.g. 01009b90006dc800
    uint32_t version = 0;
    std::string hash;        // 40 lowercase hex infohash (empty for directUrl)
    uint32_t fileId = 0;     // 1-based TorrServer file index (0 for directUrl)
    uint64_t fileSize = 0;
    bool isNsz = false;
    std::string directUrl;   // Direct http(s):// URL (e.g. notUltraNX)
    std::string displayPath;
};

struct NativeHttpRequest {
    std::string method; // "GET" or "POST"
    std::string path;   // "/pipensx/status", "/pipensx/reload", "/pipensx/task/check"
    std::string body;
    long timeoutSeconds = 5;
};

struct NativeHttpResponse {
    long status = 0;
    std::string body;
};

using NativeHttpTransport = std::function<bool(const NativeHttpRequest&,
                                               NativeHttpResponse&,
                                               std::string&)>;

enum class NativeHandoffStage {
    SubmittingTorrent,
    FetchingFiles,
    PreparingMetadata,
    StartingSystemDownload,
};

using NativeHandoffProgress = std::function<void(NativeHandoffStage)>;

struct NativeHandoffRequest {
    std::string torrserverUrl;
    std::string magnetUri;
    std::string infoHash;
    std::string baseTitleId;
    bool updateOnly = false;
    std::string targetPatchVersion;
    InstallLocation installLocation = InstallLocation::SdCard;
    bool ignoreHosWarning = false;
};

struct NativeUltraNxHandoffRequest {
    UltraNxCredentials creds;
    UltraNxGameFiles game;
    std::string baseTitleId;
    bool updateOnly = false;
    InstallLocation installLocation = InstallLocation::SdCard;
    UltraNxTransport transport;
    UltraNxAuthInvalidCallback onAuthInvalid;
    bool ignoreHosWarning = false;
};

struct NativeHandoffResult {
    bool ok = false;
    bool updateOnly = false;
    std::vector<NativeInstallTaskSpec> tasks;
    std::string error;
    uint32_t requiredSystemVersion = 0;
    uint8_t requiredKeyGeneration = 0;
    HosCompatibilityResult hosCheck;
    bool windowTooLarge = false;
    bool needsHosConfirmation = false;
};

// Pure helpers (unit-tested on PC).
std::string parseTorrserverConfigUrl(const std::string& content);
std::string mergeTorrserverConfig(const std::string& existingContent,
                                  const std::string& torrserverUrl);
std::string mergeManagedHostsBlock(const std::string& existingContent,
                                   const std::string& managedBlockContent);
std::string removeManagedHostsBlock(const std::string& existingContent);
bool hostsContentHasNimRedirect(const std::string& content);
// Simulate Atmosphère dns_mitm (last-match-wins with * / % wildcards) across
// all 25 nim / d4c / eshop / ndas / ctest domains.
bool simulateDnsMitmResolvesAllNimDomains(const std::string& hostsContent);

// Inspect and selectively restore only the [bgtc] half-awake scheduler keys in
// atmosphere/config/system_settings.ini without touching anti-telemetry blocks.
bool systemSettingsHasHalfAwakeEnabled(const std::string& iniContent);
std::string enableHalfAwakeInSystemSettings(const std::string& iniContent);

// Inspect and selectively restore the 4 [ns.notification] keys required by nim
// background downloads (leaving enable_network_update and anti-telemetry blocks
// untouched).
bool systemSettingsHasNotificationsEnabled(const std::string& iniContent);
std::string enableNotificationsInSystemSettings(const std::string& iniContent);

// Inspect and selectively ensure [atmosphere] enable_dns_mitm is not disabled
// (0), [bgtc] half-awake is enabled, and [ns.notification] download task list +
// ticket + retry intervals are enabled in system_settings.ini without touching
// anti-telemetry sections. Returns iniContent unchanged when already compatible.
bool systemSettingsHasDnsMitmEnabled(const std::string& iniContent);
std::string prepareNativeSystemSettings(const std::string& iniContent);

// Inspect and selectively enable [exosphere] enable_mem_mode=1 in exosphere.ini
// without touching blank_prodinfo_* or any other keys.
bool exosphereHasMemModeEnabled(const std::string& iniContent);
std::string setExosphereMemModeEnabled(const std::string& iniContent);

// Check whether a prod.keys text file contains the keys required by the native
// background sysmodule (`header_key` and at least one
// `key_area_key_application_XX` entry).
bool prodKeysContentHasRequiredKeys(const std::string& content);

// Select Base (...000) and/or Patch (...800) packages from a TorrServer file
// list for `baseTitleId`. DLC and unrelated titles are excluded.
std::vector<NativeInstallTaskSpec> selectNativePackages(
    const std::vector<DebridFile>& files,
    const std::string& infoHash,
    const std::string& baseTitleId,
    bool wantBase,
    bool wantPatch,
    const std::string& targetPatchVersion = {});

// Parse a /pipensx/status or /pipensx/reload JSON payload.
bool parseNativeLiveStatusJson(const std::string& json,
                               NativeSysmoduleLiveStatus& out);

// Parse a /pipensx/tasks JSON payload.
bool parseNativePinnedTasksJson(const std::string& json,
                                std::vector<NativePinnedTask>& out);

using SslBuildIdProvider = std::function<bool(std::string&, std::string&)>;
using SslNsoProvider = std::function<bool(std::vector<uint8_t>&, std::string&)>;

class NativeInstallService {
public:
    explicit NativeInstallService(
        std::string sdRoot = "sdmc:",
        std::string romfsRoot = "romfs:",
        NativeHttpTransport httpTransport = {},
        TsTransport torrserverTransport = {},
        SwitchMmcTarget mmcTarget = SwitchMmcTarget::Auto,
        SslBuildIdProvider sslBuildIdProvider = {},
        SslNsoProvider sslNsoProvider = {});

    NativeSysmoduleInstallStatus inspectInstallStatus() const;

    bool installSysmodule(const std::string& torrserverUrl,
                          bool& needsReboot,
                          std::string& error) const;

    bool uninstallSysmodule(std::string& error) const;

    // Update url= in switch/torrserver-sys.cfg and ask the running sysmodule
    // to reload without a reboot.
    bool syncConfig(const std::string& torrserverUrl,
                    std::string& error) const;

    // Ensure active-MMC hosts block and compatible system_settings.ini
    // ([bgtc] half-awake + enable_dns_mitm != 0, leaving anti-telemetry blocks
    // untouched), saving a one-time backup before editing system_settings.ini.
    bool ensureAtmosphereConfigs(bool& needsReboot, std::string& error) const;

    // Restore factory [bgtc] half-awake keys (and enable_dns_mitm if disabled)
    // in atmosphere/config/system_settings.ini, leaving anti-telemetry sections
    // untouched. Saves a one-time backup before modifying the file.
    bool enableSleepDownloads(bool& needsReboot, std::string& error) const;

    // Restore atmosphere/config/system_settings.ini from the pipensx backup
    // created before modifying it.
    bool restoreSystemSettingsBackup(bool& needsReboot,
                                     std::string& error) const;

    // Opt-in: set enable_mem_mode=1 in sdmc:/exosphere.ini (saving a one-time
    // exosphere.ini.bak backup and leaving blank_prodinfo_* untouched).
    bool enableExosphereMemMode(bool& needsReboot, std::string& error) const;

    // Restore both system_settings.ini.bak and exosphere.ini.bak if present.
    bool restoreConfigBackups(bool& needsReboot, std::string& error) const;

    bool probeLiveStatus(NativeSysmoduleLiveStatus& out,
                         std::string& error) const;

    bool reloadSysmodule(NativeSysmoduleLiveStatus& out,
                         std::string& error,
                         bool tasksOnly = false) const;

    // Query currently pinned tasks from the running sysmodule (/pipensx/tasks).
    bool fetchPinnedTasks(std::vector<NativePinnedTask>& out,
                          std::string& error) const;

    // Remove all pinned entries for `baseTitleId` from both the running
    // sysmodule (/pipensx/task/delete) and SD tasks.txt.
    bool removePinnedTask(const std::string& baseTitleId,
                          std::string& error) const;

    // Full end-to-end handoff: add torrent to TorrServer -> fetch files ->
    // select Base/Patch -> sync config -> register + pre-warm sysmodule ->
    // trigger Horizon OS nim download.
    NativeHandoffResult handoff(const NativeHandoffRequest& req,
                                std::atomic<bool>& cancelled,
                                const NativeHandoffProgress& progress = {}) const;

    // Full end-to-end handoff via notUltraNX direct HTTPS URLs (no TorrServer
    // required): resolve Base/Patch download URLs -> register + pre-warm
    // sysmodule -> trigger Horizon OS nim download.
    NativeHandoffResult handoffUltraNx(
        const NativeUltraNxHandoffRequest& req,
        std::atomic<bool>& cancelled,
        const NativeHandoffProgress& progress = {}) const;

private:
    bool checkProdKeys(std::string& error) const;
    bool findValidProdKeys(std::string* pathOut = nullptr) const;
    bool checkPackages(NativeHandoffResult& result) const;
    bool startCheckedDownload(const std::string& baseTitleId, bool updateOnly,
                              InstallLocation location, NativeHandoffResult& result) const;
    bool triggerSystemDownload(const std::string& baseTitleId, bool updateOnly,
                               InstallLocation location, std::string& error) const;
    std::string sdPath(const std::string& rel) const;
    std::string romfsPath(const std::string& rel) const;
    bool isSysmmcActive() const;
    std::string activeHostsRelPath() const;
    std::string findSystemSettingsBackupPath() const;
    std::string findExosphereBackupPath() const;
    bool syncHostsFile(bool& changed, std::string& error) const;
    bool syncSystemSettingsFile(bool& changed, std::string& error) const;
    bool syncSslPatches(bool& changed,
                        std::vector<std::string>& installedRelPaths,
                        std::string& error) const;
    bool recordInstallManifest(const std::string& hostsRelPath,
                               const std::vector<std::string>& ipsRelPaths,
                               std::string& error) const;
    bool upsertTasksFile(const std::vector<NativeInstallTaskSpec>& tasks,
                         bool clearFamily,
                         std::string& error) const;
    bool removeTasksFileFamily(const std::string& baseTitleId,
                               std::string& error) const;
    bool commitSd() const;

    std::string sdRoot_;
    std::string romfsRoot_;
    NativeHttpTransport http_;
    TsTransport tsTransport_;
    SwitchMmcTarget mmcTarget_ = SwitchMmcTarget::Auto;
    SslBuildIdProvider sslBuildIdProvider_;
    SslNsoProvider sslNsoProvider_;
};

} // namespace pipensx
