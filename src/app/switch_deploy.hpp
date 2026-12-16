#pragma once

#include "download_manager.hpp"
#include "port_archive.hpp"
#include "task_files.hpp"
#include "port_layout.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace pipensx {

enum class SwitchDeployProblem {
    None,
    TaskNotFound,
    NotReady,
    LayoutNotFound,
    NotAPort,
    UnsafePath,
    MissingSource,
    Conflict,
    NoSpace,
    NoRam,
    Busy,
    Io,
};

// Why an UnsafePath inspection failed. The deploy still stops; the UI uses
// this only to pick a sentence. NameCollision covers FAT case-folds,
// file/directory clashes, and names the card cannot store.
enum class SwitchDeployUnsafeReason : uint8_t {
    Generic,
    NameCollision,
    Symlink,
    AppDirectory,
};

enum class SwitchDeployEntryState {
    Missing,
    ExistingIdentical,
    ExistingConflict,
    WillOverwrite,
};

enum class SwitchDeployTarget : uint8_t {
    SwitchDirectory,
    SdRoot,
};

struct SwitchDeployEntry {
    std::string sourcePath;
    std::string sourceRelativePath;
    std::string destinationPath;
    std::string destinationRelativePath;
    uint64_t size = 0;
    SwitchDeployEntryState state = SwitchDeployEntryState::Missing;
    std::array<uint8_t, 32> sha256 {};
    SwitchDeployTarget target = SwitchDeployTarget::SwitchDirectory;
    bool nro = false;
    bool moveSource = false;
};

struct SwitchDeployArchive {
    std::string sourcePath;
    std::string sourceRelativePath;
    uint64_t size = 0;
    uint64_t unpackBytes = 0;
    uint64_t maxSolidBlockBytes = 0;
    size_t switchFiles = 0;
    size_t layeredFiles = 0;
    PortArchiveKind kind = PortArchiveKind::None;
    std::vector<std::string> destinationRelativePaths;
    std::vector<uint8_t> destinationSdRoot;
    // Exact mapped keys supplied by loose files: switch:<relative> / sd:<relative>.
    std::vector<std::string> excludedDestinations;
    bool extractable = true;
    std::string detail;
    std::string manualDirectory;
};

struct SwitchDeployPackage {
    std::string sourcePath;
    std::string sourceRelativePath;
    uint64_t size = 0;
    bool compressed = false;
};

struct SwitchDeployPlan {
    std::string taskId;
    std::string targetRoot;
    std::vector<SwitchDeployEntry> files;
    std::vector<SwitchDeployArchive> archives;
    std::vector<SwitchDeployPackage> packages;
    uint64_t totalBytes = 0;
    uint64_t bytesToCopy = 0;
    uint64_t bytesToMove = 0;
    uint64_t freeBytes = 0;
    size_t ignoredFiles = 0;
    size_t identicalFiles = 0;
    size_t conflictFiles = 0;
    size_t layeredOverwriteFiles = 0;
    size_t layeredForeignFiles = 0;
    bool layeredFs = false;
    bool performanceToolDetected = false;
    bool performanceProfileDetected = false;
    std::vector<std::string> layeredTitleIds;
};

struct SwitchDeployInspection {
    TaskFileInventory inventory;
    SwitchDeployPlan plan;
    SwitchDeployProblem problem = SwitchDeployProblem::None;
    SwitchDeployUnsafeReason unsafeReason = SwitchDeployUnsafeReason::Generic;
    std::string detail;

    bool canStart() const { return problem == SwitchDeployProblem::None; }
};

// Deployment to /switch is offered for a real port payload, including
// recoverable destination problems. LayoutNotFound is the normal NSP/NSZ case
// — not an error.
inline bool switchDeployOffersCopy(SwitchDeployProblem problem) {
    return problem == SwitchDeployProblem::None ||
           problem == SwitchDeployProblem::Conflict ||
           problem == SwitchDeployProblem::NoSpace ||
           problem == SwitchDeployProblem::NoRam;
}

// True when every deployable file already sits on the destination byte-for-byte
// identical and there is no archive left to extract — the port is fully
// installed and a copy offer would be a no-op.
inline bool switchDeployFullyInstalled(
    const SwitchDeployInspection& inspection) {
    return inspection.problem == SwitchDeployProblem::None &&
           inspection.plan.bytesToCopy == 0 &&
           inspection.plan.conflictFiles == 0 &&
           inspection.plan.archives.empty() &&
           inspection.plan.packages.empty() &&
           (inspection.plan.files.empty() ||
            inspection.plan.identicalFiles == inspection.plan.files.size());
}

enum class SwitchDeployPhase {
    Idle,
    Preparing,
    Copying,
    Extracting,
    InstallingPackages,
    CommittingPackage,
    Completed,
    Failed,
    Cancelled,
};

struct SwitchDeploySnapshot {
    SwitchDeployPhase phase = SwitchDeployPhase::Idle;
    SwitchDeployProblem problem = SwitchDeployProblem::None;
    SwitchDeployUnsafeReason unsafeReason = SwitchDeployUnsafeReason::Generic;
    std::string taskId;
    std::string currentPath;
    std::string detail;
    uint64_t bytesCopied = 0;
    uint64_t totalBytes = 0;
    size_t filesCopied = 0;
    size_t totalFiles = 0;
    size_t identicalFiles = 0;
    uint64_t generation = 0;
    // LayeredFS transactions surface their performance-tool findings so the
    // completion UI can warn once, after a successful install.
    bool layeredFs = false;
    bool performanceToolDetected = false;
    bool performanceProfileDetected = false;

    bool active() const {
        return phase == SwitchDeployPhase::Preparing ||
               phase == SwitchDeployPhase::Copying ||
               phase == SwitchDeployPhase::Extracting ||
               phase == SwitchDeployPhase::InstallingPackages ||
               phase == SwitchDeployPhase::CommittingPackage;
    }
};

enum class SwitchDeployReceiptState { None, Valid, Modified };

SwitchDeployInspection inspectSwitchDeploy(
    TaskFileInventory inventory, const std::string& targetRoot,
    bool installExtrasOnly = false, bool preferMainPortArchives = false,
    const PortLayoutRules& manualRules = {});

bool mkdirs(const std::string& path);

class SwitchDeployService {
public:
    SwitchDeployService(DownloadManager& manager, std::string appRoot,
                        std::string targetRoot);
    ~SwitchDeployService();

    SwitchDeployService(const SwitchDeployService&) = delete;
    SwitchDeployService& operator=(const SwitchDeployService&) = delete;

    SwitchDeployInspection inspect(const std::string& taskId) const;
    bool inventory(const std::string& taskId, TaskFileInventory& inventory,
                   std::string& error) const;
    bool start(const std::string& taskId, std::string& error,
               bool includeArchives = true, bool manualApproved = false,
               bool overwriteConflicts = false,
               const SwitchDeployInspection* precomputedInspection = nullptr);
    void cancel();
    void shutdown();
    SwitchDeploySnapshot snapshot() const;
    SwitchDeployReceiptState receiptState(const std::string& taskId) const;
    bool deployAutorun(const std::string& taskId, std::string& error);
    // Auth is handled by WebServer. This API is only available for PortInstall.
    bool remotePortRequest(const std::string& action, const std::string& taskId,
                           const std::string& body, std::string& json,
                           std::string& error);
    // Install actions authorize background deployment. Saved remote layouts
    // still require an explicit start from the panel.
    struct PendingOffer {
        std::string taskId;
        SwitchDeployInspection inspection;
        bool autoStart = false;
        bool autorunPostDeploy = false;
    };
    bool armAutoCopy(const std::string& taskId);
    void clearAutoCopy(const std::string& taskId);
    bool autoCopyArmed(const std::string& taskId) const;
    void scheduleDeployOfferPoll();
    uint64_t deployOfferPollCount() const {
        return offerPollRuns_.load(std::memory_order_relaxed);
    }
    std::optional<PendingOffer> takePendingDeployOffer();
    void dismissDeployOffer(const std::string& taskId);

private:
    void pollDeployOffers();
    bool considerDeployOffer(const std::string& taskId);
    void markInspecting(const std::string& taskId);
    void clearInspecting(const std::string& taskId);
    void run(DownloadManager::ExternalDeployLease lease,
             bool includeArchives, bool overwriteConflicts = false,
             std::optional<SwitchDeployInspection> precomputedInspection = std::nullopt);
    void finish(SwitchDeployPhase phase, SwitchDeployProblem problem,
                std::string detail,
                SwitchDeployUnsafeReason unsafeReason =
                    SwitchDeployUnsafeReason::Generic);
    void cleanupInterruptedJob();

    DownloadManager& manager_;
    std::string appRoot_;
    std::string targetRoot_;
    mutable std::mutex mutex_;
    mutable std::recursive_mutex layoutMutex_;
    bool loadLayout(const std::string& taskId, PortLayoutRules& rules,
                    bool& manual, std::string& error) const;
    SwitchDeploySnapshot snapshot_;
    std::thread worker_;
    std::thread pollWorker_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> pollInFlight_{false};
    std::atomic<bool> workerBusy_{false};
    std::atomic<uint64_t> offerPollGeneration_{1};
    std::atomic<uint64_t> offerPollRuns_{0};
    uint64_t lastPolledQueueGeneration_ = 0;  // guarded by layoutMutex_
    uint64_t lastPolledOfferGeneration_ = 0;  // guarded by layoutMutex_
    std::mutex offerMutex_;
    std::unordered_set<std::string> offerHandled_;
    std::optional<PendingOffer> pendingOffer_;
};

// What removing one installed port touches, computed up front so the
// confirmation dialog can show the breakdown. One title maps to one or more
// infohashes (task ids); every hash with a deployment receipt is cleaned.
struct PortUninstallPlan {
    std::string titleId;
    std::vector<std::string> taskIds;
    // Exact mode: destination-relative paths under /switch and the SD root
    // to delete (receipt copies plus unpacked archive members).
    std::vector<std::string> switchFiles;
    std::vector<std::string> sdRootFiles;
    // Subset of the lists above stored as DBI split folders on FAT32.
    std::vector<std::string> switchSplitFiles;
    std::vector<std::string> sdRootSplitFiles;
    uint64_t switchBytes = 0;
    uint64_t sdRootBytes = 0;
    // Folder mode: a v1 receipt whose archive is gone from the task data, so
    // the unpacked list cannot be rebuilt — these top-level folders under
    // /switch are removed entirely instead.
    std::vector<std::string> wholeFolders;
    bool hasTask = false;
    bool taskHasData = false;
};

struct PortUninstallReport {
    bool shortcutRemoved = false;
    bool filesDeleted = false;
    bool tasksRemoved = false;
    size_t filesRemoved = 0;
    size_t filesMissing = 0;
    size_t filesFailed = 0;
    std::string error;

    bool complete() const {
        return shortcutRemoved && filesDeleted && tasksRemoved;
    }
};

// Local installed artwork recorded by a port receipt; empty when unavailable.
std::string deployedPortIconPath(const std::string& appRoot,
                                 const std::string& taskId);

// Stateless helper for full port removal from "My Games": deployed files →
// download task + data → the ncm shortcut (injected, keeps this service free
// of InstalledTitleService so it builds on PC) → receipts and auto-copy
// markers. Best-effort: already-missing files are fine, and the receipts
// survive a failed run so tapping Uninstall again is safe.
class PortUninstallService {
public:
    PortUninstallService(DownloadManager& manager, std::string appRoot,
                         std::string targetRoot);

    bool receiptExists(const std::string& taskId) const;
    std::vector<std::string> deployedTitleIds() const;

    // Builds the removal breakdown for the dialog. Receipts are matched to
    // the title by the recorded title ids (v3) or the forwarder package name
    // in the task manifest (older receipts); `taskIds` (metadata-index
    // infohashes) is only a fallback for ordinary NSP titles. False when no
    // matching receipt could be read (caller falls back to a plain shortcut
    // uninstall, leaving the deployment untouched).
    bool plan(const std::string& titleId,
              const std::vector<std::string>& taskIds,
              PortUninstallPlan& plan) const;

    // Runs the removal pipeline synchronously — call from a worker thread.
    // uninstallShortcut(error) removes the ncm shortcut (existing installed
    // title uninstall); false and a non-empty error marks the run failed.
    // Returns report.complete(); on full success the receipts and auto-copy
    // markers are deleted.
    bool uninstallPort(
        const PortUninstallPlan& plan,
        const std::function<bool(std::string&)>& uninstallShortcut,
        PortUninstallReport& report) const;

private:
    bool deleteDeployed(const PortUninstallPlan& plan,
                        PortUninstallReport& report) const;
    bool removeTasks(const PortUninstallPlan& plan,
                     PortUninstallReport& report) const;

    DownloadManager& manager_;
    std::string appRoot_;
    std::string targetRoot_;
};

} // namespace pipensx
