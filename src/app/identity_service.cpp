#include "identity_service.hpp"

extern "C" {
#include "../core/ed25519.h"
#include "../core/sha256.h"
#include "../core/util.h"
}

#include <borealis/extern/nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace pipensx {
namespace {

using Json = nlohmann::json;

constexpr int kIdentitySchemaVersion = 1;
constexpr const char* kDefaultAuthor = "Player";

std::string bytesToHexLower(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[data[i] >> 4];
        out[i * 2 + 1] = kHex[data[i] & 0x0fu];
    }
    return out;
}

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool decodeLowerHexFixed(const std::string& hex, uint8_t* out, size_t outLen) {
    if (hex.size() != outLen * 2)
        return false;
    for (size_t i = 0; i < outLen; ++i) {
        int hi = hexNibble(hex[i * 2]);
        int lo = hexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string trimAsciiSpace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() &&
           (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
        ++start;
    size_t end = s.size();
    while (end > start &&
           (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
        --end;
    return s.substr(start, end - start);
}

std::string upperAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

std::string formatIsoUtc(time_t t) {
    struct tm utc{};
    gmtime_r(&t, &utc);
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec);
    return buf;
}

bool validUtf8CodePointCount(const std::string& s, size_t minCp, size_t maxCp,
                             bool allowNewline) {
    size_t cp = 0;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            if (c == 0x7f || (c < 0x20 && !(allowNewline && c == '\n')))
                return false;
            ++i;
        } else if ((c & 0xe0) == 0xc0) {
            if (i + 1 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xc0) != 0x80) return false;
            i += 2;
        } else if ((c & 0xf0) == 0xe0) {
            if (i + 2 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xc0) != 0x80 ||
                (static_cast<unsigned char>(s[i + 2]) & 0xc0) != 0x80)
                return false;
            i += 3;
        } else if ((c & 0xf8) == 0xf0) {
            if (i + 3 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xc0) != 0x80 ||
                (static_cast<unsigned char>(s[i + 2]) & 0xc0) != 0x80 ||
                (static_cast<unsigned char>(s[i + 3]) & 0xc0) != 0x80)
                return false;
            i += 4;
        } else {
            return false;
        }
        ++cp;
    }
    return cp >= minCp && cp <= maxCp;
}

bool makeParentDirectories(const std::string& filePath) {
    const size_t slash = filePath.find_last_of('/');
    if (slash == std::string::npos || slash == 0)
        return true;
    const std::string dir = filePath.substr(0, slash);
    std::string current;
    size_t start = 0;
    if (dir.rfind("sdmc:/", 0) == 0) {
        current = "sdmc:";
        start = 5;
    }
    for (size_t i = start; i <= dir.size(); ++i) {
        if (i != dir.size() && dir[i] != '/')
            continue;
        current = dir.substr(0, i);
        if (current.empty() || current == "sdmc:")
            continue;
        if (mkdir(current.c_str(), 0755) != 0 && errno != EEXIST)
            return false;
    }
    return true;
}

bool atomicWriteFile(const std::string& path, const std::string& content,
                     std::string& error) {
    makeParentDirectories(path);
    const std::string temporary = path + ".tmp";
    {
        FILE* fp = std::fopen(temporary.c_str(), "wb");
        if (!fp) {
            error = "Unable to create identity file.";
            return false;
        }
        const bool writeOk =
            content.empty() ||
            std::fwrite(content.data(), 1, content.size(), fp) == content.size();
        const bool flushOk = writeOk && (std::fflush(fp) == 0);
        if (flushOk) {
            const int fd = fileno(fp);
            if (fd >= 0) {
                (void)fsync(fd);
            }
        }
        const bool closeOk = (std::fclose(fp) == 0);
        if (!flushOk || !closeOk) {
            unlink(temporary.c_str());
            error = "Unable to write identity file.";
            return false;
        }
    }
#ifndef __SWITCH__
    (void)chmod(temporary.c_str(), 0600);
#endif
    if (rename(temporary.c_str(), path.c_str()) == 0)
        return true;

    const int renameError = errno;
    if ((unlink(path.c_str()) == 0 || errno == ENOENT) &&
        rename(temporary.c_str(), path.c_str()) == 0) {
        return true;
    }
    const int finalError = errno;
    unlink(temporary.c_str());
    error = std::string("Unable to replace identity file: ") +
            std::strerror(finalError ? finalError : renameError);
    return false;
}

void wipeBuffer(void* p, size_t n) {
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--)
        *v++ = 0;
}

} // namespace

IdentityService::IdentityService(std::string rootPath)
    : path_(std::move(rootPath) + "/identity.json") {}

IdentityService::~IdentityService() {
    wipeBuffer(seed_.data(), seed_.size());
}

bool IdentityService::load(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool fileMissing = false;
    return loadLocked(fileMissing, error);
}

bool IdentityService::loadLocked(bool& fileMissing, std::string& error) {
    error.clear();
    fileMissing = false;
    loadAttempted_ = true;

    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        if (errno == ENOENT) {
            fileMissing = true;
            hasIdentity_ = false;
            return true;
        }
        error = std::string("Unable to open identity file: ") + std::strerror(errno);
        return false;
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        error = "Unable to read identity file.";
        return false;
    }

    const Json root = Json::parse(buffer.str(), nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Identity file is not valid JSON.";
        return false;
    }
    if (!root.contains("schema_version") || !root["schema_version"].is_number_integer() ||
        root["schema_version"].get<int>() != kIdentitySchemaVersion) {
        error = "Unsupported identity schema version.";
        return false;
    }
    if (!root.contains("seed") || !root["seed"].is_string() ||
        !root.contains("pubkey") || !root["pubkey"].is_string()) {
        error = "Identity file is missing key material.";
        return false;
    }

    std::array<uint8_t, 32> seed{};
    std::array<uint8_t, 32> storedPub{};
    if (!decodeLowerHexFixed(root["seed"].get<std::string>(), seed.data(), seed.size()) ||
        !decodeLowerHexFixed(root["pubkey"].get<std::string>(), storedPub.data(), storedPub.size())) {
        wipeBuffer(seed.data(), seed.size());
        error = "Identity file has malformed hex keys.";
        return false;
    }

    std::array<uint8_t, 32> derivedPub{};
    ed25519_public_key(derivedPub.data(), seed.data());
    if (derivedPub != storedPub) {
        wipeBuffer(seed.data(), seed.size());
        error = "Identity public key does not match seed.";
        return false;
    }

    seed_ = seed;
    wipeBuffer(seed.data(), seed.size());
    pubkey_ = derivedPub;
    pubkeyHex_ = bytesToHexLower(pubkey_.data(), pubkey_.size());
    if (root.contains("author") && root["author"].is_string()) {
        const std::string parsedAuthor = trimAsciiSpace(root["author"].get<std::string>());
        if (validUtf8CodePointCount(parsedAuthor, 1, 32, false))
            author_ = parsedAuthor;
    }
    if (root.contains("created_at") && root["created_at"].is_string()) {
        createdAt_ = root["created_at"].get<std::string>();
    }
    hasIdentity_ = true;
    return true;
}

bool IdentityService::generateAndSaveLocked(std::string& error) {
    error.clear();
    std::array<uint8_t, 32> seed{};
    if (!crypto_random_bytes(seed.data(), seed.size())) {
        error = "CSPRNG failure while generating Ed25519 identity.";
        return false;
    }

    std::array<uint8_t, 32> pk{};
    ed25519_public_key(pk.data(), seed.data());

    const std::string oldPubHex = pubkeyHex_;
    const std::string oldCreated = createdAt_;
    std::array<uint8_t, 32> oldSeed = seed_;
    const std::array<uint8_t, 32> oldPub = pubkey_;
    const bool oldHas = hasIdentity_;

    seed_ = seed;
    wipeBuffer(seed.data(), seed.size());
    pubkey_ = pk;
    pubkeyHex_ = bytesToHexLower(pk.data(), pk.size());
    if (author_.empty())
        author_ = kDefaultAuthor;
    createdAt_ = formatIsoUtc(std::time(nullptr));
    hasIdentity_ = true;

    if (!saveLocked(error)) {
        wipeBuffer(seed_.data(), seed_.size());
        seed_ = oldSeed;
        wipeBuffer(oldSeed.data(), oldSeed.size());
        pubkey_ = oldPub;
        pubkeyHex_ = oldPubHex;
        createdAt_ = oldCreated;
        hasIdentity_ = oldHas;
        return false;
    }
    wipeBuffer(oldSeed.data(), oldSeed.size());
    return true;
}

bool IdentityService::saveLocked(std::string& error) const {
    Json root = Json::object();
    root["schema_version"] = kIdentitySchemaVersion;
    root["pubkey"] = pubkeyHex_;
    root["seed"] = bytesToHexLower(seed_.data(), seed_.size());
    root["author"] = author_;
    root["created_at"] = createdAt_;
    std::string serialized = root.dump(2) + "\n";
    const bool ok = atomicWriteFile(path_, serialized, error);
    wipeBuffer(serialized.data(), serialized.size());
    return ok;
}

bool IdentityService::ensureLoadedOrGenerate(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (hasIdentity_)
        return true;
    if (!loadAttempted_) {
        bool fileMissing = false;
        if (!loadLocked(fileMissing, error))
            return false;
        if (hasIdentity_)
            return true;
    }
    return generateAndSaveLocked(error);
}

bool IdentityService::hasIdentity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasIdentity_;
}

std::string IdentityService::pubkey() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pubkeyHex_;
}

std::string IdentityService::author() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return author_;
}

std::string IdentityService::createdAt() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return createdAt_;
}

bool IdentityService::setAuthor(const std::string& author, std::string& error) {
    error.clear();
    const std::string trimmed = trimAsciiSpace(author);
    if (!validUtf8CodePointCount(trimmed, 1, 32, false)) {
        error = "Author name must be 1 to 32 UTF-8 characters with no control characters.";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string previous = author_;
    author_ = trimmed;
    if (hasIdentity_ && !saveLocked(error)) {
        author_ = previous;
        return false;
    }
    return true;
}

int64_t IdentityService::clockOffsetSec() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clockOffsetSec_;
}

void IdentityService::setClockOffsetSec(int64_t offsetSec) {
    std::lock_guard<std::mutex> lock(mutex_);
    clockOffsetSec_ = offsetSec;
}

bool IdentityService::signRequest(const std::string& method,
                                  const std::string& path,
                                  const std::string& rawBody,
                                  SignedHeaders& outHeaders,
                                  std::string& error,
                                  int64_t nowOverride) {
    std::lock_guard<std::mutex> lock(mutex_);
    error.clear();
    if (!hasIdentity_) {
        if (!loadAttempted_) {
            bool fileMissing = false;
            if (!loadLocked(fileMissing, error))
                return false;
        }
        if (!hasIdentity_ && !generateAndSaveLocked(error))
            return false;
    }

    const int64_t baseNow = (nowOverride > 0)
        ? nowOverride
        : static_cast<int64_t>(std::time(nullptr));
    int64_t ts = baseNow + clockOffsetSec_;
    if (ts < 0)
        ts = 0;

    uint8_t bodyHash[32];
    sha256(rawBody.data(), rawBody.size(), bodyHash);
    const std::string bodyHashHex = bytesToHexLower(bodyHash, sizeof(bodyHash));

    const std::string tsStr = std::to_string(ts);
    const std::string canonical = upperAscii(method) + "\n" + path + "\n" +
                                  tsStr + "\n" + bodyHashHex;

    uint8_t sig[64];
    ed25519_sign(sig,
                 reinterpret_cast<const uint8_t*>(canonical.data()),
                 canonical.size(),
                 pubkey_.data(),
                 seed_.data());

    outHeaders.pubkey = pubkeyHex_;
    outHeaders.timestamp = tsStr;
    outHeaders.signature = bytesToHexLower(sig, sizeof(sig));
    return true;
}

} // namespace pipensx
