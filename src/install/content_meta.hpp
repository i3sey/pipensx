#pragma once

// CNMT meta-record assembly shared by the Switch install backend and the PC
// test suite. install_backend_switch.cpp is __SWITCH__-only, so the pure
// byte-level logic lives here to stay unit-testable on the PC.

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <limits>
#include <string>
#include <vector>

namespace pipensx::install {

// libnx NcmContentMetaType values as they appear in a packaged CNMT header
// (switch/services/ncm_types.h). Only Application and Patch metas carry
// required_system_version at extended-header offset 8.
enum : uint8_t {
    kMetaTypeApplication = 0x80,
    kMetaTypePatch = 0x81,
    kMetaTypeAddOnContent = 0x82,
};

// NS application records retain every base/patch/DLC key. Replace all versions
// of the incoming id+type, preserving unrelated keys and their storage IDs.
// Record has the NsExtContentStorageMetaKey layout; a PC fixture uses the same
// fields without requiring libnx headers.
template <typename Record>
inline void replaceApplicationRecordMeta(std::vector<Record>& records,
                                         Record incoming) {
    records.erase(std::remove_if(records.begin(), records.end(),
        [&](const Record& existing) {
            return existing.meta_key.id == incoming.meta_key.id &&
                   existing.meta_key.type == incoming.meta_key.type;
        }), records.end());
    records.push_back(incoming);
}

// Enumerate the complete record rather than trusting a separate count as a
// buffer capacity. Leave the caller's snapshot untouched on any read failure.
template <typename Record, typename Reader>
inline bool loadApplicationRecordPages(std::vector<Record>& records,
                                       Reader readPage) {
    constexpr size_t pageSize = 64;
    constexpr size_t maxRecords = 4096;
    std::vector<Record> snapshot;
    std::vector<Record> page(pageSize);
    for (;;) {
        size_t written = 0;
        if (!readPage(snapshot.size(), page, written) || written > page.size() ||
            written > maxRecords - snapshot.size())
            return false;
        snapshot.insert(snapshot.end(), page.begin(), page.begin() + written);
        if (written < page.size()) {
            records.swap(snapshot);
            return true;
        }
    }
}

// Remove entries matching shouldRemove from an NS application record after
// enumerating all pages. Skips delete+push when nothing changed, and restores
// the original snapshot if pushing the filtered record fails.
template <typename Record, typename Reader, typename Predicate,
          typename Deleter, typename Pusher>
inline bool pruneApplicationRecordMeta(Reader readPage,
                                       Predicate shouldRemove,
                                       Deleter deleteRecord,
                                       Pusher pushRecord,
                                       bool* changed = nullptr,
                                       bool* restored = nullptr) {
    if (changed)
        *changed = false;
    if (restored)
        *restored = false;
    std::vector<Record> original;
    if (!loadApplicationRecordPages(original, readPage))
        return false;
    if (original.empty())
        return true;
    std::vector<Record> filtered = original;
    const auto newEnd = std::remove_if(
        filtered.begin(), filtered.end(), shouldRemove);
    if (newEnd == filtered.end())
        return true;
    filtered.erase(newEnd, filtered.end());
    if (!deleteRecord())
        return false;
    if (!filtered.empty() && !pushRecord(filtered)) {
        const bool restoreOk = pushRecord(original);
        if (restored)
            *restored = restoreOk;
        return false;
    }
    if (changed)
        *changed = true;
    return true;
}

// Zeroes required_system_version (u32 at offset 8 of the extended header,
// right after the u64 id) in an Application/Patch meta and returns the
// original value. HOS gates title launch on this field as stored in the
// content meta database, so a title stamped for newer firmware refuses to
// launch with an "update required" nag even though its NCAs installed
// byte-identically; Awoo and Tinfoil zero the same field at install. The NCA
// payloads on storage stay untouched — only the db meta record is patched.
// Other meta types and headers shorter than 12 bytes pass through (returns 0).
inline uint32_t patchRequiredSystemVersion(uint8_t* extendedHeader,
                                           uint16_t extendedHeaderSize,
                                           uint8_t metaType) {
    if ((metaType != kMetaTypeApplication && metaType != kMetaTypePatch) ||
        extendedHeaderSize < sizeof(uint64_t) + sizeof(uint32_t)) {
        return 0;
    }
    uint32_t original = 0;
    std::memcpy(&original, extendedHeader + sizeof(uint64_t),
                sizeof(original));
    std::memset(extendedHeader + sizeof(uint64_t), 0, sizeof(original));
    return original;
}

// libnx Result layout (switch/result.h).
constexpr uint32_t kFsResultModule = 2u;
// ams::fs::RomNcaHeaderSignature1VerificationFailed (fs_results.hpp).
constexpr uint32_t kFsRomNcaHeaderSignature1VerificationFailed = 4058u;

// FSP IPC path buffers must be zero-filled to FS_MAX_PATH; libnx does not
// always pad shorter paths (see vendor/libnx-ext/libnx-ipcext/ncm-ext.c).
constexpr size_t kFspPathCapacity = 768u;

inline uint32_t resultModule(uint32_t result) {
    return result & 0x1FFu;
}

inline uint32_t resultDescription(uint32_t result) {
    return (result >> 9) & 0x1FFFu;
}

inline void copyFspPath(char* out, size_t outSize, const char* path) {
    if (!out || outSize == 0)
        return;
    std::memset(out, 0, outSize);
    if (path)
        std::strncpy(out, path, outSize - 1);
}

inline bool isRomNcaHeaderSignature1VerificationFailed(uint32_t result) {
    return resultModule(result) == kFsResultModule &&
           resultDescription(result) ==
               kFsRomNcaHeaderSignature1VerificationFailed;
}

// Formats the user-facing CNMT mount failure. Returns bytes written, or 0 if
// the buffer is too small.
inline size_t formatCnmtOpenError(char* out, size_t outSize, uint32_t result) {
    if (!out || outSize == 0)
        return 0;
    if (isRomNcaHeaderSignature1VerificationFailed(result)) {
        return static_cast<size_t>(std::snprintf(
            out, outSize,
            "Unable to open CNMT NCA (NCA header signature verification "
            "failed, 0x%08x).",
            result));
    }
    return static_cast<size_t>(std::snprintf(
        out, outSize, "Unable to open CNMT NCA (0x%08x).", result));
}

inline bool hasAsciiSuffixCaseInsensitive(const std::string& name,
                                          const char* suffix) {
    const size_t suffixLen = std::strlen(suffix);
    if (name.size() < suffixLen)
        return false;
    const size_t offset = name.size() - suffixLen;
    for (size_t i = 0; i < suffixLen; ++i) {
        const unsigned char a = static_cast<unsigned char>(name[offset + i]);
        const unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (std::tolower(a) != std::tolower(b))
            return false;
    }
    return true;
}

// Parses a 32-hex-digit NCA content ID from a PFS0 entry name. Strips any
// leading directory prefix and matches .cnmt.nca / .nca case-insensitively so
// community-repacked NSPs with uppercase extensions or folder prefixes are not
// silently ignored as non-NCA entries.
inline bool parseNcaContentId(const std::string& name,
                              uint8_t outId[16],
                              bool& isMeta) {
    isMeta = false;
    const size_t slash = name.find_last_of("/\\");
    std::string base = slash == std::string::npos ? name : name.substr(slash + 1);
    if (hasAsciiSuffixCaseInsensitive(base, ".cnmt.nca")) {
        base.resize(base.size() - 9);
        isMeta = true;
    } else if (hasAsciiSuffixCaseInsensitive(base, ".nca")) {
        base.resize(base.size() - 4);
    } else {
        return false;
    }
    if (base.size() != 32)
        return false;
    auto hexDigit = [](char c, uint8_t& nibble) -> bool {
        if (c >= '0' && c <= '9') { nibble = static_cast<uint8_t>(c - '0'); return true; }
        if (c >= 'a' && c <= 'f') { nibble = static_cast<uint8_t>(c - 'a' + 10); return true; }
        if (c >= 'A' && c <= 'F') { nibble = static_cast<uint8_t>(c - 'A' + 10); return true; }
        return false;
    };
    for (size_t i = 0; i < 16; ++i) {
        uint8_t hi = 0, lo = 0;
        if (!hexDigit(base[i * 2], hi) || !hexDigit(base[i * 2 + 1], lo))
            return false;
        outId[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

enum class CnmtContentStatus {
    OkStreamed,
    OkAlreadyInstalled,
    Missing,
    SizeMismatch,
};

struct CnmtContentCheck {
    CnmtContentStatus status = CnmtContentStatus::Missing;
    uint64_t expectedSize = 0;
    uint64_t actualSize = 0;
};

// Validates one CNMT-referenced NCA against streamed non-meta contents first,
// then against already-installed NCM storage (for shared/pre-installed NCAs in
// multi-package DLC/repack sets).
template <typename ContentRange, typename StorageLookup>
inline CnmtContentCheck verifyCnmtContentEntry(
    const uint8_t expectedId[16],
    uint64_t expectedSize,
    const ContentRange& streamedContents,
    StorageLookup lookupInstalledSize) {
    CnmtContentCheck result;
    result.expectedSize = expectedSize;
    for (const auto& content : streamedContents) {
        if (content.meta)
            continue;
        if (std::memcmp(content.id.c, expectedId, 16) == 0) {
            result.actualSize = content.size;
            result.status = (content.size == expectedSize)
                ? CnmtContentStatus::OkStreamed
                : CnmtContentStatus::SizeMismatch;
            return result;
        }
    }
    uint64_t storedSize = 0;
    if (lookupInstalledSize(expectedId, storedSize)) {
        result.actualSize = storedSize;
        result.status = (storedSize == expectedSize)
            ? CnmtContentStatus::OkAlreadyInstalled
            : CnmtContentStatus::SizeMismatch;
        return result;
    }
    result.status = CnmtContentStatus::Missing;
    return result;
}

// Validates CNMT content count (+1 for self meta fits in uint16_t) and
// optional Patch CNMT extended_data_size against the remaining CNMT bytes so a
// corrupt/malformed CNMT cannot wrap content_count or trigger a 4 GiB alloc.
inline bool validateCnmtInstallMetaBounds(size_t nonMetaContentCount,
                                          bool isPatch,
                                          uint32_t patchExtendedDataSize,
                                          uint64_t remainingBytes,
                                          std::string& error) {
    if (nonMetaContentCount >= std::numeric_limits<uint16_t>::max()) {
        error = "CNMT content count exceeds maximum.";
        return false;
    }
    if (isPatch && patchExtendedDataSize > remainingBytes) {
        error = "Patch CNMT extended data size exceeds file size.";
        return false;
    }
    return true;
}

} // namespace pipensx::install
