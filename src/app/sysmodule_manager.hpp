#pragma once

#include "native_install_service.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pipensx {

enum class SysmoduleCategory : uint8_t {
    Native = 0,
    System,
    Performance,
    Controllers,
    Network,
    Media,
    Other,
};

struct SysmoduleCatalogEntry {
    std::string id;
    std::string titleId; // 16 uppercase hex chars, e.g. "4200000000004155"
    std::string name;
    std::string author;
    SysmoduleCategory category = SysmoduleCategory::Other;
    std::string descriptionEn;
    std::string descriptionRu;
    std::string githubRepo;         // e.g. "ndeadly/MissionControl" (empty for bundled)
    std::string assetMustContain;   // optional substring filter (lowercase)
    std::vector<std::string> assetExclude; // lowercase substrings to skip
    std::string fallbackVersion;
    std::string fallbackUrl;
    uint64_t estimatedRamBytes = 0; // Resident System-pool RAM estimate
    bool requiresReboot = true;
    bool bundledNative = false;     // Installed/removed via NativeInstallService
    bool protectedFromStop = false; // Do not allow live-kill (e.g. nx-ovlloader)
    bool transientBootOnly = false; // Runs once at boot and exits (e.g. sys-patch)
};

struct SysmoduleRamPool {
    uint64_t totalBytes = 0;
    uint64_t usedBytes = 0;
    uint64_t freeBytes = 0;
    bool valid = false;
};

struct SystemMemorySnapshot {
    bool available = false;
    SysmoduleRamPool system;       // Primary sysmodule pool (PhysicalMemorySystemInfo_System)
    SysmoduleRamPool systemUnsafe; // Secondary unsafe system pool
    SysmoduleRamPool applet;       // Applet pool
    SysmoduleRamPool application;  // Application pool
};

struct SysmoduleInfo {
    // Identity & metadata
    std::string id;
    std::string titleId; // 16 uppercase hex
    uint64_t programId = 0;
    std::string name;
    std::string author;
    SysmoduleCategory category = SysmoduleCategory::Other;
    std::string descriptionEn;
    std::string descriptionRu;
    std::string githubRepo;
    std::string catalogVersion;
    std::string installedVersion;

    // Flags & source
    bool inCatalog = false;
    bool bundledNative = false;
    bool protectedFromStop = false;
    bool transientBootOnly = false;
    bool requiresReboot = true;

    // Live / SD state
    bool installed = false;
    bool bootEnabled = false;
    bool running = false;
    bool updateAvailable = false;
    bool incomplete = false;

    // RAM accounting (bytes)
    uint64_t estimatedRamBytes = 0;
    uint64_t measuredExefsBytes = 0;
    uint64_t measuredLiveDeltaBytes = 0;

    // Optional live status for pipensx Native Install
    NativeSysmoduleInstallStatus nativeInstall;
    NativeSysmoduleLiveStatus nativeLive;

    // Best estimate of resident System RAM usage when active.
    uint64_t effectiveRamBytes() const;

    const std::string& localizedDescription(const std::string& language) const;
};

struct SysmoduleRamSegment {
    std::string titleId;
    std::string label;
    uint64_t bytes = 0;
    bool isOsBase = false;
    bool isNativePipensx = false;
};

struct SysmoduleRamBreakdown {
    bool memoryAvailable = false;
    uint64_t totalBytes = 0;
    uint64_t usedBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t osBaseBytes = 0;
    uint64_t sysmodulesBytes = 0;
    std::vector<SysmoduleRamSegment> segments;
};

struct SysmoduleReleaseInfo {
    std::string version;
    std::string assetName;
    std::string downloadUrl;
    uint64_t assetSize = 0;
};

struct SysmoduleInstallResult {
    bool ok = false;
    bool needsReboot = false;
    std::string installedVersion;
    std::string error;
};

// Built-in curated catalog (pipensx Native Install + verified GitHub sysmodules).
const std::vector<SysmoduleCatalogEntry>& builtinSysmoduleCatalog();

// Pure helpers (unit-tested on PC).
std::string normalizeSysmoduleTid(const std::string& raw);
bool parseSysmoduleTid(const std::string& raw, uint64_t& out);

// Parse a PFS0 exefs.nsp file to compute page-aligned NSO (.text+.rodata+.data+.bss)
// plus main.npdm stack size. Returns false if file is missing or malformed.
bool parseExefsRamFootprint(const std::string& exefsNspPath,
                            uint64_t& ramBytesOut);

// Parse a GitHub /repos/{owner}/{repo}/releases/latest JSON document and select
// the matching .zip asset for a catalog entry.
bool parseGithubLatestRelease(const std::string& jsonBody,
                              const SysmoduleCatalogEntry& entry,
                              SysmoduleReleaseInfo& out,
                              std::string& error);

// Compute a segmented System RAM breakdown from a live memory snapshot and the
// scanned sysmodule list (capped cleanly so module estimates never exceed usedBytes).
SysmoduleRamBreakdown buildSysmoduleRamBreakdown(
    const SystemMemorySnapshot& memory,
    const std::vector<SysmoduleInfo>& modules);

// Read configured overlay heap size (in bytes) for nx-ovlloader if present on SD.
uint64_t detectOverlayLoaderHeapBytes(const std::string& sdRoot);

// Query live Horizon OS memory pools (System, SystemUnsafe, Applet, Application).
// Safe on all Switch configurations (checks envIsSyscallHinted(0x6F) first).
SystemMemorySnapshot queryHorizonSystemMemory();

class SysmoduleManager {
public:
    using ProgressCallback =
        std::function<void(uint64_t received, uint64_t total, const std::string& stage)>;
    using TextFetchFn = std::function<bool(const std::string& url,
                                           std::string& body,
                                           std::string& error)>;
    using BinaryDownloadFn = std::function<bool(
        const std::string& url,
        const std::string& destPath,
        const std::atomic<bool>& cancelled,
        const std::function<void(uint64_t, uint64_t)>& progress,
        std::string& error)>;
    using MemoryQueryFn = std::function<SystemMemorySnapshot()>;
    using ProcessRunningFn = std::function<bool(uint64_t programId)>;
    using ProcessStartFn = std::function<bool(uint64_t programId, std::string& error)>;
    using ProcessStopFn = std::function<bool(uint64_t programId, std::string& error)>;

    struct Hooks {
        TextFetchFn fetchText;
        BinaryDownloadFn downloadFile;
        MemoryQueryFn queryMemory;
        ProcessRunningFn isRunning;
        ProcessStartFn startProcess;
        ProcessStopFn stopProcess;
        NativeHttpTransport nativeHttp;
    };

    SysmoduleManager(std::string appRoot,
                     std::string sdRoot = "sdmc:",
                     std::string romfsRoot = "romfs:",
                     Hooks hooks = {});

    SystemMemorySnapshot queryMemory() const;

    // Scan built-in catalog + SD atmosphere/contents/* + live process state.
    std::vector<SysmoduleInfo> scan(bool probeNativeLive = true) const;

    // Toggle flags/boot2.flag for an installed sysmodule.
    bool setBootEnabled(const std::string& titleId,
                        bool enabled,
                        std::string& error) const;

    // Live start / stop via pm:shell (for sysmodules with !requiresReboot).
    bool startRunning(const std::string& titleId,
                      uint64_t* ramDeltaOut,
                      std::string& error) const;
    bool stopRunning(const std::string& titleId,
                     uint64_t* ramDeltaOut,
                     std::string& error) const;

    // Install or update a catalog sysmodule (bundled native or GitHub ZIP).
    SysmoduleInstallResult installFromCatalog(
        const std::string& titleId,
        const std::string& torrserverUrl,
        const std::atomic<bool>& cancelled,
        const ProgressCallback& progress = {}) const;

    // Uninstall a sysmodule (bundled native, receipt-tracked catalog, or custom).
    bool uninstall(const std::string& titleId, std::string& error) const;

private:
    bool checkNativeStart(std::string& error) const;
    std::string sdPath(const std::string& rel) const;
    std::string receiptPath(const std::string& tidUpper) const;
    bool commitSd() const;

    std::string appRoot_;
    std::string sdRoot_;
    std::string romfsRoot_;
    Hooks hooks_;
};

} // namespace pipensx
