#include "storage_manager.hpp"

#include "install_space.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace pipensx {
namespace {

constexpr const char* kInstallTemp = "/install-temp";

bool addBytes(uint64_t& target, uint64_t value) {
    if (value > UINT64_MAX - target) {
        target = UINT64_MAX;
        return false;
    }
    target += value;
    return true;
}

// Recursive file/dir size. Unlike directorySize, this never fails: a missing
// path or unreadable entry contributes 0 rather than short-circuiting the
// whole scan (a breakdown should degrade gracefully, not disappear).
void accumulateSize(const std::string& path, uint64_t& out) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        addBytes(out, static_cast<uint64_t>(st.st_size));
        return;
    }
    DIR* dir = opendir(path.c_str());
    if (!dir)
        return;
    while (dirent* entry = readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 ||
            std::strcmp(entry->d_name, "..") == 0)
            continue;
        accumulateSize(path + "/" + entry->d_name, out);
    }
    closedir(dir);
}

struct RemoveFailure {
    std::string path;
    std::string detail;
};

void recordErrnoFailure(RemoveFailure* failure, const std::string& path,
                        const char* op, int err) {
    if (!failure || !failure->path.empty())
        return;
    failure->path = path;
    failure->detail = std::string(op) + ": " + std::strerror(err) +
                      " (errno=" + std::to_string(err) + ")";
}

bool removeTree(const std::string& path, RemoveFailure* failure = nullptr) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT)
            return true;
        recordErrnoFailure(failure, path, "lstat", errno);
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path.c_str()) == 0 || errno == ENOENT)
            return true;
        if (errno == EACCES || errno == EPERM) {
            chmod(path.c_str(), 0666);
            if (unlink(path.c_str()) == 0 || errno == ENOENT)
                return true;
        }
        recordErrnoFailure(failure, path, "unlink", errno);
        return false;
    }

#ifdef __SWITCH__
    // On Horizon OS / FAT32, fsdevDeleteDirectoryRecursively deletes the
    // entire subtree inside fsp-srv (including split/concatenation files and
    // read-only entries) without holding an open FsDir handle during removal.
    const Result rc = fsdevDeleteDirectoryRecursively(path.c_str());
    if (R_SUCCEEDED(rc))
        return true;
    struct stat afterSt {};
    if (lstat(path.c_str(), &afterSt) != 0 && errno == ENOENT)
        return true;
#endif

    // Collect children and close the directory handle BEFORE deleting any
    // child so the directory table is never mutated mid-iteration.
    DIR* dir = opendir(path.c_str());
    if (!dir) {
        if (errno == ENOENT)
            return true;
        recordErrnoFailure(failure, path, "opendir", errno);
        return false;
    }
    std::vector<std::string> children;
    while (dirent* entry = readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 ||
            std::strcmp(entry->d_name, "..") == 0)
            continue;
        children.push_back(path + "/" + entry->d_name);
    }
    closedir(dir);

    bool ok = true;
    for (const std::string& child : children) {
        if (!removeTree(child, failure))
            ok = false;
    }
    if (!ok)
        return false;
    if (rmdir(path.c_str()) == 0 || errno == ENOENT)
        return true;
    if (errno == EACCES || errno == EPERM) {
        chmod(path.c_str(), 0777);
        if (rmdir(path.c_str()) == 0 || errno == ENOENT)
            return true;
    }
    const int rmdirErr = errno;
#ifdef __SWITCH__
    if (failure && failure->path.empty()) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "fsdevDeleteDirectoryRecursively=0x%08x; rmdir: %s (errno=%d)",
                      rc, std::strerror(rmdirErr), rmdirErr);
        failure->path = path;
        failure->detail = buf;
    }
#else
    recordErrnoFailure(failure, path, "rmdir", rmdirErr);
#endif
    return false;
}

std::string upperAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::toupper(c));
                   });
    return value;
}

bool isTempTorrentName(const std::string& name) {
    return name.rfind("_update_tmp_", 0) == 0 ||
           name.rfind("_catalog_tmp_", 0) == 0;
}

std::string baseName(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// True when `childPath` (a direct child of the downloads root) belongs to a
// live task. Full-path match is authoritative; the basename fallback keeps a
// task directory alive when the app root moved (SD swap) but the leaf name
// survived. Errs toward keeping: an ambiguous entry is never orphaned.
bool isActiveDownload(const std::string& childPath,
                      const std::vector<std::string>& activeDataPaths) {
    const std::string childBase = baseName(childPath);
    if (childBase.empty())
        return true;
    for (const std::string& active : activeDataPaths) {
        if (active.empty())
            continue;
        if (active == childPath)
            return true;
        if (!baseName(active).empty() && baseName(active) == childBase)
            return true;
    }
    return false;
}

} // namespace

bool directorySize(const std::string& path, uint64_t& out) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0)
        return false;
    uint64_t size = 0;
    if (!S_ISDIR(st.st_mode)) {
        size = static_cast<uint64_t>(st.st_size);
    } else {
        DIR* dir = opendir(path.c_str());
        if (!dir)
            return false;
        bool ok = true;
        while (dirent* entry = readdir(dir)) {
            if (std::strcmp(entry->d_name, ".") == 0 ||
                std::strcmp(entry->d_name, "..") == 0)
                continue;
            uint64_t childSize = 0;
            if (directorySize(path + "/" + entry->d_name, childSize))
                addBytes(size, childSize);
            else
                ok = false;
        }
        closedir(dir);
        if (!ok)
            return false;
    }
    out = size;
    return true;
}

StorageBreakdown scanStorageBreakdown(const std::string& rootPath) {
    StorageBreakdown result;
    accumulateSize(rootPath + "/downloads", result.downloadsBytes);
    accumulateSize(rootPath + "/torrents", result.torrentBytes);
    accumulateSize(rootPath + "/catalog/images", result.imageCacheBytes);
    accumulateSize(rootPath + "/catalog/metadata", result.metadataCacheBytes);
    accumulateSize(rootPath + "/installed-icons", result.iconsBytes);
    accumulateSize(rootPath + kInstallTemp, result.temporaryBytes);

    // Transient magnet-resolution torrents live directly under the root.
    DIR* dir = opendir(rootPath.c_str());
    if (dir) {
        while (dirent* entry = readdir(dir)) {
            if (isTempTorrentName(entry->d_name))
                accumulateSize(rootPath + "/" + entry->d_name,
                               result.temporaryBytes);
        }
        closedir(dir);
    }

    const StorageSpaceSnapshot storage = queryStorageSpace(rootPath);
    result.available = storage.available;
    result.totalBytes = storage.totalBytes;
    result.freeBytes = storage.freeBytes;
    if (storage.available && storage.totalBytes >= storage.freeBytes) {
        const uint64_t used = storage.totalBytes - storage.freeBytes;
        const uint64_t managed = result.downloadsBytes + result.torrentBytes +
                                 result.imageCacheBytes +
                                 result.metadataCacheBytes +
                                 result.temporaryBytes + result.iconsBytes;
        result.otherBytes = used > managed ? used - managed : 0;
    }
    return result;
}

bool clearTemporaryFiles(const std::string& rootPath, std::string& error,
                         uint64_t& recovered) {
    error.clear();
    recovered = 0;

    uint64_t tempBytes = 0;
    accumulateSize(rootPath + kInstallTemp, tempBytes);
    if (!removeTree(rootPath + kInstallTemp)) {
        error = "Unable to remove the install-temp directory.";
        return false;
    }
    addBytes(recovered, tempBytes);

    DIR* dir = opendir(rootPath.c_str());
    if (!dir) {
        error = "Unable to list application storage.";
        return false;
    }
    std::vector<std::string> tempFiles;
    while (dirent* entry = readdir(dir)) {
        if (!isTempTorrentName(entry->d_name))
            continue;
        tempFiles.push_back(rootPath + "/" + entry->d_name);
    }
    closedir(dir);
    for (const std::string& path : tempFiles) {
        uint64_t size = 0;
        accumulateSize(path, size);
        if (unlink(path.c_str()) == 0)
            addBytes(recovered, size);
    }
    return true;
}

bool clearOrphanTorrents(const std::string& torrentRoot,
                         const std::vector<std::string>& activeInfoHashes,
                         std::string& error, uint64_t& recovered) {
    error.clear();
    recovered = 0;
    DIR* dir = opendir(torrentRoot.c_str());
    if (!dir) {
        // No torrent directory yet: nothing orphaned.
        if (errno == ENOENT)
            return true;
        error = "Unable to list torrent metadata.";
        return false;
    }
    std::vector<std::string> orphanTorrents;
    while (dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.size() < 8 || name.rfind(".torrent") != name.size() - 8)
            continue;
        const std::string hash = upperAscii(name.substr(0, name.size() - 8));
        bool active = false;
        for (const std::string& candidate : activeInfoHashes)
            if (upperAscii(candidate) == hash) {
                active = true;
                break;
            }
        if (active)
            continue;
        orphanTorrents.push_back(torrentRoot + "/" + name);
    }
    closedir(dir);
    for (const std::string& path : orphanTorrents) {
        uint64_t size = 0;
        accumulateSize(path, size);
        if (unlink(path.c_str()) == 0)
            addBytes(recovered, size);
    }
    return true;
}

uint64_t orphanDownloadBytes(
    const std::string& downloadsRoot,
    const std::vector<std::string>& activeDataPaths) {
    uint64_t total = 0;
    if (downloadsRoot.empty())
        return 0;
    DIR* dir = opendir(downloadsRoot.c_str());
    if (!dir)
        return 0;
    while (dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        const std::string path = downloadsRoot + "/" + name;
        if (isActiveDownload(path, activeDataPaths))
            continue;
        accumulateSize(path, total);
    }
    closedir(dir);
    return total;
}

bool clearOrphanDownloads(const std::string& downloadsRoot,
                          const std::vector<std::string>& activeDataPaths,
                          std::string& error, uint64_t& recovered) {
    error.clear();
    recovered = 0;
    if (downloadsRoot.empty()) {
        error = "Unable to list downloads.";
        return false;
    }
    DIR* dir = opendir(downloadsRoot.c_str());
    if (!dir) {
        // No downloads directory yet: nothing orphaned.
        if (errno == ENOENT)
            return true;
        error = "Unable to list downloads.";
        return false;
    }
    std::vector<std::string> orphans;
    while (dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        const std::string path = downloadsRoot + "/" + name;
        if (isActiveDownload(path, activeDataPaths))
            continue;
        orphans.push_back(path);
    }
    closedir(dir);
    RemoveFailure firstFailure;
    bool allRemoved = true;
    for (const std::string& path : orphans) {
        uint64_t entrySize = 0;
        accumulateSize(path, entrySize);
        if (removeTree(path, &firstFailure)) {
            addBytes(recovered, entrySize);
        } else {
            uint64_t remainingSize = 0;
            accumulateSize(path, remainingSize);
            if (entrySize > remainingSize)
                addBytes(recovered, entrySize - remainingSize);
            allRemoved = false;
        }
    }
    if (!allRemoved) {
        error = "Unable to remove orphaned download data";
        if (!firstFailure.path.empty()) {
            error += " (" + firstFailure.path;
            if (!firstFailure.detail.empty())
                error += ": " + firstFailure.detail;
            error += ")";
        }
        error += ".";
        return false;
    }
    return true;
}

uint64_t orphanTorrentBytes(
    const std::string& torrentRoot,
    const std::vector<std::string>& activeInfoHashes) {
    uint64_t total = 0;
    DIR* dir = opendir(torrentRoot.c_str());
    if (!dir)
        return 0;
    while (dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.size() < 8 || name.rfind(".torrent") != name.size() - 8)
            continue;
        const std::string hash = upperAscii(name.substr(0, name.size() - 8));
        bool active = false;
        for (const std::string& candidate : activeInfoHashes)
            if (upperAscii(candidate) == hash) {
                active = true;
                break;
            }
        if (active)
            continue;
        accumulateSize(torrentRoot + "/" + name, total);
    }
    closedir(dir);
    return total;
}

} // namespace pipensx
