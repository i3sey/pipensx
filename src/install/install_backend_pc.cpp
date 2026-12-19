#include "install_backend.hpp"

#ifndef __SWITCH__

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace pipensx::install {
namespace {

bool makeDirectories(const std::string& path) {
    char buffer[1024];
    if (path.empty() || path.size() >= sizeof(buffer))
        return false;
    std::snprintf(buffer, sizeof(buffer), "%s", path.c_str());
    for (char* p = buffer + 1; *p; ++p) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(buffer, 0755) != 0 && errno != EEXIST)
            return false;
        *p = '/';
    }
    return mkdir(buffer, 0755) == 0 || errno == EEXIST;
}

std::string safeName(const std::string& value) {
    std::string result;
    for (unsigned char c : value)
        result.push_back(std::isalnum(c) || c == '.' || c == '-' ||
                         c == '_' ? static_cast<char>(c) : '_');
    return result.empty() ? "package" : result;
}

std::string hexTitleId(uint64_t titleId) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llX",
                  static_cast<unsigned long long>(titleId));
    return buf;
}

std::string simTitlePath(const std::string& workingRoot,
                         uint64_t applicationId) {
    return workingRoot + "/install-sim/titles/" +
           hexTitleId(applicationId) + ".sim";
}

bool writeSimTitleRecord(const std::string& workingRoot,
                         uint64_t applicationId,
                         uint64_t totalBytes,
                         uint64_t controlBytes,
                         uint32_t contentCount,
                         uint32_t metaCount) {
    const std::string dir = workingRoot + "/install-sim/titles";
    if (!makeDirectories(dir))
        return false;
    const std::string path = simTitlePath(workingRoot, applicationId);
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f)
        return false;
    std::fprintf(f,
                 "total_bytes=%llu\ncontrol_bytes=%llu\ncontent_count=%u\n"
                 "meta_count=%u\nsd=1\nnand=0\n",
                 static_cast<unsigned long long>(totalBytes),
                 static_cast<unsigned long long>(controlBytes),
                 contentCount, metaCount);
    const bool ok = std::fflush(f) == 0;
    std::fclose(f);
    return ok;
}

uint64_t titleIdInName(const std::string& value) {
    for (size_t i = 0; i + 16 <= value.size(); ++i) {
        uint64_t id = 0;
        bool valid = true;
        for (size_t j = 0; j < 16; ++j) {
            const unsigned char ch = value[i + j];
            unsigned digit = 0;
            if (ch >= '0' && ch <= '9')
                digit = ch - '0';
            else if (ch >= 'a' && ch <= 'f')
                digit = ch - 'a' + 10;
            else if (ch >= 'A' && ch <= 'F')
                digit = ch - 'A' + 10;
            else {
                valid = false;
                break;
            }
            id = (id << 4) | digit;
        }
        if (valid)
            return id;
    }
    return 0;
}

// F-B journal blob helpers: little-endian, length-prefixed.
void putU64(std::string& out, uint64_t value) {
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
}

void putStr(std::string& out, const std::string& value) {
    putU64(out, value.size());
    out.append(value);
}

struct BlobReader {
    const char* data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    bool raw(void* out, size_t count) {
        if (size - pos < count)
            return false;
        std::memcpy(out, data + pos, count);
        pos += count;
        return true;
    }
    bool u8(uint8_t& value) { return raw(&value, 1); }
    bool u64(uint64_t& value) {
        uint8_t bytes[8];
        if (!raw(bytes, sizeof(bytes)))
            return false;
        value = 0;
        for (int i = 0; i < 8; ++i)
            value |= static_cast<uint64_t>(bytes[i]) << (i * 8);
        return true;
    }
    bool str(std::string& value) {
        uint64_t count = 0;
        if (!u64(count) || size - pos < count)
            return false;
        value.assign(data + pos, static_cast<size_t>(count));
        pos += static_cast<size_t>(count);
        return true;
    }
    bool done() const { return pos == size; }
};

class PcInstallBackend final : public InstallBackend {
public:
    explicit PcInstallBackend(std::string root) : root_(std::move(root)) {}

    ~PcInstallBackend() override { rollbackPackage(); }
    bool setBenchmarkMode(bool enabled) override {
        if (active_) return false;
        benchmarkMode_ = enabled;
        return true;
    }

    bool beginPackage(const std::string& taskId,
                      const std::string& packageName) override {
        rollbackPackage();
        packageApplicationId_ = titleIdInName(packageName);
        directory_ = root_ + "/install-sim/" + taskId + "-" +
                     safeName(packageName);
        if (!makeDirectories(directory_)) {
            error_ = "Unable to create PC installation output.";
            return false;
        }
        active_ = true;
        return true;
    }

    bool beginFile(const std::string& name, uint64_t size) override {
        if (!active_ || file_) {
            error_ = "Invalid PC installer file state.";
            return false;
        }
        expectedFile_ = size;
        writtenFile_ = 0;
        filePath_ = directory_ + "/" + safeName(name);
        file_ = std::fopen(filePath_.c_str(), "w+b");
        if (!file_) {
            error_ = "Unable to create PC installation file.";
            return false;
        }
        if (benchmarkMode_) benchmarkFiles_.push_back(filePath_);
        expected_ += size;
        return true;
    }

    bool setFileSize(uint64_t size) override {
        if (!file_ || expectedFile_ != 0) {
            error_ = "Invalid delayed file size.";
            return false;
        }
        expectedFile_ = size;
        expected_ += size;
        return true;
    }

    bool writeFile(const uint8_t* data, size_t size) override {
        if (!file_ || writtenFile_ + size > expectedFile_ ||
            std::fwrite(data, 1, size, file_) != size) {
            error_ = "Unable to write PC installation file.";
            return false;
        }
        writtenFile_ += size;
        installed_ += size;
        return true;
    }

    bool endFile() override {
        if (!file_ || writtenFile_ != expectedFile_) {
            error_ = "PC installation file size mismatch.";
            return false;
        }
        bool ok = std::fflush(file_) == 0 && std::fclose(file_) == 0;
        file_ = nullptr;
        if (!ok)
            error_ = "Unable to flush PC installation file.";
        return ok;
    }

    bool commitPackage(bool& alreadyInstalled) override {
        alreadyInstalled = false;
        if (!active_ || file_) {
            error_ = "PC package is incomplete.";
            return false;
        }
        if (benchmarkMode_) {
            cleanBenchmarkFiles();
        } else if (packageApplicationId_ != 0 && !root_.empty()) {
            const uint64_t controlGuess = std::min<uint64_t>(installed_, 262144);
            writeSimTitleRecord(root_, packageApplicationId_, installed_,
                                controlGuess, 3, 1);
        }
        active_ = false;
        directory_.clear();
        return true;
    }

    uint64_t packageApplicationId() const override {
        return packageApplicationId_;
    }

    void rollbackPackage() override {
        if (benchmarkMode_) cleanBenchmarkFiles();
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
        if (active_ && !filePath_.empty())
            unlink(filePath_.c_str());
        active_ = false;
        directory_.clear();
        filePath_.clear();
        expected_ = 0;
        installed_ = 0;
        packageApplicationId_ = 0;
    }

    std::string checkpointPackage() override {
        if (!active_)
            return {};
        // Flush so the on-disk file matches the snapshot after a crash.
        if (file_ && std::fflush(file_) != 0)
            return {};
        std::string blob("PCB1");
        blob.push_back(file_ ? 1 : 0);
        putStr(blob, directory_);
        putStr(blob, filePath_);
        putU64(blob, expectedFile_);
        putU64(blob, writtenFile_);
        putU64(blob, expected_);
        putU64(blob, installed_);
        return blob;
    }

    void suspendPackage() override {
        if (!active_) {
            rollbackPackage();
            return;
        }
        if (file_) {
            std::fflush(file_);
            std::fclose(file_);
            file_ = nullptr;
        }
        // Keep the partial output on disk for resumePackage(); go idle.
        active_ = false;
        directory_.clear();
        filePath_.clear();
        expectedFile_ = 0;
        writtenFile_ = 0;
        expected_ = 0;
        installed_ = 0;
    }

    bool resumePackage(const std::string& taskId,
                       const std::string& packageName,
                       const std::string& state) override {
        (void)taskId;
        (void)packageName;
        rollbackPackage();
        BlobReader in { state.data(), state.size(), 0 };
        char magic[4] = {};
        uint8_t fileOpen = 0;
        std::string directory;
        std::string filePath;
        uint64_t expectedFile = 0;
        uint64_t writtenFile = 0;
        uint64_t expected = 0;
        uint64_t installed = 0;
        if (!in.raw(magic, sizeof(magic)) ||
            std::memcmp(magic, "PCB1", sizeof(magic)) != 0 ||
            !in.u8(fileOpen) || !in.str(directory) || !in.str(filePath) ||
            !in.u64(expectedFile) || !in.u64(writtenFile) ||
            !in.u64(expected) || !in.u64(installed) || !in.done() ||
            fileOpen > 1 || writtenFile > expectedFile) {
            error_ = "Install journal backend state is malformed.";
            return false;
        }
        struct stat st {};
        if (stat(directory.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            error_ = "PC installation directory is gone.";
            return false;
        }
        if (fileOpen) {
            FILE* file = std::fopen(filePath.c_str(), "r+b");
            if (!file) {
                error_ = "PC installation file is gone.";
                return false;
            }
            struct stat fst {};
            // Drop any bytes written after the checkpoint was taken; they
            // are replayed by the resumed stream.
            if (fstat(fileno(file), &fst) != 0 ||
                static_cast<uint64_t>(fst.st_size) < writtenFile ||
                ftruncate(fileno(file), static_cast<off_t>(writtenFile)) != 0 ||
                std::fseek(file, 0, SEEK_END) != 0) {
                std::fclose(file);
                error_ = "PC installation file does not match checkpoint.";
                return false;
            }
            file_ = file;
        }
        directory_ = std::move(directory);
        filePath_ = std::move(filePath);
        expectedFile_ = expectedFile;
        writtenFile_ = writtenFile;
        expected_ = expected;
        installed_ = installed;
        active_ = true;
        error_.clear();
        return true;
    }

    bool discardCheckpoint(const std::string& taskId,
                           const std::string& packageName,
                           const std::string& state) override {
        (void)taskId;
        (void)packageName;
        rollbackPackage();
        error_.clear();
        BlobReader in { state.data(), state.size(), 0 };
        char magic[4] = {};
        uint8_t fileOpen = 0;
        std::string directory;
        std::string filePath;
        uint64_t expectedFile = 0;
        uint64_t writtenFile = 0;
        uint64_t expected = 0;
        uint64_t installed = 0;
        if (!in.raw(magic, sizeof(magic)) ||
            std::memcmp(magic, "PCB1", sizeof(magic)) != 0 ||
            !in.u8(fileOpen) || !in.str(directory) || !in.str(filePath) ||
            !in.u64(expectedFile) || !in.u64(writtenFile) ||
            !in.u64(expected) || !in.u64(installed) || !in.done() ||
            fileOpen > 1 || writtenFile > expectedFile) {
            return true;
        }
        if (!filePath.empty() && unlink(filePath.c_str()) != 0 &&
            errno != ENOENT) {
            error_ = std::string("Unable to remove partial PC installation file: ") +
                     std::strerror(errno);
            return false;
        }
        return true;
    }

    uint64_t installedBytes() const override { return installed_; }
    uint64_t expectedBytes() const override { return expected_; }
    const std::string& error() const override { return error_; }
    uint64_t freeSpaceBytes() const override {
        struct statvfs vfs {};
        const std::string probe = directory_.empty() ? root_ : directory_;
        if (probe.empty() || statvfs(probe.c_str(), &vfs) != 0)
            return 0;
        return static_cast<uint64_t>(vfs.f_bavail) *
               static_cast<uint64_t>(vfs.f_frsize);
    }

private:
    bool benchmarkMode_ = false;
    std::vector<std::string> benchmarkFiles_;
    void cleanBenchmarkFiles() {
        if (file_) { std::fclose(file_); file_ = nullptr; }
        for (const auto& path : benchmarkFiles_) unlink(path.c_str());
        benchmarkFiles_.clear();
        if (!directory_.empty()) rmdir(directory_.c_str());
    }
    std::string root_;
    std::string directory_;
    std::string filePath_;
    std::string error_;
    FILE* file_ = nullptr;
    uint64_t expectedFile_ = 0;
    uint64_t writtenFile_ = 0;
    uint64_t expected_ = 0;
    uint64_t installed_ = 0;
    uint64_t packageApplicationId_ = 0;
    bool active_ = false;
};

} // namespace

std::unique_ptr<InstallBackend> createInstallBackend(
    const std::string& workingRoot, InstallStorageTarget target) {
    // The PC backend writes NCAs to disk; the storage target is a Switch-only
    // (ncm) concern, so it is accepted for signature parity and ignored.
    (void)target;
    return std::make_unique<PcInstallBackend>(workingRoot);
}

bool inspectInstalledTitleFootprint(const std::string& workingRoot,
                                    uint64_t applicationId,
                                    TitleStorageFootprint& out,
                                    std::string& error) {
    out = TitleStorageFootprint {};
    error.clear();
    if (applicationId == 0) {
        error = "Invalid application ID.";
        return false;
    }
    if (workingRoot.empty())
        return true;

    std::FILE* f = std::fopen(simTitlePath(workingRoot, applicationId).c_str(), "rb");
    if (!f)
        return true;

    out.found = true;
    out.metaRecordCount = 1;
    out.hasSdContent = true;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        char* eq = std::strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char* val = eq + 1;
        if (std::strcmp(line, "total_bytes") == 0)
            out.totalBytes = std::strtoull(val, nullptr, 10);
        else if (std::strcmp(line, "control_bytes") == 0)
            out.controlBytes = std::strtoull(val, nullptr, 10);
        else if (std::strcmp(line, "content_count") == 0)
            out.contentCount = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        else if (std::strcmp(line, "meta_count") == 0)
            out.metaRecordCount = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
        else if (std::strcmp(line, "sd") == 0)
            out.hasSdContent = std::atoi(val) != 0;
        else if (std::strcmp(line, "nand") == 0)
            out.hasNandContent = std::atoi(val) != 0;
    }
    std::fclose(f);
    out.reclaimableBytes = out.totalBytes;
    return true;
}

bool removeTitleContentPreservingSaves(const std::string& workingRoot,
                                       uint64_t applicationId,
                                       uint64_t* freedBytes,
                                       std::string& error) {
    if (freedBytes)
        *freedBytes = 0;
    error.clear();
    if (applicationId == 0) {
        error = "Invalid application ID.";
        return false;
    }
    TitleStorageFootprint footprint;
    if (!inspectInstalledTitleFootprint(workingRoot, applicationId, footprint, error))
        return false;
    if (!footprint.found)
        return true;

    const std::string path = simTitlePath(workingRoot, applicationId);
    if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        error = "Unable to remove simulated title record.";
        return false;
    }
    if (freedBytes)
        *freedBytes = footprint.totalBytes;
    return true;
}

} // namespace pipensx::install

#endif
