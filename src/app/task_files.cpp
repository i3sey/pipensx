#include "task_files.hpp"

#include "download_manager.hpp"
#include "nx_file_types.hpp"

extern "C" {
#include "../core/bencode.h"
#include "../core/metainfo.h"
#include "../platform/storage.h"
}

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace pipensx {
namespace {

constexpr int64_t kManifestVersion = 1;
constexpr size_t kMaxManifestFiles = MAX_FILES;
constexpr size_t kMaxPathBytes = 1024;
constexpr size_t kMaxScanDepth = 32;
constexpr size_t kMaxManifestBytes = 8 * 1024 * 1024;
constexpr uint64_t kFat32FileMax = 0xFFFFFFFFu;

bool filePresentAtPath(const std::string& path, uint64_t expectedSize) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode))
        return false;
    if (S_ISREG(st.st_mode))
        return static_cast<uint64_t>(st.st_size) == expectedSize;
    if (S_ISDIR(st.st_mode) && expectedSize > kFat32FileMax)
        return true;
    return false;
}

std::string bstr(const std::string& value) {
    return std::to_string(value.size()) + ":" + value;
}

std::string bint(uint64_t value) {
    return "i" + std::to_string(value) + "e";
}

bool mkdirs(const std::string& path) {
    if (path.empty() || path.size() >= 1024)
        return false;
    char buffer[1024];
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
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(buffer, 0755) != 0 && errno != EEXIST)
            return false;
        *p = '/';
    }
    return mkdir(buffer, 0755) == 0 || errno == EEXIST;
}

std::string manifestPath(const std::string& root, const std::string& id) {
    return root + "/task-files/" + id + ".bencode";
}

bool readString(const be_node_t& dict, const char* key, std::string& out) {
    be_node_t value;
    if (!be_dict_get(dict.buf, dict.buf + dict.raw_len, key,
                     std::strlen(key), &value) || value.type != BE_STR)
        return false;
    out.assign(value.sval, value.slen);
    return true;
}

bool readInteger(const be_node_t& dict, const char* key, uint64_t& out) {
    be_node_t value;
    if (!be_dict_get(dict.buf, dict.buf + dict.raw_len, key,
                     std::strlen(key), &value) || value.type != BE_INT ||
        value.ival < 0)
        return false;
    out = static_cast<uint64_t>(value.ival);
    return true;
}

bool isSettled(DownloadStatus status) {
    return status == DownloadStatus::Completed ||
           status == DownloadStatus::Installed;
}

TaskFileAction actionAt(const DownloadTask& task, size_t index,
                        bool package) {
    if (index < task.fileSelection.size()) {
        const uint8_t raw = task.fileSelection[index];
        if (raw <= static_cast<uint8_t>(TaskFileAction::Install))
            return static_cast<TaskFileAction>(raw);
    }
    return task.mode == TransferMode::StreamInstall && package
        ? TaskFileAction::Install : TaskFileAction::Download;
}

TaskFileManifest deriveTorrentManifest(const DownloadTask& task,
                                       const metainfo_t& metainfo) {
    TaskFileManifest manifest;
    manifest.taskId = task.id;
    manifest.files.reserve(metainfo.num_files);
    for (uint32_t i = 0; i < metainfo.num_files; ++i) {
        TaskFileRecord file;
        file.logicalPath = metainfo.is_multi
            ? std::string(metainfo.name) + "/" + metainfo.files[i].path
            : metainfo.files[i].path;
        file.localPath = file.logicalPath;
        file.size = static_cast<uint64_t>(metainfo.files[i].length);
        file.sourceIndex = i;
        const TorrentPreview::File previewFile{
            metainfo.files[i].path, file.size,
            isPackageName(metainfo.files[i].path),
            isCompressedName(metainfo.files[i].path),
            isCartridgeName(metainfo.files[i].path)};
        file.package = previewFile.package;
        file.compressed = previewFile.compressed;
        file.cartridge = previewFile.cartridge;
        file.action = actionAt(task, i, file.package);
        manifest.files.push_back(std::move(file));
    }
    return manifest;
}

bool scanTree(const std::string& root, const std::string& relative,
              size_t depth, std::vector<TaskFileRecord>& files,
              bool& unsafe, std::string& error) {
    if (depth > kMaxScanDepth || files.size() >= kMaxManifestFiles) {
        error = "The downloaded file tree is too large.";
        return false;
    }
    const std::string path = relative.empty() ? root : root + "/" + relative;
    DIR* dir = opendir(path.c_str());
    if (!dir) {
        error = "Unable to read the download directory.";
        return false;
    }
    bool ok = true;
    while (dirent* entry = readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 ||
            std::strcmp(entry->d_name, "..") == 0)
            continue;
        const std::string rel = relative.empty()
            ? entry->d_name : relative + "/" + entry->d_name;
        if (!taskFilePathIsSafe(rel)) {
            unsafe = true;
            continue;
        }
        const std::string child = root + "/" + rel;
        struct stat st {};
        if (lstat(child.c_str(), &st) != 0) {
            unsafe = true;
            continue;
        }
        if (S_ISLNK(st.st_mode)) {
            unsafe = true;
            TaskFileRecord record;
            record.logicalPath = rel;
            record.localPath = rel;
            files.push_back(std::move(record));
        } else if (S_ISDIR(st.st_mode)) {
            if (!scanTree(root, rel, depth + 1, files, unsafe, error)) {
                ok = false;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            TaskFileRecord record;
            record.logicalPath = rel;
            record.localPath = rel;
            record.size = static_cast<uint64_t>(st.st_size);
            record.action = TaskFileAction::Download;
            files.push_back(std::move(record));
        } else {
            unsafe = true;
        }
    }
    closedir(dir);
    return ok;
}

std::string lowerAscii(std::string value) {
    for (char& ch : value)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    return value;
}

std::vector<std::string> splitLogical(const std::string& path) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        parts.push_back(path.substr(
            start, slash == std::string::npos ? std::string::npos
                                              : slash - start));
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return parts;
}

std::string joinLogical(const std::vector<std::string>& parts, size_t begin,
                        size_t end) {
    std::string result;
    for (size_t i = begin; i < end; ++i) {
        if (!result.empty())
            result += '/';
        result += parts[i];
    }
    return result;
}

std::string switchDestinationForRoot(const std::string& logicalPath,
                                     const std::string& root) {
    const std::vector<std::string> parts = splitLogical(logicalPath);
    if (root.empty())
        return joinLogical(parts, 0, parts.size());
    const std::vector<std::string> rootParts = splitLogical(root);
    std::string destination = rootParts.empty() ? std::string()
                                                : rootParts.back();
    const std::string suffix =
        joinLogical(parts, rootParts.size(), parts.size());
    if (!suffix.empty()) {
        if (!destination.empty())
            destination += '/';
        destination += suffix;
    }
    return destination;
}

std::string escapedBytes(const std::string& value) {
    static const char hex[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char ch : value) {
        if (ch >= 0x20 && ch < 0x7f) {
            result.push_back(static_cast<char>(ch));
        } else {
            result += "\\x";
            result.push_back(hex[ch >> 4]);
            result.push_back(hex[ch & 0x0f]);
        }
    }
    return result;
}

} // namespace

bool taskReadyForSwitchDeploy(const DownloadTask& task) {
    if (task.status != DownloadStatus::Completed &&
        task.status != DownloadStatus::Installed)
        return false;
    return task.mode == TransferMode::DownloadOnly ||
           task.mode == TransferMode::StreamInstall ||
           task.mode == TransferMode::PortInstall ||
           task.mode == TransferMode::AutoRunInstall;
}

namespace {

bool isAsciiSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool asciiEqCi(const char* a, const char* b, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

bool jsonHasTaskIdField(const std::string& text, const std::string& taskId) {
    for (const char* needle : {"\"task\"", "\"taskId\""}) {
        const size_t nlen = std::strlen(needle);
        size_t pos = 0;
        while ((pos = text.find(needle, pos)) != std::string::npos) {
            size_t cur = pos + nlen;
            while (cur < text.size() && isAsciiSpace(text[cur]))
                ++cur;
            if (cur >= text.size() || text[cur] != ':') {
                pos = cur;
                continue;
            }
            ++cur;
            while (cur < text.size() && isAsciiSpace(text[cur]))
                ++cur;
            if (cur < text.size() && text[cur] == '"' &&
                cur + 1 + taskId.size() < text.size() &&
                asciiEqCi(text.data() + cur + 1, taskId.data(), taskId.size()) &&
                text[cur + 1 + taskId.size()] == '"')
                return true;
            pos = cur;
        }
    }
    return false;
}

bool isRetroOperationFileName(const std::string& name) {
    for (const char* suffix : {".json", ".json.previous"}) {
        const size_t slen = std::strlen(suffix);
        if (name.size() > slen && name.compare(name.size() - slen, slen, suffix) == 0)
            return true;
    }
    return false;
}

} // namespace

bool isRetroDownloadTask(const std::string& appRoot, const std::string& taskId) {
    if (appRoot.empty() || taskId.empty() ||
        !taskFilePathIsSafe(taskId) ||
        taskId.find('/') != std::string::npos)
        return false;
    const std::string marker = appRoot + "/retro/by-task/" + taskId;
    struct stat st {};
    if (lstat(marker.c_str(), &st) == 0 && S_ISREG(st.st_mode))
        return true;

    const std::string opsDir = appRoot + "/retro/operations";
    DIR* dir = opendir(opsDir.c_str());
    if (!dir)
        return false;

    struct CachedOpFile {
        time_t mtime = 0;
        off_t size = 0;
        std::string content;
    };
    static std::mutex cacheMutex;
    static std::unordered_map<std::string, CachedOpFile> opFileCache;

    bool found = false;
    while (struct dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (!isRetroOperationFileName(name))
            continue;
        const std::string path = opsDir + "/" + name;
        struct stat fileSt {};
        if (lstat(path.c_str(), &fileSt) != 0 || !S_ISREG(fileSt.st_mode) ||
            fileSt.st_size <= 0 || fileSt.st_size > 256 * 1024)
            continue;
        std::string content;
        bool cacheHit = false;
        {
            std::lock_guard<std::mutex> lock(cacheMutex);
            auto it = opFileCache.find(path);
            if (it != opFileCache.end() &&
                it->second.mtime == fileSt.st_mtime &&
                it->second.size == fileSt.st_size) {
                content = it->second.content;
                cacheHit = true;
            }
        }
        if (!cacheHit) {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                continue;
            content.assign(static_cast<size_t>(fileSt.st_size), '\0');
            in.read(&content[0], static_cast<std::streamsize>(content.size()));
            if (in.gcount() <= 0)
                continue;
            content.resize(static_cast<size_t>(in.gcount()));
            std::lock_guard<std::mutex> lock(cacheMutex);
            if (opFileCache.size() > 128)
                opFileCache.clear();
            opFileCache[path] = CachedOpFile{fileSt.st_mtime, fileSt.st_size, content};
        }
        if (jsonHasTaskIdField(content, taskId)) {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

bool taskHasPortOrArchiveFiles(const std::string& appRoot,
                               const DownloadTask& task) {
    if (task.mode == TransferMode::PortInstall)
        return true;
    if (isRetroDownloadTask(appRoot, task.id))
        return false;
    TaskFileManifest manifest;
    std::string error;
    if (loadTaskFileManifest(appRoot, task.id, manifest, error) &&
        !manifest.files.empty()) {
        for (const auto& file : manifest.files) {
            if (hasNroExtension(file.logicalPath) ||
                isCompressedArchiveName(file.logicalPath) ||
                isPortPayloadName(file.logicalPath))
                return true;
        }
        return false;
    }
    return task.mode == TransferMode::DownloadOnly;
}

bool taskFilePathIsSafe(const std::string& path) {
    if (path.empty() || path.size() >= kMaxPathBytes || path.front() == '/' ||
        path.front() == '\\' || path.back() == '/')
        return false;
    size_t start = 0;
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string component = path.substr(
            start, slash == std::string::npos ? std::string::npos
                                               : slash - start);
        if (component.empty() || component == "." || component == ".." ||
            component.find('\\') != std::string::npos)
            return false;
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return true;
}

bool taskFilePathIsValidUtf8(const std::string& path) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(path.data());
    size_t i = 0;
    while (i < path.size()) {
        const unsigned char first = bytes[i++];
        if (first < 0x80)
            continue;
        unsigned need = 0;
        uint32_t value = 0;
        if ((first & 0xe0) == 0xc0) {
            need = 1;
            value = first & 0x1f;
            if (value < 2)
                return false;
        } else if ((first & 0xf0) == 0xe0) {
            need = 2;
            value = first & 0x0f;
        } else if ((first & 0xf8) == 0xf0) {
            need = 3;
            value = first & 0x07;
        } else {
            return false;
        }
        if (i + need > path.size())
            return false;
        for (unsigned j = 0; j < need; ++j) {
            const unsigned char next = bytes[i++];
            if ((next & 0xc0) != 0x80)
                return false;
            value = (value << 6) | (next & 0x3f);
        }
        if ((need == 2 && value < 0x800) ||
            (need == 3 && value < 0x10000) ||
            value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            return false;
    }
    return true;
}

bool taskFilePathIsFatCompatible(const std::string& path) {
    if (!taskFilePathIsSafe(path) || !taskFilePathIsValidUtf8(path))
        return false;
    size_t start = 0;
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string component = path.substr(
            start, slash == std::string::npos ? std::string::npos
                                               : slash - start);
        if (component.size() > 255 || component.back() == ' ' ||
            component.back() == '.')
            return false;
        for (unsigned char ch : component)
            if (ch < 0x20 || ch == '<' || ch == '>' || ch == ':' ||
                ch == '"' || ch == '|' || ch == '?' || ch == '*')
                return false;
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return true;
}

TaskFileManifest makeTaskFileManifest(
    const std::string& taskId, const TorrentPreview& preview,
    const std::vector<uint8_t>& actions) {
    TaskFileManifest manifest;
    manifest.taskId = taskId;
    manifest.files.reserve(preview.files.size());
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const TorrentPreview::File& source = preview.files[i];
        TaskFileRecord file;
        file.logicalPath = preview.multi
            ? preview.name + "/" + source.path : source.path;
        file.localPath = file.logicalPath;
        file.size = source.length;
        file.sourceIndex = static_cast<uint32_t>(i);
        file.package = source.package;
        file.compressed = source.compressed;
        file.cartridge = source.cartridge;
        const uint8_t raw = i < actions.size()
            ? actions[i] : static_cast<uint8_t>(TaskFileAction::Download);
        file.action = raw <= static_cast<uint8_t>(TaskFileAction::Install)
            ? static_cast<TaskFileAction>(raw) : TaskFileAction::Download;
        manifest.files.push_back(std::move(file));
    }
    return manifest;
}

bool saveTaskFileManifest(const std::string& appRoot,
                          const TaskFileManifest& manifest,
                          std::string& error) {
    if (manifest.taskId.empty() || manifest.files.size() > kMaxManifestFiles) {
        error = "Invalid task file manifest.";
        return false;
    }
    std::string blob = "d5:filesl";
    for (const TaskFileRecord& file : manifest.files) {
        if (!taskFilePathIsSafe(file.logicalPath) ||
            (!file.localPath.empty() && !taskFilePathIsSafe(file.localPath))) {
            error = "Task file manifest contains an unsafe path.";
            return false;
        }
        blob += "d6:action" + bint(static_cast<uint8_t>(file.action));
        blob += "9:cartridge" + bint(file.cartridge ? 1 : 0);
        blob += "10:compressed" + bint(file.compressed ? 1 : 0);
        blob += "5:index" + bint(file.sourceIndex);
        blob += "5:local" + bstr(file.localPath);
        blob += "7:package" + bint(file.package ? 1 : 0);
        blob += "4:path" + bstr(file.logicalPath);
        blob += "4:size" + bint(file.size);
        blob += "e";
    }
    blob += "e4:task" + bstr(manifest.taskId);
    blob += "7:version" + bint(kManifestVersion) + "e";

    const std::string directory = appRoot + "/task-files";
    if (!mkdirs(directory)) {
        error = "Unable to create task file manifest directory.";
        return false;
    }
    const std::string path = manifestPath(appRoot, manifest.taskId);
    const std::string temporary = path + ".tmp";
    std::FILE* output = std::fopen(temporary.c_str(), "wb");
    if (!output) {
        error = "Unable to open task file manifest.";
        return false;
    }
    bool ok = std::fwrite(blob.data(), 1, blob.size(), output) == blob.size();
    ok = std::fflush(output) == 0 && ok;
#if !defined(_WIN32)
    if (ok)
        fsync(fileno(output));
#endif
    ok = std::fclose(output) == 0 && ok;
    if (!ok) {
        std::remove(temporary.c_str());
        error = "Unable to write task file manifest.";
        return false;
    }
    if (std::rename(temporary.c_str(), path.c_str()) == 0)
        return true;
    // libnx rename() does not replace an existing dest (EEXIST).
    if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        const int unlinkErrno = errno;
        std::remove(temporary.c_str());
        error = "Unable to save task file manifest (errno=" +
                std::to_string(unlinkErrno) + ").";
        return false;
    }
    if (std::rename(temporary.c_str(), path.c_str()) == 0)
        return true;
    const int saveErr = errno;
    std::remove(temporary.c_str());
    error = "Unable to save task file manifest (errno=" +
            std::to_string(saveErr) + ").";
    return false;
}

bool loadTaskFileManifest(const std::string& appRoot,
                          const std::string& taskId,
                          TaskFileManifest& manifest,
                          std::string& error) {
    std::ifstream input(manifestPath(appRoot, taskId), std::ios::binary);
    if (!input) {
        error = "Task file manifest is missing.";
        return false;
    }
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size < 0 || static_cast<uint64_t>(size) > kMaxManifestBytes) {
        error = "Task file manifest is too large.";
        return false;
    }
    input.seekg(0, std::ios::beg);
    const std::string blob((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    const char* cursor = blob.data();
    const char* end = cursor + blob.size();
    be_node_t root;
    if (!be_decode(&cursor, end, &root) || cursor != end ||
        root.type != BE_DICT) {
        error = "Task file manifest is malformed.";
        return false;
    }
    uint64_t version = 0;
    std::string storedTask;
    be_node_t list;
    if (!readInteger(root, "version", version) ||
        version != static_cast<uint64_t>(kManifestVersion) ||
        !readString(root, "task", storedTask) || storedTask != taskId ||
        !be_dict_get(root.buf, root.buf + root.raw_len, "files", 5, &list) ||
        list.type != BE_LIST) {
        error = "Task file manifest has an unsupported schema.";
        return false;
    }

    TaskFileManifest parsed;
    parsed.taskId = taskId;
    const char* itemCursor = list.buf + 1;
    const char* itemEnd = list.buf + list.raw_len - 1;
    be_node_t item;
    while (be_list_next(&itemCursor, itemEnd, &item)) {
        if (item.type != BE_DICT || parsed.files.size() >= kMaxManifestFiles) {
            error = "Task file manifest contains invalid entries.";
            return false;
        }
        TaskFileRecord file;
        uint64_t action = 0, cartridge = 0, compressed = 0, index = 0;
        uint64_t package = 0, size = 0;
        if (!readInteger(item, "action", action) || action > 2 ||
            !readInteger(item, "cartridge", cartridge) || cartridge > 1 ||
            !readInteger(item, "compressed", compressed) || compressed > 1 ||
            !readInteger(item, "index", index) || index > UINT32_MAX ||
            !readString(item, "local", file.localPath) ||
            !readInteger(item, "package", package) || package > 1 ||
            !readString(item, "path", file.logicalPath) ||
            !readInteger(item, "size", size) ||
            !taskFilePathIsSafe(file.logicalPath) ||
            (!file.localPath.empty() && !taskFilePathIsSafe(file.localPath))) {
            error = "Task file manifest contains an invalid file.";
            return false;
        }
        file.action = static_cast<TaskFileAction>(action);
        file.cartridge = cartridge != 0;
        file.compressed = compressed != 0;
        file.sourceIndex = static_cast<uint32_t>(index);
        file.package = package != 0;
        file.size = size;
        parsed.files.push_back(std::move(file));
    }
    manifest = std::move(parsed);
    return true;
}

void removeTaskFileManifest(const std::string& appRoot,
                            const std::string& taskId) {
    const std::string path = manifestPath(appRoot, taskId);
    std::remove(path.c_str());
    std::remove((path + ".tmp").c_str());
}

bool buildTaskFileInventory(const std::string& appRoot,
                            const DownloadTask& task,
                            TaskFileInventory& inventory,
                            std::string& error) {
    TaskFileManifest manifest;
    std::string ignored;
    bool completeManifest = loadTaskFileManifest(appRoot, task.id, manifest,
                                                 ignored);
    metainfo_t metainfo {};
    bool haveMetainfo = false;
    if (!task.metainfoPath.empty())
        haveMetainfo = metainfo_load(task.metainfoPath.c_str(), &metainfo) != 0;
    if (!completeManifest && haveMetainfo)
        manifest = deriveTorrentManifest(task, metainfo);
    if (!completeManifest && !haveMetainfo) {
        manifest.taskId = task.id;
        bool unsafe = false;
        if (!scanTree(task.dataPath, "", 0, manifest.files, unsafe, error))
            return false;
        if (unsafe) {
            TaskFileRecord marker;
            marker.logicalPath = "_unsafe_entry";
            marker.localPath = marker.logicalPath;
            manifest.files.push_back(std::move(marker));
        }
    }

    TaskFileInventory result;
    result.taskId = task.id;
    result.rootPath = task.dataPath;
    result.settled = isSettled(task.status);
    result.completeManifest = completeManifest || haveMetainfo;
    result.files.reserve(manifest.files.size());
    for (const TaskFileRecord& record : manifest.files) {
        TaskFileInfo file;
        static_cast<TaskFileRecord&>(file) = record;
        if (!taskFilePathIsValidUtf8(record.logicalPath) ||
            (!record.localPath.empty() &&
             !taskFilePathIsValidUtf8(record.localPath))) {
            file.logicalPath = escapedBytes(record.logicalPath);
            file.state = TaskFileState::Unsafe;
            result.files.push_back(std::move(file));
            continue;
        }
        if (record.logicalPath == "_unsafe_entry") {
            file.state = TaskFileState::Unsafe;
            result.files.push_back(std::move(file));
            continue;
        }
        if (record.action == TaskFileAction::Skip) {
            file.state = TaskFileState::Skipped;
        } else if (record.action == TaskFileAction::Install &&
                   record.package && task.mode == TransferMode::StreamInstall) {
            file.state = task.status == DownloadStatus::Installed
                ? TaskFileState::Installed : TaskFileState::Pending;
        } else if (!result.settled) {
            file.state = TaskFileState::Pending;
        } else {
            char located[1024] {};
            if (task.source == TaskSource::Torrent && haveMetainfo &&
                record.sourceIndex < metainfo.num_files &&
                storage_expected_file_path(&metainfo, task.dataPath.c_str(),
                                           record.sourceIndex, located,
                                           sizeof(located))) {
                file.absolutePath = located;
            } else if (!record.localPath.empty()) {
                file.absolutePath = task.dataPath + "/" + record.localPath;
            }
            if (file.absolutePath.empty()) {
                file.state = TaskFileState::Missing;
            } else if (result.settled) {
                /* After completion the engine just wrote these files; a
                   second stat of thousands of them freezes deploy inspect
                   the same way locate+access froze completion save. */
                file.state = TaskFileState::Present;
                result.presentBytes += record.size;
            } else if (!filePresentAtPath(file.absolutePath, record.size)) {
                file.state = TaskFileState::Missing;
            } else {
                file.state = TaskFileState::Present;
                result.presentBytes += record.size;
            }
        }
        result.files.push_back(std::move(file));
    }
    if (haveMetainfo)
        metainfo_free(&metainfo);
    std::sort(result.files.begin(), result.files.end(),
              [](const TaskFileInfo& a, const TaskFileInfo& b) {
                  const std::string lowerA = lowerAscii(a.logicalPath);
                  const std::string lowerB = lowerAscii(b.logicalPath);
                  return lowerA == lowerB ? a.logicalPath < b.logicalPath
                                          : lowerA < lowerB;
              });
    annotateTaskFileDestinations(result);
    inventory = std::move(result);
    return true;
}

void annotateTaskFileDestinations(TaskFileInventory& inventory) {
    std::map<std::string, std::string> nroRoots;
    for (const TaskFileInfo& file : inventory.files) {
        if ((file.action != TaskFileAction::Download &&
             file.action != TaskFileAction::Install) ||
            file.package || file.cartridge ||
            !hasNroExtension(file.logicalPath))
            continue;
        const std::vector<std::string> parts = splitLogical(file.logicalPath);
        if (parts.empty())
            continue;
        const std::string root = joinLogical(parts, 0, parts.size() - 1);
        nroRoots.emplace(lowerAscii(root), root);
    }
    for (TaskFileInfo& file : inventory.files) {
        file.kind = classifySwitchPath(file.logicalPath);
        file.destinationRoot.clear();
        file.destinationExample.clear();
        file.destinationPaths.clear();
        file.destinationCount = 0;
        file.staysInDownloads = true;
        if (file.action == TaskFileAction::Skip)
            continue;
        if (file.package || file.kind == SwitchPathKind::Package) {
            file.kind = SwitchPathKind::Package;
            file.staysInDownloads = false;
            continue;
        }
        if (file.cartridge || file.kind == SwitchPathKind::Cartridge) {
            file.kind = SwitchPathKind::Cartridge;
            continue;
        }
        std::string layeredDest;
        if (isLayeredFsRomfsPath(file.logicalPath, nullptr, nullptr,
                                 &layeredDest)) {
            file.kind = SwitchPathKind::LayeredFsRomfs;
            file.destinationRoot = "/atmosphere";
            file.destinationExample = layeredDest;
            file.destinationPaths.push_back("/" + layeredDest);
            file.destinationCount = 1;
            file.staysInDownloads = false;
            continue;
        }
        if (isLayeredFsExefsPath(file.logicalPath, &layeredDest) ||
            isLayeredFsCheatsPath(file.logicalPath, &layeredDest) ||
            isAtmosphereExefsPatchesPath(file.logicalPath, &layeredDest)) {
            file.destinationRoot = "/atmosphere";
            file.destinationExample = layeredDest;
            file.destinationPaths.push_back("/" + layeredDest);
            file.destinationCount = 1;
            file.staysInDownloads = false;
            continue;
        }
        if (file.kind == SwitchPathKind::Archive) {
            file.staysInDownloads = false;
            continue;
        }
        const std::string folded = lowerAscii(file.logicalPath);
        const std::pair<const std::string, std::string>* selectedRoot = nullptr;
        for (const auto& root : nroRoots) {
            const bool inside = root.first.empty() ||
                folded == root.first ||
                folded.rfind(root.first + "/", 0) == 0;
            if (inside && (!selectedRoot ||
                           root.first.size() > selectedRoot->first.size()))
                selectedRoot = &root;
        }
        if (!selectedRoot)
            continue;
        const std::string dest =
            switchDestinationForRoot(file.logicalPath, selectedRoot->second);
        file.kind = SwitchPathKind::Nro;
        file.destinationRoot = "/switch";
        file.destinationExample = dest;
        file.destinationPaths.push_back("/switch/" + dest);
        file.destinationCount = 1;
        file.staysInDownloads = false;
    }
}

bool refreshTorrentManifestLocalPaths(const std::string& appRoot,
                                      const DownloadTask& task,
                                      std::string& error) {
    if (task.source != TaskSource::Torrent || task.metainfoPath.empty())
        return true;
    TaskFileManifest manifest;
    if (!loadTaskFileManifest(appRoot, task.id, manifest, error))
        return false;
    metainfo_t metainfo {};
    if (!metainfo_load(task.metainfoPath.c_str(), &metainfo)) {
        error = "Unable to read the stored .torrent file.";
        return false;
    }
    const std::string prefix = task.dataPath + "/";
    for (TaskFileRecord& file : manifest.files) {
        if (file.sourceIndex >= metainfo.num_files)
            continue;
        if (file.action == TaskFileAction::Skip)
            continue;
        char located[1024] {};
        if (!storage_expected_file_path(&metainfo, task.dataPath.c_str(),
                                        file.sourceIndex, located,
                                        sizeof(located)))
            continue;
        const std::string absolute = located;
        if (absolute.rfind(prefix, 0) == 0)
            file.localPath = absolute.substr(prefix.size());
        else if (absolute.rfind(task.dataPath, 0) == 0) {
            std::string relative = absolute.substr(task.dataPath.size());
            if (!relative.empty() && relative.front() == '/')
                relative.erase(0, 1);
            file.localPath = std::move(relative);
        } else {
            file.localPath = absolute;
        }
    }
    metainfo_free(&metainfo);
    return saveTaskFileManifest(appRoot, manifest, error);
}

namespace {
std::mutex gRetroAutoPrepStateMutex;
std::map<std::string, RetroAutoPrepareSnapshot> gRetroAutoPrepSnapshots;
std::map<std::string, std::shared_ptr<std::atomic<bool>>> gRetroAutoPrepCancels;
uint64_t gRetroAutoPrepGeneration = 0;
} // namespace

RetroAutoPrepareSnapshot retroAutoPrepareSnapshot(const std::string& taskId) {
    if (taskId.empty())
        return {};
    std::lock_guard<std::mutex> lock(gRetroAutoPrepStateMutex);
    const auto it = gRetroAutoPrepSnapshots.find(taskId);
    if (it == gRetroAutoPrepSnapshots.end())
        return {};
    return it->second;
}

void setRetroAutoPrepareProgress(const std::string& taskId,
                                 bool active,
                                 uint64_t doneBytes,
                                 uint64_t totalBytes,
                                 size_t doneFiles,
                                 size_t totalFiles,
                                 bool installingEmulator,
                                 bool creatingForwarder) {
    if (taskId.empty())
        return;
    std::lock_guard<std::mutex> lock(gRetroAutoPrepStateMutex);
    ++gRetroAutoPrepGeneration;
    if (!active) {
        const auto it = gRetroAutoPrepSnapshots.find(taskId);
        if (it == gRetroAutoPrepSnapshots.end())
            return;
        if (it->second.failed || it->second.cancelled) {
            it->second.active = false;
            it->second.cancelling = false;
            it->second.generation = gRetroAutoPrepGeneration;
        } else {
            gRetroAutoPrepSnapshots.erase(it);
        }
        return;
    }
    auto& s = gRetroAutoPrepSnapshots[taskId];
    const bool wasActive = s.active;
    s.active = true;
    if (!wasActive) {
        s.cancelling = false;
    }
    s.cancelled = false;
    s.failed = false;
    s.error.clear();
    s.taskId = taskId;
    s.doneBytes = doneBytes;
    s.totalBytes = totalBytes;
    s.doneFiles = doneFiles;
    s.totalFiles = totalFiles;
    s.installingEmulator = installingEmulator;
    s.creatingForwarder = creatingForwarder;
    s.generation = gRetroAutoPrepGeneration;
}

void setRetroAutoPrepareResult(const std::string& taskId,
                               bool failed,
                               bool cancelled,
                               const std::string& error) {
    if (taskId.empty())
        return;
    std::lock_guard<std::mutex> lock(gRetroAutoPrepStateMutex);
    ++gRetroAutoPrepGeneration;
    if (!failed && !cancelled) {
        gRetroAutoPrepSnapshots.erase(taskId);
        return;
    }
    auto& s = gRetroAutoPrepSnapshots[taskId];
    s.taskId = taskId;
    s.cancelling = false;
    s.failed = failed;
    s.cancelled = cancelled;
    s.error = error;
    s.generation = gRetroAutoPrepGeneration;
}

std::shared_ptr<std::atomic<bool>> beginRetroAutoPrepareCancel(const std::string& taskId) {
    auto flag = std::make_shared<std::atomic<bool>>(false);
    if (taskId.empty())
        return flag;
    std::lock_guard<std::mutex> lock(gRetroAutoPrepStateMutex);
    gRetroAutoPrepCancels[taskId] = flag;
    return flag;
}

bool requestRetroAutoPrepareCancel(const std::string& taskId) {
    if (taskId.empty())
        return false;
    std::lock_guard<std::mutex> lock(gRetroAutoPrepStateMutex);
    bool found = false;
    if (const auto cancelIt = gRetroAutoPrepCancels.find(taskId);
        cancelIt != gRetroAutoPrepCancels.end() && cancelIt->second) {
        cancelIt->second->store(true, std::memory_order_relaxed);
        found = true;
    }
    if (const auto snapIt = gRetroAutoPrepSnapshots.find(taskId);
        snapIt != gRetroAutoPrepSnapshots.end() && snapIt->second.active) {
        ++gRetroAutoPrepGeneration;
        snapIt->second.cancelling = true;
        snapIt->second.generation = gRetroAutoPrepGeneration;
        found = true;
    }
    return found;
}

void cancelAllRetroAutoPrepares() {
    std::lock_guard<std::mutex> lock(gRetroAutoPrepStateMutex);
    for (auto& [id, flag] : gRetroAutoPrepCancels) {
        (void)id;
        if (flag)
            flag->store(true, std::memory_order_relaxed);
    }
    for (auto& [id, snap] : gRetroAutoPrepSnapshots) {
        (void)id;
        if (snap.active) {
            ++gRetroAutoPrepGeneration;
            snap.cancelling = true;
            snap.generation = gRetroAutoPrepGeneration;
        }
    }
}

void finishRetroAutoPrepareCancel(const std::string& taskId) {
    if (taskId.empty())
        return;
    std::lock_guard<std::mutex> lock(gRetroAutoPrepStateMutex);
    gRetroAutoPrepCancels.erase(taskId);
}

} // namespace pipensx
