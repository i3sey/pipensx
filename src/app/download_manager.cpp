#include "download_manager.hpp"
#include "task_actions.hpp"
#include "task_files.hpp"
#include "request_gate.hpp"
#include "stream_budget_arbiter.hpp"
#include "stream_ram_budget.hpp"
#include "web_seed_source.hpp"
#include "torbox_provider.hpp"
#include "torrserver_provider.hpp"
#include "realdebrid_provider.hpp"
#include "alldebrid_provider.hpp"
#include "debridlink_provider.hpp"
#include "premiumize_provider.hpp"
#include "ultranx_provider.hpp"
#include "debrid_transfer.hpp"
#include "package_coordinator.hpp"
#include "nx_file_types.hpp"
#include "port_selection.hpp"
#include "magnet_resolver.hpp"
#include "../install/install_backend.hpp"
#include "../install/install_journal.hpp"
#include "../install/system_cleanup.hpp"
#include "../install/package_stream.hpp"
#include "../platform/storage.h"
#include "../platform/thread_affinity.hpp"

extern "C" {
#include "../core/bencode.h"
#include "../core/metainfo.h"
#include "../core/util.h"
}

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <typeinfo>
#include <unistd.h>

namespace pipensx {
namespace {

// Each runner uses kBasePeerPort + slot index for TCP and UDP (51413-51416).
// Shared DHT uses UDP 51412 so it cannot take a runner's µTP port.
constexpr uint16_t kBasePeerPort = 51413;

uint8_t actionValue(FileAction action) {
    return static_cast<uint8_t>(action);
}

std::string canonicalTaskId(std::string value) {
    for (char& ch : value) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return value;
}

int taskStatusRetentionRank(DownloadStatus status) {
    switch (status) {
        case DownloadStatus::Installed: return 4;
        case DownloadStatus::Completed: return 3;
        case DownloadStatus::Paused: return 2;
        case DownloadStatus::Error: return 0;
        default: return 1;
    }
}

bool shouldReplaceDuplicateTask(const DownloadTask& existing,
                                const DownloadTask& candidate) {
    const int existingRank = taskStatusRetentionRank(existing.status);
    const int candidateRank = taskStatusRetentionRank(candidate.status);
    if (existingRank != candidateRank)
        return candidateRank > existingRank;
    if (existing.packagesInstalled != candidate.packagesInstalled)
        return candidate.packagesInstalled > existing.packagesInstalled;
    if (existing.completedBytes != candidate.completedBytes)
        return candidate.completedBytes > existing.completedBytes;
    if (existing.resumeBitfield.empty() != candidate.resumeBitfield.empty())
        return !candidate.resumeBitfield.empty();
    if (existing.debridId.empty() != candidate.debridId.empty())
        return !candidate.debridId.empty();
    return false;
}

bool isValidFileAction(uint8_t value) {
    return value == actionValue(FileAction::Skip) ||
           value == actionValue(FileAction::Download) ||
           value == actionValue(FileAction::Install);
}

FileAction defaultActionFor(const TorrentPreview::File& file,
                            TransferMode mode) {
    return defaultFileAction(file.package, mode);
}

std::vector<uint8_t> actionsFromLegacySelection(
    const TorrentPreview& preview,
    TransferMode mode,
    const std::vector<uint8_t>& selectedFiles) {
    std::vector<uint8_t> actions;
    actions.reserve(preview.files.size());
    const bool useSelection = !selectedFiles.empty();
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const bool selected = !useSelection || selectedFiles[i] != 0;
        if (!selected) {
            actions.push_back(actionValue(FileAction::Skip));
        } else {
            actions.push_back(actionValue(defaultActionFor(preview.files[i],
                                                          mode)));
        }
    }
    return actions;
}

// One mkdir level where EEXIST only counts when the name is already a
// directory (same rule as storage.c mkdir_one, B2). On Switch a FAT folder
// with the archive bit set is a concatenation *file* to HOS: mkdir reports
// EEXIST, yet opening a child later fails with a cryptic ENOENT.
bool mkdirOneChecked(const char* path) {
    if (mkdir(path, 0755) == 0)
        return true;
    if (errno != EEXIST)
        return false;
    struct stat st {};
    if (stat(path, &st) != 0)
        return false;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return false;
    }
    return true;
}

bool makeDirectories(const std::string& path) {
    if (path.empty())
        return false;
    char buffer[1024];
    if (path.size() >= sizeof(buffer))
        return false;
    std::snprintf(buffer, sizeof(buffer), "%s", path.c_str());
    char* start = buffer + 1;
    char* colon = std::strchr(buffer, ':');
    if (colon && colon[1] == '/')
        start = colon + 2;
    if (*start == '\0') {
        struct stat st {};
        return stat(buffer, &st) == 0 && S_ISDIR(st.st_mode);
    }
    size_t len = path.size();
    while (len > 1 && buffer[len - 1] == '/' && (len < 2 || buffer[len - 2] != ':')) {
        buffer[--len] = '\0';
    }
    for (char* p = start; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (!mkdirOneChecked(buffer))
                return false;
            *p = '/';
        }
    }
    return mkdirOneChecked(buffer);
}

bool directoryEmpty(const std::string& path) {
    DIR* dir = opendir(path.c_str());
    if (!dir)
        return false;
    bool empty = true;
    while (struct dirent* entry = readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") != 0 &&
            std::strcmp(entry->d_name, "..") != 0) {
            empty = false;
            break;
        }
    }
    closedir(dir);
    return empty;
}

// Remove stray resolve temp files left by a cancelled update-file chooser:
// brls::Dialog dismisses with B without invoking any callback, so the unlink
// on the "later" button is skipped. Startup-only — no resolve can be in
// flight while the manager is being constructed.
void sweepTempTorrents(const std::string& root, const char* prefix) {
    DIR* dir = opendir(root.c_str());
    if (!dir)
        return;
    const size_t prefixLen = std::strlen(prefix);
    while (struct dirent* entry = readdir(dir)) {
        if (std::strncmp(entry->d_name, prefix, prefixLen) == 0)
            ::unlink((root + "/" + entry->d_name).c_str());
    }
    closedir(dir);
}

bool copyFile(const std::string& source, const std::string& destination) {
    std::ifstream input(source, std::ios::binary);
    if (!input)
        return false;
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output)
        return false;
    output << input.rdbuf();
    output.flush();
    return input.good() || input.eof() ? output.good() : false;
}

bool removeTree(const std::string& path) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0)
        return errno == ENOENT;
    if (!S_ISDIR(st.st_mode))
        return unlink(path.c_str()) == 0;

    DIR* dir = opendir(path.c_str());
    if (!dir)
        return false;
    bool ok = true;
    while (dirent* entry = readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 ||
            std::strcmp(entry->d_name, "..") == 0)
            continue;
        std::string child = path + "/" + entry->d_name;
        if (!removeTree(child))
            ok = false;
    }
    closedir(dir);
    return ok && rmdir(path.c_str()) == 0;
}

std::string safeComponent(const std::string& name) {
    std::string result;
    result.reserve(std::min<size_t>(name.size(), 64));
    for (unsigned char c : name) {
        if (result.size() >= 64)
            break;
        if (std::isalnum(c) || c == '-' || c == '_')
            result.push_back(static_cast<char>(c));
        else if (c == ' ' || c == '.')
            result.push_back('_');
    }
    if (result.empty())
        result = "download";
    return result;
}

bool isManagedChild(const std::string& root, const std::string& path) {
    std::string prefix = root + "/";
    if (path.rfind(prefix, 0) != 0)
        return false;
    std::string child = path.substr(prefix.size());
    return !child.empty() && child.find('/') == std::string::npos &&
           child != "." && child != "..";
}

std::string bstr(const std::string& value) {
    return std::to_string(value.size()) + ":" + value;
}

std::string bint(uint64_t value) {
    return "i" + std::to_string(value) + "e";
}

DownloadTask copyTaskUi(const DownloadTask& src) {
    DownloadTask dst;
    dst.id = src.id;
    dst.name = src.name;
    dst.metainfoPath = src.metainfoPath;
    dst.dataPath = src.dataPath;
    dst.error = src.error;
    dst.status = src.status;
    dst.mode = src.mode;
    dst.source = src.source;
    dst.debridProvider = src.debridProvider;
    dst.debridId = src.debridId;
    dst.fetchProgress = src.fetchProgress;
    dst.totalBytes = src.totalBytes;
    dst.completedBytes = src.completedBytes;
    dst.wantedTotalBytes = src.wantedTotalBytes;
    dst.wantedCompletedBytes = src.wantedCompletedBytes;
    dst.speedBytesPerSecond = src.speedBytesPerSecond;
    dst.uploadedBytes = src.uploadedBytes;
    dst.uploadSpeedBytesPerSecond = src.uploadSpeedBytesPerSecond;
    dst.seedCacheBytes = src.seedCacheBytes;
    dst.seeding = src.seeding;
    dst.downloadProgressUpdatedAtMs = src.downloadProgressUpdatedAtMs;
    dst.peers = src.peers;
    dst.dhtGood = src.dhtGood;
    dst.dhtDubious = src.dhtDubious;
    dst.piecesDone = src.piecesDone;
    dst.piecesTotal = src.piecesTotal;
    dst.piecesVerified = src.piecesVerified;
    dst.packageCount = src.packageCount;
    dst.packagesInstalled = src.packagesInstalled;
    dst.installedBytes = src.installedBytes;
    dst.installTotalBytes = src.installTotalBytes;
    dst.installSpeedBytesPerSecond = src.installSpeedBytesPerSecond;
    dst.installSpeedUpdatedAtMs = src.installSpeedUpdatedAtMs;
    dst.installRateBaseBytes = src.installRateBaseBytes;
    dst.installRateBaseAtMs = src.installRateBaseAtMs;
    dst.currentPackage = src.currentPackage;
    dst.recoveryTrusted = src.recoveryTrusted || src.recoveryTrustedClaim ||
                          !src.resumeBitfield.empty();
    dst.recoveryTrustedClaim = src.recoveryTrustedClaim;
    dst.recoveryBytePoint = src.recoveryBytePoint;
    dst.recoveryUnitBytes = src.recoveryUnitBytes;
    dst.recoveryUnitTotal = src.recoveryUnitTotal;
    return dst;
}

bool dictionaryString(const be_node_t& dict, const char* key,
                      std::string& value) {
    be_node_t node;
    if (!be_dict_get(dict.buf, dict.buf + dict.raw_len, key,
                     std::strlen(key), &node) ||
        node.type != BE_STR)
        return false;
    value.assign(node.sval, node.slen);
    return true;
}

bool dictionaryInteger(const be_node_t& dict, const char* key,
                       uint64_t& value) {
    be_node_t node;
    if (!be_dict_get(dict.buf, dict.buf + dict.raw_len, key,
                     std::strlen(key), &node) ||
        node.type != BE_INT || node.ival < 0)
        return false;
    value = static_cast<uint64_t>(node.ival);
    return true;
}


void upgradeLegacySelection(DownloadTask& task) {
    if (task.fileSelection.empty())
        return;
    metainfo_t metainfo;
    if (!metainfo_load(task.metainfoPath.c_str(), &metainfo))
        return;
    if (task.fileSelection.size() == metainfo.num_files) {
        std::vector<uint8_t> actions;
        actions.reserve(task.fileSelection.size());
        for (uint32_t i = 0; i < metainfo.num_files; ++i) {
            if (task.fileSelection[i] == 0) {
                actions.push_back(actionValue(FileAction::Skip));
            } else if (task.mode == TransferMode::StreamInstall &&
                       isPackageName(metainfo.files[i].path)) {
                actions.push_back(actionValue(FileAction::Install));
            } else {
                actions.push_back(actionValue(FileAction::Download));
            }
        }
        task.fileSelection = std::move(actions);
    }
    metainfo_free(&metainfo);
}


DownloadStatus persistedStatus(const std::string& value) {
    if (value == "paused")
        return DownloadStatus::Paused;
    if (value == "completed")
        return DownloadStatus::Completed;
    if (value == "installed")
        return DownloadStatus::Installed;
    if (value == "error")
        return DownloadStatus::Error;
    return DownloadStatus::Queued;
}

std::string persistedStatus(DownloadStatus status) {
    switch (status) {
        case DownloadStatus::Paused: return "paused";
        case DownloadStatus::Completed: return "completed";
        case DownloadStatus::Installed: return "installed";
        case DownloadStatus::Error: return "error";
        default: return "queued";
    }
}

const char* persistedSource(TaskSource source) {
    return source == TaskSource::Debrid ? "debrid" : "torrent";
}

TaskSource persistedSource(const std::string& value) {
    return (value == "debrid" || value == "torbox")
           ? TaskSource::Debrid : TaskSource::Torrent;
}

} // namespace

TransferMode persistedMode(const std::string& value) {
    if (value == "port")
        return TransferMode::PortInstall;
    if (value == "autorun")
        return TransferMode::AutoRunInstall;
    return value == "install" ? TransferMode::StreamInstall
                              : TransferMode::DownloadOnly;
}

const char* persistedMode(TransferMode mode) {
    if (mode == TransferMode::PortInstall)
        return "port";
    if (mode == TransferMode::AutoRunInstall)
        return "autorun";
    return mode == TransferMode::StreamInstall ? "install" : "download";
}

void injectMissingFallbackTrackers(metainfo_t& mi) {
    if (mi.num_trackers != 0)
        return;
    const std::vector<std::string> pool = rutrackerFallbackTrackers();
    for (const std::string& tracker : pool) {
        if (mi.num_trackers >= MAX_TRACKERS)
            break;
        std::snprintf(mi.trackers[mi.num_trackers],
                      sizeof(mi.trackers[0]), "%s", tracker.c_str());
        ++mi.num_trackers;
    }
}

void updateTaskDownloadProgress(DownloadTask& task, uint64_t completedBytes,
                                uint64_t progressAtMs) {
    // During startup/final verification the engine reports completed_bytes
    // growing from zero. Keep the high-water mark so a pause/resume does not
    // flash the UI back to 0% while pieces are re-found on disk.
    if ((task.status == DownloadStatus::Checking ||
         task.status == DownloadStatus::Verifying) &&
        completedBytes < task.completedBytes) {
        task.downloadProgressUpdatedAtMs = 0;
        return;
    }
    if (completedBytes < task.completedBytes) {
        task.downloadProgressUpdatedAtMs = 0;
    } else if (progressAtMs >= task.downloadProgressUpdatedAtMs) {
        task.downloadProgressUpdatedAtMs = progressAtMs;
    }
    task.completedBytes = completedBytes;
}

void updateTaskInstallProgress(DownloadTask& task, uint64_t installedBytes,
                               uint64_t installTotalBytes,
                               DownloadStatus status, uint64_t nowMs) {
    auto resetRate = [&task] {
        task.installSpeedBytesPerSecond = 0;
        task.installSpeedUpdatedAtMs = 0;
        task.installRateBaseBytes = 0;
        task.installRateBaseAtMs = 0;
    };
    const bool continuing = task.status == DownloadStatus::Installing &&
                            status == DownloadStatus::Installing &&
                            installTotalBytes > installedBytes &&
                            installedBytes >= task.installedBytes;
    if (!continuing)
        resetRate();

    task.status = status;
    task.installedBytes = installedBytes;
    task.installTotalBytes = installTotalBytes;

    if (status != DownloadStatus::Installing || !installTotalBytes ||
        installedBytes >= installTotalBytes) {
        resetRate();
        return;
    }

    if (!task.installRateBaseAtMs ||
        installedBytes < task.installRateBaseBytes) {
        task.installRateBaseBytes = installedBytes;
        task.installRateBaseAtMs = nowMs;
        return;
    }

    if (nowMs <= task.installRateBaseAtMs ||
        nowMs - task.installRateBaseAtMs < kInstallRateWindowMs ||
        installedBytes == task.installRateBaseBytes)
        return;

    const uint64_t elapsed = nowMs - task.installRateBaseAtMs;
    const uint64_t sample =
        (installedBytes - task.installRateBaseBytes) * 1000 / elapsed;
    if (sample) {
        if (task.installSpeedBytesPerSecond) {
            const uint64_t previous = task.installSpeedBytesPerSecond;
            task.installSpeedBytesPerSecond = sample >= previous
                ? previous + (sample - previous) * 3 / 10
                : previous - (previous - sample) * 3 / 10;
        } else {
            task.installSpeedBytesPerSecond = sample;
        }
        task.installSpeedUpdatedAtMs = nowMs;
    }
    task.installRateBaseBytes = installedBytes;
    task.installRateBaseAtMs = nowMs;
}

uint64_t currentInstallSpeed(const DownloadTask& task, uint64_t nowMs) {
    if (task.status != DownloadStatus::Installing ||
        !task.installSpeedBytesPerSecond || !task.installSpeedUpdatedAtMs ||
        nowMs < task.installSpeedUpdatedAtMs ||
        nowMs - task.installSpeedUpdatedAtMs > kProgressRateStaleMs)
        return 0;
    return task.installSpeedBytesPerSecond;
}

std::optional<uint64_t> taskEtaSeconds(const DownloadTask& task,
                                       uint64_t nowMs) {
    uint64_t completed = 0;
    uint64_t total = 0;
    uint64_t speed = 0;
    if (task.status == DownloadStatus::Downloading) {
        const auto wanted = downloadProgressBytes(task);
        completed = wanted.first;
        total = wanted.second;
        speed = task.speedBytesPerSecond;
        if (!task.downloadProgressUpdatedAtMs ||
            nowMs < task.downloadProgressUpdatedAtMs ||
            nowMs - task.downloadProgressUpdatedAtMs > kProgressRateStaleMs)
            return std::nullopt;
    } else if (task.status == DownloadStatus::Installing) {
        completed = task.installedBytes;
        total = task.installTotalBytes;
        speed = currentInstallSpeed(task, nowMs);
    } else {
        return std::nullopt;
    }
    if (!total || completed >= total || !speed)
        return std::nullopt;
    const uint64_t remaining = total - completed;
    return remaining / speed + (remaining % speed != 0);
}

const char* statusName(DownloadStatus status) {
    switch (status) {
        case DownloadStatus::Queued: return "Queued";
        case DownloadStatus::Checking: return "Checking";
        case DownloadStatus::Fetching: return "Fetching on debrid service";
        case DownloadStatus::Downloading: return "Downloading";
        case DownloadStatus::Paused: return "Paused";
        case DownloadStatus::Verifying: return "Verifying";
        case DownloadStatus::Completed: return "Completed";
        case DownloadStatus::Installing: return "Installing";
        case DownloadStatus::Committing: return "Committing";
        case DownloadStatus::Installed: return "Installed";
        case DownloadStatus::Error: return "Error";
        case DownloadStatus::Removing: return "Removing";
    }
    return "Unknown";
}

static std::string defaultAutorunWineRoot(const std::string& rootPath) {
    size_t slash = rootPath.find_last_of('/');
    if (slash != std::string::npos)
        return rootPath.substr(0, slash) + "/wine";
    return rootPath + "/wine";
}

static std::string defaultAutorunGamesRoot(const std::string& rootPath) {
    return defaultAutorunWineRoot(rootPath) + "/drive_c/Games";
}

DownloadManager::DownloadManager(std::string rootPath, bool startWorker)
    : rootPath_(std::move(rootPath)),
      torrentRoot_(rootPath_ + "/torrents"),
      downloadRoot_(rootPath_ + "/downloads"),
      autorunWineRoot_(defaultAutorunWineRoot(rootPath_)),
      autorunGamesRoot_(defaultAutorunGamesRoot(rootPath_)),
      statePath_(rootPath_ + "/queue.bencode"),
      pendingDebrid_(rootPath_) {
    makeDirectories(rootPath_);
    makeDirectories(torrentRoot_);
    makeDirectories(downloadRoot_);
    // B-dismissed update-file choosers leave orphaned resolve temp files.
    sweepTempTorrents(rootPath_, "_update_tmp_");
    load();
    pruneExpiredPendingDebrid();
    reportInterruptedInstalls();
    persistenceWorkerStarted_ = true;
    persistenceWorker_ =
        std::thread(&DownloadManager::persistenceMain, this);
    if (startWorker) {
        workerStarted_ = true;
        worker_ = std::thread(&DownloadManager::schedulerMain, this);
    }
}

DownloadManager::~DownloadManager() {
    shutdown();
    shutdownPersistence();
}

void DownloadManager::setAutorunWineRoot(std::string root) {
    std::lock_guard<std::mutex> lock(mutex_);
    autorunWineRoot_ = std::move(root);
}

std::string DownloadManager::autorunWineRoot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return autorunWineRoot_;
}

void DownloadManager::setAutorunGamesRoot(std::string root) {
    std::lock_guard<std::mutex> lock(mutex_);
    autorunGamesRoot_ = std::move(root);
}

std::string DownloadManager::autorunGamesRoot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return autorunGamesRoot_;
}

// F5: the install liveness marker is written before a package stream's first
// byte and removed by every clean teardown. One left in the working root can
// only be the previous session dying mid-install — a console reboot, panic or
// hard power-off. That death also killed the log line that would have named
// the cause, so the marker's last memory / target headroom is reported here
// as the startup [diagnostic] record QR triage looks for. The stale marker is
// then dropped: it has served its purpose, and a resumed install re-arms a
// fresh one.
void DownloadManager::reportInterruptedInstalls() {
    DIR* dir = opendir(rootPath_.c_str());
    if (!dir)
        return;
    const std::string prefix = "install-active-";
    const std::string suffix = ".bencode";
    std::vector<std::string> markers;
    while (struct dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.size() <= prefix.size() + suffix.size() ||
            name.compare(0, prefix.size(), prefix) != 0 ||
            name.compare(name.size() - suffix.size(), suffix.size(),
                         suffix) != 0)
            continue;
        markers.push_back(rootPath_ + "/" + name);
    }
    closedir(dir);
    for (const std::string& path : markers) {
        install::InstallMarker marker;
        if (!install::loadInstallMarker(path, marker)) {
            log_msg("[install] unreadable install marker '%s'; dropped\n",
                    path.c_str());
            install::removeInstallMarker(path);
            continue;
        }
        diagnostic_error(
            "install", "reboot",
            "event=unclean_shutdown task=%s package=%s consumed_bytes=%llu "
            "package_bytes=%llu heap_bytes=%llu kernel_headroom_bytes=%llu "
            "target_free_bytes=%llu",
            marker.taskId.c_str(), marker.packageId.c_str(),
            (unsigned long long)marker.consumed,
            (unsigned long long)marker.packageSize,
            (unsigned long long)marker.heapAvailableBytes,
            (unsigned long long)marker.kernelHeadroomBytes,
            (unsigned long long)marker.storageFreeBytes);
        log_msg("[install] previous session ended without a clean teardown "
                "during install of '%s' (task=%s); stream position %llu bytes\n",
                marker.packageId.c_str(), marker.taskId.c_str(),
                (unsigned long long)marker.consumed);
        install::removeInstallMarker(path);
    }
}

DownloadManager::ExternalDeployLease::ExternalDeployLease(
    ExternalDeployLease&& other) noexcept
    : owner_(other.owner_), task_(std::move(other.task_)) {
    other.owner_ = nullptr;
}

DownloadManager::ExternalDeployLease&
DownloadManager::ExternalDeployLease::operator=(
    ExternalDeployLease&& other) noexcept {
    if (this != &other) {
        release();
        owner_ = other.owner_;
        task_ = std::move(other.task_);
        other.owner_ = nullptr;
    }
    return *this;
}

DownloadManager::ExternalDeployLease::~ExternalDeployLease() { release(); }

void DownloadManager::ExternalDeployLease::release() {
    if (!owner_)
        return;
    owner_->endExternalDeploy(task_.id);
    owner_ = nullptr;
}

bool DownloadManager::previewTorrent(const std::string& path,
                                     TorrentPreview& preview,
                                     std::string& error) {
    metainfo_t metainfo;
    if (!metainfo_load(path.c_str(), &metainfo)) {
        error = "The selected file is not a valid or safe .torrent file.";
        return false;
    }
    char hash[41];
    hex20(hash, metainfo.info_hash);
    preview.name = metainfo.name;
    preview.infoHash = hash;
    preview.multi = metainfo.is_multi != 0;
    preview.totalBytes = static_cast<uint64_t>(metainfo.total_length);
    preview.fileCount = metainfo.num_files;
    preview.trackerCount = metainfo.num_trackers;
    preview.pieceCount = metainfo.num_pieces;
    preview.files.reserve(metainfo.num_files);
    for (uint32_t i = 0; i < metainfo.num_files; ++i) {
        TorrentPreview::File file;
        file.path = metainfo.files[i].path;
        file.length = static_cast<uint64_t>(metainfo.files[i].length);
        file.package = isPackageName(metainfo.files[i].path);
        file.compressed = isCompressedName(metainfo.files[i].path);
        if (file.package)
            ++preview.packageCount;
        file.cartridge = isCartridgeName(metainfo.files[i].path);
        if (file.cartridge)
            ++preview.cartridgeCount;
        preview.files.push_back(std::move(file));
    }
    metainfo_free(&metainfo);
    return true;
}

// F3: rank-sorted install order for the Install packages of a mask —
// mirrors the stable sort in PackageCoordinator (base before update,
// source order as tie-break).
static std::vector<uint32_t> installOrderOf(const TorrentPreview& preview,
                                            const std::vector<uint8_t>& mask) {
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < mask.size() && i < preview.files.size(); ++i)
        if (preview.files[i].package &&
            mask[i] == actionValue(FileAction::Install))
            order.push_back(i);
    std::stable_sort(order.begin(), order.end(),
                     [&preview](uint32_t a, uint32_t b) {
                         const int ra = packageInstallRank(preview.files[a].path);
                         const int rb = packageInstallRank(preview.files[b].path);
                         if (ra != rb)
                             return ra < rb;
                         return a < b;
                     });
    return order;
}

bool DownloadManager::runnerActiveLocked(const std::string& id) const {
    for (const auto& runner : runners_)
        if (runner && runner->taskId == id && !runner->done)
            return true;
    return false;
}

namespace {

struct PendingImportGuard {
    std::mutex& mutex;
    std::unordered_set<std::string>& pending;
    std::string id;
    bool active = false;

    void dismissLocked() {
        if (active) {
            pending.erase(id);
            active = false;
        }
    }

    ~PendingImportGuard() {
        if (active) {
            std::lock_guard<std::mutex> lock(mutex);
            pending.erase(id);
        }
    }
};

} // namespace

bool DownloadManager::mergeImportSelection(DownloadTask& task,
                                           const TorrentPreview* preview,
                                           const std::vector<uint8_t>&
                                               incomingActions,
                                           TransferMode incomingMode,
                                           std::string& error,
                                           std::vector<uint8_t>* outMergedSelection) {
    // The decline error is load-bearing: the UI greps for it to surface
    // "already in downloads" (game_detail.hpp finishImport). A declined
    // merge is the honest answer for a re-import that adds nothing.
    const auto decline = [this, &task, &error](const char* why) {
        error = "This torrent is already in the download manager.";
        log_msg("[manager] import merge declined for %s: %s\n",
                task.id.c_str(), why);
        return false;
    };
    if (task.status == DownloadStatus::Removing)
        return decline("task is being removed");
    if (task.status == DownloadStatus::Committing)
        return decline("NAND commit in flight");
    if (externallyLeasedLocked(task.id))
        return decline("task files are leased to the deployer");

    std::vector<uint8_t> incoming = incomingActions;
    if (incoming.empty()) {
        if (!preview)
            return decline("no metadata to derive a selection from");
        incoming.resize(preview->files.size());
        for (size_t i = 0; i < incoming.size(); ++i)
            incoming[i] = actionValue(defaultFileAction(
                preview->files[i].package, incomingMode));
    }
    // Debrid tasks added without a picker store an empty mask meaning
    // "everything, default actions". Materialize it so the union has a
    // baseline: the merge then lands only when the re-import actually
    // changes behavior (e.g. install a package the task was only
    // downloading).
    std::vector<uint8_t> effective = task.fileSelection;
    if (effective.empty()) {
        if (!preview)
            return decline("no metadata to materialize the stored selection");
        effective.resize(preview->files.size());
        for (size_t i = 0; i < effective.size(); ++i)
            effective[i] = actionValue(defaultFileAction(
                preview->files[i].package, task.mode));
    }
    if (effective.size() != incoming.size() || !preview ||
        preview->files.size() != incoming.size())
        return decline("selection size does not match the stored task");
    std::vector<uint8_t> merged = effective;
    for (size_t i = 0; i < merged.size(); ++i)
        merged[i] = std::max(merged[i], incoming[i]);

    // PortInstall retains packages on disk without changing their actions.
    const bool promotePort = task.mode == TransferMode::DownloadOnly && incomingMode == TransferMode::PortInstall;
    if (task.packagesInstalled > 0 &&
        task.mode == TransferMode::StreamInstall) {
        // The coordinator SKIPs the first packagesInstalled entries of the
        // rank-sorted install order — those are the packages already on the
        // console. A package the merge added must not slide in front of an
        // installed one; it is demoted to Download (its bytes still land on
        // disk) instead of shifting the installed prefix.
        const std::vector<uint32_t> oldOrder =
            installOrderOf(*preview, effective);
        while (true) {
            const std::vector<uint32_t> newOrder =
                installOrderOf(*preview, merged);
            if (newOrder.size() < task.packagesInstalled ||
                oldOrder.size() < task.packagesInstalled)
                break;
            const std::vector<uint32_t> prefix(
                newOrder.begin(),
                newOrder.begin() + task.packagesInstalled);
            const std::vector<uint32_t> installed(
                oldOrder.begin(),
                oldOrder.begin() + task.packagesInstalled);
            if (prefix == installed)
                break;
            bool demoted = false;
            for (uint32_t idx : prefix) {
                if (std::find(oldOrder.begin(), oldOrder.end(), idx) ==
                    oldOrder.end()) {
                    merged[idx] = actionValue(FileAction::Download);
                    demoted = true;
                    log_msg("[manager] merge demotes added package %s to "
                            "download to keep installed package order\n",
                            preview->files[idx].path.c_str());
                    break;
                }
            }
            if (!demoted)
                break;
        }
    }
    if (merged == effective && !promotePort)
        return decline("selection adds no new files");

    const bool installPackageAdded = [&] {
        for (size_t i = 0; i < merged.size(); ++i)
            if (preview->files[i].package &&
                merged[i] == actionValue(FileAction::Install))
                return true;
        return false;
    }();
    if (promotePort) task.mode = TransferMode::PortInstall;
    if (installPackageAdded && task.mode == TransferMode::DownloadOnly)
        task.mode = TransferMode::StreamInstall;
    if (task.mode == TransferMode::PortInstall) {
        task.packageCount = 0;
        for (size_t i = 0; i < merged.size(); ++i)
            if (preview->files[i].package && merged[i] == actionValue(FileAction::Install))
                ++task.packageCount;
    }
    task.fileSelection = std::move(merged);
    // Stale fast-resume bits: the saved bitfield pre-marks previously
    // skipped pieces done (skipped-range preset). Presetting it over the
    // expanded selection would mark the added files' pieces done-unreadable
    // and they would never download. Drop it — the next start rescans,
    // reclaiming existing pieces by hash, so nothing is lost.
    task.resumeBitfield.clear();
    task.recoveryTrusted = false;
    task.recoveryTrustedClaim = false;
    if (runnerActiveLocked(task.id)) {
        // The active runner works from its claim snapshot; park the task so
        // it tears down. runTask (and the debrid runner) requeue on the way
        // out once they see the selection no longer matches their claim.
        task.status = DownloadStatus::Paused;
        task.speedBytesPerSecond = 0;
    } else if (task.status != DownloadStatus::Queued) {
        task.status = DownloadStatus::Queued;
        task.error.clear();
    }
    condition_.notify_all();

    if (outMergedSelection)
        *outMergedSelection = task.fileSelection;
    log_msg("[manager] merged import into task %s: %zu files, mode=%s\n",
            task.id.c_str(), task.fileSelection.size(),
            task.mode == TransferMode::StreamInstall ? "install"
                : task.mode == TransferMode::PortInstall ? "port"
                : task.mode == TransferMode::AutoRunInstall ? "autorun"
                                                         : "download");
    return true;
}

bool DownloadManager::installDownloaded(const std::string& taskId, std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    DownloadTask* task = findLocked(taskId);
    if (!task || task->mode != TransferMode::DownloadOnly ||
        task->status != DownloadStatus::Completed) {
        error = "A completed download is required.";
        return false;
    }
    const std::string taskName = task->name;
    const std::string metainfoPath = task->metainfoPath;
    const TaskSource source = task->source;
    if (metainfoPath.empty() && source == TaskSource::Debrid) {
        if (externallyLeasedLocked(taskId) || runnerActiveLocked(taskId)) {
            error = "Task files are currently in use.";
            return false;
        }
        lock.unlock();
        TaskFileManifest manifest;
        if (!loadTaskFileManifest(rootPath_, taskId, manifest, error))
            return false;
        TorrentPreview preview;
        preview.name = taskName;
        preview.infoHash = taskId;
        // Manifest paths already include their release directories. Do not
        // invent torrent indices or prefix the task name a second time.
        for (const auto& file : manifest.files) {
            if (file.action == TaskFileAction::Skip) continue;
            TorrentPreview::File entry;
            entry.path = file.logicalPath;
            entry.length = file.size;
            entry.package = isPackageName(entry.path);
            entry.compressed = isCompressedName(entry.path);
            entry.cartridge = isCartridgeName(entry.path);
            preview.files.push_back(std::move(entry));
        }
        const bool port = torrentPortLayoutDetected(preview);
        uint32_t packages = 0;
        for (auto& file : manifest.files) {
            if (file.action == TaskFileAction::Skip) continue;
            file.package = isPackageName(file.logicalPath);
            if (file.package) ++packages;
            if (file.package && !port) file.action = TaskFileAction::Install;
        }
        if (!port && packages == 0) {
            error = "No installable packages or port payload found.";
            return false;
        }
        if (!saveTaskFileManifest(rootPath_, manifest, error))
            return false;
        lock.lock();
        task = findLocked(taskId);
        if (!task || task->mode != TransferMode::DownloadOnly ||
            task->status != DownloadStatus::Completed ||
            !task->metainfoPath.empty() || task->source != TaskSource::Debrid) {
            const bool removed = task == nullptr;
            lock.unlock();
            if (removed)
                removeTaskFileManifest(rootPath_, taskId);
            error = "A completed download is required.";
            return false;
        }
        if (externallyLeasedLocked(taskId) || runnerActiveLocked(taskId)) {
            error = "Task files are currently in use.";
            return false;
        }
        task->mode = port ? TransferMode::PortInstall : TransferMode::StreamInstall;
        task->packageCount = packages;
        task->fileSelection.clear(); // Selection travels by full relative path.
        task->resumeBitfield.clear();
        task->recoveryTrusted = false;
        task->recoveryTrustedClaim = false;
        task->error.clear();
        task->status = DownloadStatus::Queued;
        std::string persistError;
        persistState(lock, persistError);
        condition_.notify_all();
        log_msg("[manager] install downloaded task=%s reused_task=1 manifest=1 packages=%u\n",
                taskId.c_str(), packages);
        return true;
    }
    lock.unlock();
    TorrentPreview preview;
    if (metainfoPath.empty() || !previewTorrent(metainfoPath, preview, error) ||
        preview.infoHash != taskId) {
        error = "Stored torrent metadata is unavailable or mismatched.";
        return false;
    }
    const bool port = torrentPortLayoutDetected(preview);
    std::vector<uint8_t> actions;
    if (port) actions = selectPortInstallActions(preview);
    else for (const auto& file : preview.files)
        actions.push_back(actionValue(defaultFileAction(file.package, TransferMode::StreamInstall)));
    bool installable = port;
    for (const auto& file : preview.files) installable |= file.package;
    if (!installable) { error = "No installable packages or port payload found."; return false; }

    lock.lock();
    task = findLocked(taskId);
    if (!task || task->mode != TransferMode::DownloadOnly ||
        task->status != DownloadStatus::Completed) {
        error = "A completed download is required.";
        return false;
    }
    std::vector<uint8_t> mergedSelection;
    if (!mergeImportSelection(*task, &preview, actions,
                              port ? TransferMode::PortInstall : TransferMode::StreamInstall,
                              error, &mergedSelection))
        return false;
    task->packageCount = 0;
    for (size_t i = 0; i < preview.files.size(); ++i)
        if (preview.files[i].package && task->fileSelection[i] != actionValue(FileAction::Skip))
            ++task->packageCount;
    // Same persistence semantics as re-import: keep the in-memory upgrade if
    // the state write fails; the manager's persistence diagnostics report it.
    std::string persistError;
    persistState(lock, persistError);
    lock.unlock();
    std::string manifestError;
    if (!saveTaskFileManifest(
            rootPath_, makeTaskFileManifest(taskId, preview, mergedSelection),
            manifestError))
        diagnostic_error("task_files", "save", "task=%s error=%s",
                         taskId.c_str(), manifestError.c_str());
    log_msg("[manager] install downloaded task=%s reused_task=1\n", taskId.c_str());
    return true;
}

bool DownloadManager::importTorrent(const std::string& path,
                                    TransferMode mode,
                                    const std::vector<uint8_t>& selectedFiles,
                                    std::string& taskId,
                                    std::string& error,
                                    const std::vector<uint8_t>& initialPeers,
                                    const std::string& autorunFolder) {
    TorrentPreview preview;
    if (!previewTorrent(path, preview, error))
        return false;
    if (!selectedFiles.empty() && selectedFiles.size() != preview.files.size()) {
        error = "Selected file list does not match torrent contents.";
        return false;
    }
    if (mode == TransferMode::AutoRunInstall) {
        std::vector<uint8_t> actions;
        if (!selectedFiles.empty()) {
            actions.reserve(preview.files.size());
            for (size_t i = 0; i < preview.files.size(); ++i)
                actions.push_back(selectedFiles[i] ? actionValue(FileAction::Download) : actionValue(FileAction::Skip));
        } else {
            actions.assign(preview.files.size(), actionValue(FileAction::Download));
        }
        return importTorrentActions(path, actions, taskId, error, initialPeers,
                                    TransferMode::AutoRunInstall, autorunFolder);
    }
    if (mode != TransferMode::DownloadOnly && selectedFiles.empty() && torrentPortLayoutDetected(preview))
        return importTorrentActions(path, selectPortInstallActions(preview),
                                    taskId, error, initialPeers);
    if (mode == TransferMode::PortInstall) {
        auto actions = selectPortInstallActions(preview);
        const auto installable = portInstallableFiles(preview);
        if (!selectedFiles.empty())
            for (size_t i = 0; i < actions.size(); ++i)
                actions[i] = !selectedFiles[i] ? actionValue(FileAction::Skip)
                    : actionValue(installable[i] ? FileAction::Install : FileAction::Download);
        return importTorrentActions(path, actions, taskId, error, initialPeers);
    }
    return importTorrentActions(path,
                                actionsFromLegacySelection(preview, mode,
                                                           selectedFiles),
                                taskId, error, initialPeers);
}

bool DownloadManager::importTorrentActions(
                                    const std::string& path,
                                    const std::vector<uint8_t>& fileActions,
                                    std::string& taskId,
                                    std::string& error,
                                    const std::vector<uint8_t>& initialPeers,
                                    TransferMode requestedMode,
                                    const std::string& autorunFolder,
                                    bool requireNewTask) {
    TorrentPreview preview;
    if (!previewTorrent(path, preview, error))
        return false;
    if (!fileActions.empty() && fileActions.size() != preview.files.size()) {
        error = "Selected file actions do not match torrent contents.";
        return false;
    }
    if (initialPeers.size() % 6 != 0) {
        error = "Initial peer endpoint list is malformed.";
        return false;
    }

    std::vector<uint8_t> selection = fileActions;
    if (requestedMode != TransferMode::DownloadOnly && selection.empty() && torrentPortLayoutDetected(preview))
        selection = selectPortInstallActions(preview);
    bool useSelection = !selection.empty();
    uint32_t installPackageCount = 0;
    bool hasSelectedFiles = false;
    const auto installable = portInstallableFiles(preview);
    for (size_t i = 0; i < preview.files.size(); ++i) {
        uint8_t action = useSelection
            ? selection[i]
            : actionValue(defaultFileAction(preview.files[i].package,
                                            requestedMode));
        if (!isValidFileAction(action)) {
            error = "Selected file action is invalid.";
            return false;
        }
        if (action != actionValue(FileAction::Skip)) {
            hasSelectedFiles = true;
        }
        if (action == actionValue(FileAction::Install)) {
            if (preview.files[i].package)
                ++installPackageCount;
        }
        if (action == actionValue(FileAction::Install) &&
            !installable[i]) {
            error = "This file has no supported installation destination.";
            return false;
        }
    }
    if (!hasSelectedFiles) {
        error = "Select at least one file.";
        return false;
    }
    TransferMode mode;
    bool portInstall = false;
    if (requestedMode == TransferMode::AutoRunInstall) {
        mode = TransferMode::AutoRunInstall;
        for (size_t i = 0; i < selection.size(); ++i) {
            if (selection[i] != actionValue(FileAction::Skip))
                selection[i] = actionValue(FileAction::Download);
        }
    } else {
        portInstall = selectionIsPortTransaction(preview, selection);
        mode = portInstall
            ? TransferMode::PortInstall
            : installPackageCount > 0 ? TransferMode::StreamInstall
                                      : TransferMode::DownloadOnly;
    }

    const std::string id = preview.infoHash;
    PendingImportGuard importGuard{mutex_, pendingImports_, id, false};
    std::unique_lock<std::mutex> lock(mutex_);
    if (DownloadTask* existing = findLocked(id)) {
        if (requireNewTask) {
            error = "This torrent is already in the download manager.";
            return false;
        }
        // F3: the torrent is already queued — merge the selection instead of
        // losing the request (or the task's progress) outright.
        std::vector<uint8_t> mergedSelection;
        if (!mergeImportSelection(*existing, &preview, selection, mode, error,
                                  &mergedSelection))
            return false;
        taskId = existing->id;
        // The merge already notified the scheduler; persisting keeps the
        // merged selection across a crash. A persist failure is reported
        // through the persistence-error machinery — the in-memory merge
        // still stands.
        std::string persistError;
        persistState(lock, persistError);
        lock.unlock();
        std::string manifestError;
        if (!saveTaskFileManifest(
                rootPath_, makeTaskFileManifest(taskId, preview, mergedSelection),
                manifestError))
            diagnostic_error("task_files", "save", "task=%s error=%s",
                             taskId.c_str(), manifestError.c_str());
        return true;
    }
    if (pendingImports_.count(id) != 0) {
        error = "This torrent is already in the download manager.";
        return false;
    }
    pendingImports_.insert(id);
    importGuard.active = true;

    std::string metainfoPath = torrentRoot_ + "/" + id + ".torrent";
    std::string dataPath;
    if (mode == TransferMode::AutoRunInstall) {
        std::string folder = !autorunFolder.empty()
            ? safeComponent(autorunFolder)
            : safeComponent(preview.name);
        dataPath = autorunGamesRoot_ + "/" + folder;
    } else {
        dataPath = downloadRoot_ + "/" + safeComponent(preview.name) +
                   "-" + id.substr(0, 8);
    }
    lock.unlock();

    if (!copyFile(path, metainfoPath)) {
        error = "Unable to copy the torrent file into application storage.";
        return false;
    }
    if (!makeDirectories(dataPath)) {
        unlink(metainfoPath.c_str());
        error = "Unable to create the download directory.";
        return false;
    }

    bool hasSkipped = false;
    for (const uint8_t action : selection)
        hasSkipped |= action == actionValue(FileAction::Skip);
    const bool freshEmptyDir =
        preview.pieceCount > 0 && !hasSkipped && directoryEmpty(dataPath);

    std::string manifestError;
    if (!saveTaskFileManifest(
            rootPath_, makeTaskFileManifest(id, preview, selection),
            manifestError)) {
        diagnostic_error("task_files", "save", "task=%s error=%s",
                         id.c_str(), manifestError.c_str());
    }

    DownloadTask task;
    task.id = id;
    task.name = preview.name;
    task.metainfoPath = metainfoPath;
    task.dataPath = dataPath;
    task.autorunFolder = autorunFolder;
    task.totalBytes = preview.totalBytes;
    task.status = DownloadStatus::Queued;
    task.mode = mode;
    task.packageCount = (mode == TransferMode::AutoRunInstall) ? 0
                      : installPackageCount;
    task.fileSelection = std::move(selection);
    task.initialPeers = initialPeers;
    // Fast resume: a genuinely fresh download has nothing on disk to find,
    // so an all-zero trusted bitfield lets the engine skip hashing the
    // preallocated files. A re-import over kept data (same deterministic
    // dataPath) stays untrusted so the full scan reclaims existing pieces.
    // Skipped files break the shortcut: the trusted bitfield skips the
    // startup scan that pre-marks their pieces done (storage_range_skipped),
    // so the engine would download the whole torrent and discard everything
    // but the selection.
    if (freshEmptyDir)
        task.resumeBitfield.assign((preview.pieceCount + 7) / 8, 0);

    lock.lock();
    tasks_.push_back(std::move(task));
    taskId = id;

    if (!persistState(lock, error)) {
        for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
            if (it->id == id) {
                tasks_.erase(it);
                break;
            }
        }
        importGuard.dismissLocked();
        lock.unlock();
        unlink(metainfoPath.c_str());
        removeTree(dataPath);
        removeTaskFileManifest(rootPath_, id);
        return false;
    }
    importGuard.dismissLocked();
    condition_.notify_all();
    return true;
}

bool DownloadManager::importDebrid(const DebridImport& import,
                                    std::string& taskId, std::string& error, bool requireNewTask) {
    const std::string canonicalHash = canonicalTaskId(import.infoHash);
    if (canonicalHash.size() != 40) {
        error = "Invalid torrent hash for the debrid task.";
        return false;
    }
    TransferMode importMode = import.mode;
    std::vector<uint8_t> importSelection = import.fileSelection;
    uint32_t importPackageCount = import.packageCount;
    TorrentPreview importPreview;
    bool hasImportPreview = false;
    if (!import.torrentPath.empty()) {
        std::string previewError;
        if (previewTorrent(import.torrentPath, importPreview, previewError)) {
            hasImportPreview = true;
            if (!importSelection.empty() &&
                importSelection.size() != importPreview.files.size()) {
                error = "Selected file actions do not match torrent contents.";
                return false;
            }
            if (import.mode != TransferMode::DownloadOnly && importSelection.empty() && torrentPortLayoutDetected(importPreview))
                importSelection = selectPortInstallActions(importPreview);
            importPackageCount = 0;
            const auto installable = portInstallableFiles(importPreview);
            for (size_t i = 0; i < importPreview.files.size(); ++i) {
                const uint8_t action = importSelection.empty()
                    ? actionValue(defaultFileAction(
                          importPreview.files[i].package, importMode))
                    : importSelection[i];
                if (action == actionValue(FileAction::Skip))
                    continue;
                if (action == actionValue(FileAction::Install) &&
                    !installable[i]) {
                    error = "This file has no supported installation destination.";
                    return false;
                }
                if (importPreview.files[i].package && action == actionValue(FileAction::Install))
                    ++importPackageCount;
            }
            if (import.mode == TransferMode::AutoRunInstall) {
                importMode = TransferMode::AutoRunInstall;
                importPackageCount = 0;
            } else if (selectionIsPortTransaction(importPreview, importSelection)) {
                importMode = TransferMode::PortInstall;
            } else {
                importMode = importPackageCount > 0 ? TransferMode::StreamInstall
                                                    : TransferMode::DownloadOnly;
            }
        }
    }
    if (!importSelection.empty()) {
        bool hasSelectedFile = false;
        for (uint8_t action : importSelection) {
            if (!isValidFileAction(action)) {
                error = "Selected file action is invalid.";
                return false;
            }
            hasSelectedFile |= action != actionValue(FileAction::Skip);
        }
        if (!hasSelectedFile) {
            error = "Select at least one file.";
            return false;
        }
    }
    PendingImportGuard importGuard{mutex_, pendingImports_, canonicalHash, false};
    std::unique_lock<std::mutex> lock(mutex_);
    if (DownloadTask* existing = findLocked(canonicalHash)) {
        if (requireNewTask) {
            error = "This torrent is already in the download manager.";
            return false;
        }
        // F3: merge the repeated debrid import into the task that already
        // owns this infoHash instead of refusing it.
        const bool needExistingPreview =
            !hasImportPreview && !existing->metainfoPath.empty();
        const std::string existingMetainfoPath = existing->metainfoPath;
        const bool needCopyMetainfo =
            existing->metainfoPath.empty() && !import.torrentPath.empty();
        const std::string copiedMetainfoPath =
            torrentRoot_ + "/" + canonicalHash + ".torrent";
        TorrentPreview mergePreview;
        bool hasMergePreview = false;
        bool copiedMetainfo = false;
        if (needExistingPreview || needCopyMetainfo) {
            lock.unlock();
            std::string previewError;
            if (needExistingPreview)
                hasMergePreview = previewTorrent(existingMetainfoPath,
                                                 mergePreview, previewError);
            if (needCopyMetainfo)
                copiedMetainfo = copyFile(import.torrentPath, copiedMetainfoPath);
            lock.lock();
            existing = findLocked(canonicalHash);
        }
        if (existing) {
            const TorrentPreview* previewForMerge = hasImportPreview
                ? &importPreview
                : (hasMergePreview ? &mergePreview : nullptr);
            std::vector<uint8_t> mergedSelection;
            if (!mergeImportSelection(*existing, previewForMerge, importSelection,
                                      importMode, error, &mergedSelection)) {
                if (copiedMetainfo && existing->metainfoPath.empty()) {
                    lock.unlock();
                    unlink(copiedMetainfoPath.c_str());
                }
                return false;
            }
            // A debrid task with no stored metainfo gains one from the incoming
            // import: the claim needs it to convey selectionPaths to the
            // provider. Best-effort — a bare magnet still works, just without
            // the per-file selection.
            if (needCopyMetainfo && existing->metainfoPath.empty()) {
                if (copiedMetainfo)
                    existing->metainfoPath = copiedMetainfoPath;
                else
                    diagnostic_error("manager", "merge-metainfo",
                                     "task=%s", canonicalHash.c_str());
            }
            taskId = existing->id;
            std::string persistError;
            persistState(lock, persistError);
            lock.unlock();
            if (previewForMerge) {
                std::string manifestError;
                if (!saveTaskFileManifest(
                        rootPath_,
                        makeTaskFileManifest(taskId, *previewForMerge,
                                             mergedSelection),
                        manifestError))
                    diagnostic_error("task_files", "save", "task=%s error=%s",
                                     taskId.c_str(), manifestError.c_str());
            }
            std::string pendingError;
            pendingDebrid_.remove(import.provider, canonicalHash, pendingError);
            return true;
        }
        if (copiedMetainfo) {
            lock.unlock();
            unlink(copiedMetainfoPath.c_str());
            lock.lock();
        }
    }
    if (pendingImports_.count(canonicalHash) != 0) {
        error = "This torrent is already in the download manager.";
        return false;
    }
    pendingImports_.insert(canonicalHash);
    importGuard.active = true;

    std::string metainfoPath;
    if (!import.torrentPath.empty())
        metainfoPath = torrentRoot_ + "/" + canonicalHash + ".torrent";
    std::string dataPath;
    if (importMode == TransferMode::AutoRunInstall) {
        std::string folder = !import.autorunFolder.empty()
            ? safeComponent(import.autorunFolder)
            : safeComponent(import.name);
        dataPath = autorunGamesRoot_ + "/" + folder;
    } else {
        dataPath = downloadRoot_ + "/" + safeComponent(import.name) +
                   "-" + canonicalHash.substr(0, 8);
    }
    lock.unlock();

    if (!metainfoPath.empty() && !copyFile(import.torrentPath, metainfoPath)) {
        error = "Unable to copy the torrent file into application storage.";
        return false;
    }
    if (!makeDirectories(dataPath)) {
        if (!metainfoPath.empty())
            unlink(metainfoPath.c_str());
        error = "Unable to create the download directory.";
        return false;
    }
    if (!metainfoPath.empty() && hasImportPreview) {
        std::vector<uint8_t> actions = importSelection;
        if (actions.empty()) {
            actions.reserve(importPreview.files.size());
            for (const TorrentPreview::File& file : importPreview.files) {
                actions.push_back(static_cast<uint8_t>(
                    importMode == TransferMode::StreamInstall &&
                            file.package
                        ? FileAction::Install : FileAction::Download));
            }
        }
        std::string manifestError;
        if (!saveTaskFileManifest(
                rootPath_, makeTaskFileManifest(canonicalHash, importPreview, actions),
                manifestError)) {
            diagnostic_error("task_files", "save", "task=%s error=%s",
                             canonicalHash.c_str(), manifestError.c_str());
        }
    }

    DownloadTask task;
    task.id = canonicalHash;
    task.name = import.name;
    task.metainfoPath = metainfoPath;
    task.dataPath = dataPath;
    task.autorunFolder = import.autorunFolder;
    task.totalBytes = import.totalBytes;
    task.status = DownloadStatus::Queued;
    task.mode = importMode;
    task.source = TaskSource::Debrid;
    task.debridProvider = import.provider;
    task.debridId = import.debridId;
    task.packageCount =
        (importMode == TransferMode::StreamInstall ||
         importMode == TransferMode::PortInstall)
            ? importPackageCount : 0;
    task.fileSelection = importSelection;

    lock.lock();
    tasks_.push_back(std::move(task));
    taskId = canonicalHash;

    if (!persistState(lock, error)) {
        for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
            if (it->id == canonicalHash) {
                tasks_.erase(it);
                break;
            }
        }
        importGuard.dismissLocked();
        lock.unlock();
        if (!metainfoPath.empty())
            unlink(metainfoPath.c_str());
        removeTree(dataPath);
        removeTaskFileManifest(rootPath_, canonicalHash);
        return false;
    }
    importGuard.dismissLocked();
    condition_.notify_all();
    lock.unlock();
    std::string pendingError;
    pendingDebrid_.remove(import.provider, canonicalHash, pendingError);
    return true;
}

void DownloadManager::pruneExpiredPendingDebrid() {
    const auto expired =
        pendingDebrid_.pruneExpired(static_cast<int64_t>(std::time(nullptr)));
    if (expired.empty())
        return;
    std::vector<DebridCleanup> readyCleanups;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (const PendingDebridEntry& entry : expired) {
            const std::string key = apiKeyFor(entry.provider);
            if (!key.empty())
                readyCleanups.push_back({entry.provider, key, entry.debridId});
            else
                deferredExpiredCleanups_.push_back(entry);
        }
    }
    for (const DebridCleanup& cleanup : readyCleanups)
        removeFromDebridAsync(cleanup.provider, cleanup.apiKey, cleanup.debridId);
}

void DownloadManager::flushDeferredPendingCleanups(DebridProviderKind kind,
                                                   const std::string& apiKey) {
    if (apiKey.empty())
        return;
    std::vector<std::string> ids;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        auto it = deferredExpiredCleanups_.begin();
        while (it != deferredExpiredCleanups_.end()) {
            if (it->provider == kind) {
                ids.push_back(it->debridId);
                it = deferredExpiredCleanups_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const std::string& id : ids)
        removeFromDebridAsync(kind, apiKey, id);
}

void DownloadManager::setTorboxApiKey(const std::string& key) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        torboxApiKey_ = key;
    }
    flushDeferredPendingCleanups(DebridProviderKind::TorBox, key);
}

void DownloadManager::setTorrserverUrl(const std::string& url) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        torrserverUrl_ = url;
    }
    flushDeferredPendingCleanups(DebridProviderKind::TorrServer, url);
}

void DownloadManager::setRealdebridApiKey(const std::string& key) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        realdebridApiKey_ = key;
    }
    flushDeferredPendingCleanups(DebridProviderKind::RealDebrid, key);
}

void DownloadManager::setAlldebridApiKey(const std::string& key) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        alldebridApiKey_ = key;
    }
    flushDeferredPendingCleanups(DebridProviderKind::AllDebrid, key);
}

void DownloadManager::setDebridlinkApiKey(const std::string& key) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        debridlinkApiKey_ = key;
    }
    flushDeferredPendingCleanups(DebridProviderKind::DebridLink, key);
}

void DownloadManager::setPremiumizeApiKey(const std::string& key) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        premiumizeApiKey_ = key;
    }
    flushDeferredPendingCleanups(DebridProviderKind::Premiumize, key);
}

void DownloadManager::setUltraNxCredentials(
    const std::string& username, const std::string& password,
    const std::string& accessToken,
    std::function<void(const std::string&)> onTokenUpdated) {
    UltraNxCredentials creds{username, password, accessToken};
    const std::string encoded = encodeUltraNxCredential(creds);
    std::unique_lock<std::mutex> lock(mutex_);
    ultraNxCredential_ = encoded;
    if (onTokenUpdated)
        ultraNxTokenCallback_ = std::move(onTokenUpdated);
}

std::string DownloadManager::apiKeyFor(DebridProviderKind provider) const {
    if (provider == DebridProviderKind::TorrServer)
        return torrserverUrl_;
    if (provider == DebridProviderKind::RealDebrid)
        return realdebridApiKey_;
    if (provider == DebridProviderKind::AllDebrid)
        return alldebridApiKey_;
    if (provider == DebridProviderKind::DebridLink)
        return debridlinkApiKey_;
    if (provider == DebridProviderKind::Premiumize)
        return premiumizeApiKey_;
    if (provider == DebridProviderKind::UltraNx)
        return ultraNxCredential_;
    return torboxApiKey_;
}

std::unique_ptr<DebridProvider> DownloadManager::makeProvider(
    DebridProviderKind provider, const std::string& key) {
    if (provider == DebridProviderKind::TorrServer)
        return std::make_unique<TorrserverProvider>(key);
    if (provider == DebridProviderKind::RealDebrid)
        return std::make_unique<RealdebridProvider>(key);
    if (provider == DebridProviderKind::AllDebrid)
        return std::make_unique<AlldebridProvider>(key);
    if (provider == DebridProviderKind::DebridLink)
        return std::make_unique<DebridlinkProvider>(key);
    if (provider == DebridProviderKind::Premiumize)
        return std::make_unique<PremiumizeProvider>(key);
    if (provider == DebridProviderKind::UltraNx)
        return std::make_unique<UltraNxProvider>(key);
    return std::make_unique<TorboxProvider>(key);
}

// Best-effort: a transfer we drop locally should not sit on the account
// burning the user's quota. The call remains asynchronous because remove()
// runs on the UI thread, but the worker is manager-owned: libnx's detach()
// throws ENOSYS and the joinable temporary then terminates the process.
void DownloadManager::removeFromDebridAsync(DebridProviderKind provider,
                                            const std::string& apiKey,
                                            const std::string& debridId) {
    if (apiKey.empty() || debridId.empty())
        return;
    try {
        std::unique_lock<std::mutex> lock(debridCleanupMutex_);
        if (debridCleanupStopping_) {
            log_msg("[debrid] account cleanup skipped during shutdown id=%s\n",
                    debridId.c_str());
            return;
        }
        debridCleanups_.push_back({provider, apiKey, debridId});
        if (!debridCleanupWorkerStarted_) {
            try {
                debridCleanupWorker_ =
                    std::thread(&DownloadManager::debridCleanupMain, this);
                debridCleanupWorkerStarted_ = true;
            } catch (...) {
                debridCleanups_.pop_back();
                throw;
            }
        }
    } catch (const std::exception& e) {
        // Remote deletion is best-effort; failing to allocate/start its worker
        // must never turn a successful local deletion into an app crash.
        log_msg("[debrid] unable to start account cleanup id=%s: %s\n",
                debridId.c_str(), e.what());
        return;
    } catch (...) {
        log_msg("[debrid] unable to start account cleanup id=%s\n",
                debridId.c_str());
        return;
    }
    debridCleanupCondition_.notify_one();
}

void DownloadManager::debridCleanupMain() {
    configureBackgroundThread(2, 0x3A);
    while (true) {
        DebridCleanup cleanup;
        {
            std::unique_lock<std::mutex> lock(debridCleanupMutex_);
            debridCleanupCondition_.wait(lock, [this] {
                return debridCleanupStopping_ || !debridCleanups_.empty();
            });
            if (debridCleanupStopping_)
                return;
            if (debridCleanups_.empty())
                continue;
            cleanup = std::move(debridCleanups_.front());
            debridCleanups_.pop_front();
        }
        try {
            std::string error;
            if (!makeProvider(cleanup.provider, cleanup.apiKey)
                     ->remove(cleanup.debridId, error)) {
                log_msg("[debrid] account cleanup failed id=%s: %s\n",
                        cleanup.debridId.c_str(), error.c_str());
            } else {
                log_msg("[debrid] account cleanup done id=%s\n",
                        cleanup.debridId.c_str());
            }
        } catch (const std::exception& e) {
            log_msg("[debrid] account cleanup threw id=%s: %s\n",
                    cleanup.debridId.c_str(), e.what());
        } catch (...) {
            log_msg("[debrid] account cleanup threw id=%s\n",
                    cleanup.debridId.c_str());
        }
    }
}

void DownloadManager::shutdownDebridCleanup() {
    {
        std::lock_guard<std::mutex> lock(debridCleanupMutex_);
        debridCleanupStopping_ = true;
        debridCleanups_.clear();
    }
    debridCleanupCondition_.notify_all();
    if (debridCleanupWorker_.joinable())
        debridCleanupWorker_.join();
    debridCleanupWorkerStarted_ = false;
}

std::string DownloadManager::torboxApiKey() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return torboxApiKey_;
}

void DownloadManager::setTorrentingEnabled(bool enabled) {
    torrentingEnabled_.store(enabled);
    condition_.notify_all();
}

bool DownloadManager::torrentingEnabled() const {
    return torrentingEnabled_.load();
}

void DownloadManager::setActiveDebridProvider(DebridProviderKind kind) {
    std::unique_lock<std::mutex> lock(mutex_);
    activeDebridProvider_ = kind;
}

DebridProviderKind DownloadManager::activeDebridProvider() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return activeDebridProvider_;
}

std::string DownloadManager::activeDebridCredential() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return apiKeyFor(activeDebridProvider_);
}

bool DownloadManager::pause(const std::string& taskId, std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    DownloadTask* task = findLocked(taskId);
    if (!task) {
        error = taskActionReasonName(TaskActionReason::NotFound);
        return false;
    }
    const TaskAction decision =
        taskCapabilities(*task, externallyLeasedLocked(taskId)).pause;
    if (!decision.allowed) {
        error = taskActionReasonName(decision.reason);
        return false;
    }
    error.clear();
    task->status = DownloadStatus::Paused;
    task->speedBytesPerSecond = 0;
    requestStateSaveLocked();
    condition_.notify_all();
    return true;
}

bool DownloadManager::resume(const std::string& taskId, std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    DownloadTask* task = findLocked(taskId);
    if (!task) {
        error = taskActionReasonName(TaskActionReason::NotFound);
        return false;
    }
    const TaskAction decision =
        taskCapabilities(*task, externallyLeasedLocked(taskId)).resume;
    if (!decision.allowed) {
        error = taskActionReasonName(decision.reason);
        return false;
    }
    error.clear();
    task->status = DownloadStatus::Queued;
    task->error.clear();
    requestStateSaveLocked();
    condition_.notify_all();
    return true;
}

void DownloadManager::pauseAll() {
    std::unique_lock<std::mutex> lock(mutex_);
    bool changed = false;
    for (DownloadTask& task : tasks_) {
        if (!taskCapabilities(task, externallyLeasedLocked(task.id))
                 .pause.allowed)
            continue;
        task.status = DownloadStatus::Paused;
        task.speedBytesPerSecond = 0;
        changed = true;
    }
    if (changed) {
        requestStateSaveLocked();
    }
    condition_.notify_all();
}

void DownloadManager::resumeAll() {
    std::unique_lock<std::mutex> lock(mutex_);
    bool changed = false;
    for (DownloadTask& task : tasks_) {
        if (!taskCapabilities(task, externallyLeasedLocked(task.id))
                 .resume.allowed)
            continue;
        task.status = DownloadStatus::Queued;
        task.error.clear();
        changed = true;
    }
    if (changed) {
        requestStateSaveLocked();
    }
    condition_.notify_all();
}

bool DownloadManager::retry(const std::string& taskId) {
    return resume(taskId);
}

bool DownloadManager::verify(const std::string& taskId, std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    DownloadTask* task = findLocked(taskId);
    if (!task) {
        error = taskActionReasonName(TaskActionReason::NotFound);
        return false;
    }
    const TaskAction decision =
        taskCapabilities(*task, externallyLeasedLocked(taskId)).verify;
    if (!decision.allowed) {
        error = taskActionReasonName(decision.reason);
        return false;
    }
    error.clear();
    task->status = DownloadStatus::Queued;
    task->error.clear();
    task->piecesVerified = 0;
    task->resumeBitfield.clear();  // a recheck must really rehash
    requestStateSaveLocked();
    condition_.notify_all();
    return true;
}

bool DownloadManager::moveToFront(const std::string& taskId,
                                  std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (externallyLeasedLocked(taskId)) {
        error = "Task files are being copied to /switch.";
        return false;
    }
    auto target = std::find_if(tasks_.begin(), tasks_.end(),
                               [&taskId](const DownloadTask& task) {
        return task.id == taskId;
    });
    if (target == tasks_.end()) {
        error = "Download task not found.";
        return false;
    }
    if (target->status != DownloadStatus::Queued) {
        error = "Only a queued download can be moved.";
        return false;
    }
    auto firstQueued = std::find_if(tasks_.begin(), tasks_.end(),
                                    [](const DownloadTask& task) {
        return task.status == DownloadStatus::Queued;
    });
    if (firstQueued == target)
        return true; // already next up
    // Rotate rather than swap: everything between the two keeps its relative
    // order, so promoting one download does not shuffle the rest of the queue.
    std::rotate(firstQueued, target, target + 1);
    requestStateSaveLocked();
    return true;
}

bool DownloadManager::moveTask(const std::string& taskId, bool up,
                               std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (externallyLeasedLocked(taskId)) {
        error = "Task files are being copied to /switch.";
        return false;
    }
    auto target = std::find_if(tasks_.begin(), tasks_.end(),
                               [&taskId](const DownloadTask& task) {
        return task.id == taskId;
    });
    if (target == tasks_.end()) {
        error = "Download task not found.";
        return false;
    }
    if (target->status != DownloadStatus::Queued) {
        error = "Only a queued download can be moved.";
        return false;
    }
    if (up) {
        auto other = target;
        while (other != tasks_.begin()) {
            --other;
            if (other->status == DownloadStatus::Queued) {
                std::iter_swap(other, target);
                requestStateSaveLocked();
                return true;
            }
        }
        return true; // already the first queued task
    }
    auto other = target;
    ++other;
    while (other != tasks_.end()) {
        if (other->status == DownloadStatus::Queued) {
            std::iter_swap(other, target);
            requestStateSaveLocked();
            return true;
        }
        ++other;
    }
    return true; // already the last queued task
}

bool DownloadManager::remove(const std::string& taskId, bool deleteData,
                             std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (externallyLeasedLocked(taskId)) {
        error = "Task files are being copied to /switch.";
        return false;
    }
    DownloadTask* task = findLocked(taskId);
    if (!task) {
        error = "Download task not found.";
        return false;
    }

#ifdef PIPENSX_ENABLE_TEST_API
    if (syntheticTestTaskIds_.count(taskId) != 0) {
        for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
            if (it->id == taskId) {
                tasks_.erase(it);
                break;
            }
        }
        syntheticTestTaskIds_.erase(taskId);
        queueGeneration_.fetch_add(1, std::memory_order_release);
        return true;
    }
#endif

    if (task->seeding || task->status == DownloadStatus::Checking ||
        task->status == DownloadStatus::Fetching ||
        task->status == DownloadStatus::Downloading ||
        task->status == DownloadStatus::Installing ||
        task->status == DownloadStatus::Committing ||
        task->status == DownloadStatus::Verifying) {
        task->status = DownloadStatus::Removing;
        task->error = deleteData ? "delete-data" : "keep-data";
        condition_.notify_all();
        return true;
    }
    std::string debridId = task->debridId;
    DebridProviderKind provider = task->debridProvider;
    std::string apiKey = apiKeyFor(provider);
    if (!removeLocked(lock, taskId, deleteData, error))
        return false;
    lock.unlock();
    removeFromDebridAsync(provider, apiKey, debridId);
    return true;
}

void DownloadManager::cleanupDebridAsync(DebridProviderKind provider,
                                         const std::string& debridId) {
    std::string apiKey;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        apiKey = apiKeyFor(provider);
    }
    removeFromDebridAsync(provider, apiKey, debridId);
}

bool DownloadManager::clearCompleted(bool deleteData, std::string& error,
                                     ClearCompletedResult* result) {
    ClearCompletedResult stats;
    struct Cleanup {
        DebridProviderKind provider;
        std::string apiKey;
        std::string debridId;
    };
    std::vector<Cleanup> cleanups;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        std::vector<std::string> ids;
        for (const DownloadTask& task : tasks_) {
            switch (classifyClearCompleted(task.status, task.id,
                                           externalDeployTaskId_)) {
            case ClearCompletedClass::Ignore:
                break;
            case ClearCompletedClass::Busy:
                ++stats.skippedBusy;
                break;
            case ClearCompletedClass::Clear:
                ids.push_back(task.id);
                break;
            }
        }
        for (const std::string& id : ids) {
            DownloadTask* task = findLocked(id);
            if (!task)
                continue;
            // removeLocked unlocks while it deletes files, so a later entry
            // can become leased or leave the finished states before we reach it.
            if (classifyClearCompleted(task->status, task->id,
                                       externalDeployTaskId_) !=
                ClearCompletedClass::Clear) {
                ++stats.skippedBusy;
                continue;
            }
            Cleanup cleanup{task->debridProvider, apiKeyFor(task->debridProvider),
                            task->debridId};
            if (!removeLocked(lock, id, deleteData, error, false)) {
                if (result)
                    *result = stats;
                return false;
            }
            ++stats.cleared;
            cleanups.push_back(std::move(cleanup));
        }
        if (stats.cleared > 0 && !persistState(lock, error)) {
            if (result)
                *result = stats;
            return false;
        }
    }
    for (const Cleanup& cleanup : cleanups)
        removeFromDebridAsync(cleanup.provider, cleanup.apiKey, cleanup.debridId);
    if (result)
        *result = stats;
    return true;
}

std::vector<DownloadTask> DownloadManager::snapshot() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return tasks_;
}

std::optional<DownloadTask> DownloadManager::snapshot(
    const std::string& id) const {
    std::unique_lock<std::mutex> lock(mutex_);
    const DownloadTask* task = findLocked(id);
    return task ? std::optional<DownloadTask>(*task) : std::nullopt;
}

std::vector<DownloadTask> DownloadManager::snapshotUi() const {
    const uint64_t startedUs = telemetry_enabled() ? now_us() : 0;
    std::vector<DownloadTask> out;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        out.reserve(tasks_.size());
        for (const DownloadTask& task : tasks_)
            out.push_back(copyTaskUi(task));
    }
    static std::atomic<uint64_t> lastSnapshotLogMs{0};
    const uint64_t now = now_ms();
    uint64_t previous = lastSnapshotLogMs.load(std::memory_order_relaxed);
    if (startedUs && (previous == 0 || now - previous >= 5000) &&
        lastSnapshotLogMs.compare_exchange_strong(previous, now,
                                                  std::memory_order_relaxed))
        telemetry_log(
            "ui", "downloads", "event=snapshot duration_us=%llu tasks=%llu",
            (unsigned long long)(now_us() - startedUs),
            (unsigned long long)out.size());
    return out;
}

std::optional<DownloadTask> DownloadManager::snapshotUi(
    const std::string& id) const {
    std::unique_lock<std::mutex> lock(mutex_);
    const DownloadTask* task = findLocked(id);
    return task ? std::optional<DownloadTask>(copyTaskUi(*task)) : std::nullopt;
}

std::optional<DownloadManager::ExternalDeployLease>
DownloadManager::beginExternalDeploy(const std::string& taskId,
                                     std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (systemCleanupActive_) {
        error = "System installation storage is being cleaned.";
        return std::nullopt;
    }
    if (stopping_) {
        error = "The download manager is shutting down.";
        return std::nullopt;
    }
    if (!externalDeployTaskId_.empty()) {
        error = "Another /switch copy is already active.";
        return std::nullopt;
    }
    if (installTokenHeld_) {
        error = "A package installation is active.";
        return std::nullopt;
    }
    DownloadTask* task = findLocked(taskId);
    if (!task) {
        error = "Download task not found.";
        return std::nullopt;
    }
    if (!taskReadyForSwitchDeploy(*task)) {
        error = "Finish the download before copying files to /switch.";
        return std::nullopt;
    }
    if (task->seeding) {
        for (const auto& runner : runners_)
            if (runner->taskId == taskId) runner->stopSeeding = true;
        condition_.wait(lock, [this, &taskId] { return !runnerActiveLocked(taskId); });
        task = findLocked(taskId);
        if (!task) {
            error = "Download task not found.";
            return std::nullopt;
        }
    }
    for (const auto& runner : runners_) {
        if (runner && runner->taskId == taskId && !runner->done) {
            error = "The download is still closing its files.";
            return std::nullopt;
        }
    }
    externalDeployTaskId_ = taskId;
    return ExternalDeployLease(this, *task);
}

void DownloadManager::updateExternalPortInstall(
    const std::string& taskId, uint32_t packagesInstalled,
    const std::string& currentPackage, uint64_t installedBytes,
    uint64_t installTotalBytes, DownloadStatus status) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (externalDeployTaskId_ != taskId)
        return;
    DownloadTask* task = findLocked(taskId);
    if (!task || task->mode != TransferMode::PortInstall ||
        task->status == DownloadStatus::Error)
        return;
    const bool packageCommitted = packagesInstalled > task->packagesInstalled;
    task->packagesInstalled = std::max(task->packagesInstalled, packagesInstalled);
    task->currentPackage = currentPackage;
    updateTaskInstallProgress(*task, installedBytes, installTotalBytes, status,
                              now_ms());
    // A port copy has no install journal. Finished packages stay installed;
    // the open package or file copy starts again from its last checkpoint.
    task->recoveryTrusted = false;
    task->recoveryTrustedClaim = false;
    task->recoveryBytePoint = false;
    task->recoveryUnitBytes = installedBytes;
    task->recoveryUnitTotal = installTotalBytes;
    if (packageCommitted)
        persistPackageCheckpoint(lock, taskId, packagesInstalled);
}

void DownloadManager::finishExternalPortInstall(
    const std::string& taskId, bool success, const std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (externalDeployTaskId_ != taskId)
        return;
    DownloadTask* task = findLocked(taskId);
    if (!task || task->mode != TransferMode::PortInstall ||
        task->status == DownloadStatus::Error)
        return;
    task->status = success ? DownloadStatus::Installed
                           : DownloadStatus::Completed;
    task->error = success ? std::string() : error;
    task->currentPackage.clear();
    task->installedBytes = 0;
    task->installTotalBytes = 0;
    task->recoveryBytePoint = false;
    task->recoveryUnitBytes = 0;
    task->recoveryUnitTotal = 0;
    persistState(lock);
}

bool DownloadManager::externalDeployActive() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return !externalDeployTaskId_.empty();
}

std::string DownloadManager::externalDeployTaskId() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return externalDeployTaskId_;
}

bool DownloadManager::hasTask(const std::string& id) const {
    std::unique_lock<std::mutex> lock(mutex_);
    for (const DownloadTask& task : tasks_)
        if (task.id == id)
            return true;
    return false;
}

#ifdef PIPENSX_ENABLE_TEST_API
namespace {

bool isSafeSyntheticTaskId(const std::string& id) {
    if (id.empty() || id.size() > 64)
        return false;
    for (unsigned char c : id) {
        if (!std::isalnum(c) && c != '-' && c != '_')
            return false;
    }
    return true;
}

}  // namespace

bool DownloadManager::injectSyntheticTaskForTest(const DownloadTask& task,
                                                 std::string& error) {
    if (!isSafeSyntheticTaskId(task.id)) {
        error = "Synthetic task id must be 1-64 chars of [a-zA-Z0-9_-].";
        return false;
    }
    if (task.totalBytes > 0 && task.completedBytes > task.totalBytes) {
        error = "completedBytes exceeds totalBytes.";
        return false;
    }
    if (task.wantedTotalBytes > 0 &&
        task.wantedCompletedBytes > task.wantedTotalBytes) {
        error = "wantedCompletedBytes exceeds wantedTotalBytes.";
        return false;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    if (findLocked(task.id) != nullptr) {
        error = "Task id already exists.";
        return false;
    }
    DownloadTask copy = task;
    copy.metainfoPath.clear();
    copy.dataPath = downloadRoot_ + "/" + copy.id;
    copy.initialPeers.clear();
    copy.resumeBitfield.clear();
    tasks_.push_back(std::move(copy));
    syntheticTestTaskIds_.insert(task.id);
    queueGeneration_.fetch_add(1, std::memory_order_release);
    return true;
}

bool DownloadManager::resetForTest(size_t& clearedTasks,
                                   size_t& pendingRemoval,
                                   std::string& error) {
    clearedTasks = 0;
    pendingRemoval = 0;
    std::unique_lock<std::mutex> lock(mutex_);
    if (systemCleanupActive_) {
        error = "System installation storage is being cleaned.";
        return false;
    }
    if (!externalDeployTaskId_.empty()) {
        error = "Task files are being copied to /switch.";
        return false;
    }
    std::vector<std::string> ids;
    ids.reserve(tasks_.size());
    for (const DownloadTask& task : tasks_)
        ids.push_back(task.id);

    size_t clearedReal = 0;
    bool ok = true;
    for (const std::string& id : ids) {
        DownloadTask* task = findLocked(id);
        if (!task)
            continue;
        if (syntheticTestTaskIds_.count(id) != 0) {
            for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
                if (it->id == id) {
                    tasks_.erase(it);
                    break;
                }
            }
            syntheticTestTaskIds_.erase(id);
            queueGeneration_.fetch_add(1, std::memory_order_release);
            ++clearedTasks;
            continue;
        }
        if (runnerActiveLocked(id) || task->seeding) {
            task->status = DownloadStatus::Removing;
            task->error = "keep-data";
            ++pendingRemoval;
            continue;
        }
        if (!removeLocked(lock, id, /*deleteData=*/false, error,
                          /*persist=*/false)) {
            ok = false;
            break;
        }
        ++clearedTasks;
        ++clearedReal;
    }
    if (clearedReal > 0) {
        std::string persistError;
        if (!persistState(lock, persistError) && ok) {
            error = persistError;
            ok = false;
        }
    }
    lock.unlock();
    setTestFaults(TestFaults{});
    if (pendingRemoval > 0)
        condition_.notify_all();
    return ok;
}

namespace {
std::atomic<bool> gTestFaultNetworkDrop{false};
std::atomic<bool> gTestFaultDiskFull{false};
std::atomic<bool> gTestFaultDebridRateLimit{false};
} // namespace

void DownloadManager::setTestFaults(const TestFaults& faults) {
    gTestFaultNetworkDrop.store(faults.networkDrop, std::memory_order_release);
    gTestFaultDiskFull.store(faults.diskFull, std::memory_order_release);
    gTestFaultDebridRateLimit.store(faults.debridRateLimit,
                                    std::memory_order_release);
}

DownloadManager::TestFaults DownloadManager::testFaults() const {
    return TestFaults{
        gTestFaultNetworkDrop.load(std::memory_order_acquire),
        gTestFaultDiskFull.load(std::memory_order_acquire),
        gTestFaultDebridRateLimit.load(std::memory_order_acquire),
    };
}

bool testFaultNetworkDrop() {
    return gTestFaultNetworkDrop.load(std::memory_order_acquire);
}

bool testFaultDiskFull() {
    return gTestFaultDiskFull.load(std::memory_order_acquire);
}

bool testFaultDebridRateLimit() {
    return gTestFaultDebridRateLimit.load(std::memory_order_acquire);
}

bool DownloadManager::isSyntheticTestTask(const std::string& id) const {
    std::unique_lock<std::mutex> lock(mutex_);
    return syntheticTestTaskIds_.count(id) != 0;
}
#endif

bool DownloadManager::hasActiveTransfer() const {
    std::unique_lock<std::mutex> lock(mutex_);
    for (const DownloadTask& task : tasks_) {
        switch (task.status) {
            case DownloadStatus::Queued:
            case DownloadStatus::Checking:
            case DownloadStatus::Fetching:
            case DownloadStatus::Downloading:
            case DownloadStatus::Verifying:
            case DownloadStatus::Installing:
            case DownloadStatus::Committing:
                return true;
            case DownloadStatus::Paused:
            case DownloadStatus::Completed:
            case DownloadStatus::Installed:
            case DownloadStatus::Error:
            case DownloadStatus::Removing:
                break;
        }
    }
    return false;
}

std::vector<DownloadPowerTask> DownloadManager::powerSnapshot() const {
    std::unique_lock<std::mutex> lock(mutex_);
    std::vector<DownloadPowerTask> result;
    result.reserve(tasks_.size());
    for (const auto& task : tasks_)
        result.push_back({task.id, task.status});
    return result;
}

bool DownloadManager::hasActiveInstallation() const {
    std::unique_lock<std::mutex> lock(mutex_);
    for (const DownloadTask& task : tasks_) {
        if (task.status == DownloadStatus::Installing ||
            task.status == DownloadStatus::Committing)
            return true;
    }
    return false;
}

bool DownloadManager::beginSystemCleanup(std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (systemCleanupActive_) {
        error = "System cleanup is already running.";
        return false;
    }
    if (!runners_.empty() || !externalDeployTaskId_.empty()) {
        error = "Wait for active transfers to finish before system cleanup.";
        return false;
    }
    for (const DownloadTask& task : tasks_) {
        switch (task.status) {
            case DownloadStatus::Queued:
            case DownloadStatus::Checking:
            case DownloadStatus::Fetching:
            case DownloadStatus::Downloading:
            case DownloadStatus::Installing:
            case DownloadStatus::Committing:
            case DownloadStatus::Verifying:
            case DownloadStatus::Removing:
                error = "Pause queued and active transfers before system cleanup.";
                return false;
            case DownloadStatus::Paused:
            case DownloadStatus::Completed:
            case DownloadStatus::Installed:
            case DownloadStatus::Error:
                break;
        }
    }
    systemCleanupActive_ = true;
    error.clear();
    return true;
}

void DownloadManager::endSystemCleanup() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!systemCleanupActive_)
        return;
    systemCleanupActive_ = false;
    condition_.notify_all();
}

bool DownloadManager::save(std::string& error) const {
    std::unique_lock<std::mutex> lock(mutex_);
    return persistState(lock, error);
}

bool DownloadManager::takePersistenceError(std::string& error) const {
    std::lock_guard<std::mutex> lock(persistenceMutex_);
    if (persistenceFailed_ == 0 ||
        persistenceErrorReported_ == persistenceFailed_)
        return false;
    persistenceErrorReported_ = persistenceFailed_;
    error = persistenceError_;
    return true;
}

std::string DownloadManager::serializeStateLocked() const {
    std::ostringstream state;
    state << "d5:tasks";
    state << "l";
    for (const DownloadTask& task : tasks_) {
        if (task.status == DownloadStatus::Removing)
            continue;
#ifdef PIPENSX_ENABLE_TEST_API
        if (syntheticTestTaskIds_.count(task.id) != 0)
            continue;
#endif
        // Bencode dict keys must stay in lexicographic order.
        state << "d";
        state << "9:completed" << bint(task.completedBytes);
        state << "4:data" << bstr(task.dataPath);
        state << "9:debrid-id" << bstr(task.debridId);
        state << "5:error" << bstr(task.error);
        state << "2:id" << bstr(task.id);
        state << "13:install-bytes" << bint(task.installedBytes);
        state << "13:install-total" << bint(task.installTotalBytes);
        state << "8:metainfo" << bstr(task.metainfoPath);
        state << "4:mode" << bstr(persistedMode(task.mode));
        state << "4:name" << bstr(task.name);
        state << "13:package-count" << bint(task.packageCount);
        state << "13:packages-done" << bint(task.packagesInstalled);
        state << "11:pieces-done" << bint(task.piecesDone);
        state << "12:pieces-total" << bint(task.piecesTotal);
        state << "8:provider" << bstr(
            task.debridProvider == DebridProviderKind::TorrServer
                ? "torrserver"
                : task.debridProvider == DebridProviderKind::RealDebrid
                ? "realdebrid"
                : task.debridProvider == DebridProviderKind::AllDebrid
                ? "alldebrid"
                : task.debridProvider == DebridProviderKind::DebridLink
                ? "debridlink"
                : task.debridProvider == DebridProviderKind::Premiumize
                ? "premiumize"
                : task.debridProvider == DebridProviderKind::UltraNx
                ? "ultranx"
                : "torbox");
        state << "13:recovery-byte" << bint(task.recoveryBytePoint ? 1 : 0);
        state << "13:recovery-unit" << bint(task.recoveryUnitBytes);
        state << "19:recovery-unit-total" << bint(task.recoveryUnitTotal);
        if (!task.resumeBitfield.empty())
            state << "9:resume-bf"
                  << bstr(std::string(task.resumeBitfield.begin(),
                                      task.resumeBitfield.end()));
        state << "9:selection" << bstr(std::string(task.fileSelection.begin(),
                                                   task.fileSelection.end()));
        state << "6:source" << bstr(persistedSource(task.source));
        state << "6:status" << bstr(persistedStatus(task.status));
        state << "5:total" << bint(task.totalBytes);
        state << "8:uploaded" << bint(task.uploadedBytes);
        state << "16:wanted-completed" << bint(task.wantedCompletedBytes);
        state << "12:wanted-total" << bint(task.wantedTotalBytes);
        state << "e";
    }
    state << "e";
    state << "7:versioni9e";
    state << "e";
    return state.str();
}

bool DownloadManager::writeStateFile(const std::string& payload,
                                     std::string& error,
                                     bool syncFile) const {
    const std::string temporary = statePath_ + ".tmp";
    std::FILE* file = std::fopen(temporary.c_str(), "wb");
    if (!file) {
        error = "Unable to open queue state for writing.";
        return false;
    }
    bool ok = std::fwrite(payload.data(), 1, payload.size(), file) ==
              payload.size();
    if (!ok && !errno)
        errno = EIO;
    ok = std::fflush(file) == 0 && ok;
#if !defined(_WIN32)
    // F5: durable transitions (add, pause, commit, error, completion, exit)
    // fsync so a reboot cannot swallow queue state. Periodic progress
    // checkpoints omit fsync to avoid SD contention during active transfers.
    if (ok && syncFile) {
        fsync(fileno(file));
        persistenceFsyncCount_.fetch_add(1, std::memory_order_relaxed);
    }
#else
    (void)syncFile;
#endif
    ok = std::fclose(file) == 0 && ok;
    if (!ok) {
        error = std::string("Unable to write queue state: ") +
                std::strerror(errno ? errno : EIO);
        unlink(temporary.c_str());
        return false;
    }
    if (rename(temporary.c_str(), statePath_.c_str()) != 0) {
        int renameErrno = errno;
        if (renameErrno != EEXIST)
            log_msg("[manager] queue state rename failed: %s\n",
                    std::strerror(renameErrno));
        if (unlink(statePath_.c_str()) != 0 && errno != ENOENT) {
            int unlinkErrno = errno;
            unlink(temporary.c_str());
            error = std::string("Unable to remove old queue state: ") +
                    std::strerror(unlinkErrno);
            return false;
        }
        if (rename(temporary.c_str(), statePath_.c_str()) == 0)
            return true;
        int replaceErrno = errno;
        unlink(temporary.c_str());
        error = std::string("Unable to replace queue state: ") +
                std::strerror(replaceErrno);
        return false;
    }
    return true;
}

void DownloadManager::requestStateSaveLocked(bool durable) const {
    queueGeneration_.fetch_add(1, std::memory_order_release);
    {
        std::lock_guard<std::mutex> persistenceLock(persistenceMutex_);
        ++persistenceRequested_;
        if (durable)
            persistenceDurableRequested_ = persistenceRequested_;
    }
    persistenceCondition_.notify_one();
}

bool DownloadManager::persistState(std::unique_lock<std::mutex>& lock,
                                   std::string& error) const {
    queueGeneration_.fetch_add(1, std::memory_order_release);
    uint64_t requested;
    {
        std::lock_guard<std::mutex> persistenceLock(persistenceMutex_);
        requested = ++persistenceRequested_;
        persistenceDurableRequested_ = requested;
    }
    persistenceCondition_.notify_one();

    // Explicit save/import/remove callers need a durable result, but never
    // hold the queue mutex while the writer waits on the SD card.
    lock.unlock();
    std::unique_lock<std::mutex> persistenceLock(persistenceMutex_);
    persistenceCondition_.wait(persistenceLock, [this, requested] {
        return persistenceCompleted_ >= requested;
    });
    const bool ok = persistenceSuccessful_ >= requested;
    if (!ok) {
        error = persistenceError_;
        // This caller receives the failure directly; do not make the UI show
        // the same error a second time on its next polling tick.
        persistenceErrorReported_ = persistenceFailed_;
    }
    persistenceLock.unlock();
    lock.lock();
    return ok;
}

void DownloadManager::persistState(std::unique_lock<std::mutex>& lock,
                                   bool durable) const {
    (void)lock;
    requestStateSaveLocked(durable);
}

void DownloadManager::persistPackageCheckpoint(
    std::unique_lock<std::mutex>& lock, const std::string& taskId,
    uint32_t completed) {
    // Wait only at a completed-package boundary, never per HTTP chunk.
    // A pause, shutdown or a second resume must not overtake this snapshot.
    std::string error;
    if (!persistState(lock, error)) {
        if (DownloadTask* task = findLocked(taskId)) {
            if (task->status != DownloadStatus::Removing) {
                task->status = DownloadStatus::Error;
                task->error = "Unable to save installation progress: " + error;
            }
        }
        diagnostic_error("manager", "package_checkpoint",
                         "task=%s completed=%u error=%s", taskId.c_str(),
                         completed, error.c_str());
        return;
    }
    log_msg("[manager] package checkpoint saved task=%s completed=%u\n",
            taskId.c_str(), completed);
}

void DownloadManager::persistenceMain() {
    configureBackgroundThread(2, 0x38);
    for (;;) {
        {
            std::unique_lock<std::mutex> persistenceLock(persistenceMutex_);
            persistenceCondition_.wait(persistenceLock, [this] {
                return persistenceStopping_ ||
                       persistenceRequested_ > persistenceCompleted_;
            });
            if (persistenceStopping_ &&
                persistenceRequested_ <= persistenceCompleted_)
                return;
        }

        uint64_t generation;
        uint64_t durableTarget;
        bool syncFile = false;
        std::string payload;
        {
            // Producers can continue advancing the generation until this
            // lock is acquired. The snapshot therefore coalesces everything
            // accepted before serialization begins.
            std::unique_lock<std::mutex> stateLock(mutex_);
            {
                std::lock_guard<std::mutex> persistenceLock(
                    persistenceMutex_);
                generation = persistenceRequested_;
                durableTarget = persistenceDurableRequested_;
                syncFile = durableTarget > persistenceDurableCompleted_;
            }
            payload = serializeStateLocked();
        }

        std::string error;
        const bool ok = writeStateFile(payload, error, syncFile);
        {
            std::lock_guard<std::mutex> persistenceLock(persistenceMutex_);
            persistenceCompleted_ = generation;
            if (ok) {
                persistenceSuccessful_ = generation;
                if (syncFile)
                    persistenceDurableCompleted_ = generation;
                // A newer durable snapshot has recovered any older failure;
                // do not surface that stale error after recovery.
                if (persistenceFailed_ < generation)
                    persistenceErrorReported_ = persistenceFailed_;
            } else {
                persistenceFailed_ = generation;
                persistenceError_ = error;
            }
        }
        if (!ok)
            diagnostic_error("manager", "queue_save", "error=%s",
                             error.c_str());
        persistenceCondition_.notify_all();
    }
}

void DownloadManager::shutdownPersistence() {
    if (!persistenceWorkerStarted_)
        return;
    bool needFinalDurableSave = false;
    {
        std::unique_lock<std::mutex> lock(persistenceMutex_);
        const uint64_t requested = persistenceRequested_;
        persistenceCondition_.wait(lock, [this, requested] {
            return persistenceCompleted_ >= requested;
        });
        needFinalDurableSave =
            persistenceSuccessful_ < requested ||
            persistenceDurableCompleted_ < requested;
    }
    // Every durable transition already fsynced. Avoid another SD write on a
    // clean idle shutdown, but flush durably if a non-fsync periodic
    // checkpoint or failed save is the latest generation.
    if (needFinalDurableSave) {
        std::string error;
        if (!save(error))
            diagnostic_error("manager", "queue_save_shutdown", "error=%s",
                             error.c_str());
    }
    {
        std::lock_guard<std::mutex> lock(persistenceMutex_);
        persistenceStopping_ = true;
    }
    persistenceCondition_.notify_all();
    if (persistenceWorker_.joinable())
        persistenceWorker_.join();
    persistenceWorkerStarted_ = false;
}

void DownloadManager::load() {
    std::ifstream input(statePath_, std::ios::binary);
    if (!input)
        return;
    std::string data((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
    const char* cursor = data.data();
    const char* end = cursor + data.size();
    be_node_t root;
    if (!be_decode(&cursor, end, &root) || root.type != BE_DICT)
        return;

    be_node_t version;
    if (!be_dict_get(root.buf, root.buf + root.raw_len, "version", 7,
                     &version) ||
        version.type != BE_INT ||
        (version.ival != 1 && version.ival != 2 && version.ival != 3 &&
         version.ival != 4 && version.ival != 5 && version.ival != 6 &&
         version.ival != 7 && version.ival != 8 && version.ival != 9))
        return;

    be_node_t list;
    if (!be_dict_get(root.buf, root.buf + root.raw_len, "tasks", 5, &list) ||
        list.type != BE_LIST)
        return;

    const char* itemCursor = list.buf + 1;
    const char* itemEnd = list.buf + list.raw_len - 1;
    be_node_t item;
    while (be_list_next(&itemCursor, itemEnd, &item)) {
        if (item.type != BE_DICT)
            continue;
        DownloadTask task;
        std::string status;
        if (!dictionaryString(item, "id", task.id) ||
            !dictionaryString(item, "name", task.name) ||
            !dictionaryString(item, "metainfo", task.metainfoPath) ||
            !dictionaryString(item, "data", task.dataPath) ||
            !dictionaryString(item, "status", status) ||
            !dictionaryInteger(item, "total", task.totalBytes))
            continue;
        dictionaryString(item, "error", task.error);
        if (version.ival >= 2) {
            std::string mode;
            uint64_t packageCount = 0;
            uint64_t packagesDone = 0;
            if (dictionaryString(item, "mode", mode))
                task.mode = persistedMode(mode);
            if (dictionaryInteger(item, "package-count", packageCount))
                task.packageCount = static_cast<uint32_t>(packageCount);
            if (dictionaryInteger(item, "packages-done", packagesDone))
                task.packagesInstalled =
                    static_cast<uint32_t>(packagesDone);
        }
        if (version.ival >= 3) {
            std::string selection;
            if (dictionaryString(item, "selection", selection)) {
                task.fileSelection.assign(selection.begin(), selection.end());
            }
        }
        if (version.ival >= 4) {
            std::string source;
            uint64_t torboxId = 0;
            if (dictionaryString(item, "source", source))
                task.source = persistedSource(source);
            // v4 only ever spoke TorBox, and kept the transfer id as an int.
            if (dictionaryInteger(item, "torbox-id", torboxId)) {
                task.debridProvider = DebridProviderKind::TorBox;
                task.debridId = std::to_string(torboxId);
            }
        }
        // v5 gained two independent sets of keys — the resume bitfield and the
        // debrid provider/id. Each is optional, so a state file written by
        // either lineage loads with the other side's fields left at default.
        if (version.ival >= 5) {
            std::string bitfield;
            if (dictionaryString(item, "resume-bf", bitfield))
                task.resumeBitfield.assign(bitfield.begin(), bitfield.end());
            std::string provider;
            std::string debridId;
            if (dictionaryString(item, "provider", provider))
                task.debridProvider =
                    provider == "torrserver"
                        ? DebridProviderKind::TorrServer
                        : provider == "realdebrid"
                        ? DebridProviderKind::RealDebrid
                        : provider == "alldebrid"
                        ? DebridProviderKind::AllDebrid
                        : provider == "debridlink"
                        ? DebridProviderKind::DebridLink
                        : provider == "premiumize"
                        ? DebridProviderKind::Premiumize
                        : provider == "ultranx"
                        ? DebridProviderKind::UltraNx
                        : DebridProviderKind::TorBox;
            if (dictionaryString(item, "debrid-id", debridId))
                task.debridId = debridId;
        }
        // v6 persists the last reported download progress so a paused task
        // still shows its bar after an app restart (resume-bf alone is not
        // enough — the UI reads completed/wanted bytes, not the bitfield).
        if (version.ival >= 6) {
            uint64_t completed = 0;
            uint64_t wantedCompleted = 0;
            uint64_t wantedTotal = 0;
            uint64_t piecesDone = 0;
            uint64_t piecesTotal = 0;
            if (dictionaryInteger(item, "completed", completed))
                task.completedBytes = completed;
            if (dictionaryInteger(item, "wanted-completed", wantedCompleted))
                task.wantedCompletedBytes = wantedCompleted;
            if (dictionaryInteger(item, "wanted-total", wantedTotal))
                task.wantedTotalBytes = wantedTotal;
            if (dictionaryInteger(item, "pieces-done", piecesDone))
                task.piecesDone = static_cast<uint32_t>(piecesDone);
            if (dictionaryInteger(item, "pieces-total", piecesTotal))
                task.piecesTotal = static_cast<uint32_t>(piecesTotal);
        }
        if (version.ival >= 9)
            dictionaryInteger(item, "uploaded", task.uploadedBytes);
        if (version.ival >= 8) {
            uint64_t installBytes = 0;
            uint64_t installTotal = 0;
            uint64_t recoveryByte = 0;
            uint64_t recoveryUnit = 0;
            uint64_t recoveryUnitTotal = 0;
            if (dictionaryInteger(item, "install-bytes", installBytes))
                task.installedBytes = installBytes;
            if (dictionaryInteger(item, "install-total", installTotal))
                task.installTotalBytes = installTotal;
            if (dictionaryInteger(item, "recovery-byte", recoveryByte))
                task.recoveryBytePoint = recoveryByte != 0;
            if (dictionaryInteger(item, "recovery-unit", recoveryUnit))
                task.recoveryUnitBytes = recoveryUnit;
            if (dictionaryInteger(item, "recovery-unit-total",
                                  recoveryUnitTotal))
                task.recoveryUnitTotal = recoveryUnitTotal;
        }
        task.recoveryTrusted = !task.resumeBitfield.empty();
        task.status = persistedStatus(status);
        if (task.status == DownloadStatus::Completed ||
            task.status == DownloadStatus::Installed)
            task.completedBytes = task.totalBytes;
        bool metainfoRequired = task.source == TaskSource::Torrent ||
                                !task.metainfoPath.empty();
        const bool dataPathManaged =
            isManagedChild(downloadRoot_, task.dataPath) ||
            (task.mode == TransferMode::AutoRunInstall &&
             isManagedChild(autorunGamesRoot_, task.dataPath));
        if (!dataPathManaged ||
            (metainfoRequired &&
             !isManagedChild(torrentRoot_, task.metainfoPath))) {
            task.status = DownloadStatus::Error;
            task.error = "The stored task contains an invalid path.";
        } else if (metainfoRequired &&
                   access(task.metainfoPath.c_str(), R_OK) != 0) {
            task.status = DownloadStatus::Error;
            task.error = "The stored .torrent file is missing.";
        }
        if (version.ival == 3 && task.status != DownloadStatus::Error)
            upgradeLegacySelection(task);
        task.id = canonicalTaskId(std::move(task.id));
        if (DownloadTask* existing = findLocked(task.id)) {
            log_msg("[manager] deduplicated stored task id=%s\n",
                    task.id.c_str());
            if (shouldReplaceDuplicateTask(*existing, task)) {
                if (task.resumeBitfield.empty() && !existing->resumeBitfield.empty()) {
                    task.resumeBitfield = std::move(existing->resumeBitfield);
                    task.recoveryTrusted = true;
                }
                if (task.debridId.empty() && !existing->debridId.empty())
                    task.debridId = std::move(existing->debridId);
                *existing = std::move(task);
            } else {
                if (existing->resumeBitfield.empty() && !task.resumeBitfield.empty()) {
                    existing->resumeBitfield = std::move(task.resumeBitfield);
                    existing->recoveryTrusted = true;
                }
                if (existing->debridId.empty() && !task.debridId.empty())
                    existing->debridId = std::move(task.debridId);
            }
            continue;
        }
        tasks_.push_back(std::move(task));
    }
    if (!tasks_.empty())
        queueGeneration_.fetch_add(1, std::memory_order_release);
}

DownloadTask* DownloadManager::findLocked(const std::string& id) {
    const std::string canonical = canonicalTaskId(id);
    for (DownloadTask& task : tasks_)
        if (task.id == canonical)
            return &task;
    return nullptr;
}

const DownloadTask* DownloadManager::findLocked(const std::string& id) const {
    const std::string canonical = canonicalTaskId(id);
    for (const DownloadTask& task : tasks_)
        if (task.id == canonical)
            return &task;
    return nullptr;
}

bool DownloadManager::externallyLeasedLocked(const std::string& taskId) const {
    return externalDeployTaskId_ == taskId;
}

void DownloadManager::endExternalDeploy(const std::string& taskId) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (externalDeployTaskId_ != taskId)
        return;
    externalDeployTaskId_.clear();
    condition_.notify_all();
}

bool DownloadManager::removeLocked(std::unique_lock<std::mutex>& lock,
                                   const std::string& id, bool deleteData,
                                   std::string& error, bool persist) {
    if (systemCleanupActive_) {
        error = "System installation storage is being cleaned.";
        return false;
    }
    for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
        if (it->id != id)
            continue;
        if (it->seeding) {
            it->status = DownloadStatus::Removing;
            it->error = deleteData ? "delete-data" : "keep-data";
            return true;
        }
        const bool dataPathManaged =
            isManagedChild(downloadRoot_, it->dataPath) ||
            (it->mode == TransferMode::AutoRunInstall &&
             isManagedChild(autorunGamesRoot_, it->dataPath));
        if ((!it->metainfoPath.empty() &&
             !isManagedChild(torrentRoot_, it->metainfoPath)) ||
            !dataPathManaged) {
            error = "Refusing to remove a path outside application storage.";
            it->status = DownloadStatus::Error;
            it->error = error;
            persistState(lock);
            return false;
        }
        // A recoverable interrupted install owns NCM placeholders through its
        // journal. Deleting the journal first loses the only IDs capable of
        // rolling those bytes back; that was the system-storage leak cleaned
        // later by DBI. Reattach and roll back before forgetting the task.
        const std::string savedTaskId = it->id;
        lock.unlock();
        std::string installCleanupError;
        const bool installCleanupOk = install::discardSavedInstall(
            rootPath_, savedTaskId, installCleanupError);
        lock.lock();
        it = tasks_.end();
        for (auto again = tasks_.begin(); again != tasks_.end(); ++again) {
            if (again->id == id) {
                it = again;
                break;
            }
        }
        if (it == tasks_.end())
            return true;
        if (!installCleanupOk) {
            error = installCleanupError.empty()
                ? "Unable to clean the interrupted install state."
                : installCleanupError;
            it->status = DownloadStatus::Error;
            it->error = error;
            persistState(lock);
            return false;
        }
        // FAT32 unlink of a big torrent tree can take minutes. Holding
        // mutex_ across it froze snapshot() and the UI until the console
        // looked crashed.
        if (deleteData) {
            const std::string dataPath = it->dataPath;
            lock.unlock();
            const bool ok = removeTree(dataPath);
            lock.lock();
            it = tasks_.end();
            for (auto again = tasks_.begin(); again != tasks_.end(); ++again) {
                if (again->id == id) {
                    it = again;
                    break;
                }
            }
            if (it == tasks_.end())
                return true;
            if (!ok) {
                error = "Unable to remove all downloaded data.";
                it->status = DownloadStatus::Error;
                it->error = error;
                persistState(lock);
                return false;
            }
        }
        if (!it->metainfoPath.empty())
            unlink(it->metainfoPath.c_str());
        install::removeInstallJournal(
            install::installJournalPath(rootPath_, it->id));
        removeTaskFileManifest(rootPath_, it->id);
        unlink((rootPath_ + "/autorun-" + it->id + ".json").c_str());
#ifdef PIPENSX_ENABLE_TEST_API
        syntheticTestTaskIds_.erase(it->id);
#endif
        tasks_.erase(it);
        queueGeneration_.fetch_add(1, std::memory_order_release);
        return persist ? persistState(lock, error) : true;
    }
    error = "Download task not found.";
    return false;
}

bool taskClaimableUnderInstallToken(const DownloadTask& task,
                                    bool installTokenHeld) {
    if (task.status != DownloadStatus::Queued)
        return false;
    return !(task.mode == TransferMode::StreamInstall && installTokenHeld);
}

QueueSummary summarizeQueue(const std::vector<DownloadTask>& tasks,
                            uint64_t nowMs) {
    QueueSummary summary;
    uint64_t throughput = 0;
    for (const DownloadTask& task : tasks) {
        switch (task.status) {
        case DownloadStatus::Checking:
        case DownloadStatus::Fetching:
        case DownloadStatus::Downloading:
            ++summary.downloading;
            break;
        case DownloadStatus::Installing:
        case DownloadStatus::Committing:
        case DownloadStatus::Verifying:
            ++summary.installing;
            break;
        case DownloadStatus::Queued:
            ++summary.queued;
            break;
        case DownloadStatus::Paused:
            ++summary.paused;
            break;
        case DownloadStatus::Completed:
        case DownloadStatus::Installed:
            ++summary.completed;
            break;
        case DownloadStatus::Error:
            ++summary.errors;
            break;
        default:
            break; // Removing is transient
        }
        const bool outstanding =
            task.status == DownloadStatus::Queued ||
            task.status == DownloadStatus::Checking ||
            task.status == DownloadStatus::Fetching ||
            task.status == DownloadStatus::Downloading ||
            task.status == DownloadStatus::Installing ||
            task.status == DownloadStatus::Committing ||
            task.status == DownloadStatus::Verifying;
        if (outstanding) {
            const auto progress = downloadProgressBytes(task);
            uint64_t remaining = progress.second > progress.first
                ? progress.second - progress.first : 0;
            if (task.status == DownloadStatus::Installing ||
                task.status == DownloadStatus::Committing) {
                const uint64_t installRemaining =
                    task.installTotalBytes > task.installedBytes
                        ? task.installTotalBytes - task.installedBytes : 0;
                remaining = std::max(remaining, installRemaining);
            }
            summary.totalRemainingBytes += remaining;
        }
        summary.uploadedBytes += task.uploadedBytes;
        summary.uploadSpeedBps += task.uploadSpeedBytesPerSecond;
        summary.downloadSpeedBps += task.speedBytesPerSecond;
        const uint64_t installSpeed = currentInstallSpeed(task, nowMs);
        summary.installSpeedBps += installSpeed;
        // The same bytes can be downloaded and installed concurrently.
        // Remaining bytes use the larger progress domain above; use its rate
        // once per task instead of counting streaming traffic twice.
        throughput += std::max(task.speedBytesPerSecond, installSpeed);
    }
    if (throughput > 0 && summary.totalRemainingBytes > 0)
        summary.etaSeconds =
            summary.totalRemainingBytes / throughput +
            (summary.totalRemainingBytes % throughput != 0);
    return summary;
}

DownloadTask* DownloadManager::claimableLocked() {
    if (systemCleanupActive_)
        return nullptr;
    for (DownloadTask& task : tasks_) {
        if (pendingImports_.count(task.id) != 0)
            continue;
#ifdef PIPENSX_ENABLE_TEST_API
        if (syntheticTestTaskIds_.count(task.id) != 0)
            continue;
#endif
        if (!taskClaimableUnderInstallToken(
                task, installTokenHeld_ || !externalDeployTaskId_.empty()))
            continue;
        // A just-paused task can be resumed to Queued while its runner is
        // still tearing down. Claiming it again would start a second engine
        // on the same data directory.
        bool busy = false;
        for (const auto& runner : runners_) {
            if (runner && runner->taskId == task.id) {
                busy = true;
                break;
            }
        }
        if (!busy)
            return &task;
    }
    return nullptr;
}

// Move finished runners out of runners_ and join them with mutex_ released
// (a join can wait on engine teardown; holding the lock would stall the UI).
void DownloadManager::reapRunnersLocked(std::unique_lock<std::mutex>& lock) {
    std::vector<std::unique_ptr<RunnerSlot>> finished;
    for (auto it = runners_.begin(); it != runners_.end();) {
        if ((*it)->done) {
            finished.push_back(std::move(*it));
            it = runners_.erase(it);
        } else {
            ++it;
        }
    }
    if (finished.empty())
        return;
    lock.unlock();
    for (auto& runner : finished)
        if (runner->thread.joinable())
            runner->thread.join();
    lock.lock();
}

void DownloadManager::schedulerMain() {
    configureBackgroundThread(2, 0x38);
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        condition_.wait(lock, [this] {
            if (stopping_)
                return true;
            for (const auto& runner : runners_)
                if (runner->done)
                    return true;
            return runners_.size() < maxActive_ &&
                   claimableLocked() != nullptr;
        });
        reapRunnersLocked(lock);
        if (stopping_)
            break;
        if (runners_.size() >= maxActive_)
            continue;
        bool seedClosing = false;
        for (const auto& runner : runners_) {
            if (runner->seeding && !runner->done) {
                seedClosing = true;
                runner->stopSeeding = true;
            }
        }
        if (seedClosing) {
            condition_.wait(lock, [this] {
                if (stopping_) return true;
                for (const auto& runner : runners_)
                    if (runner->seeding && !runner->done) return false;
                return true;
            });
            continue;
        }
        DownloadTask* task = claimableLocked();
        if (!task)
            continue;

        // Torrents hash local pieces first (Checking). Debrid waits on the
        // remote cache fill — surface Fetching immediately so the UI shows
        // server-side progress instead of a bogus "Checking" label.
        task->status = task->source == TaskSource::Debrid
                           ? DownloadStatus::Fetching
                           : DownloadStatus::Checking;
        ClaimedTask claim;
        claim.id = task->id;
        claim.name = task->name;
        claim.metainfoPath = task->metainfoPath;
        claim.dataPath = task->dataPath;
        claim.mode = task->mode;
        claim.source = task->source;
        claim.debridProvider = task->debridProvider;
        claim.debridId = task->debridId;
        claim.packagesInstalled = task->packagesInstalled;
        claim.fileSelection = task->fileSelection;
        claim.initialPeers = task->initialPeers;
        // Claim a snapshot without consuming the trusted map yet. Rejected
        // starts (disabled torrenting, unreadable metadata, coordinator
        // errors) never touch the engine and must retain fast resume.
        claim.resumeBitfield = task->resumeBitfield;
        task->recoveryTrustedClaim = !claim.resumeBitfield.empty();
        task->recoveryTrusted = task->recoveryTrustedClaim;
        persistState(lock);

        auto slot = std::make_unique<RunnerSlot>();
        slot->taskId = claim.id;
        slot->holdsInstallToken = claim.mode == TransferMode::StreamInstall;
        if (slot->holdsInstallToken)
            installTokenHeld_ = true;
        uint32_t slotIndex = 0;
        while (slotBitmap_ & (1u << slotIndex))
            ++slotIndex;
        slotBitmap_ |= 1u << slotIndex;
        slot->slotIndex = slotIndex;
        RunnerSlot* raw = slot.get();
        runners_.push_back(std::move(slot));
        raw->thread = std::thread(
            [this, raw, moved = std::move(claim)]() mutable {
                // Thread entry point: an exception that escapes here is an
                // instant std::terminate and takes the whole app with it,
                // losing the state file and the log along the way. A failed
                // task is a failed task — report it and let the slot unwind.
                const std::string id = moved.id;
                configureBackgroundThread(1, 0x32);
                try {
                    runTask(raw, std::move(moved));
                } catch (const std::exception& e) {
                    log_msg("[manager] task %s threw %s: %s\n", id.c_str(),
                            typeid(e).name(), e.what());
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (DownloadTask* task = findLocked(id)) {
                        task->status = DownloadStatus::Error;
                        task->error = std::string("Internal error: ") + e.what();
                        task->speedBytesPerSecond = 0;
                        persistState(lock);
                    }
                } catch (...) {
                    log_msg("[manager] task %s threw a non-std exception\n",
                            id.c_str());
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (DownloadTask* task = findLocked(id)) {
                        task->status = DownloadStatus::Error;
                        task->error = "Internal error during the transfer.";
                        task->speedBytesPerSecond = 0;
                        persistState(lock);
                    }
                }
                std::lock_guard<std::mutex> guard(mutex_);
                if (raw->holdsInstallToken)
                    installTokenHeld_ = false;
                slotBitmap_ &= ~(1u << raw->slotIndex);
                raw->done = true;
                condition_.notify_all();
            });
    }
    // stopping_: runners break their tick loops on it; join them all.
    std::vector<std::unique_ptr<RunnerSlot>> remaining;
    remaining.swap(runners_);
    installTokenHeld_ = false;
    slotBitmap_ = 0;
    lock.unlock();
    for (auto& runner : remaining)
        if (runner->thread.joinable())
            runner->thread.join();
}

void DownloadManager::setMaxActiveDownloads(uint32_t count) {
    std::unique_lock<std::mutex> lock(mutex_);
    maxActive_ = clampMaxActiveDownloads(count);
    condition_.notify_all();
}

void DownloadManager::runDebridTask(const ClaimedTask& claim) {
    const std::string& activeId = claim.id;
    std::string apiKey;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        apiKey = apiKeyFor(claim.debridProvider);
    }
    if (apiKey.empty()) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (DownloadTask* task = findLocked(activeId)) {
            task->status = DownloadStatus::Error;
            task->error =
                claim.debridProvider == DebridProviderKind::TorrServer
                    ? "TorrServer address missing — set it in Settings."
                    : claim.debridProvider == DebridProviderKind::RealDebrid
                    ? "Real-Debrid key missing — link your account in Settings."
                    : claim.debridProvider == DebridProviderKind::AllDebrid
                    ? "AllDebrid key missing — link your account in Settings."
                    : claim.debridProvider == DebridProviderKind::DebridLink
                    ? "Debrid-Link key missing — link your account in Settings."
                    : claim.debridProvider == DebridProviderKind::Premiumize
                    ? "Premiumize key missing — link your account in Settings."
                    : claim.debridProvider == DebridProviderKind::UltraNx
                    ? "notUltraNX account not linked — sign in under Settings -> Source."
                    : "TorBox key missing — link your account in Settings.";
            persistState(lock);
        }
        return;
    }

    DebridTaskSpec spec;
    spec.taskId = activeId;
    spec.debridId = claim.debridId;
    spec.keepUncached = keepUncachedDebrid();
    spec.torrentPath = claim.metainfoPath;
    spec.dataPath = claim.dataPath;
    spec.workingRoot = rootPath_;
    spec.installTarget = installTarget_.load(std::memory_order_relaxed);
    spec.ncaVerifyMode = ncaVerifyMode_.load(std::memory_order_relaxed);
    spec.ncaVerifyWarnCallback = ncaVerifyWarnCallback();
    spec.hosCompatWarnCallback = hosCompatWarnCallback();
    spec.installBatchBytes = installBatchBytes_.load();
    spec.mode = claim.mode;
    spec.fileSelection = claim.fileSelection;
    spec.packagesInstalled = claim.packagesInstalled;
    spec.budgetArbiter = &arbiter_;
    spec.filesResolved = [this, id = activeId](
                             const std::vector<DebridTaskSpec::ResolvedFile>&
                                 resolved) {
        TaskFileManifest manifest;
        manifest.taskId = id;
        manifest.files.reserve(resolved.size());
        for (const DebridTaskSpec::ResolvedFile& source : resolved) {
            TaskFileRecord file;
            file.logicalPath = source.path;
            file.localPath = source.localPath;
            file.size = source.bytes;
            file.action = source.action <=
                                  static_cast<uint8_t>(TaskFileAction::Install)
                ? static_cast<TaskFileAction>(source.action)
                : TaskFileAction::Skip;
            file.package = isPackageName(source.path);
            file.compressed = isCompressedName(source.path);
            file.cartridge = isCartridgeName(source.path);
            manifest.files.push_back(std::move(file));
        }
        std::string manifestError;
        if (!saveTaskFileManifest(rootPath_, manifest, manifestError)) {
            diagnostic_error("task_files", "save_debrid",
                             "task=%s error=%s", id.c_str(),
                             manifestError.c_str());
        }
    };

    // The provider takes a magnet, not our .torrent, and it names files its
    // own way — so the selection travels as (basename, size) pairs rather
    // than as the metainfo's index mask.
    metainfo_t metainfo;
    if (claim.metainfoPath.empty() ||
        !metainfo_load(claim.metainfoPath.c_str(), &metainfo)) {
        spec.magnet = "magnet:?xt=urn:btih:" + activeId;
        if (claim.mode != TransferMode::DownloadOnly) {
            TaskFileManifest manifest;
            std::string manifestError;
            if (loadTaskFileManifest(rootPath_, activeId, manifest, manifestError)) {
                for (const auto& file : manifest.files)
                    if (file.action != TaskFileAction::Skip)
                        spec.selectionRelativePaths.emplace_back(file.logicalPath, file.size);
            }
        }
    } else {
        char hex[41];
        for (int i = 0; i < 20; ++i)
            std::snprintf(hex + i * 2, 3, "%02x", metainfo.info_hash[i]);
        std::vector<std::string> trackers;
        for (uint32_t i = 0; i < metainfo.num_trackers; ++i)
            trackers.emplace_back(metainfo.trackers[i]);
        spec.magnet = buildRichMagnet(hex, metainfo.name, trackers);
        for (uint32_t i = 0; i < metainfo.num_files; ++i) {
            if (i >= claim.fileSelection.size() || !claim.fileSelection[i])
                continue;
            std::string path = metainfo.files[i].path;
            size_t slash = path.find_last_of('/');
            spec.selectionPaths.emplace_back(
                slash == std::string::npos ? path : path.substr(slash + 1),
                static_cast<uint64_t>(metainfo.files[i].length));
        }
        metainfo_free(&metainfo);
    }

    auto shouldStop = [this, &activeId] {
        if (stopping_)
            return true;
        std::unique_lock<std::mutex> lock(mutex_);
        const DownloadTask* task = findLocked(activeId);
        return !task || task->status == DownloadStatus::Error ||
               task->status == DownloadStatus::Paused ||
               task->status == DownloadStatus::Removing;
    };
    // Crash checkpoint (B1): per-chunk progress used to stay in-memory until
    // a package boundary — a kill mid-package reopened the bar from stale
    // bytes. A throttled non-fsync checkpoint every 25s bounds loss without
    // competing with active SD/install I/O; package boundaries still fsync.
    const uint64_t debridCheckpointMs =
        periodicCheckpointIntervalMs_.load(std::memory_order_relaxed);
    uint64_t lastDebridPersistMs = 0;
    uint64_t lastDebridPersistedBytes = 0;
    auto onProgress = [this, &activeId, &lastDebridPersistMs,
                       &lastDebridPersistedBytes,
                       debridCheckpointMs](const DebridProgress& p) {
        std::unique_lock<std::mutex> lock(mutex_);
        DownloadTask* task = findLocked(activeId);
        if (!task || task->status == DownloadStatus::Removing ||
            task->status == DownloadStatus::Error)
            return;
        const bool packageCommitted = p.packagesInstalled > task->packagesInstalled;
        task->packagesInstalled = std::max(task->packagesInstalled, p.packagesInstalled);
        task->currentPackage = p.currentPackage;
        if (p.observedRequiredSystemVersion > task->observedRequiredSystemVersion)
            task->observedRequiredSystemVersion = p.observedRequiredSystemVersion;
        if (p.observedKeyGeneration > task->observedKeyGeneration)
            task->observedKeyGeneration = p.observedKeyGeneration;
        if (p.hasRecovery) {
            task->recoveryBytePoint = p.recoveryBytePoint;
            task->recoveryUnitBytes = p.recoveryUnitBytes;
            task->recoveryUnitTotal = p.recoveryUnitTotal;
            task->recoveryTrusted = false;
            task->recoveryTrustedClaim = false;
        }
        if (task->status == DownloadStatus::Paused) {
            if (packageCommitted)
                persistPackageCheckpoint(lock, activeId, p.packagesInstalled);
            return;
        }
        // Provider lookup has no new byte sample. Retain the saved bar until
        // the transfer reports bytes for the remaining package.
        if (p.status != DownloadStatus::Fetching || p.completedBytes != 0)
            updateTaskDownloadProgress(*task, p.completedBytes, now_ms());
        if (p.totalBytes)
            task->totalBytes = p.totalBytes;
        task->speedBytesPerSecond = p.speedBytesPerSecond;
        task->fetchProgress = p.fetchProgress;
        const DownloadStatus prevStatus = task->status;
        updateTaskInstallProgress(*task, p.installedBytes,
                                  p.installTotalBytes, p.status, now_ms());
        if (task->status != prevStatus)
            queueGeneration_.fetch_add(1, std::memory_order_release);
        // Package boundaries always hit the state file; per-chunk progress
        // additionally checkpoints on a throttle.
        const uint64_t progressNowMs = now_ms();
        if (packageCommitted ||
            (task->completedBytes != lastDebridPersistedBytes &&
             progressNowMs - lastDebridPersistMs >= debridCheckpointMs)) {
            lastDebridPersistMs = progressNowMs;
            lastDebridPersistedBytes = task->completedBytes;
            if (packageCommitted)
                persistPackageCheckpoint(lock, activeId, p.packagesInstalled);
            else
                persistState(lock, false);
        }
    };

    std::unique_ptr<DebridProvider> provider;
    if (claim.debridProvider == DebridProviderKind::UltraNx) {
        std::function<void(const std::string&)> onToken;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            onToken = ultraNxTokenCallback_;
        }
        provider = std::make_unique<UltraNxProvider>(
            apiKey, UltraNxTransport{},
            [this, onToken](const std::string& newToken) {
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    UltraNxCredentials c;
                    if (decodeUltraNxCredential(ultraNxCredential_, c)) {
                        c.accessToken = newToken;
                        ultraNxCredential_ = encodeUltraNxCredential(c);
                    }
                }
                if (onToken)
                    onToken(newToken);
            });
    } else {
        provider = makeProvider(claim.debridProvider, apiKey);
    }
    DebridTransfer transfer(*provider);
    std::string createdId;
    std::string runError;
    log_msg("[manager] starting debrid transfer \"%s\"%s%s\n",
            claim.name.c_str(),
            spec.mode == TransferMode::StreamInstall ? " (install)" : "",
            !spec.debridId.empty() ? " (catalog)" : "");
    if (spec.packagesInstalled > 0)
        log_msg("[manager] resuming debrid task=%s committed_packages=%u; only remaining packages\n",
                activeId.c_str(), spec.packagesInstalled);
    DebridRunResult result =
        transfer.run(spec, shouldStop, onProgress, createdId, runError);
    log_msg("[debrid] transfer %s %s%s%s\n", activeId.c_str(),
            result == DebridRunResult::Finished ? "finished"
                : result == DebridRunResult::Stopped ? "stopped" : "FAILED",
            runError.empty() ? "" : ": ", runError.c_str());

    // Decided under the lock, acted on outside it: the account cleanup below
    // is a full HTTPS round trip, and holding mutex_ across it freezes every
    // snapshot() the UI makes.
    std::string removeId;
    DebridProviderKind removeProvider = claim.debridProvider;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        DownloadTask* task = findLocked(activeId);
        if (!task)
            return;
        // The transfer may have created a remote id, or replaced an account
        // torrent whose file selection was already finalized. Persist the
        // active id before anything else so retry/resume continues from that
        // same Real-Debrid selection instead of creating it again.
        if (!createdId.empty() && task->debridId != createdId) {
            log_msg("[debrid] task %s remote id updated %s -> %s\n",
                    activeId.c_str(), task->debridId.c_str(),
                    createdId.c_str());
            task->debridId = createdId;
        }
        if (task->status == DownloadStatus::Removing) {
            bool deleteData = task->error == "delete-data";
            removeId = task->debridId;
            removeProvider = task->debridProvider;
            std::string removeError;
            removeLocked(lock, activeId, deleteData, removeError);
        } else {
            if (result == DebridRunResult::Failed) {
                task->status = DownloadStatus::Error;
                task->error = runError;
            }
            task->speedBytesPerSecond = 0;
            // F3: a mid-run re-import merged an expanded selection and
            // parked the transfer; requeue so the merged mask is claimed
            // without a manual resume.
            if (task->status == DownloadStatus::Paused &&
                claim.fileSelection != task->fileSelection)
                task->status = DownloadStatus::Queued;
            persistState(lock);
            return;
        }
    }
    // This runner thread is about to end anyway, so the cleanup rides it out
    // instead of spawning a detached thread that would outlive the manager.
    if (!removeId.empty() && !apiKey.empty()) {
        std::string error;
        if (!makeProvider(removeProvider, apiKey)->remove(removeId, error))
            log_msg("[debrid] account cleanup failed id=%s: %s\n",
                    removeId.c_str(), error.c_str());
        else
            log_msg("[debrid] account cleanup done id=%s\n", removeId.c_str());
    }
    log_msg("[debrid] runner finished for %s\n", activeId.c_str());
}

void DownloadManager::runTask(RunnerSlot* slot, ClaimedTask claim) {
    // Both branches below happen before the arbiter registration: a debrid
    // task runs no engine, so reserving engine RAM for it would starve the
    // torrent slots for nothing.
    // B4 (#75): the old text pointed at a toggle the user could not find —
    // the setting is called "Direct BitTorrent" under Download source.
    if (claim.source == TaskSource::Torrent && !torrentingEnabled_.load()) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (DownloadTask* task = findLocked(claim.id)) {
            task->status = DownloadStatus::Error;
            task->error = "Torrenting is off — enable Direct BitTorrent "
                            "in Settings (Download source) to retry.";
            task->speedBytesPerSecond = 0;
            persistState(lock);
        }
        return;
    }
    if (claim.source == TaskSource::Debrid) {
        runDebridTask(claim);
        return;
    }

    // Register this slot's engine overhead with the budget arbiter for the
    // whole task lifetime, error paths included.
    arbiter_.engineSlotStarted();
    struct EngineSlotGuard {
        StreamBudgetArbiter& arbiter;
        ~EngineSlotGuard() { arbiter.engineSlotFinished(); }
    } slotGuard{arbiter_};

    const std::string activeId = claim.id;
    const std::string dataPath = claim.dataPath;
    const TransferMode mode = claim.mode;
    const uint32_t packagesInstalled = claim.packagesInstalled;
    const std::vector<uint8_t>& fileSelection = claim.fileSelection;
    const std::vector<uint8_t>& initialPeers = claim.initialPeers;
    const std::vector<uint8_t>& resumeBitfield = claim.resumeBitfield;

    metainfo_t metainfo;
    if (!metainfo_load(claim.metainfoPath.c_str(), &metainfo)) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (DownloadTask* task = findLocked(activeId)) {
            task->status = DownloadStatus::Error;
            task->error = "Unable to read the stored .torrent file.";
            persistState(lock);
        }
        return;
    }
    /* #94: torrents resolved while the HTTPS cache won the metadata race
       were stored without a single tracker, leaving the engine DHT-only.
       Every start of a tracker-less task injects the RuTracker mirror pool
       in memory — this heals downloads queued by older builds without
       touching the stored .torrent on disk. */
    if (metainfo.num_trackers == 0 && !metainfo.is_private) {
        injectMissingFallbackTrackers(metainfo);
        log_msg("[manager] task %s had no trackers; injected %u RuTracker "
                "fallback announce(s)\n",
                activeId.c_str(),
                static_cast<unsigned>(metainfo.num_trackers));
    }

    std::unique_ptr<PackageCoordinator> coordinator;
    torrent_options_t options {};
    options.upload_enabled = liveSeedingEnabled_.load();
    options.disable_mse = preferMse_.load() ? 0 : 1;
    options.defer_completed = mode == TransferMode::StreamInstall;
    {
        coordinator = std::make_unique<PackageCoordinator>(
            metainfo, activeId, rootPath_,
            mode == TransferMode::StreamInstall, fileSelection,
            packagesInstalled,
            installTarget_.load(std::memory_order_relaxed),
            arbiter_,
            [this, activeId](uint32_t completed,
                             const std::string& package,
                             uint64_t installed, uint64_t expected,
                             DownloadStatus status) {
                std::unique_lock<std::mutex> lock(mutex_);
                DownloadTask* task = findLocked(activeId);
                if (!task || task->status == DownloadStatus::Removing ||
                    task->status == DownloadStatus::Error)
                    return;
                const bool packageCommitted = completed > task->packagesInstalled;
                task->packagesInstalled = std::max(task->packagesInstalled, completed);
                task->currentPackage = package;
                if (task->status == DownloadStatus::Paused) {
                    if (packageCommitted)
                        persistPackageCheckpoint(lock, activeId, completed);
                    return;
                }
                updateTaskInstallProgress(*task, installed, expected, status,
                                          now_ms());
                if (packageCommitted) {
                    persistPackageCheckpoint(lock, activeId, completed);
                }
            },
            ncaVerifyMode_.load(std::memory_order_relaxed),
            ncaVerifyWarnCallback(),
            hosCompatWarnCallback());
        if (!coordinator->error().empty()) {
            std::unique_lock<std::mutex> lock(mutex_);
            if (DownloadTask* task = findLocked(activeId)) {
                task->status = DownloadStatus::Error;
                task->error = coordinator->error();
                if (coordinator->observedRequiredSystemVersion() >
                    task->observedRequiredSystemVersion) {
                    task->observedRequiredSystemVersion =
                        coordinator->observedRequiredSystemVersion();
                }
                if (coordinator->observedKeyGeneration() >
                    task->observedKeyGeneration) {
                    task->observedKeyGeneration =
                        coordinator->observedKeyGeneration();
                }
                persistState(lock);
            }
            coordinator.reset();
            metainfo_free(&metainfo);
            return;
        }
        options.files = coordinator->configs().data();
        if (mode == TransferMode::StreamInstall) {
            options.strict_piece_order = 1;
            options.piece_order = coordinator->pieceOrder().data();
            options.piece_order_count =
                static_cast<uint32_t>(coordinator->pieceOrder().size());
            options.request_allowed = &PackageCoordinator::requestAllowedThunk;
            options.request_allowed_user = coordinator.get();
            // Initial window only; the loop below resizes it from the
            // install sink's backlog (PERF_PLAN 5.1).
            options.strict_order_lookahead = coordinator->initialLookahead();
            options.max_inflight_pieces = coordinator->maxInflightPieces();
            options.strict_fill_pending_first = 1;
            // Per-peer in-flight ceiling (4 MiB = 256 x 16 KiB blocks =
            // MAX_PIPELINE). The engine scales the actual window per peer by
            // measured speed (PERF_PLAN 5.2); this is only the fast-peer cap.
            // Was 64 (1 MiB), which pinned even 2 MB/s peers at the ceiling.
            options.request_pipeline_limit = 256;
            options.hedge_after_ms = 5000;
            options.seed_cache_bytes = options.upload_enabled
                ? coordinator->seedCacheBytes() : 0;
        }
        options.telemetry_tag = activeId.c_str();
        if (!resumeBitfield.empty()) {
            options.have_bitfield = resumeBitfield.data();
            options.have_bitfield_len =
                static_cast<uint32_t>(resumeBitfield.size());
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (DownloadTask* task = findLocked(activeId))
            task->packageCount = coordinator->packageCount();
    }

    // Only disarm once setup has succeeded and the engine is about to touch
    // storage. A subsequent crash still requires a scan until a checkpoint
    // or orderly teardown supplies a new verified map.
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (DownloadTask* task = findLocked(activeId)) {
            task->resumeBitfield.clear();
            persistState(lock);
        }
    }
    torrent_t* torrent = torrent_create_ex(
        &metainfo, static_cast<uint16_t>(kBasePeerPort + slot->slotIndex),
        dataPath.c_str(), &options);
    if (!torrent) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (DownloadTask* task = findLocked(activeId)) {
            task->status = DownloadStatus::Error;
            const char* storageError = storage_open_error();
            if (storageError[0])
                task->error = storageError;
            else
                task->error = "Unable to initialize torrent storage or network.";
            persistState(lock);
        }
        coordinator.reset();
        metainfo_free(&metainfo);
        return;
    }
    torrent_adopt_stashed_peers(torrent);
    if (!initialPeers.empty()) {
        torrent_add_initial_peers(
            torrent, initialPeers.data(),
            static_cast<uint32_t>(initialPeers.size() / 6));
    }

    // BEP-19 web seed: pull whole pieces over HTTP in parallel with the
    // swarm. Deterministic bandwidth independent of how few peers we can
    // reach over plaintext TCP (Bug A). Single-file torrents only — the
    // package torrents pipensx ships are one NSP payload. Verification is
    // the engine's job (torrent_submit_web_piece re-checks the SHA-1).
    constexpr size_t kWebSeedParallel = 8;
    std::unique_ptr<WebSeedSource> webSeed;
    uint32_t webSeedCursor = 0;
    if (metainfo.num_web_seeds > 0 && metainfo.num_files == 1 &&
        metainfo.num_pieces > 0) {
        webSeed = std::make_unique<WebSeedSource>(
            metainfo.web_seeds[0], metainfo.name,
            static_cast<uint64_t>(metainfo.piece_length),
            static_cast<uint64_t>(metainfo.total_length),
            metainfo.num_pieces);
    }

    bool finished = false;
    uint64_t uploadedBeforeSession = 0;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (const DownloadTask* task = findLocked(activeId))
            uploadedBeforeSession = task->uploadedBytes;
    }
    // Crash checkpoint (B1): the claim above consumed the trusted bitfield,
    // and the tick loop below only kept progress in memory until a
    // pause/error/finish teardown — a kill mid-transfer lost both, so the
    // next boot did a full rehash with the bar rebuilt from stale bytes.
    // Re-arm a fresh bitfield and persist progress every 25s without fsync
    // so post-crash resume work stays bounded without SD fsync churn during
    // active transfers; durable state transitions still fsync immediately.
    const uint64_t resumeCheckpointMs =
        periodicCheckpointIntervalMs_.load(std::memory_order_relaxed);
    uint64_t lastCheckpointMs = now_ms();
    uint32_t lastCheckpointPieces = 0;
    // F1: name the freeze reason in the [torrent] log when the install
    // gate starts/stops pacing admission, so a QR report shows whether a
    // speed collapse was gate-driven (throttled/paused) or peer-driven.
    const char* lastGateState = "free";
    bool lastFreeze = false;
    uint64_t lastCheckpointBytes = 0;
    bool downloadingSeen = false;
    SlowProgressTracker slowTracker;
    while (!stopping_) {
        torrent_set_upload_enabled(torrent, liveSeedingEnabled_.load());
        torrent_set_prefer_mse(torrent, preferMse_.load() ? 1 : 0);
        if (mode == TransferMode::StreamInstall && liveSeedingEnabled_.load())
            torrent_set_seed_cache_limit(torrent, coordinator->seedCacheBytes());
        {
            std::unique_lock<std::mutex> lock(mutex_);
            DownloadTask* task = findLocked(activeId);
            if (!task || task->status == DownloadStatus::Error ||
                task->status == DownloadStatus::Paused ||
                task->status == DownloadStatus::Removing)
                break;
            // The user can flip torrenting off mid-transfer; stop talking to
            // peers on the next tick rather than at the end of the download.
            // If every package is already committed, extras still in the
            // swarm must not fail the install (RE dump + rusifikator).
            if (!torrentingEnabled_.load()) {
                if (mode == TransferMode::StreamInstall &&
                    task->packageCount > 0 &&
                    task->packagesInstalled == task->packageCount) {
                    task->status = DownloadStatus::Installed;
                    task->error.clear();
                    task->speedBytesPerSecond = 0;
                    persistState(lock);
                    finished = true;
                    break;
                }
                task->status = DownloadStatus::Error;
                task->error = "Torrenting is off — enable Direct BitTorrent "
                                "in Settings (Download source) to retry.";
                task->speedBytesPerSecond = 0;
                persistState(lock);
                break;
            }
        }

        std::string installError = coordinator
            ? coordinator->error() : std::string();
        int running = installError.empty() ? torrent_tick(torrent) : -1;

        // Web-seed pump — runs on this (the torrent) thread, so the
        // submit/query seams never race the engine.
        if (running > 0 && webSeed) {
            WebSeedSource::Completed done;
            while (webSeed->popCompleted(done)) {
                if (done.ok)
                    torrent_submit_web_piece(
                        torrent, done.piece, done.data.data(),
                        static_cast<uint32_t>(done.data.size()));
            }
            uint32_t np = webSeed->numPieces();
            while (webSeed->inFlight() < kWebSeedParallel) {
                bool assignedOne = false;
                for (uint32_t n = 0; n < np; ++n) {
                    uint32_t piece = (webSeedCursor + n) % np;
                    if (torrent_piece_done(torrent, piece))
                        continue;
                    if (webSeed->enqueue(piece)) {
                        webSeedCursor = (piece + 1) % np;
                        assignedOne = true;
                        break;
                    }
                }
                if (!assignedOne)
                    break; // every remaining piece is done or in-flight
            }
        }

        torrent_stat_t stat;
        torrent_stat(torrent, &stat);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (DownloadTask* task = findLocked(activeId)) {
                task->uploadedBytes = uploadedBeforeSession + stat.uploaded;
                task->uploadSpeedBytesPerSecond = stat.upload_bps;
                task->seedCacheBytes = stat.seed_cache_bytes;
            }
        }
        if (running > 0 && mode == TransferMode::StreamInstall) {
            torrent_set_strict_lookahead(
                torrent,
                coordinator->adaptiveLookahead(stat.num_active_peers));
            torrent_set_piece_buf_limit(
                torrent, coordinator->maxInflightPieces());
            const bool curtailed = coordinator->requestsCurtailed();
            torrent_set_rate_freeze(torrent, curtailed ? 1 : 0);
            const char* gateState = coordinator->requestGateStateName();
            if (gateState != lastGateState || curtailed != lastFreeze) {
                log_msg("[torrent] install request gate %s, rate_freeze=%d\n",
                        gateState, curtailed ? 1 : 0);
                lastGateState = gateState;
                lastFreeze = curtailed;
            }
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            DownloadTask* task = findLocked(activeId);
            if (!task)
                break;
            updateTaskDownloadProgress(*task, stat.completed_bytes,
                                       stat.last_payload_ms);
            task->totalBytes = stat.total_bytes;
            const uint64_t skipped = stat.skipped_bytes > stat.total_bytes
                ? stat.total_bytes : stat.skipped_bytes;
            task->wantedTotalBytes = stat.total_bytes - skipped;
            const uint64_t wantedDone = stat.completed_bytes > skipped
                ? stat.completed_bytes - skipped : 0;
            // Same high-water rule as completedBytes: the UI reads wanted*
            // first, so a verify pass that starts at 0 must not blank the bar.
            if (!(task->status == DownloadStatus::Checking ||
                  task->status == DownloadStatus::Verifying) ||
                wantedDone >= task->wantedCompletedBytes)
                task->wantedCompletedBytes = wantedDone;
            task->speedBytesPerSecond = stat.speed_bps;
            task->peers = stat.num_peers;
            task->dhtGood = stat.dht_good;
            task->dhtDubious = stat.dht_dubious;
            task->piecesDone = stat.num_pieces_done;
            task->piecesTotal = stat.num_pieces;
            task->piecesVerified = stat.num_pieces_verified;
            task->recoveryTrusted = !task->resumeBitfield.empty() ||
                                    task->recoveryTrustedClaim;
            if (mode == TransferMode::StreamInstall && coordinator) {
                if (coordinator->packageResumeActive()) {
                    task->recoveryBytePoint = true;
                    task->recoveryUnitBytes = coordinator->packageResumeBytes();
                    if (task->installTotalBytes)
                        task->recoveryUnitTotal = task->installTotalBytes;
                } else if (task->status == DownloadStatus::Installing ||
                           task->status == DownloadStatus::Committing) {
                    task->recoveryBytePoint = false;
                    task->recoveryUnitBytes = task->installedBytes;
                    task->recoveryUnitTotal = task->installTotalBytes;
                } else {
                    task->recoveryBytePoint = false;
                    task->recoveryUnitBytes = 0;
                    task->recoveryUnitTotal = 0;
                }
            } else {
                task->recoveryBytePoint = false;
                task->recoveryUnitBytes = 0;
                task->recoveryUnitTotal = 0;
            }
            if (task->status != DownloadStatus::Removing &&
                task->status != DownloadStatus::Paused &&
                task->status != DownloadStatus::Installing &&
                task->status != DownloadStatus::Committing) {
                if (stat.verifying)
                    task->status = DownloadStatus::Verifying;
                else
                    task->status = DownloadStatus::Downloading;
            }
            // Start the checkpoint interval when the transfer first reaches
            // Downloading: the claim disarmed the bitfield, and the test
            // suite (plus any UI polling) must observe that disarmed state
            // before the first checkpoint re-arms it.
            if (task->status == DownloadStatus::Downloading &&
                !downloadingSeen) {
                downloadingSeen = true;
                lastCheckpointMs = now_ms();
            }
            if (running > 0) {
                if (task->status == DownloadStatus::Downloading) {
                    const uint32_t limitHours = slowSkipHours_.load();
                    if (slowTracker.update(stat.downloaded, now_ms(),
                                           limitHours)) {
                        log_msg("[manager] auto-pausing stalled task %s after "
                                "%uh without progress\n",
                                activeId.c_str(),
                                static_cast<unsigned>(limitHours));
                        task->status = DownloadStatus::Paused;
                        task->error = kPauseReasonSlowSkip;
                        task->speedBytesPerSecond = 0;
                        condition_.notify_all();
                        break;
                    }
                } else {
                    slowTracker.reset(stat.downloaded, now_ms());
                }
            }
            if (running < 0) {
                if (coordinator) {
                    if (coordinator->observedRequiredSystemVersion() >
                        task->observedRequiredSystemVersion) {
                        task->observedRequiredSystemVersion =
                            coordinator->observedRequiredSystemVersion();
                    }
                    if (coordinator->observedKeyGeneration() >
                        task->observedKeyGeneration) {
                        task->observedKeyGeneration =
                            coordinator->observedKeyGeneration();
                    }
                }
                if (mode == TransferMode::StreamInstall &&
                    task->packageCount > 0 &&
                    task->packagesInstalled == task->packageCount) {
                    task->status = DownloadStatus::Installed;
                    task->error.clear();
                    task->speedBytesPerSecond = 0;
                    finished = true;
                } else {
                    task->status = DownloadStatus::Error;
                    task->error = !installError.empty()
                        ? installError : torrent_last_error(torrent);
                    if (coordinator && installError.empty())
                        coordinator->markRecoverableError(task->error);
                    task->speedBytesPerSecond = 0;
                }
            }
        }
        // Throttled crash checkpoint: snapshot the have-bitfield off the
        // engine lock (same seam as the teardown below) and persist it with
        // the in-memory progress, so a kill loses at most one interval.
        // An error teardown re-arms right after this, so skip it there.
        if (running > 0 && now_ms() - lastCheckpointMs >= resumeCheckpointMs) {
            std::vector<uint8_t> checkpointBitfield;
            if (uint32_t need =
                    torrent_copy_have_bitfield(torrent, nullptr, 0)) {
                checkpointBitfield.resize(need);
                if (!torrent_copy_have_bitfield(
                        torrent, checkpointBitfield.data(), need))
                    checkpointBitfield.clear();
            }
            std::unique_lock<std::mutex> lock(mutex_);
            if (DownloadTask* task = findLocked(activeId)) {
                const bool progressAdvanced =
                    task->piecesDone != lastCheckpointPieces ||
                    task->completedBytes != lastCheckpointBytes;
                if (!checkpointBitfield.empty() || progressAdvanced) {
                    // An empty bitfield means the startup scan is still
                    // running: the bytes alone still rescue the bar, and the
                    // scan result arms the bitfield on the next interval.
                    // F3: a mid-run re-import expanded the selection and
                    // cleared the fast-resume bitfield on purpose — the old
                    // bits pre-mark the added files' pieces as done, so they
                    // must never be re-armed over the merged mask.
                    if (!checkpointBitfield.empty() &&
                        claim.fileSelection == task->fileSelection) {
                        if (mode == TransferMode::StreamInstall && coordinator)
                            coordinator->clampResumeBitfield(checkpointBitfield);
                        task->resumeBitfield = checkpointBitfield;
                    }
                    lastCheckpointMs = now_ms();
                    lastCheckpointPieces = task->piecesDone;
                    lastCheckpointBytes = task->completedBytes;
                    persistState(lock, false);
                }
            }
        }
        if (running < 0)
            break;
        if (!running) {
            torrent_enter_upload_only(torrent, 0);
            bool installOk = true;
            if (mode == TransferMode::StreamInstall) {
                coordinator->finishBegin();
                while (true) {
                    const auto drain = coordinator->finishPoll();
                    if (drain != PackageCoordinator::DrainState::Running) {
                        installOk = drain == PackageCoordinator::DrainState::Done;
                        break;
                    }
                    {
                        std::unique_lock<std::mutex> lock(mutex_);
                        const DownloadTask* task = findLocked(activeId);
                        if (stopping_ || !task || task->status == DownloadStatus::Paused ||
                            task->status == DownloadStatus::Removing) {
                            installOk = false;
                            break;
                        }
                    }
                    if (torrent_tick(torrent) < 0) {
                        installOk = false;
                        break;
                    }
                    torrent_stat_t upload;
                    torrent_stat(torrent, &upload);
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (DownloadTask* task = findLocked(activeId)) {
                        task->uploadedBytes = uploadedBeforeSession + upload.uploaded;
                        task->uploadSpeedBytesPerSecond = upload.upload_bps;
                    }
                }
            }
            std::unique_lock<std::mutex> lock(mutex_);
            DownloadTask* task = findLocked(activeId);
            if (!stopping_ && task && task->status != DownloadStatus::Removing &&
                task->status != DownloadStatus::Paused) {
                if (coordinator) {
                    if (coordinator->observedRequiredSystemVersion() >
                        task->observedRequiredSystemVersion) {
                        task->observedRequiredSystemVersion =
                            coordinator->observedRequiredSystemVersion();
                    }
                    if (coordinator->observedKeyGeneration() >
                        task->observedKeyGeneration) {
                        task->observedKeyGeneration =
                            coordinator->observedKeyGeneration();
                    }
                }
                if (!installOk) {
                    task->status = DownloadStatus::Error;
                    task->error = coordinator->error();
                } else if (mode == TransferMode::StreamInstall &&
                           task->packagesInstalled != task->packageCount) {
                    task->status = DownloadStatus::Error;
                    task->error =
                        "Torrent ended before all packages were installed.";
                } else {
                    task->status = mode == TransferMode::StreamInstall
                        ? DownloadStatus::Installed
                        : DownloadStatus::Completed;
                    finished = true;
                }
                task->completedBytes = task->totalBytes;
                task->wantedCompletedBytes = task->wantedTotalBytes
                    ? task->wantedTotalBytes : task->totalBytes;
                task->speedBytesPerSecond = 0;
                log_msg("[manager] completed %s, destroying torrent\n",
                        activeId.c_str());
            }
            break;
        }
    }

    if (finished && (mode == TransferMode::StreamInstall ||
                     mode == TransferMode::DownloadOnly)) {
        torrent_enter_upload_only(torrent, 1);
        webSeed.reset();
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (DownloadTask* task = findLocked(activeId)) {
                task->seeding = liveSeedingEnabled_.load();
                slot->seeding = task->seeding;
                if (slot->holdsInstallToken) {
                    slot->holdsInstallToken = false;
                    installTokenHeld_ = false;
                }
                persistState(lock);
            }
        }
        log_msg("[seed] task=%s upload-only until exit or next transfer\n", activeId.c_str());
        while (!stopping_ && torrentingEnabled_.load() && liveSeedingEnabled_.load()) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const DownloadTask* task = findLocked(activeId);
                if (!task || slot->stopSeeding || (task->status != DownloadStatus::Installed &&
                              task->status != DownloadStatus::Completed)) break;
                bool needsMemory = false;
                for (const DownloadTask& next : tasks_)
                    if (next.id != activeId &&
                        (next.status == DownloadStatus::Queued ||
                         next.status == DownloadStatus::Checking ||
                         next.status == DownloadStatus::Fetching ||
                         next.status == DownloadStatus::Downloading ||
                         next.status == DownloadStatus::Installing ||
                         next.status == DownloadStatus::Committing ||
                         next.status == DownloadStatus::Verifying))
                        needsMemory = true;
                if (needsMemory) break;
            }
            if (torrent_tick(torrent) < 0) break;
            torrent_stat_t upload;
            torrent_stat(torrent, &upload);
            if (!upload.available_pieces) break;
            std::unique_lock<std::mutex> lock(mutex_);
            if (DownloadTask* task = findLocked(activeId)) {
                task->uploadedBytes = uploadedBeforeSession + upload.uploaded;
                task->uploadSpeedBytesPerSecond = upload.upload_bps;
                task->seedCacheBytes = upload.seed_cache_bytes;
                task->peers = upload.num_peers;
                task->dhtGood = upload.dht_good;
                task->dhtDubious = upload.dht_dubious;
                task->piecesDone = upload.num_pieces_done;
                task->piecesTotal = upload.num_pieces;
                task->piecesVerified = upload.num_pieces_verified;
                if (now_ms() - lastCheckpointMs >= resumeCheckpointMs &&
                    task->uploadedBytes != lastCheckpointBytes) {
                    lastCheckpointBytes = task->uploadedBytes;
                    lastCheckpointMs = now_ms();
                    persistState(lock, false);
                }
            }
        }
    }

    webSeed.reset(); // join HTTP fetch threads before tearing down engine
    // Fast resume: snapshot the have-bitfield on the torrent thread while
    // the engine is still alive. Returns 0 (no arming) when the startup
    // scan was interrupted — that bitfield would be incomplete.
    std::vector<uint8_t> teardownBitfield;
    if (uint32_t need = torrent_copy_have_bitfield(torrent, nullptr, 0)) {
        teardownBitfield.resize(need);
        if (!torrent_copy_have_bitfield(torrent, teardownBitfield.data(),
                                        need))
            teardownBitfield.clear();
    }
    torrent_destroy(torrent);
    log_msg("[manager] torrent destroyed %s\n", activeId.c_str());
    if (coordinator) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const DownloadTask* task = findLocked(activeId);
            if (!task || task->status == DownloadStatus::Removing)
                coordinator->abandonResume();
        }
        coordinator->stopForTeardown();
        if (mode == TransferMode::StreamInstall && !finished)
            coordinator->clampResumeBitfield(teardownBitfield);
    }
    coordinator.reset();
    metainfo_free(&metainfo);

    {
        std::unique_lock<std::mutex> lock(mutex_);
        DownloadTask* task = findLocked(activeId);
        if (task) task->seeding = false;
        if (task && task->status == DownloadStatus::Removing) {
            bool deleteData = task->error == "delete-data";
            std::string removeError;
            removeLocked(lock, activeId, deleteData, removeError);
        } else if (task) {
            task->speedBytesPerSecond = 0;
            task->seeding = false;
            task->uploadSpeedBytesPerSecond = 0;
            task->seedCacheBytes = 0;
            // F3: a mid-run re-import expanded the selection; the merge
            // cleared the fast-resume bitfield because the old bits pre-mark
            // the added files' pieces as done (skipped-range preset). Keep
            // it cleared — the next start rescans and reclaims existing
            // pieces by hash.
            const bool selectionMerged =
                claim.fileSelection != task->fileSelection;
            // Arm fast resume for an interrupted task (pause / error /
            // shutdown). A finished task never re-runs and verify() must
            // do a real rehash, so it stays disarmed.
            if (finished || selectionMerged)
                task->resumeBitfield.clear();
            else
                task->resumeBitfield = std::move(teardownBitfield);
            // The merge parked a running task as Paused so this teardown
            // could happen; requeue so the merged mask is picked up without
            // a manual resume.
            if (selectionMerged && !finished &&
                task->status == DownloadStatus::Paused)
                task->status = DownloadStatus::Queued;
            persistState(lock);
            if (finished) {
                DownloadTask done = *task;
                lock.unlock();
                std::string manifestError;
                if (!refreshTorrentManifestLocalPaths(rootPath_, done,
                                                      manifestError))
                    diagnostic_error("task_files", "refresh_paths",
                                     "task=%s error=%s", activeId.c_str(),
                                     manifestError.c_str());
                log_msg("[manager] completion saved %s\n",
                        activeId.c_str());
            }
        }
    }
    if (finished)
        condition_.notify_all();
}

void DownloadManager::shutdown() {
    if (workerStarted_) {
        stopping_ = true;
        condition_.notify_all();
        if (worker_.joinable())
            worker_.join();
        workerStarted_ = false;
    }
    // A manager built without the scheduler (tests and a few tools) can still
    // queue debrid cleanup, so this join is intentionally outside the branch.
    shutdownDebridCleanup();
    if (persistenceWorkerStarted_) {
        bool needDurableFlush = false;
        {
            std::unique_lock<std::mutex> lock(persistenceMutex_);
            const uint64_t requested = persistenceRequested_;
            persistenceCondition_.wait(lock, [this, requested] {
                return persistenceCompleted_ >= requested;
            });
            needDurableFlush =
                persistenceSuccessful_ < requested ||
                persistenceDurableCompleted_ < requested;
        }
        if (needDurableFlush) {
            std::string error;
            if (!save(error))
                diagnostic_error("manager", "queue_save_shutdown", "error=%s",
                                 error.c_str());
        }
    }
}

} // namespace pipensx
