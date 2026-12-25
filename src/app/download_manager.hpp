#pragma once

#include "debrid_provider.hpp"
#include "pending_debrid.hpp"
#include "recovery_account.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
#include "../core/torrent.h"
}

#include "../install/install_backend.hpp"
#include "stream_budget_arbiter.hpp"

namespace pipensx {

// Supported range for setMaxActiveDownloads(). Inline because the settings
// layer validates against it and not every binary links download_manager.cpp.
inline constexpr uint32_t kMinActiveDownloads = 1;
inline constexpr uint32_t kMaxActiveDownloads = 4;
inline constexpr uint64_t kInstallRateWindowMs = 1000;
inline constexpr uint64_t kProgressRateStaleMs = 3000;

inline uint32_t clampMaxActiveDownloads(uint64_t value) {
    if (value < kMinActiveDownloads)
        return kMinActiveDownloads;
    if (value > kMaxActiveDownloads)
        return kMaxActiveDownloads;
    return static_cast<uint32_t>(value);
}

inline constexpr const char* kPauseReasonSlowSkip = "slow_skip";

// Tracks whether downloaded bytes have stalled for slowSkipHours while a task
// is actively downloading. Resets on any byte growth, limit change to 0, or
// explicit reset() (e.g. verifying/installing/paused states).
class SlowProgressTracker {
public:
    void reset(uint64_t bytes, uint64_t nowMs) {
        active_ = false;
        lastBytes_ = bytes;
        lastProgressMs_ = nowMs;
    }

    bool update(uint64_t bytes, uint64_t nowMs, uint32_t limitHours) {
        if (limitHours == 0) {
            reset(bytes, nowMs);
            return false;
        }
        if (!active_ || bytes > lastBytes_) {
            active_ = true;
            lastBytes_ = bytes;
            lastProgressMs_ = nowMs;
            return false;
        }
        if (nowMs < lastProgressMs_) {
            lastProgressMs_ = nowMs;
            return false;
        }
        const uint64_t limitMs =
            static_cast<uint64_t>(limitHours) * 3600ULL * 1000ULL;
        return (nowMs - lastProgressMs_) >= limitMs;
    }

private:
    bool active_ = false;
    uint64_t lastBytes_ = 0;
    uint64_t lastProgressMs_ = 0;
};

enum class DownloadStatus {
    Queued,
    Checking,
    Fetching,
    Downloading,
    Paused,
    Verifying,
    Completed,
    Installing,
    Committing,
    Installed,
    Error,
    Removing,
};

struct DownloadPowerTask {
    std::string id;
    DownloadStatus status;
};

enum class TaskSource { Torrent, Debrid };

// #94: torrents stored without a single tracker (the HTTPS-cache metadata
// race shipped tracker-less .torrent files) are healed by copying the
// RuTracker mirror pool into the parsed metainfo before the engine starts.
// No-op when the torrent already carries an announce. Exposed for tests.
void injectMissingFallbackTrackers(metainfo_t& mi);

enum class TransferMode {
    DownloadOnly,
    StreamInstall,
    // Unified port transaction: download every selected file to disk first;
    // SwitchDeployService then deploys NRO payloads and installs packages.
    PortInstall,
    // Direct deployment to Wine-NX: download files straight into
    // sdmc:/switch/wine/drive_c/Games/<target_folder>/; SwitchDeployService
    // creates dxvk.conf, merges user.reg tweaks, and sets up .lnk shortcuts.
    AutoRunInstall,
};

enum class FileAction : uint8_t {
    Skip = 0,
    Download = 1,
    Install = 2,
};

// Stream-install of a retail dump only pulls NSP/NSZ. Extra files (readme,
// rusifikator zip, LayeredFS) stay skipped unless the picker set Download
// (save to disk) or Install (save and unpack to SD) or the torrent is a
// PortInstall.
inline FileAction defaultFileAction(bool package, TransferMode mode) {
    if (mode == TransferMode::StreamInstall)
        return package ? FileAction::Install : FileAction::Skip;
    return FileAction::Download;
}

struct DownloadTask {
    std::string id;
    std::string name;
    std::string metainfoPath;
    std::string dataPath;
    std::string error;
    DownloadStatus status = DownloadStatus::Queued;
    TransferMode mode = TransferMode::DownloadOnly;
    TaskSource source = TaskSource::Torrent;
    DebridProviderKind debridProvider = DebridProviderKind::TorBox;
    std::string debridId;
    double fetchProgress = 0.0;
    uint64_t totalBytes = 0;
    uint64_t completedBytes = 0;
    /* Progress denominators excluding skipped storage ranges (unselected
       files, consumed resume prefixes): those pieces are pre-marked done by
       the engine's startup scan, so completedBytes/totalBytes alone would
       overstate progress. Transient — set by the torrent poll loop, zero
       before the engine reports (fall back to total/completed then). */
    uint64_t wantedTotalBytes = 0;
    uint64_t wantedCompletedBytes = 0;
    uint64_t speedBytesPerSecond = 0;
    uint64_t uploadedBytes = 0;
    uint64_t uploadSpeedBytesPerSecond = 0;
    uint64_t seedCacheBytes = 0;
    bool seeding = false;
    uint64_t downloadProgressUpdatedAtMs = 0;
    uint32_t peers = 0;
    uint32_t dhtGood = 0;
    uint32_t dhtDubious = 0;
    uint32_t piecesDone = 0;
    uint32_t piecesTotal = 0;
    uint32_t piecesVerified = 0;
    uint32_t packageCount = 0;
    uint32_t packagesInstalled = 0;
    uint64_t installedBytes = 0;
    uint64_t installTotalBytes = 0;
    uint64_t installSpeedBytesPerSecond = 0;
    uint64_t installSpeedUpdatedAtMs = 0;
    // Transient baseline for the shared install-rate estimator. Rate state is
    // intentionally omitted from queue persistence.
    uint64_t installRateBaseBytes = 0;
    uint64_t installRateBaseAtMs = 0;
    std::string currentPackage;
    std::string autorunFolder;
    std::vector<uint8_t> fileSelection;
    /* Compact IPv4 endpoints verified during magnet resolution. Ephemeral:
       queued before tracker/DHT results and intentionally not persisted. */
    std::vector<uint8_t> initialPeers;
    /* Fast resume: have-bitfield from the last orderly torrent teardown.
       Empty = untrusted (crash or mid-run) and the next start does a full
       hash scan. */
    std::vector<uint8_t> resumeBitfield;
    /* Live recovery inputs. The state file stores the byte/unit fields and
       the bitfield; recoveryTrustedClaim is only the in-memory window after
       a claim has consumed the bitfield and before the next checkpoint. */
    bool recoveryTrusted = false;
    bool recoveryTrustedClaim = false;
    bool recoveryBytePoint = false;
    uint64_t recoveryUnitBytes = 0;
    uint64_t recoveryUnitTotal = 0;
    // Real CNMT required_system_version and max NCA keyGeneration observed
    // during in-app installation (BUG-096; transient, preserved on failure so
    // failure hints report real firmware requirements).
    uint32_t observedRequiredSystemVersion = 0;
    uint8_t observedKeyGeneration = 0;
};

// (done, total) download-progress byte pair. Falls back to the raw engine
// numbers until the poll loop fills the wanted fields (queued task, debrid
// source, or engine not yet reporting).
inline std::pair<uint64_t, uint64_t> downloadProgressBytes(
    const DownloadTask& task) {
    if (task.wantedTotalBytes) {
        const uint64_t done = task.wantedCompletedBytes > task.wantedTotalBytes
            ? task.wantedTotalBytes : task.wantedCompletedBytes;
        return {done, task.wantedTotalBytes};
    }
    return {task.completedBytes, task.totalBytes};
}

inline RecoveryPhase recoveryPhaseOf(const DownloadTask& task) {
    const bool installStatus = task.status == DownloadStatus::Installing ||
                               task.status == DownloadStatus::Committing;
    const bool installMode = task.mode != TransferMode::DownloadOnly;
    // installedBytes alone is the last package's counter and must not turn a
    // paused download of the next package into an install resume.
    const bool openPackage =
        installMode &&
        (task.recoveryBytePoint || task.recoveryUnitBytes > 0) &&
        (task.packageCount == 0 ||
         task.packagesInstalled < task.packageCount);
    if (installStatus ||
        (openPackage && (task.status == DownloadStatus::Paused ||
                         task.status == DownloadStatus::Queued ||
                         task.status == DownloadStatus::Error ||
                         task.status == DownloadStatus::Checking ||
                         task.status == DownloadStatus::Verifying)))
        return RecoveryPhase::Installing;
    const auto downloaded = downloadProgressBytes(task);
    if (downloaded.first == 0 && task.packagesInstalled == 0 &&
        task.installedBytes == 0 && task.recoveryUnitBytes == 0 &&
        !task.recoveryBytePoint)
        return RecoveryPhase::Preparing;
    return RecoveryPhase::Downloading;
}

inline RecoveryEvent recoveryEventOf(const DownloadTask& task) {
    switch (task.status) {
        case DownloadStatus::Checking:
        case DownloadStatus::Verifying:
            return RecoveryEvent::Resume;
        case DownloadStatus::Paused:
            return RecoveryEvent::Pause;
        case DownloadStatus::Queued:
            return RecoveryEvent::Restart;
        case DownloadStatus::Error:
            return RecoveryEvent::NetworkLoss;
        default:
            return RecoveryEvent::Resume;
    }
}

inline bool recoveryTransferQuiet(DownloadStatus status) {
    return status == DownloadStatus::Downloading ||
           status == DownloadStatus::Installing ||
           status == DownloadStatus::Committing ||
           status == DownloadStatus::Fetching;
}

inline RecoveryAccount recoveryAccountOf(const DownloadTask& task) {
    const auto downloaded = downloadProgressBytes(task);
    RecoveryInput in;
    in.source = task.source == TaskSource::Debrid ? RecoverySource::Debrid
                                                  : RecoverySource::Direct;
    in.mode = task.mode == TransferMode::PortInstall ? RecoveryMode::Port
            : task.mode == TransferMode::StreamInstall ? RecoveryMode::Stream
                                                       : RecoveryMode::DownloadOnly;
    in.phase = recoveryPhaseOf(task);
    in.event = recoveryEventOf(task);
    in.downloadedBytes = downloaded.first;
    in.downloadTotalBytes = downloaded.second;
    in.packagesInstalled = task.packagesInstalled;
    in.packageCount = task.packageCount;
    in.unitBytes = task.recoveryUnitBytes;
    in.unitTotal = task.recoveryUnitTotal;
    in.trustedPieces = task.recoveryTrusted || task.recoveryTrustedClaim ||
                       !task.resumeBitfield.empty();
    in.bytePoint = task.recoveryBytePoint;
    RecoveryAccount account = accountRecovery(in);
    // Live tasks only report verifyingSaved while actually Checking/Verifying
    // saved pieces (BUG-105: prevents active Downloading tasks from showing
    // "Verifying saved data").
    if (task.status != DownloadStatus::Checking &&
        task.status != DownloadStatus::Verifying) {
        account.verifyingSaved = false;
    }
    // Finished tasks retain their saved-byte counters, but have no recovery
    // work pending. Do not turn the final result into a new hash scan.
    if (task.status == DownloadStatus::Completed ||
        task.status == DownloadStatus::Installed) {
        account.work = RecoveryWork::None;
        account.savedBytes = downloaded.first;
        account.reworkBytes = 0;
        account.verifyingSaved = false;
        account.byteExact = false;
    }
    return account;
}

// Stream-install progress fraction. While a package is installing or
// committing, blend the package axis (packagesInstalled + current install
// fraction over packageCount) with the selection-aware download fraction,
// taking the max so the bar never drops below the download axis. Outside
// those phases the bar is the download fraction alone: a single-package port
// whose forwarder commits early must not peg at 100% while its data files
// are still downloading.
inline float streamInstallProgressOf(const DownloadTask& task) {
    const auto wanted = downloadProgressBytes(task);
    const float wantedFrac = wanted.second
        ? std::min(1.0f, static_cast<float>(wanted.first) /
                         static_cast<float>(wanted.second))
        : 0.0f;
    if (task.mode != TransferMode::StreamInstall || task.packageCount == 0 ||
        (task.status != DownloadStatus::Installing &&
         task.status != DownloadStatus::Committing))
        return wantedFrac;
    const float installFrac = task.installTotalBytes
        ? std::min(1.0f, static_cast<float>(task.installedBytes) /
                         static_cast<float>(task.installTotalBytes))
        : 0.0f;
    const float fromPackages =
        (static_cast<float>(task.packagesInstalled) + installFrac) /
        static_cast<float>(task.packageCount);
    return std::min(1.0f, std::max(wantedFrac, fromPackages));
}

struct TorrentPreview {
    std::string name;
    std::string infoHash;
    bool multi = false;
    uint64_t totalBytes = 0;
    uint32_t fileCount = 0;
    uint32_t trackerCount = 0;
    uint32_t packageCount = 0;
    uint32_t cartridgeCount = 0;
    uint32_t pieceCount = 0;
    struct File {
        std::string path;
        uint64_t length = 0;
        bool package = false;
        bool compressed = false;
        bool cartridge = false;
    };
    std::vector<File> files;
};

struct DebridImport {
    std::string infoHash;               // lowercase hex, becomes task id
    std::string name;
    uint64_t totalBytes = 0;
    DebridProviderKind provider = DebridProviderKind::TorBox;
    std::string debridId;              // nonzero when already created (catalog)
    std::string torrentPath;           // local .torrent to copy+upload ("" for catalog)
    TransferMode mode = TransferMode::DownloadOnly;
    std::vector<uint8_t> fileSelection;
    uint32_t packageCount = 0;         // selected packages (0 if mode DownloadOnly)
    std::string autorunFolder;
};

// Completed and Installed are the only statuses a bulk clear may remove.
// Anything still running, queued, paused, or failed stays in the list.
inline bool finishedDownloadStatus(DownloadStatus status) {
    return status == DownloadStatus::Completed ||
           status == DownloadStatus::Installed;
}

enum class ClearCompletedClass { Ignore, Clear, Busy };

// A finished task whose files are being copied is Busy: clear leaves it
// alone. leasedTaskId is DownloadManager::externalDeployTaskId().
inline ClearCompletedClass classifyClearCompleted(
    DownloadStatus status, const std::string& taskId,
    const std::string& leasedTaskId) {
    if (!finishedDownloadStatus(status))
        return ClearCompletedClass::Ignore;
    if (!leasedTaskId.empty() && taskId == leasedTaskId)
        return ClearCompletedClass::Busy;
    return ClearCompletedClass::Clear;
}

struct ClearCompletedPlan {
    size_t clearable = 0;
    size_t skippedBusy = 0;
};

inline ClearCompletedPlan planClearCompleted(
    const std::vector<DownloadTask>& tasks,
    const std::string& leasedTaskId) {
    ClearCompletedPlan plan;
    for (const DownloadTask& task : tasks) {
        switch (classifyClearCompleted(task.status, task.id, leasedTaskId)) {
        case ClearCompletedClass::Ignore:
            break;
        case ClearCompletedClass::Busy:
            ++plan.skippedBusy;
            break;
        case ClearCompletedClass::Clear:
            ++plan.clearable;
            break;
        }
    }
    return plan;
}

struct ClearCompletedResult {
    size_t cleared = 0;
    size_t skippedBusy = 0;
};

class DownloadManager {
public:
    class ExternalDeployLease {
    public:
        ExternalDeployLease() = default;
        ExternalDeployLease(ExternalDeployLease&& other) noexcept;
        ExternalDeployLease& operator=(ExternalDeployLease&& other) noexcept;
        ~ExternalDeployLease();

        ExternalDeployLease(const ExternalDeployLease&) = delete;
        ExternalDeployLease& operator=(const ExternalDeployLease&) = delete;

        const DownloadTask& task() const { return task_; }
        explicit operator bool() const { return owner_ != nullptr; }

    private:
        friend class DownloadManager;
        ExternalDeployLease(DownloadManager* owner, DownloadTask task)
            : owner_(owner), task_(std::move(task)) {}
        void release();

        DownloadManager* owner_ = nullptr;
        DownloadTask task_;
    };

    explicit DownloadManager(std::string rootPath, bool startWorker = true);
    ~DownloadManager();

    DownloadManager(const DownloadManager&) = delete;
    DownloadManager& operator=(const DownloadManager&) = delete;

    static bool previewTorrent(const std::string& path, TorrentPreview& preview,
                               std::string& error);

    bool importTorrent(const std::string& path, TransferMode mode,
                       const std::vector<uint8_t>& selectedFiles,
                       std::string& taskId, std::string& error,
                       const std::vector<uint8_t>& initialPeers = {},
                       const std::string& autorunFolder = {});
    bool importTorrentActions(const std::string& path,
                              const std::vector<uint8_t>& fileActions,
                              std::string& taskId, std::string& error,
                              const std::vector<uint8_t>& initialPeers = {},
                              TransferMode requestedMode = TransferMode::StreamInstall,
                              const std::string& autorunFolder = {},
                              bool requireNewTask = false);
    bool importTorrent(const std::string& path, TransferMode mode,
                       std::string& taskId, std::string& error,
                       const std::string& autorunFolder = {}) {
        std::vector<uint8_t> selectedFiles;
        return importTorrent(path, mode, selectedFiles, taskId, error, {},
                             autorunFolder);
    }
    bool importTorrent(const std::string& path, std::string& taskId,
                       std::string& error) {
        return importTorrent(path, TransferMode::DownloadOnly, taskId, error);
    }
    bool importDebrid(const DebridImport& import,
                      std::string& taskId, std::string& error, bool requireNewTask = false);
    void setTorboxApiKey(const std::string& key);
    void setTorrserverUrl(const std::string& url);
    void setRealdebridApiKey(const std::string& key);
    void setAlldebridApiKey(const std::string& key);
    void setDebridlinkApiKey(const std::string& key);
    void setPremiumizeApiKey(const std::string& key);
    void setUltraNxCredentials(
        const std::string& username, const std::string& password,
        const std::string& accessToken,
        std::function<void(const std::string&)> onTokenUpdated = {});
    std::string torboxApiKey() const;
    void setTorrentingEnabled(bool enabled);
    bool torrentingEnabled() const;
    void setLiveSeedingEnabled(bool enabled) { liveSeedingEnabled_ = enabled; }
    void setPreferMse(bool enabled) { preferMse_ = enabled; }
    void setSlowSkipHours(uint32_t hours) { slowSkipHours_ = hours; }
    void setAutorunWineRoot(std::string root);
    std::string autorunWineRoot() const;
    void setAutorunGamesRoot(std::string root);
    std::string autorunGamesRoot() const;
    // Which debrid account the saved source uses when torrenting is off.
    // The keys themselves stay on the setters above.
    void setActiveDebridProvider(DebridProviderKind kind);
    DebridProviderKind activeDebridProvider() const;
    void setKeepUncachedDebrid(bool enabled) { keepUncachedDebrid_.store(enabled); }
    bool keepUncachedDebrid() const { return keepUncachedDebrid_.load(); }
    std::string activeDebridCredential() const;
    PendingDebridStore& pendingDebrid() { return pendingDebrid_; }
    const PendingDebridStore& pendingDebrid() const { return pendingDebrid_; }
    void pruneExpiredPendingDebrid();
    // `error` is a taskActionReasonName() code when the command is refused.
    bool pause(const std::string& taskId, std::string& error);
    bool pause(const std::string& taskId) {
        std::string error;
        return pause(taskId, error);
    }
    bool resume(const std::string& taskId, std::string& error);
    // Upgrade a completed download in place, retaining its debrid identity and data.
    bool installDownloaded(const std::string& taskId, std::string& error);
    bool resume(const std::string& taskId) {
        std::string error;
        return resume(taskId, error);
    }
    bool retry(const std::string& taskId);
    bool verify(const std::string& taskId, std::string& error);
    bool verify(const std::string& taskId) {
        std::string error;
        return verify(taskId, error);
    }
    bool remove(const std::string& taskId, bool deleteData,
                std::string& error);
    // Best-effort removal for remotely prepared items that never entered the
    // queue (for example, cancelling catalog batch preparation).
    void cleanupDebridAsync(DebridProviderKind provider,
                            const std::string& debridId);
    // Pause every task the shared pause action allows. Committing is not
    // pausable: a NAND commit already in flight is left alone. One lock,
    // one state write.
    void pauseAll();
    // Requeue every Paused and Error task. One lock, one state write.
    void resumeAll();
    // Drop Completed/Installed tasks. deleteData matches per-row remove and
    // does not uninstall games or ports. A finished task leased for an
    // external copy is left in place and counted in skippedBusy. One lock
    // and one state write; debrid account cleanup runs after unlock.
    bool clearCompleted(bool deleteData, std::string& error,
                        ClearCompletedResult* result = nullptr);

    // Make a queued task the next one to start. The scheduler always claims
    // the first claimable Queued entry in list order, so "next up" is a
    // position, not a priority field — this moves the task ahead of every
    // other queued one and leaves the order behind it alone. Note: while the
    // single install token is held, a stream-install task at the front can
    // still be passed by download-only tasks behind it.
    bool moveToFront(const std::string& taskId, std::string& error);

    // Move a queued task one position up (earlier) or down (later) within the
    // queue. Only queued tasks can move; a move past the edge of the queue is
    // a no-op success. Returns false for an unknown id, a non-queued task, or
    // when the task is leased for external deploy.
    bool moveTask(const std::string& taskId, bool up, std::string& error);

    // How many torrents may download concurrently (clamped to
    // [kMinActiveDownloads, kMaxActiveDownloads]).
    // Shrinking takes effect as running tasks finish; nothing is preempted.
    void setMaxActiveDownloads(uint32_t count);

    // Where stream installs commit content (PERF_PLAN 7.4). Applied to
    // coordinators started after the call; a transfer in flight keeps the
    // target it began with. Default is SD.
    void setInstallTarget(install::InstallStorageTarget target) {
        installTarget_.store(target, std::memory_order_relaxed);
    }

    install::InstallStorageTarget installTarget() const {
        return installTarget_.load(std::memory_order_relaxed);
    }

    void setNcaVerifyMode(install::NcaVerifyMode mode) {
        ncaVerifyMode_.store(mode, std::memory_order_relaxed);
    }

    install::NcaVerifyMode ncaVerifyMode() const {
        return ncaVerifyMode_.load(std::memory_order_relaxed);
    }

    void setNcaVerifyWarnCallback(install::NcaVerifyWarnCallback callback) {
        std::lock_guard<std::mutex> lock(verifyCallbackMutex_);
        ncaVerifyWarnCallback_ = std::move(callback);
    }

    install::NcaVerifyWarnCallback ncaVerifyWarnCallback() const {
        std::lock_guard<std::mutex> lock(verifyCallbackMutex_);
        return ncaVerifyWarnCallback_;
    }

    void setHosCompatWarnCallback(install::HosCompatWarnCallback callback) {
        std::lock_guard<std::mutex> lock(verifyCallbackMutex_);
        hosCompatWarnCallback_ = std::move(callback);
    }

    install::HosCompatWarnCallback hosCompatWarnCallback() const {
        std::lock_guard<std::mutex> lock(verifyCallbackMutex_);
        return hosCompatWarnCallback_;
    }

    bool hasActiveTransfer() const;
    std::vector<DownloadPowerTask> powerSnapshot() const;
    // Cheap status probe for consumers that need to shed optional memory
    // specifically while NCM/package commit work is active.
    bool hasActiveInstallation() const;
    // Prevent queued tasks from entering NCM while system installation
    // storage is being scanned or cleaned. New imports can still queue and
    // are claimed after endSystemCleanup().
    bool beginSystemCleanup(std::string& error);
    void endSystemCleanup();
    // Existence check without the full deep copy snapshot() makes.
    bool hasTask(const std::string& id) const;
    std::vector<DownloadTask> snapshot() const;
    std::optional<DownloadTask> snapshot(const std::string& id) const;
    // UI pollers: same as snapshot() without fileSelection / initialPeers /
    // resumeBitfield. Those vectors are KBs each and never drawn.
    std::vector<DownloadTask> snapshotUi() const;
    std::optional<DownloadTask> snapshotUi(const std::string& id) const;
    std::optional<ExternalDeployLease> beginExternalDeploy(
        const std::string& taskId, std::string& error);
    // Progress/final state published by the post-download port transaction
    // while it owns an ExternalDeployLease.
    void updateExternalPortInstall(const std::string& taskId,
                                   uint32_t packagesInstalled,
                                   const std::string& currentPackage,
                                   uint64_t installedBytes,
                                   uint64_t installTotalBytes,
                                   DownloadStatus status);
    void finishExternalPortInstall(const std::string& taskId, bool success,
                                   const std::string& error = {});
    bool externalDeployActive() const;
    std::string externalDeployTaskId() const;
    // Returns each asynchronous queue-write failure once. UI pollers use this
    // to surface an SD-card error without making button handlers wait for I/O.
    bool takePersistenceError(std::string& error) const;
    uint64_t queueGeneration() const {
        return queueGeneration_.load(std::memory_order_acquire);
    }
    static constexpr uint64_t kDefaultPeriodicCheckpointMs = 25000;
    uint64_t periodicCheckpointIntervalMs() const {
        return periodicCheckpointIntervalMs_.load(std::memory_order_relaxed);
    }
    void setPeriodicCheckpointIntervalMs(uint64_t ms) {
        periodicCheckpointIntervalMs_.store(ms, std::memory_order_relaxed);
    }
    uint64_t persistenceFsyncCount() const {
        return persistenceFsyncCount_.load(std::memory_order_relaxed);
    }

    bool save(std::string& error) const;
    void shutdown();

    const std::string& rootPath() const { return rootPath_; }
    bool setInstallBatchBytes(size_t bytes) {
        if (bytes != (256u << 10) && bytes != (1u << 20) && bytes != (4u << 20)) return false;
        installBatchBytes_.store(bytes);
        return true;
    }
    size_t installBatchBytes() const { return installBatchBytes_.load(); }
    const std::string& downloadRoot() const { return downloadRoot_; }
    const std::string& torrentRoot() const { return torrentRoot_; }

#ifdef PIPENSX_ENABLE_TEST_API
    // E2E Test & Control API hooks (compiled out when PIPENSX_ENABLE_TEST_API
    // is disabled). Synthetic tasks live strictly in memory, never enter
    // claimableLocked(), and never touch external trackers or debrid APIs.
    struct TestFaults {
        bool networkDrop = false;
        bool diskFull = false;
        bool debridRateLimit = false;
    };
    bool injectSyntheticTaskForTest(const DownloadTask& task,
                                    std::string& error);
    bool resetForTest(size_t& clearedTasks, size_t& pendingRemoval,
                      std::string& error);
    bool isSyntheticTestTask(const std::string& id) const;
    void setTestFaults(const TestFaults& faults);
    TestFaults testFaults() const;
#endif

private:
    // Everything the worker copies out of a task under mutex_ when it claims
    // it; runTask then runs lock-free against these until it re-locks to
    // publish progress.
    struct ClaimedTask {
        std::string id;
        std::string name;
        std::string metainfoPath;
        std::string dataPath;
        TransferMode mode = TransferMode::DownloadOnly;
        TaskSource source = TaskSource::Torrent;
        DebridProviderKind debridProvider = DebridProviderKind::TorBox;
        std::string debridId;
        uint32_t packagesInstalled = 0;
        std::vector<uint8_t> fileSelection;
        std::vector<uint8_t> initialPeers;
        std::vector<uint8_t> resumeBitfield;
    };

    // One active torrent slot: a runner thread owning one engine instance.
    // The slot index picks the listen port (base + index), so N=1 always
    // runs on the classic port.
    struct RunnerSlot {
        std::thread thread;
        std::string taskId;
        uint32_t slotIndex = 0;
        bool holdsInstallToken = false;
        bool seeding = false;
        bool stopSeeding = false;
        std::atomic<bool> done{false};
    };

    void load();
    // F5: report install liveness markers left by a previous session that
    // died mid-install (console reboot, panic, hard power-off). Startup-only,
    // before any task can start a new install.
    void reportInterruptedInstalls();
    void schedulerMain();
    // F3: a repeated import of an infoHash the manager already holds merges
    // the incoming per-file actions into the existing task (download the
    // missing files) instead of refusing. Declines — with the historical
    // "already in the download manager" error — when the import adds nothing
    // new or the task cannot take a merge right now. Caller holds mutex_;
    // the task is left Queued (or Paused when a runner must tear down
    // first) and persisted by the caller.
    bool mergeImportSelection(DownloadTask& task,
                              const TorrentPreview* preview,
                              const std::vector<uint8_t>& incomingActions,
                              TransferMode incomingMode, std::string& error,
                              std::vector<uint8_t>* outMergedSelection = nullptr);
    // True when an (unfinished) runner thread currently owns the task.
    bool runnerActiveLocked(const std::string& id) const;
    void runTask(RunnerSlot* slot, ClaimedTask claim);
    // The debrid half of runTask: no engine, no peers, no arbiter slot — the
    // provider fetches the torrent and we pull the result over HTTPS.
    void runDebridTask(const ClaimedTask& claim);
    DownloadTask* claimableLocked();
    void reapRunnersLocked(std::unique_lock<std::mutex>& lock);
    std::string serializeStateLocked() const;
    bool writeStateFile(const std::string& payload, std::string& error,
                        bool syncFile = true) const;
    void requestStateSaveLocked(bool durable = true) const;
    bool persistState(std::unique_lock<std::mutex>& lock,
                      std::string& error) const;
    void persistState(std::unique_lock<std::mutex>& lock,
                      bool durable = true) const;
    void persistPackageCheckpoint(std::unique_lock<std::mutex>& lock,
                                  const std::string& taskId,
                                  uint32_t completed);
    void persistenceMain();
    void shutdownPersistence();
    DownloadTask* findLocked(const std::string& id);
    const DownloadTask* findLocked(const std::string& id) const;
    void endExternalDeploy(const std::string& taskId);
    bool externallyLeasedLocked(const std::string& taskId) const;
    bool removeLocked(std::unique_lock<std::mutex>& lock, const std::string& id,
                      bool deleteData, std::string& error, bool persist = true);
    struct DebridCleanup {
        DebridProviderKind provider = DebridProviderKind::TorBox;
        std::string apiKey;
        std::string debridId;
    };
    // Queue account cleanup on one manager-owned worker. libnx implements
    // std::thread but not detach(), so detached cleanup terminated the app.
    void removeFromDebridAsync(DebridProviderKind provider,
                               const std::string& apiKey,
                               const std::string& debridId);
    void flushDeferredPendingCleanups(DebridProviderKind kind,
                                      const std::string& apiKey);
    void debridCleanupMain();
    void shutdownDebridCleanup();
    std::string apiKeyFor(DebridProviderKind provider) const;
    static std::unique_ptr<class DebridProvider> makeProvider(
        DebridProviderKind provider, const std::string& key);

    std::string rootPath_;
    std::atomic<size_t> installBatchBytes_{4u << 20};
    std::string torrentRoot_;
    std::string downloadRoot_;
    std::string autorunWineRoot_;
    std::string autorunGamesRoot_;
    std::string statePath_;
    PendingDebridStore pendingDebrid_;
    std::vector<PendingDebridEntry> deferredExpiredCleanups_;
    std::string torboxApiKey_;
    std::string torrserverUrl_;
    std::string realdebridApiKey_;
    std::string alldebridApiKey_;
    std::string debridlinkApiKey_;
    std::string premiumizeApiKey_;
    std::string ultraNxCredential_;
    std::function<void(const std::string&)> ultraNxTokenCallback_;
    DebridProviderKind activeDebridProvider_ = DebridProviderKind::TorBox;
    std::atomic<bool> keepUncachedDebrid_{false};
    // Off until someone opts in. The constructor starts the worker before any
    // caller can configure the manager, so a restored Queued torrent task is
    // eligible for pickup during that window — defaulting to true would let it
    // reach a tracker on a console where the user has torrenting disabled.
    std::atomic<bool> torrentingEnabled_{false};
    std::atomic<bool> liveSeedingEnabled_{true};
    std::atomic<bool> preferMse_{true};
    std::atomic<uint32_t> slowSkipHours_{0};

    mutable std::mutex mutex_;
    std::condition_variable condition_;
    StreamBudgetArbiter arbiter_;
    std::vector<DownloadTask> tasks_;
    std::thread worker_; // scheduler thread
    std::vector<std::unique_ptr<RunnerSlot>> runners_; // guarded by mutex_
    // Lazy, single-threaded provider cleanup queue. It is separate from the
    // scheduler so a slow HTTPS delete cannot delay transfer scheduling.
    std::mutex debridCleanupMutex_;
    std::condition_variable debridCleanupCondition_;
    std::deque<DebridCleanup> debridCleanups_;
    std::thread debridCleanupWorker_;
    bool debridCleanupWorkerStarted_ = false;
    bool debridCleanupStopping_ = false;
    uint32_t maxActive_ = 1;          // guarded by mutex_
    // Single install token: only one stream-install task may write to NCM
    // at a time; download-only tasks pass token-blocked stream tasks.
    bool installTokenHeld_ = false;   // guarded by mutex_
    bool systemCleanupActive_ = false; // guarded by mutex_
    std::string externalDeployTaskId_; // guarded by mutex_
    std::unordered_set<std::string> pendingImports_; // guarded by mutex_
#ifdef PIPENSX_ENABLE_TEST_API
    std::unordered_set<std::string> syntheticTestTaskIds_; // guarded by mutex_
#endif
    uint32_t slotBitmap_ = 0;         // guarded by mutex_
    mutable std::atomic<uint64_t> queueGeneration_{1};
    std::atomic<bool> stopping_{false};
    std::atomic<install::InstallStorageTarget> installTarget_{
        install::InstallStorageTarget::SdCard};
    std::atomic<install::NcaVerifyMode> ncaVerifyMode_{
        install::NcaVerifyMode::Warn};
    mutable std::mutex verifyCallbackMutex_;
    install::NcaVerifyWarnCallback ncaVerifyWarnCallback_;
    install::HosCompatWarnCallback hosCompatWarnCallback_;
    bool workerStarted_ = false;

    // One writer owns queue.bencode. Producers only advance the requested
    // generation; the writer snapshots the newest state and skips superseded
    // intermediate generations.
    mutable std::mutex persistenceMutex_;
    mutable std::condition_variable persistenceCondition_;
    std::thread persistenceWorker_;
    mutable uint64_t persistenceRequested_ = 0;
    mutable uint64_t persistenceDurableRequested_ = 0;
    mutable uint64_t persistenceCompleted_ = 0;
    mutable uint64_t persistenceDurableCompleted_ = 0;
    mutable uint64_t persistenceSuccessful_ = 0;
    mutable uint64_t persistenceFailed_ = 0;
    mutable uint64_t persistenceErrorReported_ = 0;
    mutable std::string persistenceError_;
    mutable std::atomic<uint64_t> persistenceFsyncCount_{0};
    std::atomic<uint64_t> periodicCheckpointIntervalMs_{kDefaultPeriodicCheckpointMs};
    bool persistenceStopping_ = false;
    bool persistenceWorkerStarted_ = false;
};

const char* statusName(DownloadStatus status);
TransferMode persistedMode(const std::string& value);
const char* persistedMode(TransferMode mode);

void updateTaskInstallProgress(DownloadTask& task, uint64_t installedBytes,
                               uint64_t installTotalBytes,
                               DownloadStatus status, uint64_t nowMs);
void updateTaskDownloadProgress(DownloadTask& task, uint64_t completedBytes,
                                uint64_t nowMs);
uint64_t currentInstallSpeed(const DownloadTask& task, uint64_t nowMs);
std::optional<uint64_t> taskEtaSeconds(const DownloadTask& task,
                                       uint64_t nowMs);

// The scheduler's claim rule, exposed for tests: a Queued task may start
// unless it is a stream install while another one holds the install token.
bool taskClaimableUnderInstallToken(const DownloadTask& task,
                                     bool installTokenHeld);

// Aggregate view of the queue for the Downloads summary header: counts per
// status, total download/install throughput, and the bytes + ETA to drain the
// outstanding work. etaSeconds is 0 when the throughput is unknown (zero).
struct QueueSummary {
    uint32_t downloading = 0;
    uint32_t queued = 0;
    uint32_t installing = 0;
    uint32_t paused = 0;
    uint32_t completed = 0;
    uint32_t errors = 0;
    uint64_t uploadedBytes = 0;
    uint64_t uploadSpeedBps = 0;
    uint64_t downloadSpeedBps = 0;
    uint64_t installSpeedBps = 0;
    uint64_t totalRemainingBytes = 0;
    uint64_t etaSeconds = 0;
};

QueueSummary summarizeQueue(const std::vector<DownloadTask>& tasks,
                            uint64_t nowMs);

// User-facing download health for an active transfer. NotActive when the
// task is not downloading. Stall uses the same 3s window as ETA.
enum class TorrentHealth {
    NotActive,
    Poor,
    Slow,
    Excellent,
};

inline TorrentHealth torrentHealth(const DownloadTask& task, uint64_t nowMs) {
    if (task.status != DownloadStatus::Downloading)
        return TorrentHealth::NotActive;
    const bool stalled = !task.downloadProgressUpdatedAtMs ||
                         nowMs < task.downloadProgressUpdatedAtMs ||
                         nowMs - task.downloadProgressUpdatedAtMs >
                             kProgressRateStaleMs;
    constexpr uint64_t kSlowThreshold = 512ull * 1024ull;
    const uint64_t speed = task.speedBytesPerSecond;
    if (task.source == TaskSource::Debrid) {
        if (stalled)
            return TorrentHealth::Poor;
        if (speed < kSlowThreshold)
            return TorrentHealth::Slow;
        return TorrentHealth::Excellent;
    }
    if (task.peers == 0 && (stalled || speed == 0))
        return TorrentHealth::Poor;
    if (stalled || speed < kSlowThreshold)
        return TorrentHealth::Slow;
    return TorrentHealth::Excellent;
}

#ifdef PIPENSX_ENABLE_TEST_API
// Lightweight process-wide fault-injection flags consulted only when compiled
// with PIPENSX_ENABLE_TEST_API. Cleared automatically by resetForTest().
bool testFaultNetworkDrop();
bool testFaultDiskFull();
bool testFaultDebridRateLimit();
#endif

} // namespace pipensx
