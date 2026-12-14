#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace pipensx {

// Compact, bounds-checked little-endian binary stream helpers for local cache
// snapshots (catalog / metadata index). Uses a 256 KiB stdio buffer to keep
// Switch SD card IPC calls minimal and avoids large intermediate RAM buffers.
class BinaryWriter {
public:
    explicit BinaryWriter(std::string finalPath)
        : finalPath_(std::move(finalPath)),
          tmpPath_(finalPath_ + ".tmp"),
          ioBuf_(256 * 1024) {
        fp_ = std::fopen(tmpPath_.c_str(), "wb");
        if (fp_) {
            std::setvbuf(fp_, ioBuf_.data(), _IOFBF, ioBuf_.size());
        } else {
            ok_ = false;
        }
    }

    ~BinaryWriter() {
        if (fp_) {
            std::fclose(fp_);
            fp_ = nullptr;
            std::remove(tmpPath_.c_str());
        }
    }

    BinaryWriter(const BinaryWriter&) = delete;
    BinaryWriter& operator=(const BinaryWriter&) = delete;

    bool ok() const { return ok_ && fp_ != nullptr; }

    void writeRaw(const void* data, size_t len) {
        if (!ok_ || !fp_ || len == 0)
            return;
        if (std::fwrite(data, 1, len, fp_) != len)
            ok_ = false;
    }

    template <typename T>
    void writePod(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        writeRaw(&v, sizeof(T));
    }

    void writeBool(bool v) { writePod<uint8_t>(v ? 1u : 0u); }

    void writeStr(const std::string& s) {
        if (s.size() > 0x7FFFFFFFu) {
            ok_ = false;
            return;
        }
        writePod<uint32_t>(static_cast<uint32_t>(s.size()));
        writeRaw(s.data(), s.size());
    }

    void writeBytes(const std::vector<uint8_t>& b) {
        if (b.size() > 0x7FFFFFFFu) {
            ok_ = false;
            return;
        }
        writePod<uint32_t>(static_cast<uint32_t>(b.size()));
        writeRaw(b.data(), b.size());
    }

    void writeStrVec(const std::vector<std::string>& vec) {
        if (vec.size() > 0x7FFFFFFFu) {
            ok_ = false;
            return;
        }
        writePod<uint32_t>(static_cast<uint32_t>(vec.size()));
        for (const auto& s : vec)
            writeStr(s);
    }

    bool commit() {
        if (!fp_)
            return false;
        const bool flushOk = (std::fflush(fp_) == 0);
        const bool closeOk = (std::fclose(fp_) == 0);
        fp_ = nullptr;
        if (!ok_ || !flushOk || !closeOk) {
            std::remove(tmpPath_.c_str());
            return false;
        }
        if (std::rename(tmpPath_.c_str(), finalPath_.c_str()) != 0) {
            // Switch FAT32 rejects rename() over an existing destination.
            ::unlink(finalPath_.c_str());
            if (std::rename(tmpPath_.c_str(), finalPath_.c_str()) != 0) {
                std::remove(tmpPath_.c_str());
                return false;
            }
        }
        return true;
    }

private:
    std::string finalPath_;
    std::string tmpPath_;
    std::vector<char> ioBuf_;
    FILE* fp_ = nullptr;
    bool ok_ = true;
};

class BinaryReader {
public:
    explicit BinaryReader(const std::string& path)
        : ioBuf_(256 * 1024) {
        fp_ = std::fopen(path.c_str(), "rb");
        if (fp_) {
            std::setvbuf(fp_, ioBuf_.data(), _IOFBF, ioBuf_.size());
        } else {
            ok_ = false;
        }
    }

    ~BinaryReader() {
        if (fp_) {
            std::fclose(fp_);
            fp_ = nullptr;
        }
    }

    BinaryReader(const BinaryReader&) = delete;
    BinaryReader& operator=(const BinaryReader&) = delete;

    bool ok() const { return ok_ && fp_ != nullptr; }

    bool readRaw(void* dst, size_t len) {
        if (!ok_ || !fp_)
            return false;
        if (len == 0)
            return true;
        if (std::fread(dst, 1, len, fp_) != len) {
            ok_ = false;
            return false;
        }
        return true;
    }

    template <typename T>
    bool readPod(T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        return readRaw(&v, sizeof(T));
    }

    bool readBool(bool& v) {
        uint8_t b = 0;
        if (!readPod(b) || b > 1u) {
            ok_ = false;
            return false;
        }
        v = (b != 0);
        return true;
    }

    bool readStr(std::string& out, uint32_t maxLen = 4u * 1024u * 1024u) {
        uint32_t len = 0;
        if (!readPod(len) || len > maxLen) {
            ok_ = false;
            return false;
        }
        out.resize(len);
        if (len > 0 && !readRaw(out.data(), len)) {
            out.clear();
            return false;
        }
        return true;
    }

    bool readBytes(std::vector<uint8_t>& out,
                   uint32_t maxLen = 8u * 1024u * 1024u) {
        uint32_t len = 0;
        if (!readPod(len) || len > maxLen) {
            ok_ = false;
            return false;
        }
        out.resize(len);
        if (len > 0 && !readRaw(out.data(), len)) {
            out.clear();
            return false;
        }
        return true;
    }

    bool readStrVec(std::vector<std::string>& out,
                    uint32_t maxCount = 65536u,
                    uint32_t maxItemLen = 1024u * 1024u) {
        uint32_t count = 0;
        if (!readPod(count) || count > maxCount) {
            ok_ = false;
            return false;
        }
        out.clear();
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            std::string item;
            if (!readStr(item, maxItemLen))
                return false;
            out.push_back(std::move(item));
        }
        return true;
    }

    bool verifyEof() {
        if (!ok_ || !fp_)
            return false;
        uint8_t extra = 0;
        if (std::fread(&extra, 1, 1, fp_) != 0) {
            ok_ = false;
            return false;
        }
        return std::feof(fp_) != 0;
    }

private:
    std::vector<char> ioBuf_;
    FILE* fp_ = nullptr;
    bool ok_ = true;
};

} // namespace pipensx
