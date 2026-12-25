#include "install/content_meta.hpp"
#include "install/content_registration.hpp"
#include "install/hos_compat.hpp"
#include "install/ticket_rights.hpp"
#include "install_backend.hpp"

#ifdef __SWITCH__

extern "C" {
#include "../core/util.h"
}

#include <switch.h>
#include <switch-ipcext.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

namespace pipensx::install {
namespace {

// content_meta.hpp hardcodes the packaged meta type bytes; fail the build if
// they ever drift from libnx.
static_assert(static_cast<int>(kMetaTypeApplication) == NcmContentMetaType_Application &&
                  static_cast<int>(kMetaTypePatch) == NcmContentMetaType_Patch &&
                  static_cast<int>(kMetaTypeAddOnContent) == NcmContentMetaType_AddOnContent,
              "content_meta.hpp meta type constants drifted from libnx");

// PERF_PLAN 7.4: install target is selectable so NAND (eMMC) can be measured
// against the ~16 MB/s SD write ceiling. NcmContentStorage APIs act on the
// opened handle, so free-space and placeholder writes follow the target with
// no path changes; only the storage id, the record storage id, and the
// telemetry `target=` string differ.
NcmStorageId ncmStorageId(InstallStorageTarget target) {
    return target == InstallStorageTarget::Nand ? NcmStorageId_BuiltInUser
                                                : NcmStorageId_SdCard;
}

const char* targetName(InstallStorageTarget target) {
    return target == InstallStorageTarget::Nand ? "nand" : "sd";
}

bool parseContentId(const std::string& name, NcmContentId& id,
                    bool* isMeta = nullptr) {
    bool meta = false;
    if (!parseNcaContentId(name, id.c, meta))
        return false;
    if (isMeta)
        *isMeta = meta;
    return true;
}

bool containsContentId(const std::vector<NcmContentId>& ids,
                       const NcmContentId& id) {
    for (const auto& candidate : ids)
        if (std::memcmp(candidate.c, id.c, sizeof(id.c)) == 0)
            return true;
    return false;
}

std::string hexBytes(const uint8_t* data, size_t size) {
    static constexpr char Digits[] = "0123456789abcdef";
    std::string result(size * 2, '0');
    for (size_t i = 0; i < size; ++i) {
        result[i * 2] = Digits[data[i] >> 4];
        result[i * 2 + 1] = Digits[data[i] & 0x0f];
    }
    return result;
}

bool rightsIdInstalled(const uint8_t rightsId[16]) {
    auto matches = [&](const EsRightsId* ids, u32 count) {
        for (u32 i = 0; i < count; ++i) {
            if (std::memcmp(ids[i].fs_id.c, rightsId, 16) == 0)
                return true;
        }
        return false;
    };
    u32 commonCount = esCountCommonTicket();
    if (commonCount > 0) {
        std::vector<EsRightsId> ids(commonCount);
        u32 written = 0;
        if (R_SUCCEEDED(esListCommonTicket(
                &written, ids.data(), ids.size() * sizeof(EsRightsId))) &&
            matches(ids.data(), written))
            return true;
    }
    u32 personalizedCount = esCountPersonalizedTicket();
    if (personalizedCount > 0) {
        std::vector<EsRightsId> ids(personalizedCount);
        u32 written = 0;
        if (R_SUCCEEDED(esListPersonalizedTicket(
                &written, ids.data(), ids.size() * sizeof(EsRightsId))) &&
            matches(ids.data(), written))
            return true;
    }
    return false;
}

// F-B journal blob helpers: little-endian, length-prefixed.
void putU64(std::string& out, uint64_t value) {
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<char>((value >> (i * 8)) & 0xff));
}

void putRaw(std::string& out, const void* data, size_t size) {
    out.append(static_cast<const char*>(data), size);
}

void putStr(std::string& out, const std::string& value) {
    putU64(out, value.size());
    out.append(value);
}

void putBytes(std::string& out, const std::vector<uint8_t>& value) {
    putU64(out, value.size());
    out.append(reinterpret_cast<const char*>(value.data()), value.size());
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
        uint8_t bytes8[8];
        if (!raw(bytes8, sizeof(bytes8)))
            return false;
        value = 0;
        for (int i = 0; i < 8; ++i)
            value |= static_cast<uint64_t>(bytes8[i]) << (i * 8);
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
    bool bytes(std::vector<uint8_t>& value) {
        uint64_t count = 0;
        if (!u64(count) || size - pos < count)
            return false;
        const auto* begin = reinterpret_cast<const uint8_t*>(data + pos);
        value.assign(begin, begin + static_cast<size_t>(count));
        pos += static_cast<size_t>(count);
        return true;
    }
    bool done() const { return pos == size; }
};

uint64_t baseApplicationId(uint64_t id, NcmContentMetaType type) {
    if (type == NcmContentMetaType_Patch)
        return id ^ 0x800;
    if (type == NcmContentMetaType_AddOnContent)
        return (id ^ 0x1000) & ~0xFFFULL;
    return id;
}

std::string resultError(const char* message, Result rc) {
    char text[160];
    std::snprintf(text, sizeof(text), "%s (0x%08x).", message, rc);
    return text;
}

struct NcmStoragePair {
    NcmStorageId id {};
    NcmContentStorage storage {};
    NcmContentMetaDatabase database {};
    bool storageOpen = false;
    bool dbOpen = false;

    ~NcmStoragePair() { close(); }

    bool open(NcmStorageId targetId, std::string& error) {
        close();
        id = targetId;
        Result rc = ncmOpenContentStorage(&storage, targetId);
        if (R_FAILED(rc)) {
            error = resultError("Unable to open content storage", rc);
            return false;
        }
        storageOpen = true;
        rc = ncmOpenContentMetaDatabase(&database, targetId);
        if (R_FAILED(rc)) {
            ncmContentStorageClose(&storage);
            storageOpen = false;
            error = resultError("Unable to open content meta database", rc);
            return false;
        }
        dbOpen = true;
        return true;
    }

    void close() {
        if (dbOpen) {
            ncmContentMetaDatabaseClose(&database);
            dbOpen = false;
        }
        if (storageOpen) {
            ncmContentStorageClose(&storage);
            storageOpen = false;
        }
    }
};

bool listMetaContentInfos(NcmContentMetaDatabase& db,
                          const NcmContentMetaKey& key,
                          std::vector<NcmContentInfo>& out,
                          std::string& error) {
    out.clear();
    s32 start = 0;
    std::array<NcmContentInfo, 64> page {};
    for (;;) {
        s32 written = 0;
        const Result rc = ncmContentMetaDatabaseListContentInfo(
            &db, &written, page.data(), static_cast<s32>(page.size()),
            &key, start);
        if (R_FAILED(rc)) {
            error = resultError("Unable to list content metadata entries", rc);
            return false;
        }
        if (written <= 0)
            break;
        for (s32 i = 0; i < written; ++i)
            out.push_back(page[i]);
        start += written;
        if (written < static_cast<s32>(page.size()))
            break;
    }
    return true;
}

bool deleteOrphanedContents(NcmContentMetaDatabase& db,
                            NcmContentStorage& storage,
                            const std::vector<NcmContentId>& candidateIds,
                            uint64_t* deletedBytes,
                            std::string& error) {
    std::vector<NcmContentId> unique;
    unique.reserve(candidateIds.size());
    for (const auto& id : candidateIds) {
        if (!containsContentId(unique, id))
            unique.push_back(id);
    }
    size_t offset = 0;
    while (offset < unique.size()) {
        const s32 count = static_cast<s32>(
            std::min<size_t>(256, unique.size() - offset));
        std::array<bool, 256> orphaned {};
        const Result rc = ncmContentMetaDatabaseLookupOrphanContent(
            &db, orphaned.data(), unique.data() + offset, count);
        if (R_FAILED(rc)) {
            error = resultError("Unable to check orphaned content", rc);
            return false;
        }
        for (s32 i = 0; i < count; ++i) {
            if (!orphaned[i])
                continue;
            const NcmContentId& contentId = unique[offset + static_cast<size_t>(i)];
            s64 contentSize = 0;
            if (deletedBytes &&
                R_SUCCEEDED(ncmContentStorageGetSizeFromContentId(
                    &storage, &contentSize, &contentId)) &&
                contentSize > 0) {
                *deletedBytes += static_cast<uint64_t>(contentSize);
            }
            const Result delRc = ncmContentStorageDelete(&storage, &contentId);
            if (R_FAILED(delRc)) {
                log_msg("[install] cleanup warning: delete NCA failed rc=0x%08x\n",
                        delRc);
            }
        }
        offset += static_cast<size_t>(count);
    }
    return true;
}

struct Content {
    std::string name;
    NcmContentId id {};
    NcmPlaceHolderId placeholder {};
    uint64_t size = 0;
    uint64_t written = 0;
    uint64_t allocated = 0;
    bool existing = false;
    bool registered = false;
    bool meta = false;
};

struct ParsedMeta {
    NcmExtPackagedContentMetaHeader header {};
    std::vector<uint8_t> extendedHeader;
    std::vector<NcmPackagedContentInfo> contents;   // delta fragments removed
    std::vector<NcmContentMetaInfo> metaInfos;
    std::vector<NcmContentId> deltaIds;             // content ids we skip
    uint32_t extendedDataSize = 0;                  // patch delta history size
    // Original CNMT required_system_version, captured before it is zeroed
    // (see patchRequiredSystemVersion). Logged for "update required" triage.
    uint32_t requiredSystemVersion = 0;
};

Result flushContentPlaceholders(NcmContentStorage* storage) {
    if (!hosversionAtLeast(3, 0, 0))
        return 0;
    return ncmContentStorageFlushPlaceHolder(storage);
}

Result resolveCnmtNcaPath(NcmContentStorage* storage, const Content& content,
                          char path[FS_MAX_PATH]) {
    Result rc = flushContentPlaceholders(storage);
    if (R_FAILED(rc))
        return rc;
    if (content.existing || content.registered) {
        return ncmContentStorageGetPath(storage, path, FS_MAX_PATH,
                                        &content.id);
    }
    return ncmContentStorageGetPlaceHolderPath(storage, path, FS_MAX_PATH,
                                               &content.placeholder);
}

bool readPackagedMeta(const std::string& ncaPath, ParsedMeta& out,
                      std::string& error) {
    char fspPath[FS_MAX_PATH] {};
    copyFspPath(fspPath, sizeof(fspPath), ncaPath.c_str());
    FsFileSystem filesystem {};
    Result rc = fsOpenFileSystemWithId(&filesystem, 0,
        FsFileSystemType_ContentMeta, fspPath,
        FsContentAttributes_All);
    if (R_FAILED(rc)) {
        char text[128];
        formatCnmtOpenError(text, sizeof(text), rc);
        error = text;
        return false;
    }

    FsDir dir {};
    rc = fsFsOpenDirectory(&filesystem, "/",
                           FsDirOpenMode_ReadFiles, &dir);
    if (R_FAILED(rc)) {
        fsFsClose(&filesystem);
        error = "Unable to list CNMT filesystem.";
        return false;
    }
    FsDirectoryEntry entry {};
    s64 count = 0;
    std::string cnmtName;
    uint64_t cnmtSize = 0;
    while (R_SUCCEEDED(fsDirRead(&dir, &count, 1, &entry)) && count == 1) {
        std::string name = entry.name;
        if (hasAsciiSuffixCaseInsensitive(name, ".cnmt")) {
            cnmtName = "/" + name;
            cnmtSize = static_cast<uint64_t>(entry.file_size);
            break;
        }
    }
    fsDirClose(&dir);
    if (cnmtName.empty() || cnmtSize < sizeof(out.header) ||
        cnmtSize > 16 * 1024 * 1024) {
        fsFsClose(&filesystem);
        error = "CNMT file is missing or invalid.";
        return false;
    }

    FsFile file {};
    rc = fsFsOpenFile(&filesystem, cnmtName.c_str(), FsOpenMode_Read, &file);
    if (R_FAILED(rc)) {
        fsFsClose(&filesystem);
        error = "Unable to open CNMT file.";
        return false;
    }
    std::vector<uint8_t> data(cnmtSize);
    uint64_t read = 0;
    rc = fsFileRead(&file, 0, data.data(), data.size(),
                    FsReadOption_None, &read);
    fsFileClose(&file);
    fsFsClose(&filesystem);
    if (R_FAILED(rc) || read != data.size()) {
        error = "Unable to read CNMT file.";
        return false;
    }

    std::memcpy(&out.header, data.data(), sizeof(out.header));
    NcmContentMetaType type =
        static_cast<NcmContentMetaType>(out.header.type);
    if (type != NcmContentMetaType_Application &&
        type != NcmContentMetaType_Patch &&
        type != NcmContentMetaType_AddOnContent) {
        error = "Only games, updates and DLC are supported.";
        return false;
    }
    uint64_t required = sizeof(out.header) +
        out.header.extended_header_size +
        static_cast<uint64_t>(out.header.content_count) *
            sizeof(NcmPackagedContentInfo) +
        static_cast<uint64_t>(out.header.content_meta_count) *
            sizeof(NcmContentMetaInfo);
    if (required > data.size()) {
        error = "CNMT content table is truncated.";
        return false;
    }
    const uint8_t* cursor = data.data() + sizeof(out.header);
    out.extendedHeader.assign(cursor,
        cursor + out.header.extended_header_size);
    // Issue #60: HOS enforces required_system_version from the meta database
    // record, not from the NCA payloads. Zero it so a title stamped for
    // newer firmware still launches; the NCAs stay byte-identical.
    out.requiredSystemVersion = patchRequiredSystemVersion(
        out.extendedHeader.data(),
        out.header.extended_header_size,
        out.header.type);
    cursor += out.header.extended_header_size;
    std::vector<NcmPackagedContentInfo> packaged(out.header.content_count);
    std::memcpy(packaged.data(), cursor,
                packaged.size() * sizeof(NcmPackagedContentInfo));
    cursor += packaged.size() * sizeof(NcmPackagedContentInfo);
    out.metaInfos.resize(out.header.content_meta_count);
    std::memcpy(out.metaInfos.data(), cursor,
                out.metaInfos.size() * sizeof(NcmContentMetaInfo));

    // Update packages bundle delta fragments alongside the full NCAs. They are
    // not installed for a fresh, full install (matching Awoo/Tinfoil); keep
    // them out of the registered content and the stored meta, but remember
    // their ids so the streamed placeholders can be discarded.
    for (const auto& content : packaged) {
        if (content.info.content_type == NcmContentType_DeltaFragment)
            out.deltaIds.push_back(content.info.content_id);
        else if (content.info.content_type != NcmContentType_Meta)
            out.contents.push_back(content);
    }

    // A patch meta carries delta history as extended data after the records.
    // The installed meta reserves the same space (zero-filled) so ns accepts
    // it, even though we drop the deltas themselves.
    const bool isPatch = (type == NcmContentMetaType_Patch);
    uint32_t patchExtendedDataSize = 0;
    if (isPatch &&
        out.extendedHeader.size() >= sizeof(NcmPatchMetaExtendedHeader)) {
        NcmPatchMetaExtendedHeader patchHeader {};
        std::memcpy(&patchHeader, out.extendedHeader.data(),
                    sizeof(patchHeader));
        patchExtendedDataSize = patchHeader.extended_data_size;
    }
    const uint64_t remaining = data.size() - required;
    if (!validateCnmtInstallMetaBounds(out.contents.size(), isPatch,
                                       patchExtendedDataSize, remaining,
                                       error)) {
        return false;
    }
    out.extendedDataSize = patchExtendedDataSize;
    return true;
}

class SwitchInstallBackend final : public InstallBackend {
public:
    SwitchInstallBackend(std::string root, InstallStorageTarget target)
        : root_(std::move(root)),
          storageId_(ncmStorageId(target)),
          targetName_(targetName(target)) {}

    ~SwitchInstallBackend() override { rollbackPackage(); }
    bool setBenchmarkMode(bool enabled) override {
        if (active_) return false;
        benchmarkMode_ = enabled;
        return true;
    }

    void setNcaVerification(
        NcaVerifyMode mode,
        NcaVerifyWarnCallback onWarn = {},
        const NcaHeaderKey* headerKeyOverride = nullptr,
        const uint8_t* rsaModulusOverride = nullptr) override {
        verifyMode_ = mode;
        verifyWarnCallback_ = std::move(onWarn);
        if (headerKeyOverride) {
            headerKey_ = *headerKeyOverride;
            headerKeyLoaded_ = true;
            headerKeyOverrideSet_ = true;
        } else {
            headerKeyOverrideSet_ = false;
        }
        if (rsaModulusOverride) {
            std::memcpy(rsaModulusOverride_.data(), rsaModulusOverride, 256);
            rsaModulusOverrideSet_ = true;
        } else {
            rsaModulusOverrideSet_ = false;
        }
    }

    void setHosCompatibilityCheck(
        HosCompatWarnCallback onWarn,
        unsigned hosMajor = 0, unsigned hosMinor = 0, unsigned hosMicro = 0) override {
        hosWarnCallback_ = std::move(onWarn);
        hosOverrideMajor_ = hosMajor;
        hosOverrideMinor_ = hosMinor;
        hosOverrideMicro_ = hosMicro;
    }

    uint32_t observedRequiredSystemVersion() const override {
        return observedRequiredSystemVersion_;
    }

    uint8_t observedKeyGeneration() const override {
        return observedKeyGeneration_;
    }

    bool beginPackage(const std::string& taskId,
                      const std::string& packageName) override {
        rollbackPackage();
        error_.clear();
        observedRequiredSystemVersion_ = 0;
        observedKeyGeneration_ = 0;
        taskId_ = taskId;
        packageStartedMs_ = now_ms();
        Result rc = ncmOpenContentStorage(&storage_, storageId_);
        if (R_SUCCEEDED(rc))
            rc = ncmOpenContentMetaDatabase(&database_, storageId_);
        if (R_FAILED(rc)) {
            errorResult("Unable to open content storage", rc);
            closeServices();
            return false;
        }
        if (storageId_ == NcmStorageId_BuiltInUser) {
            s64 freeSpace = 0;
            const Result spaceRc =
                ncmContentStorageGetFreeSpaceSize(&storage_, &freeSpace);
            if (R_SUCCEEDED(spaceRc) && (freeSpace < 0 ||
                static_cast<uint64_t>(freeSpace) < kNandSafetyMarginBytes)) {
                error_ = "Not enough system memory (NAND). The system requires "
                         "at least 512 MB of free space to operate safely. "
                         "Please install to SD card.";
                closeServices();
                return false;
            }
        }
        active_ = true;
        packageName_ = packageName;
        log_msg("[install] package begin '%s'\n", packageName_.c_str());
        telemetry_log("ncm", taskId_.c_str(),
                      "event=package_begin target=%s", targetName_);
        return true;
    }

    bool beginFile(const std::string& name, uint64_t size) override {
        if (!active_ || current_) {
            error_ = "Invalid installer file state.";
            return false;
        }
        currentName_ = name;
        bool ticket = hasAsciiSuffixCaseInsensitive(name, ".tik");
        bool certificate = hasAsciiSuffixCaseInsensitive(name, ".cert");
        if (ticket || certificate) {
            auxiliary_.clear();
            auxiliaryExpected_ = size;
            auxiliaryKind_ = ticket ? ".tik" : ".cert";
            expected_ += size;
            return true;
        }
        NcmContentId id {};
        bool isMeta = false;
        if (!parseContentId(name, id, &isMeta)) {
            ignoredRemaining_ = size;
            return true;
        }
        contents_.push_back({});
        current_ = &contents_.back();
        current_->name = name;
        current_->id = id;
        current_->meta = isMeta;
        headerBufFilled_ = 0;
        headerChecked_ = false;
        resetFileTelemetry(now_ms());
        if (size == 0) {
            log_msg("[install] NCA begin '%s' size=pending id=%s meta=%d\n",
                    name.c_str(), hexBytes(id.c, sizeof(id.c)).c_str(),
                    current_->meta ? 1 : 0);
        } else {
            log_msg("[install] NCA begin '%s' size=%llu id=%s meta=%d\n",
                    name.c_str(), static_cast<unsigned long long>(size),
                    hexBytes(id.c, sizeof(id.c)).c_str(),
                    current_->meta ? 1 : 0);
        }
        return size == 0 || setFileSize(size);
    }

    bool setFileSize(uint64_t size) override {
        if (!current_ || current_->size != 0 || size == 0) {
            error_ = "Invalid NCA size.";
            return false;
        }
        uint64_t setupStartedUs = telemetry_enabled() ? now_us() : 0;
        current_->size = size;
        expected_ += size;
        log_msg("[install] NCA size resolved '%s' bytes=%llu\n",
                current_->name.c_str(),
                static_cast<unsigned long long>(size));
        bool exists = false;
        Result rc = ncmContentStorageHas(&storage_, &exists, &current_->id);
        if (R_FAILED(rc)) {
            errorResult("Unable to query installed content", rc);
            return false;
        }
        exists = exists && !benchmarkMode_;
        current_->existing = exists;
        if (!exists) {
            s64 freeSpace = 0;
            rc = ncmContentStorageGetFreeSpaceSize(&storage_, &freeSpace);
            if (R_FAILED(rc)) {
                errorResult("Unable to query free content space", rc);
                return false;
            }
            const uint64_t safetyMargin =
                storageId_ == NcmStorageId_BuiltInUser
                    ? kNandSafetyMarginBytes
                    : 0;
            // Every prior placeholder was already pre-allocated at its full
            // size by ncmContentStorageCreatePlaceHolder(), so freeSpace
            // already reflects all earlier placeholders.
            const uint64_t totalNeed =
                size > std::numeric_limits<uint64_t>::max() - safetyMargin
                    ? std::numeric_limits<uint64_t>::max()
                    : size + safetyMargin;
            if (freeSpace < 0 ||
                static_cast<uint64_t>(freeSpace) < totalNeed) {
                char required[32];
                char available[32];
                fmt_bytes(required, sizeof(required), totalNeed);
                fmt_bytes(available, sizeof(available),
                          freeSpace > 0 ? static_cast<uint64_t>(freeSpace) : 0);
                if (storageId_ == NcmStorageId_BuiltInUser) {
                    error_ = "Not enough system memory (NAND). The system requires "
                             "at least 512 MB of free space to operate safely (need " +
                             std::string(required) + ", free " + available +
                             "). Please install to SD card.";
                } else {
                    const char* where = "SD card";
                    error_ = std::string("Not enough ") + where + " space for " +
                             current_->name + ": need " + required + ", free " +
                             available + ".";
                }
                log_msg("[install] insufficient space name='%s' need=%llu "
                        "margin=%llu free=%lld\n",
                        current_->name.c_str(),
                        static_cast<unsigned long long>(size),
                        static_cast<unsigned long long>(safetyMargin),
                        static_cast<long long>(freeSpace));
                return false;
            }
            rc = ncmContentStorageGeneratePlaceHolderId(
                &storage_, &current_->placeholder);
            if (R_SUCCEEDED(rc))
                rc = ncmContentStorageCreatePlaceHolder(
                    &storage_, &current_->id, &current_->placeholder,
                    static_cast<s64>(size));
            if (R_FAILED(rc)) {
                placeholderErrorResult("Unable to create content placeholder",
                                       rc, 0, 0);
                return false;
            }
            current_->allocated = size;
        } else {
            current_->allocated = size;
        }
        sha256ContextCreate(&sha_);
        hashActive_ = true;
        if (setupStartedUs) {
            uint64_t setupUs = now_us() - setupStartedUs;
            telemetry_log("ncm", taskId_.c_str(),
                "event=file_setup target=%s bytes=%llu allocated=%llu "
                "existing=%d setup_us=%llu",
                targetName_, (unsigned long long)size,
                (unsigned long long)current_->allocated,
                current_->existing ? 1 : 0,
                (unsigned long long)setupUs);
        }
        return true;
    }

    bool writeFile(const uint8_t* data, size_t size) override {
        if (!active_)
            return false;
        if (!auxiliaryKind_.empty()) {
            if (auxiliary_.size() + size > auxiliaryExpected_) {
                error_ = "Auxiliary package file exceeds declared size.";
                return false;
            }
            auxiliary_.insert(auxiliary_.end(), data, data + size);
            installed_ += size;
            return true;
        }
        if (ignoredRemaining_) {
            if (size > ignoredRemaining_)
                return false;
            ignoredRemaining_ -= size;
            return true;
        }
        if (!current_ || current_->written + size > current_->size) {
            error_ = "NCA data exceeds declared size.";
            return false;
        }
        if (!headerChecked_ && current_->written == headerBufFilled_ &&
            headerBufFilled_ < kNcaHeaderVerifyBytes) {
            const size_t take = std::min(size,
                                         kNcaHeaderVerifyBytes - headerBufFilled_);
            std::memcpy(headerBuf_.data() + headerBufFilled_, data, take);
            headerBufFilled_ += take;
            if (headerBufFilled_ == kNcaHeaderVerifyBytes) {
                headerChecked_ = true;
                if (!checkBufferedNcaKeyGeneration())
                    return false;
                if (verifyMode_ != NcaVerifyMode::Off &&
                    !verifyOverrideApproved_ &&
                    !verifyBufferedNcaHeader())
                    return false;
            }
        }
        prepareFileTelemetry();
        bool track = telemetry_enabled();
        if (!current_->existing) {
            if (!stageAndWritePlaceHolder(current_->written, data, size))
                return false;
        }
        uint64_t shaStartedUs = track ? now_us() : 0;
        sha256ContextUpdate(&sha_, data, size);
        uint64_t shaUs = shaStartedUs ? now_us() - shaStartedUs : 0;
        current_->written += size;
        installed_ += size;
        if (!current_->existing && current_->written == current_->size) {
            if (!flushWriteStage())
                return false;
        }
        if (track) {
            telemetryWriteBytes_ += size;
            telemetryShaUs_ += shaUs;
            telemetryTotalWriteBytes_ += size;
            telemetryTotalShaUs_ += shaUs;
            if (current_->existing)
                telemetryTotalExistingBytes_ += size;
            emitFileTelemetry(now_ms(), false, false);
        }
        return true;
    }

    bool endFile() override {
        if (!active_)
            return false;
        if (!auxiliaryKind_.empty()) {
            if (auxiliary_.size() != auxiliaryExpected_) {
                error_ = "Auxiliary package file is truncated.";
                return false;
            }
            if (auxiliaryKind_ == ".tik")
                ticket_ = auxiliary_;
            else
                certificate_ = auxiliary_;
            auxiliary_.clear();
            auxiliaryKind_.clear();
            auxiliaryExpected_ = 0;
            currentName_.clear();
            return true;
        }
        if (ignoredRemaining_) {
            error_ = "Ignored package file is truncated.";
            return false;
        }
        if (!current_) {
            currentName_.clear();
            return true;
        }
        if (!flushWriteStage())
            return false;
        if (current_->written != current_->size) {
            error_ = "NCA file is truncated.";
            return false;
        }
        std::array<uint8_t, 32> digest {};
        uint64_t finishStartedUs = telemetry_enabled() ? now_us() : 0;
        if (!hashActive_) {
            error_ = "Unable to finalize NCA hash.";
            return false;
        }
        sha256ContextGetHash(&sha_, digest.data());
        hashActive_ = false;
        if (finishStartedUs) {
            uint64_t finishUs = now_us() - finishStartedUs;
            telemetryShaUs_ += finishUs;
            telemetryTotalShaUs_ += finishUs;
        }
        if (std::memcmp(digest.data(), current_->id.c, 16) != 0) {
            // Patched/translated NCAs commonly retain the original content ID.
            // Torrent piece hashes still protect the streamed bytes in transit.
            log_msg("[install] warning: NCA hash mismatch '%s' expected=%s actual=%s\n",
                    current_->name.c_str(),
                    hexBytes(current_->id.c, sizeof(current_->id.c)).c_str(),
                    hexBytes(digest.data(), sizeof(current_->id.c)).c_str());
            if (verifyMode_ != NcaVerifyMode::Off && !verifyOverrideApproved_) {
                NcaVerifyFailure failure;
                failure.kind = NcaVerifyFailureKind::ContentHashMismatch;
                failure.packageName = packageName_;
                failure.ncaName = current_->name;
                failure.detail = "Modified NCA detected: '" + current_->name +
                                 "' SHA-256 does not match its content ID.";
                if (!handleVerificationFailure(failure))
                    return false;
            }
        }
        log_msg("[install] NCA complete '%s' bytes=%llu\n",
                current_->name.c_str(),
                static_cast<unsigned long long>(current_->written));
        emitFileTelemetry(now_ms(), true, true);
        if (current_->meta && !benchmarkMode_) {
            if (!prepareEarlyMeta(*current_))
                return false;
        }
        current_ = nullptr;
        currentName_.clear();
        return true;
    }

    // Delta fragments identified by the early CNMT parse are dropped by the
    // package stream before decode/AES/SHA/ncm (PERF_PLAN 3.4). Only works
    // for deltas that follow the CNMT NCA in the PFS0; earlier ones stream
    // as before and their placeholders are discarded at commit.
    bool shouldSkipFile(const std::string& name) const override {
        if (!earlyMetaValid_)
            return false;
        NcmContentId id {};
        if (!parseContentId(name, id))
            return false;
        if (!containsContentId(earlyMeta_.deltaIds, id))
            return false;
        skippedDeltaIds_.push_back(id);
        log_msg("[install] delta fragment '%s' excluded from install\n",
                name.c_str());
        return true;
    }

    uint64_t packageApplicationId() const override {
        if (!earlyMetaValid_)
            return 0;
        return baseApplicationId(
            earlyMeta_.header.id,
            static_cast<NcmContentMetaType>(earlyMeta_.header.type));
    }

    bool commitPackage(bool& alreadyInstalled) override {
        uint64_t commitStartedUs = telemetry_enabled() ? now_us() : 0;
        alreadyInstalled = false;
        Content* metaContent = nullptr;
        for (auto& content : contents_)
            if (content.meta)
                metaContent = &content;
        if (!active_ || current_ || !metaContent) {
            error_ = "Package does not contain a complete CNMT NCA.";
            return false;
        }
        if (benchmarkMode_) {
            Result rc = flushContentPlaceholders(&storage_);
            if (R_FAILED(rc)) {
                errorResult("Unable to flush benchmark placeholders", rc);
                return false;
            }
            for (auto& content : contents_) {
                if (content.existing || !content.size) continue;
                rc = ncmContentStorageDeletePlaceHolder(&storage_, &content.placeholder);
                if (R_FAILED(rc)) {
                    errorResult("Unable to remove benchmark placeholder", rc);
                    return false;
                }
                content.size = 0; // rollback must not delete an already removed placeholder.
            }
            telemetry_log("benchmark", taskId_.c_str(),
                          "event=placeholders_discarded installed_bytes=%llu registered=0",
                          (unsigned long long)installed_);
            finishSuccess();
            return true;
        }

        // FS resolves NCAs by their content-storage path, not by the libnx
        // "sdmc:" devoptab path of the on-disk copy. Register the CNMT NCA so we
        // can mount it through NCM. On an already-installed title the CNMT NCA's
        // content id already exists (existing == true), so we never register here.
        Result flushRc = flushContentPlaceholders(&storage_);
        if (R_FAILED(flushRc)) {
            errorResult("Unable to flush CNMT placeholder", flushRc);
            return false;
        }
        if (!metaContent->existing && !metaContent->registered) {
            Result rc = registerContent(*metaContent);
            if (R_FAILED(rc)) {
                errorResult("Unable to register CNMT NCA", rc);
                return false;
            }
            metaContent->registered = true;
        }
        ParsedMeta meta;
        if (earlyMetaValid_) {
            meta = earlyMeta_;
        } else {
            char metaNcaPath[FS_MAX_PATH];
            Result pathRc = resolveCnmtNcaPath(&storage_, *metaContent,
                                               metaNcaPath);
            if (R_FAILED(pathRc)) {
                errorResult("Unable to resolve CNMT NCA path", pathRc);
                return false;
            }
            if (!readPackagedMeta(metaNcaPath, meta, error_))
                return false;
        }
        if (meta.requiredSystemVersion > observedRequiredSystemVersion_)
            observedRequiredSystemVersion_ = meta.requiredSystemVersion;
        if (!checkCnmtHosCompatibility(meta.requiredSystemVersion))
            return false;
        log_msg("[install] CNMT parsed title=%016llx version=%u contents=%u rsv=0x%08x (%u.%u.%u)%s\n",
                static_cast<unsigned long long>(meta.header.id),
                meta.header.version, meta.header.content_count,
                meta.requiredSystemVersion,
                (meta.requiredSystemVersion >> 26) & 0x3fu,
                (meta.requiredSystemVersion >> 20) & 0x3fu,
                (meta.requiredSystemVersion >> 16) & 0xfu,
                meta.requiredSystemVersion ? " zeroed" : "");

        NcmContentMetaKey key {
            meta.header.id,
            meta.header.version,
            meta.header.type,
            NcmContentInstallType_Full,
            {}
        };
        bool exists = false;
        Result rc = ncmContentMetaDatabaseHas(&database_, &exists, &key);
        if (R_FAILED(rc)) {
            errorResult("Unable to query installed title metadata", rc);
            return false;
        }
        std::vector<NcmContentId> displacedContentIds;
        if (exists) {
            NcmContentId existingMetaId {};
            const Result metaIdRc = ncmContentMetaDatabaseGetContentIdByType(
                &database_, &existingMetaId, &key, NcmContentType_Meta);
            if (R_SUCCEEDED(metaIdRc) &&
                std::memcmp(existingMetaId.c, metaContent->id.c,
                            sizeof(existingMetaId.c)) == 0) {
                alreadyInstalled = true;
                discardPlaceholders();
                finishSuccess();
                telemetry_log("ncm", taskId_.c_str(),
                    "event=package_commit target=%s already_installed=1 commit_us=%llu",
                    targetName_, (unsigned long long)(commitStartedUs
                        ? now_us() - commitStartedUs : 0));
                return true;
            }
            std::vector<NcmContentInfo> oldInfos;
            std::string ignoreErr;
            if (listMetaContentInfos(database_, key, oldInfos, ignoreErr)) {
                for (const auto& info : oldInfos)
                    displacedContentIds.push_back(info.content_id);
            }
        }

        for (const auto& packaged : meta.contents) {
            uint64_t packagedSize = 0;
            ncmContentInfoSizeToU64(&packaged.info, &packagedSize);
            const auto check = verifyCnmtContentEntry(
                packaged.info.content_id.c, packagedSize, contents_,
                [this](const uint8_t idBytes[16], uint64_t& storedSize) {
                    NcmContentId cid {};
                    std::memcpy(cid.c, idBytes, sizeof(cid.c));
                    bool has = false;
                    if (R_FAILED(ncmContentStorageHas(&storage_, &has, &cid)) || !has)
                        return false;
                    s64 sz = 0;
                    if (R_FAILED(ncmContentStorageGetSizeFromContentId(
                            &storage_, &sz, &cid)) || sz < 0)
                        return false;
                    storedSize = static_cast<uint64_t>(sz);
                    return true;
                });
            if (check.status == CnmtContentStatus::OkAlreadyInstalled) {
                log_msg("[install] CNMT content id=%s (%llu bytes) already present in NCM storage\n",
                        hexBytes(packaged.info.content_id.c,
                                 sizeof(packaged.info.content_id.c)).c_str(),
                        static_cast<unsigned long long>(packagedSize));
                continue;
            }
            if (check.status != CnmtContentStatus::OkStreamed) {
                const std::string cidHex = hexBytes(
                    packaged.info.content_id.c,
                    sizeof(packaged.info.content_id.c));
                const char* reason = check.status == CnmtContentStatus::Missing
                    ? "missing" : "size_mismatch";
                log_msg("[install] CNMT content mismatch title=%016llx id=%s type=%u "
                        "reason=%s expected=%llu actual=%llu streamed_ncas=%zu\n",
                        static_cast<unsigned long long>(meta.header.id),
                        cidHex.c_str(),
                        static_cast<unsigned>(packaged.info.content_type),
                        reason,
                        static_cast<unsigned long long>(check.expectedSize),
                        static_cast<unsigned long long>(check.actualSize),
                        contents_.size());
                if (check.status == CnmtContentStatus::Missing) {
                    error_ = "CNMT references missing or mismatched NCA content "
                             "(missing " + cidHex + ").";
                } else {
                    error_ = "CNMT references missing or mismatched NCA content "
                             "(" + cidHex + " size " +
                             std::to_string(check.actualSize) + " != " +
                             std::to_string(check.expectedSize) + ").";
                }
                return false;
            }
        }

        for (auto& content : contents_) {
            if (content.existing || content.registered)
                continue;
            if (containsContentId(meta.deltaIds, content.id)) {
                // Delta fragment: streamed but not installed; drop placeholder.
                // Reaching here (rather than shouldSkipFile) means the entry
                // preceded the CNMT NCA in the PFS0 — skip was structurally
                // impossible for it (PERF_PLAN 7.5).
                telemetry_log("package", taskId_.c_str(),
                    "event=skip_missed name=%s bytes=%llu reason=before_cnmt",
                    content.name.c_str(),
                    (unsigned long long)content.size);
                ncmContentStorageDeletePlaceHolder(&storage_,
                                                   &content.placeholder);
                continue;
            }
            rc = registerContent(content);
            if (R_FAILED(rc)) {
                errorResult("Unable to register installed content", rc);
                return false;
            }
            content.registered = true;
        }

        // Delta ids from the CNMT that never showed up as a streamed content
        // at all — not shipped in this package, so skip had nothing to act on
        // (PERF_PLAN 7.5: distinguish from the before_cnmt case above).
        for (const auto& deltaId : meta.deltaIds) {
            if (containsContentId(skippedDeltaIds_, deltaId))
                continue;
            bool streamed = std::any_of(contents_.begin(), contents_.end(),
                [&deltaId](const Content& content) {
                    return std::memcmp(content.id.c, deltaId.c,
                                       sizeof(deltaId.c)) == 0;
                });
            if (!streamed)
                telemetry_log("package", taskId_.c_str(),
                    "event=skip_missed id=%s reason=not_in_package",
                    hexBytes(deltaId.c, sizeof(deltaId.c)).c_str());
        }

        NcmContentInfo self {};
        self.content_id = metaContent->id;
        self.content_type = NcmContentType_Meta;
        ncmU64ToContentInfoSize(metaContent->size, &self);

        size_t metaSize = sizeof(NcmContentMetaHeader) +
                          meta.extendedHeader.size() +
                          (meta.contents.size() + 1) *
                              sizeof(NcmContentInfo) +
                          meta.metaInfos.size() *
                              sizeof(NcmContentMetaInfo) +
                          meta.extendedDataSize;
        std::vector<uint8_t> installMeta(metaSize);
        auto* header = reinterpret_cast<NcmContentMetaHeader*>(
            installMeta.data());
        header->extended_header_size =
            static_cast<uint16_t>(meta.extendedHeader.size());
        header->content_count =
            static_cast<uint16_t>(meta.contents.size() + 1);
        header->content_meta_count = meta.header.content_meta_count;
        header->attributes = meta.header.attributes;
        header->storage_id = meta.header.storage_id;
        uint8_t* cursor = installMeta.data() + sizeof(*header);
        std::memcpy(cursor, meta.extendedHeader.data(),
                    meta.extendedHeader.size());
        cursor += meta.extendedHeader.size();
        std::memcpy(cursor, &self, sizeof(self));
        cursor += sizeof(self);
        for (const auto& content : meta.contents) {
            std::memcpy(cursor, &content.info, sizeof(content.info));
            cursor += sizeof(content.info);
        }
        std::memcpy(cursor, meta.metaInfos.data(),
                    meta.metaInfos.size() * sizeof(NcmContentMetaInfo));

        rc = ncmContentMetaDatabaseSet(&database_, &key,
                                       installMeta.data(),
                                       installMeta.size());
        if (R_SUCCEEDED(rc))
            rc = ncmContentMetaDatabaseCommit(&database_);
        if (R_FAILED(rc)) {
            errorResult("Unable to commit title metadata", rc);
            return false;
        }
        metaCommitted_ = true;
        committedKey_ = key;

        uint64_t appId = baseApplicationId(
            meta.header.id,
            static_cast<NcmContentMetaType>(meta.header.type));
        std::vector<NsExtContentStorageMetaKey> records;
        // Distinguish a fresh application from a failed metadata query before
        // touching its NS record. CountApplicationContentMeta is not a safe
        // way to infer that no application record exists.
        std::vector<NsApplicationRecord> applications;
        if (!loadApplicationRecordPages(applications,
                [&](size_t offset, std::vector<NsApplicationRecord>& page,
                    size_t& written) {
                    s32 outCount = 0;
                    const Result listRc = nsListApplicationRecord(
                        page.data(), static_cast<s32>(page.size()),
                        static_cast<s32>(offset), &outCount);
                    if (R_FAILED(listRc)) {
                        errorResult("Unable to list existing applications", listRc);
                        return false;
                    }
                    if (outCount < 0)
                        return false;
                    written = static_cast<size_t>(outCount);
                    return true;
                })) {
            if (error_.empty())
                error_ = "Application listing is incomplete.";
            return false;
        }
        const bool existingApplication = std::any_of(
            applications.begin(), applications.end(),
            [appId](const NsApplicationRecord& record) {
                return record.application_id == appId;
            });
        if (existingApplication) {
            const bool loaded = loadApplicationRecordPages(records,
                [&](size_t offset, std::vector<NsExtContentStorageMetaKey>& page,
                    size_t& written) {
                    uint32_t outCount = 0;
                    const Result listRc = nsextListApplicationRecordContentMeta(
                        offset, appId, page.data(), page.size(), &outCount);
                    if (R_FAILED(listRc)) {
                        errorResult("Unable to read existing application record", listRc);
                        return false;
                    }
                    written = outCount;
                    return true;
                });
            if (!loaded || records.empty()) {
                if (error_.empty())
                    error_ = "Existing application record is incomplete.";
                return false;
            }
        }
        previousRecords_ = records;
        applicationId_ = appId;
        replaceApplicationRecordMeta(records,
            NsExtContentStorageMetaKey{key, storageId_});
        log_msg("[install] application record app=%016llx type=%u version=%u "
                "previous=%zu merged=%zu\n", (unsigned long long)appId,
                key.type, key.version, previousRecords_.size(), records.size());
        if (!previousRecords_.empty()) {
            rc = nsextDeleteApplicationRecord(appId);
            if (R_FAILED(rc)) {
                errorResult("Unable to replace application record", rc);
                return false;
            }
            // A failed push must restore the previous base/update/DLC record.
            applicationRecordTouched_ = true;
        }
        rc = nsextPushApplicationRecord(
            appId, NsExtApplicationEvent_Present,
            records.data(), records.size());
        if (R_FAILED(rc)) {
            errorResult("Unable to update application record", rc);
            return false;
        }
        applicationRecordTouched_ = true;

        if (!ticket_.empty()) {
            if (certificate_.empty()) {
                error_ = "Ticket certificate is missing.";
                return false;
            }
            uint8_t rightsId[16] {};
            if (!parseTicketRightsId(ticket_.data(), ticket_.size(), rightsId)) {
                error_ = "Title ticket is invalid or truncated.";
                return false;
            }
            log_msg("[install] importing ticket rights_id=%s ticket_bytes=%zu "
                    "cert_bytes=%zu\n",
                    hexBytes(rightsId, sizeof(rightsId)).c_str(),
                    ticket_.size(), certificate_.size());
            if (!rightsIdInstalled(rightsId)) {
                rc = esImportTicket(ticket_.data(), ticket_.size(),
                                    certificate_.data(), certificate_.size());
                if (R_FAILED(rc)) {
                    if (rc == 0x291u && rightsIdInstalled(rightsId)) {
                        log_msg("[install] ticket import returned 0x291 but "
                                "ticket is present, continuing\n");
                    } else if (rc == 0x291u) {
                        error_ = "Title ticket import failed (0x00000291). ES "
                                 "signature patches (sys-patch) may be missing "
                                 "or outdated for this firmware.";
                        log_msg("[install] error: %s file='%s' package='%s'\n",
                                error_.c_str(), currentName_.c_str(),
                                packageName_.c_str());
                        return false;
                    } else {
                        errorResult("Unable to import title ticket", rc);
                        return false;
                    }
                }
            } else {
                log_msg("[install] ticket already present, skipping import\n");
            }
        }

        bool sameStorageMetaRemoved = false;
        for (const auto& prev : previousRecords_) {
            if (prev.meta_key.id != key.id ||
                prev.meta_key.type != key.type) {
                continue;
            }
            if (prev.storage_id == static_cast<uint8_t>(storageId_)) {
                if (prev.meta_key.version == key.version)
                    continue; // Same-key overwrite already collected above.
                bool hasOld = false;
                if (R_SUCCEEDED(ncmContentMetaDatabaseHas(
                        &database_, &hasOld, &prev.meta_key)) &&
                    hasOld) {
                    std::vector<NcmContentInfo> oldInfos;
                    std::string cleanErr;
                    if (listMetaContentInfos(database_, prev.meta_key, oldInfos,
                                             cleanErr)) {
                        for (const auto& info : oldInfos)
                            displacedContentIds.push_back(info.content_id);
                    }
                    const Result rmRc = ncmContentMetaDatabaseRemove(
                        &database_, &prev.meta_key);
                    if (R_SUCCEEDED(rmRc)) {
                        sameStorageMetaRemoved = true;
                        log_msg("[install] removed superseded meta id=%016llx "
                                "type=%u version=%u storage=%u\n",
                                static_cast<unsigned long long>(prev.meta_key.id),
                                prev.meta_key.type, prev.meta_key.version,
                                prev.storage_id);
                    } else {
                        log_msg("[install] warning removing superseded meta "
                                "id=%016llx version=%u: 0x%08x\n",
                                static_cast<unsigned long long>(prev.meta_key.id),
                                prev.meta_key.version, rmRc);
                    }
                }
                continue;
            }
            NcmStoragePair other;
            std::string cleanErr;
            if (!other.open(static_cast<NcmStorageId>(prev.storage_id), cleanErr)) {
                log_msg("[install] warning opening displaced storage %u: %s\n",
                        prev.storage_id, cleanErr.c_str());
                continue;
            }
            bool hasOld = false;
            if (R_SUCCEEDED(ncmContentMetaDatabaseHas(
                    &other.database, &hasOld, &prev.meta_key)) &&
                hasOld) {
                std::vector<NcmContentInfo> oldInfos;
                std::vector<NcmContentId> oldIds;
                if (listMetaContentInfos(other.database, prev.meta_key,
                                         oldInfos, cleanErr)) {
                    oldIds.reserve(oldInfos.size());
                    for (const auto& info : oldInfos)
                        oldIds.push_back(info.content_id);
                }
                if (R_SUCCEEDED(ncmContentMetaDatabaseRemove(
                        &other.database, &prev.meta_key)) &&
                    R_SUCCEEDED(ncmContentMetaDatabaseCommit(&other.database))) {
                    log_msg("[install] removed superseded meta id=%016llx "
                            "type=%u version=%u storage=%u\n",
                            static_cast<unsigned long long>(prev.meta_key.id),
                            prev.meta_key.type, prev.meta_key.version,
                            prev.storage_id);
                    if (!oldIds.empty()) {
                        deleteOrphanedContents(other.database, other.storage,
                                               oldIds, nullptr, cleanErr);
                    }
                }
            }
        }
        if (sameStorageMetaRemoved) {
            const Result commitRc = ncmContentMetaDatabaseCommit(&database_);
            if (R_FAILED(commitRc)) {
                log_msg("[install] warning committing superseded meta cleanup: 0x%08x\n",
                        commitRc);
            }
        }
        if (!displacedContentIds.empty()) {
            std::string cleanErr;
            if (!deleteOrphanedContents(database_, storage_,
                                        displacedContentIds, nullptr, cleanErr)) {
                log_msg("[install] warning removing displaced NCAs: %s\n",
                        cleanErr.c_str());
            }
        }

        finishSuccess();
        log_msg("[install] package committed '%s'\n", packageName_.c_str());
        telemetry_log("ncm", taskId_.c_str(),
            "event=package_commit target=%s already_installed=0 commit_us=%llu package_ms=%llu",
            targetName_, (unsigned long long)(commitStartedUs
                ? now_us() - commitStartedUs : 0),
            (unsigned long long)(now_ms() - packageStartedMs_));
        return true;
    }

    void rollbackPackage() override {
        if (active_) {
            uint64_t rollbackNow = now_ms();
            emitFileTelemetry(rollbackNow, true, true);
            telemetry_log("ncm", taskId_.c_str(),
                          "event=rollback target=%s package_ms=%llu",
                          targetName_,
                          (unsigned long long)(rollbackNow - packageStartedMs_));
        }
        hashActive_ = false;
        if (active_) {
            if (applicationRecordTouched_) {
                nsextDeleteApplicationRecord(applicationId_);
                if (!previousRecords_.empty()) {
                    nsextPushApplicationRecord(
                        applicationId_, NsExtApplicationEvent_Present,
                        previousRecords_.data(), previousRecords_.size());
                }
            }
            if (metaCommitted_) {
                ncmContentMetaDatabaseRemove(&database_, &committedKey_);
                ncmContentMetaDatabaseCommit(&database_);
            }
            for (auto& content : contents_) {
                if (content.registered)
                    ncmContentStorageDelete(&storage_, &content.id);
                else if (!content.existing && content.size)
                    ncmContentStorageDeletePlaceHolder(
                        &storage_, &content.placeholder);
            }
        }
        closeServices();
        resetState();
    }

    // F-B: opaque snapshot of the ncm bookkeeping at a stream safe point.
    // Flush any coalesced staging bytes before snapshotting so every
    // acknowledged writeFile() byte up to current_->written is persisted in
    // the NCM placeholder on disk.
    std::string checkpointPackage() override {
        static_assert(std::is_trivially_copyable<Sha256Context>::value,
                      "Sha256Context must be raw-serializable");
        if (!active_)
            return {};
        // Never checkpoint mid-header before the first 0x400 bytes of an NCA
        // have been buffered and verified; NXB1 does not persist headerBuf_.
        if (current_ && current_->written > 0 &&
            current_->written < kNcaHeaderVerifyBytes)
            return {};
        if (!flushWriteStage())
            return {};
        std::string blob("NXB1");
        putU64(blob, static_cast<uint64_t>(storageId_));
        putStr(blob, taskId_);
        putStr(blob, packageName_);
        putU64(blob, expected_);
        putU64(blob, installed_);
        putU64(blob, ignoredRemaining_);
        putStr(blob, auxiliaryKind_);
        putU64(blob, auxiliaryExpected_);
        putBytes(blob, auxiliary_);
        putBytes(blob, ticket_);
        putBytes(blob, certificate_);
        putStr(blob, currentName_);
        putU64(blob, contents_.size());
        uint64_t currentIndexPlusOne = 0;
        for (size_t i = 0; i < contents_.size(); ++i) {
            const Content& content = contents_[i];
            if (&content == current_)
                currentIndexPlusOne = i + 1;
            putStr(blob, content.name);
            putRaw(blob, content.id.c, sizeof(content.id.c));
            putRaw(blob, &content.placeholder, sizeof(content.placeholder));
            putU64(blob, content.size);
            putU64(blob, content.written);
            uint8_t flags = (content.existing ? 1 : 0) |
                            (content.registered ? 2 : 0) |
                            (content.meta ? 4 : 0);
            blob.push_back(static_cast<char>(flags));
        }
        putU64(blob, currentIndexPlusOne);
        blob.push_back(hashActive_ ? 1 : 0);
        if (hashActive_) {
            putU64(blob, sizeof(sha_));
            putRaw(blob, &sha_, sizeof(sha_));
        }
        putU64(blob, skippedDeltaIds_.size());
        for (const auto& id : skippedDeltaIds_)
            putRaw(blob, id.c, sizeof(id.c));
        return blob;
    }

    // F-B: detach without deleting placeholders or a registered CNMT NCA;
    // resumePackage() re-attaches to them from the journal blob.
    void suspendPackage() override {
        if (!active_) {
            rollbackPackage();
            return;
        }
        emitFileTelemetry(now_ms(), true, true);
        telemetry_log("ncm", taskId_.c_str(),
                      "event=package_suspend target=%s installed=%llu "
                      "contents=%zu",
                      targetName_, (unsigned long long)installed_,
                      contents_.size());
        log_msg("[install] package suspended '%s' installed=%llu\n",
                packageName_.c_str(),
                static_cast<unsigned long long>(installed_));
        flushWriteStage();
        hashActive_ = false;
        closeServices();
        resetState();
    }

    bool resumePackage(const std::string& taskId,
                       const std::string& packageName,
                       const std::string& state) override {
        rollbackPackage();
        error_.clear();
        ParsedCheckpoint parsed;
        if (!parseCheckpointBlob(state, parsed)) {
            error_ = "Install journal backend state is malformed.";
            return false;
        }
        if (parsed.storageId != static_cast<uint64_t>(storageId_)) {
            error_ = "Install journal targets a different storage.";
            return false;
        }
        if (parsed.packageName != packageName) {
            error_ = "Install journal does not match this package.";
            return false;
        }

        Result rc = ncmOpenContentStorage(&storage_, storageId_);
        if (R_SUCCEEDED(rc))
            rc = ncmOpenContentMetaDatabase(&database_, storageId_);
        if (R_FAILED(rc)) {
            errorResult("Unable to open content storage", rc);
            closeServices();
            return false;
        }
        // Every checkpointed content must still be present on this console;
        // otherwise discard the leftovers and let the caller start fresh.
        bool valid = true;
        for (auto& content : parsed.contents) {
            bool has = false;
            if (content.existing || content.registered) {
                valid = R_SUCCEEDED(ncmContentStorageHas(
                            &storage_, &has, &content.id)) && has;
                content.allocated = content.size;
            } else if (content.size) {
                valid = R_SUCCEEDED(ncmContentStorageHasPlaceHolder(
                            &storage_, &has, &content.placeholder)) && has;
                if (valid && !restorePlaceholderAllocated(content))
                    valid = false;
            } else {
                valid = content.written == 0;
            }
            if (!valid) {
                log_msg("[install] resume rejected: '%s' is missing\n",
                        content.name.c_str());
                break;
            }
        }
        if (valid && verifyMode_ != NcaVerifyMode::Off &&
            parsed.currentIndexPlusOne != 0) {
            const Content& activeContent =
                parsed.contents[parsed.currentIndexPlusOne - 1];
            if (activeContent.written > 0 &&
                activeContent.written < kNcaHeaderVerifyBytes) {
                log_msg("[install] resume rejected: '%s' checkpointed mid-NCA "
                        "header (%llu bytes)\n",
                        activeContent.name.c_str(),
                        static_cast<unsigned long long>(activeContent.written));
                valid = false;
            }
        }
        if (!valid) {
            for (const auto& content : parsed.contents) {
                if (content.registered && !content.existing)
                    ncmContentStorageDelete(&storage_, &content.id);
                else if (!content.existing && content.size)
                    ncmContentStorageDeletePlaceHolder(&storage_,
                                                       &content.placeholder);
            }
            closeServices();
            error_ = "Checkpointed install no longer matches this console.";
            return false;
        }

        taskId_ = taskId;
        packageName_ = packageName;
        contents_ = std::move(parsed.contents);
        ticket_ = std::move(parsed.ticket);
        certificate_ = std::move(parsed.certificate);
        auxiliary_ = std::move(parsed.auxiliary);
        auxiliaryKind_ = std::move(parsed.auxiliaryKind);
        auxiliaryExpected_ = parsed.auxiliaryExpected;
        currentName_ = std::move(parsed.currentName);
        ignoredRemaining_ = parsed.ignoredRemaining;
        expected_ = parsed.expected;
        installed_ = parsed.installed;
        skippedDeltaIds_ = std::move(parsed.skipped);
        current_ = parsed.currentIndexPlusOne
                       ? &contents_[parsed.currentIndexPlusOne - 1] : nullptr;
        if (parsed.hashActive) {
            std::memcpy(&sha_, &parsed.sha, sizeof(sha_));
            hashActive_ = true;
        }
        active_ = true;
        packageStartedMs_ = now_ms();
        resetFileTelemetry(now_ms());
        // Re-derive the early CNMT parse (PERF_PLAN 3.4) so delta skipping
        // keeps working after the restart.
        for (auto& content : contents_)
            if (content.meta && content.size &&
                content.written == content.size)
                prepareEarlyMeta(content);
        log_msg("[install] package resumed '%s' contents=%zu installed=%llu\n",
                packageName_.c_str(), contents_.size(),
                static_cast<unsigned long long>(installed_));
        telemetry_log("ncm", taskId_.c_str(),
                      "event=package_resume target=%s contents=%zu "
                      "installed=%llu",
                      targetName_, contents_.size(),
                      (unsigned long long)installed_);
        return true;
    }

    uint64_t installedBytes() const override { return installed_; }
    uint64_t expectedBytes() const override { return expected_; }
    const std::string& error() const override { return error_; }

    // F5 reboot forensics: free space on the install target. NcmContentStorage
    // acts on the open handle, so this is only meaningful while a package is
    // active; the marker writer always samples it at a safe point.
    uint64_t freeSpaceBytes() const override {
        if (!active_)
            return 0;
        s64 freeSpace = 0;
        if (R_FAILED(ncmContentStorageGetFreeSpaceSize(&storage_, &freeSpace)) ||
            freeSpace < 0)
            return 0;
        return static_cast<uint64_t>(freeSpace);
    }

    bool discardCheckpoint(const std::string& taskId,
                           const std::string& packageName,
                           const std::string& state) override {
        rollbackPackage();
        error_.clear();
        ParsedCheckpoint parsed;
        if (!parseCheckpointBlob(state, parsed) ||
            parsed.storageId != static_cast<uint64_t>(storageId_) ||
            parsed.packageName != packageName) {
            log_msg("[install] discard checkpoint ignored malformed/mismatched "
                    "state for '%s'\n", packageName.c_str());
            return true;
        }

        bool hasOwnedArtifacts = false;
        for (const auto& content : parsed.contents) {
            if (!content.existing && (content.registered || content.size)) {
                hasOwnedArtifacts = true;
                break;
            }
        }
        if (!hasOwnedArtifacts)
            return true;

        Result rc = ncmOpenContentStorage(&storage_, storageId_);
        if (R_FAILED(rc)) {
            errorResult("Unable to open content storage", rc);
            closeServices();
            return false;
        }

        bool allCleaned = true;
        size_t purged = 0;
        size_t alreadyGone = 0;
        for (const auto& content : parsed.contents) {
            if (content.existing)
                continue;
            if (content.registered) {
                bool has = false;
                Result hasRc = ncmContentStorageHas(
                    &storage_, &has, &content.id);
                if (R_FAILED(hasRc)) {
                    if (allCleaned)
                        errorResult("Unable to check staged install content",
                                    hasRc);
                    allCleaned = false;
                    continue;
                }
                if (!has) {
                    ++alreadyGone;
                    continue;
                }
                Result delRc = ncmContentStorageDelete(&storage_, &content.id);
                if (R_FAILED(delRc)) {
                    bool stillHas = true;
                    if (R_SUCCEEDED(ncmContentStorageHas(
                            &storage_, &stillHas, &content.id)) && !stillHas) {
                        ++alreadyGone;
                        continue;
                    }
                    if (allCleaned)
                        errorResult("Unable to delete staged install content",
                                    delRc);
                    allCleaned = false;
                    continue;
                }
                ++purged;
            } else if (content.size) {
                bool has = false;
                Result hasRc = ncmContentStorageHasPlaceHolder(
                    &storage_, &has, &content.placeholder);
                if (R_FAILED(hasRc)) {
                    if (allCleaned)
                        errorResult("Unable to check install placeholder",
                                    hasRc);
                    allCleaned = false;
                    continue;
                }
                if (!has) {
                    ++alreadyGone;
                    continue;
                }
                Result delRc = ncmContentStorageDeletePlaceHolder(
                    &storage_, &content.placeholder);
                if (R_FAILED(delRc)) {
                    bool stillHas = true;
                    if (R_SUCCEEDED(ncmContentStorageHasPlaceHolder(
                            &storage_, &stillHas, &content.placeholder)) &&
                        !stillHas) {
                        ++alreadyGone;
                        continue;
                    }
                    if (allCleaned)
                        errorResult("Unable to delete install placeholder",
                                    delRc);
                    allCleaned = false;
                    continue;
                }
                ++purged;
            }
        }
        closeServices();
        resetState();
        if (!allCleaned)
            return false;

        log_msg("[install] checkpoint discarded '%s' purged=%zu missing=%zu\n",
                packageName.c_str(), purged, alreadyGone);
        telemetry_log("ncm", taskId.c_str(),
                      "event=checkpoint_discard target=%s purged=%zu "
                      "missing=%zu",
                      targetName_, purged, alreadyGone);
        return true;
    }

private:
    struct ParsedCheckpoint {
        uint64_t storageId = 0;
        std::string taskId;
        std::string packageName;
        uint64_t expected = 0;
        uint64_t installed = 0;
        uint64_t ignoredRemaining = 0;
        std::string auxiliaryKind;
        uint64_t auxiliaryExpected = 0;
        std::vector<uint8_t> auxiliary;
        std::vector<uint8_t> ticket;
        std::vector<uint8_t> certificate;
        std::string currentName;
        std::vector<Content> contents;
        uint64_t currentIndexPlusOne = 0;
        uint8_t hashActive = 0;
        Sha256Context sha {};
        std::vector<NcmContentId> skipped;
    };

    static bool parseCheckpointBlob(const std::string& state,
                                    ParsedCheckpoint& out) {
        BlobReader in { state.data(), state.size(), 0 };
        char magic[4] = {};
        uint64_t contentCount = 0;
        bool parsed =
            in.raw(magic, sizeof(magic)) &&
            std::memcmp(magic, "NXB1", sizeof(magic)) == 0 &&
            in.u64(out.storageId) && in.str(out.taskId) &&
            in.str(out.packageName) && in.u64(out.expected) &&
            in.u64(out.installed) && in.u64(out.ignoredRemaining) &&
            in.str(out.auxiliaryKind) && in.u64(out.auxiliaryExpected) &&
            in.bytes(out.auxiliary) && in.bytes(out.ticket) &&
            in.bytes(out.certificate) && in.str(out.currentName) &&
            in.u64(contentCount) && contentCount <= 4096;
        for (uint64_t i = 0; parsed && i < contentCount; ++i) {
            Content content;
            uint8_t flags = 0;
            parsed = in.str(content.name) &&
                     in.raw(content.id.c, sizeof(content.id.c)) &&
                     in.raw(&content.placeholder,
                            sizeof(content.placeholder)) &&
                     in.u64(content.size) && in.u64(content.written) &&
                     in.u8(flags) && content.written <= content.size;
            if (parsed) {
                content.existing = flags & 1;
                content.registered = flags & 2;
                content.meta = flags & 4;
                out.contents.push_back(std::move(content));
            }
        }
        if (parsed)
            parsed = in.u64(out.currentIndexPlusOne) &&
                     out.currentIndexPlusOne <= out.contents.size() &&
                     in.u8(out.hashActive) && out.hashActive <= 1;
        if (parsed && out.hashActive) {
            uint64_t shaSize = 0;
            parsed = in.u64(shaSize) && shaSize == sizeof(out.sha) &&
                     in.raw(&out.sha, sizeof(out.sha)) &&
                     out.currentIndexPlusOne != 0;
        }
        uint64_t skippedCount = 0;
        if (parsed)
            parsed = in.u64(skippedCount) && skippedCount <= 4096;
        for (uint64_t i = 0; parsed && i < skippedCount; ++i) {
            NcmContentId id {};
            parsed = in.raw(id.c, sizeof(id.c));
            if (parsed)
                out.skipped.push_back(id);
        }
        return parsed && in.done();
    }
    Result registerContent(Content& content) {
        return registerContentWithDirectoryRecovery(
            [&]() -> uint32_t {
                return ncmContentStorageRegister(&storage_, &content.id,
                                                &content.placeholder);
            },
            [&](bool& exists) -> uint32_t {
                Result rc = ncmContentStorageHasPlaceHolder(
                    &storage_, &exists, &content.placeholder);
                log_msg("[install] register path missing content=%s placeholder=%s "
                        "source_exists=%d query=0x%08x\n",
                        hexBytes(content.id.c, sizeof(content.id.c)).c_str(),
                        hexBytes(reinterpret_cast<const uint8_t*>(&content.placeholder),
                                 sizeof(content.placeholder)).c_str(), exists ? 1 : 0, rc);
                return rc;
            },
            [&]() -> uint32_t {
                // CreatePlaceHolder ensures the registered-content parent for
                // this content ID. Use a fresh, empty scratch file, never the
                // original placeholder holding the downloaded NCA.
                NcmPlaceHolderId scratch {};
                Result rc = ncmContentStorageGeneratePlaceHolderId(&storage_, &scratch);
                if (R_FAILED(rc)) return rc;
                rc = ncmContentStorageCreatePlaceHolder(&storage_, &content.id, &scratch, 0);
                if (R_FAILED(rc)) return rc;
                Result deleteRc = ncmContentStorageDeletePlaceHolder(&storage_, &scratch);
                log_msg("[install] register destination restored content=%s cleanup=0x%08x\n",
                        hexBytes(content.id.c, sizeof(content.id.c)).c_str(), deleteRc);
                return deleteRc;
            });
    }

    bool benchmarkMode_ = false;
    // PERF_PLAN 3.4: parse the CNMT as soon as its NCA completes, so delta
    // fragments that follow it in the PFS0 can be skipped by shouldSkipFile
    // instead of being streamed through zstd/AES/SHA/ncm and dropped at
    // commit. Best effort: any failure here is retried authoritatively at
    // commitPackage, which then fails with a proper error.
    bool prepareEarlyMeta(Content& metaContent) {
        if (earlyMetaValid_)
            return true;
        char path[FS_MAX_PATH];
        Result rc = resolveCnmtNcaPath(&storage_, metaContent, path);
        if (R_FAILED(rc)) {
            log_msg("[install] early CNMT path failed (0x%08x) existing=%d "
                    "id=%s\n",
                    rc, metaContent.existing ? 1 : 0,
                    hexBytes(metaContent.id.c, sizeof(metaContent.id.c)).c_str());
            return true;
        }
        log_msg("[install] early CNMT path existing=%d id=%s prefix='%.32s'\n",
                metaContent.existing ? 1 : 0,
                hexBytes(metaContent.id.c, sizeof(metaContent.id.c)).c_str(),
                path);
        ParsedMeta meta;
        std::string parseError;
        if (!readPackagedMeta(path, meta, parseError)) {
            log_msg("[install] early CNMT parse failed: %s\n",
                    parseError.c_str());
            return true;
        }
        if (meta.requiredSystemVersion > observedRequiredSystemVersion_)
            observedRequiredSystemVersion_ = meta.requiredSystemVersion;
        earlyMeta_ = std::move(meta);
        earlyMetaValid_ = true;
        log_msg("[install] CNMT parsed early: contents=%zu deltas=%zu rsv=0x%08x\n",
                earlyMeta_.contents.size(), earlyMeta_.deltaIds.size(),
                earlyMeta_.requiredSystemVersion);
        return checkCnmtHosCompatibility(earlyMeta_.requiredSystemVersion);
    }

    void resetFileTelemetry(uint64_t now) {
        telemetryGeneration_ = telemetry_generation();
        telemetryFileStartedMs_ = now;
        telemetryLastMs_ = now;
        telemetryWriteBytes_ = 0;
        telemetryNcmUs_ = 0;
        telemetryShaUs_ = 0;
        telemetryNcmMaxUs_ = 0;
        telemetryWriteCalls_ = 0;
        telemetryTotalWriteBytes_ = 0;
        telemetryTotalExistingBytes_ = 0;
        telemetryTotalNcmUs_ = 0;
        telemetryTotalShaUs_ = 0;
        telemetryTotalNcmMaxUs_ = 0;
        telemetryTotalWriteCalls_ = 0;
    }

    void resetFileInterval(uint64_t now) {
        telemetryLastMs_ = now;
        telemetryWriteBytes_ = 0;
        telemetryNcmUs_ = 0;
        telemetryShaUs_ = 0;
        telemetryNcmMaxUs_ = 0;
        telemetryWriteCalls_ = 0;
    }

    void prepareFileTelemetry() {
        if (!current_)
            return;
        uint32_t generation = telemetry_generation();
        if (telemetryGeneration_ != generation)
            resetFileTelemetry(now_ms());
    }

    void emitFileTelemetry(uint64_t now, bool force, bool summary) {
        if (!telemetry_enabled() || !telemetryFileStartedMs_)
            return;
        uint64_t elapsedMs = summary
            ? now - telemetryFileStartedMs_ : now - telemetryLastMs_;
        if (!force && elapsedMs < 5000)
            return;
        if (!elapsedMs)
            elapsedMs = 1;
        uint64_t bytes = summary
            ? telemetryTotalWriteBytes_ : telemetryWriteBytes_;
        uint64_t ncmUs = summary ? telemetryTotalNcmUs_ : telemetryNcmUs_;
        uint64_t shaUs = summary ? telemetryTotalShaUs_ : telemetryShaUs_;
        uint64_t maxUs = summary
            ? telemetryTotalNcmMaxUs_ : telemetryNcmMaxUs_;
        uint32_t calls = summary
            ? telemetryTotalWriteCalls_ : telemetryWriteCalls_;
        telemetry_log("ncm", taskId_.c_str(),
            "event=%s target=%s interval_ms=%llu bytes=%llu bps=%llu calls=%u "
            "ncm_us=%llu sha_us=%llu ncm_max_us=%llu existing_bytes=%llu",
            summary ? "summary" : "interval",
            targetName_,
            (unsigned long long)elapsedMs, (unsigned long long)bytes,
            (unsigned long long)(bytes * 1000 / elapsedMs), calls,
            (unsigned long long)ncmUs, (unsigned long long)shaUs,
            (unsigned long long)maxUs,
            (unsigned long long)(summary ? telemetryTotalExistingBytes_ : 0));
        if (!summary)
            resetFileInterval(now);
    }

    // Restore the on-disk placeholder size after resume. 4.0.0+ can query
    // it; older firmware that still supports SetPlaceHolderSize extends to
    // the full NCA so a sparse file cannot be written past EOF.
    bool restorePlaceholderAllocated(Content& content) {
        if (content.existing || !content.size) {
            content.allocated = content.size;
            return true;
        }
        if (hosversionAtLeast(4, 0, 0)) {
            s64 phSize = 0;
            Result rc = ncmContentStorageGetSizeFromPlaceHolderId(
                &storage_, &phSize, &content.placeholder);
            if (R_FAILED(rc) || phSize < 0 ||
                static_cast<uint64_t>(phSize) < content.written) {
                log_msg("[install] resume rejected: '%s' placeholder "
                        "size mismatch written=%llu size=%lld rc=0x%08x\n",
                        content.name.c_str(),
                        static_cast<unsigned long long>(content.written),
                        static_cast<long long>(phSize), rc);
                return false;
            }
            content.allocated = static_cast<uint64_t>(phSize);
            return true;
        }
        content.allocated = content.size;
        return true;
    }

    void errorResult(const char* message, Result rc) {
        char text[160];
        std::snprintf(text, sizeof(text), "%s (0x%08x).", message, rc);
        error_ = text;
        log_msg("[install] error: %s file='%s' package='%s'\n",
                error_.c_str(), currentName_.c_str(), packageName_.c_str());
        // F5: an NCM failure this severe is a console-reboot candidate, and
        // [install] lines are not what QR triage keeps — one structured
        // [diagnostic] per package with the raw NCM result.
        if (!ncmDiagnosticSent_) {
            ncmDiagnosticSent_ = true;
            diagnostic_error("install", "ncm",
                             "event=error rc=0x%08x message=%s file=%s "
                             "package=%s installed=%llu expected=%llu",
                             rc, message, currentName_.c_str(),
                             packageName_.c_str(),
                             (unsigned long long)installed_,
                             (unsigned long long)expected_);
        }
    }

    void placeholderErrorResult(const char* message, Result rc,
                                uint64_t offset, size_t chunk) {
        if (current_ && !current_->existing) {
            s64 freeSpace = 0;
            const Result spaceRc =
                ncmContentStorageGetFreeSpaceSize(&storage_, &freeSpace);
            if (R_SUCCEEDED(spaceRc) && freeSpace >= 0) {
                const uint64_t remaining =
                    current_->size > current_->written
                        ? current_->size - current_->written
                        : 0;
                const uint64_t safetyMargin =
                    storageId_ == NcmStorageId_BuiltInUser
                        ? kNandSafetyMarginBytes
                        : 0;
                if (static_cast<uint64_t>(freeSpace) < remaining + safetyMargin) {
                    char required[32];
                    char available[32];
                    fmt_bytes(required, sizeof(required), remaining + safetyMargin);
                    fmt_bytes(available, sizeof(available),
                              static_cast<uint64_t>(freeSpace));
                    if (storageId_ == NcmStorageId_BuiltInUser) {
                        error_ = "Not enough system memory (NAND). The system requires "
                                 "at least 512 MB of free space to operate safely (need " +
                                 std::string(required) + ", free " + available +
                                 "). Please install to SD card.";
                    } else {
                        const char* where = "SD card";
                        error_ = std::string("Not enough ") + where + " space for " +
                                 current_->name + ": need " + required + ", free " +
                                 available + ".";
                    }
                    log_msg("[install] placeholder error: %s offset=%llu "
                            "chunk=%zu margin=%llu free=%lld rc=0x%08x\n",
                            error_.c_str(),
                            static_cast<unsigned long long>(offset), chunk,
                            static_cast<unsigned long long>(safetyMargin),
                            static_cast<long long>(freeSpace), rc);
                    return;
                }
            }
        }
        errorResult(message, rc);
        if (current_) {
            log_msg("[install] placeholder error: %s offset=%llu chunk=%zu "
                    "written=%llu file='%s' rc=0x%08x\n",
                    error_.c_str(), static_cast<unsigned long long>(offset),
                    chunk, static_cast<unsigned long long>(current_->written),
                    current_->name.c_str(), rc);
        }
    }

    void discardPlaceholders() {
        for (auto& content : contents_)
            if (!content.existing && content.size)
                ncmContentStorageDeletePlaceHolder(
                    &storage_, &content.placeholder);
    }

    void closeServices() {
        ncmContentMetaDatabaseClose(&database_);
        ncmContentStorageClose(&storage_);
        std::memset(&database_, 0, sizeof(database_));
        std::memset(&storage_, 0, sizeof(storage_));
    }

    static constexpr size_t kNcmWriteChunkBytes = 4 * 1024 * 1024;

    bool writePlaceHolderDirect(uint64_t offset, const uint8_t* data,
                                size_t size) {
        if (!size || !current_ || current_->existing)
            return true;
        const bool track = telemetry_enabled();
        const uint64_t ncmStartedUs = track ? now_us() : 0;
        const Result rc = ncmContentStorageWritePlaceHolder(
            &storage_, &current_->placeholder, offset, data, size);
        const uint64_t ncmUs = ncmStartedUs ? now_us() - ncmStartedUs : 0;
        if (R_FAILED(rc)) {
            placeholderErrorResult("Unable to write content placeholder", rc,
                                   offset, size);
            return false;
        }
        if (track) {
            telemetryNcmUs_ += ncmUs;
            telemetryWriteCalls_++;
            telemetryNcmMaxUs_ = std::max(telemetryNcmMaxUs_, ncmUs);
            telemetryTotalNcmUs_ += ncmUs;
            telemetryTotalWriteCalls_++;
            telemetryTotalNcmMaxUs_ = std::max(telemetryTotalNcmMaxUs_, ncmUs);
            const uint64_t now = now_ms();
            if (ncmUs >= 100000 && now - telemetryLastStallLogMs_ >= 1000) {
                telemetry_log("ncm_stall", taskId_.c_str(),
                    "target=%s write_us=%llu bytes=%zu offset=%llu existing=%d",
                    targetName_, (unsigned long long)ncmUs, size,
                    (unsigned long long)offset,
                    current_->existing ? 1 : 0);
                telemetryLastStallLogMs_ = now;
            }
        }
        return true;
    }

    bool flushWriteStage() {
        if (writeStage_.empty())
            return true;
        if (!current_ || current_->existing) {
            writeStage_.clear();
            writeStageOffset_ = 0;
            return true;
        }
        const bool ok = writePlaceHolderDirect(
            writeStageOffset_, writeStage_.data(), writeStage_.size());
        if (!ok)
            return false;
        writeStage_.clear();
        writeStageOffset_ = 0;
        return true;
    }

    bool stageAndWritePlaceHolder(uint64_t baseOffset,
                                  const uint8_t* data,
                                  size_t size) {
        if (!size || !current_ || current_->existing)
            return true;
        size_t pos = 0;
        if (!writeStage_.empty()) {
            const size_t need = kNcmWriteChunkBytes - writeStage_.size();
            const size_t take = std::min(need, size);
            writeStage_.insert(writeStage_.end(), data, data + take);
            pos += take;
            if (writeStage_.size() == kNcmWriteChunkBytes) {
                if (!flushWriteStage())
                    return false;
            }
        }
        while (size - pos >= kNcmWriteChunkBytes) {
            if (!writePlaceHolderDirect(baseOffset + pos, data + pos,
                                        kNcmWriteChunkBytes))
                return false;
            pos += kNcmWriteChunkBytes;
        }
        if (pos < size) {
            if (writeStage_.empty()) {
                writeStageOffset_ = baseOffset + pos;
                if (writeStage_.capacity() < kNcmWriteChunkBytes)
                    writeStage_.reserve(kNcmWriteChunkBytes);
            }
            writeStage_.insert(writeStage_.end(), data + pos, data + size);
        }
        return true;
    }

    void finishSuccess() {
        closeServices();
        active_ = false;
        contents_.clear();
        ticket_.clear();
        certificate_.clear();
        writeStage_.clear();
        writeStage_.shrink_to_fit();
        writeStageOffset_ = 0;
        current_ = nullptr;
        earlyMeta_ = ParsedMeta {};
        earlyMetaValid_ = false;
        skippedDeltaIds_.clear();
    }

    void resetState() {
        active_ = false;
        current_ = nullptr;
        contents_.clear();
        ticket_.clear();
        certificate_.clear();
        auxiliary_.clear();
        auxiliaryKind_.clear();
        writeStage_.clear();
        writeStage_.shrink_to_fit();
        writeStageOffset_ = 0;
        expected_ = 0;
        installed_ = 0;
        ignoredRemaining_ = 0;
        earlyMeta_ = ParsedMeta {};
        earlyMetaValid_ = false;
        skippedDeltaIds_.clear();
        metaCommitted_ = false;
        applicationRecordTouched_ = false;
        applicationId_ = 0;
        previousRecords_.clear();
        ncmDiagnosticSent_ = false;
        verifyOverrideApproved_ = false;
        missingKeyLogged_ = false;
        hosWarnApproved_ = false;
        headerBufFilled_ = 0;
        headerChecked_ = false;
    }

    void resolveConsoleHos(unsigned& major, unsigned& minor,
                           unsigned& micro) const {
        if (hosOverrideMajor_ > 0) {
            major = hosOverrideMajor_;
            minor = hosOverrideMinor_;
            micro = hosOverrideMicro_;
            return;
        }
        const u32 ver = hosversionGet();
        major = HOSVER_MAJOR(ver);
        minor = HOSVER_MINOR(ver);
        micro = HOSVER_MICRO(ver);
    }

    void ensureHeaderKeyLoaded() {
        if (headerKeyLoaded_ || headerKeyOverrideSet_)
            return;
        std::string keyErr;
        headerKeyLoaded_ = true;
        if (loadDefaultHeaderKey(headerKey_, keyErr)) {
            log_msg("[install] loaded NCA header_key from %s\n",
                    headerKey_.sourcePath.c_str());
        } else {
            log_msg("[install] NCA header_key not loaded: %s\n",
                    keyErr.c_str());
        }
    }

    bool checkBufferedNcaKeyGeneration() {
        if (benchmarkMode_)
            return true;
        ensureHeaderKeyLoaded();
        if (!headerKey_.valid)
            return true;
        uint8_t kg = 0;
        if (!extractNcaKeyGeneration(headerBuf_.data(), headerKey_, kg))
            return true;
        if (kg > observedKeyGeneration_)
            observedKeyGeneration_ = kg;
        unsigned major = 0, minor = 0, micro = 0;
        resolveConsoleHos(major, minor, micro);
        if (major == 0)
            return true;
        const uint8_t maxKg = maxNcaKeyGenForHos(major, minor, micro);
        if (kg > 1 && kg < 64 && kg > maxKg) {
            const uint32_t minHos = minHosVersionForNcaKeyGen(kg);
            if (minHos > observedRequiredSystemVersion_)
                observedRequiredSystemVersion_ = minHos;
            const std::string reqText = formatHosSystemVersion(minHos);
            const std::string curText = formatHosVersionTriple(major, minor, micro);
            error_ = "Requires Horizon OS " +
                     (reqText.empty() ? std::string("newer") : reqText) +
                     " or newer (console is " + curText +
                     ", key generation " + std::to_string(kg) + ").";
            log_msg("[install] HOS hard-block pkg='%s' nca='%s' keygen=%u max=%u req=%s console=%s\n",
                    packageName_.c_str(),
                    current_ ? current_->name.c_str() : currentName_.c_str(),
                    static_cast<unsigned>(kg), static_cast<unsigned>(maxKg),
                    reqText.c_str(), curText.c_str());
            return false;
        }
        return true;
    }

    bool checkCnmtHosCompatibility(uint32_t requiredSystemVersion) {
        if (benchmarkMode_ || requiredSystemVersion == 0 || hosWarnApproved_)
            return true;
        unsigned major = 0, minor = 0, micro = 0;
        resolveConsoleHos(major, minor, micro);
        if (!hosRequiresNewerFirmware(requiredSystemVersion, major, minor, micro))
            return true;
        const std::string reqText = formatHosSystemVersion(requiredSystemVersion);
        const std::string curText = formatHosVersionTriple(major, minor, micro);
        log_msg("[install] CNMT required_system_version=%s > console=%s for '%s'\n",
                reqText.c_str(), curText.c_str(), packageName_.c_str());
        if (!hosWarnCallback_)
            return true;
        HosCompatCheckInfo info;
        info.packageName = packageName_;
        info.ncaName = current_ ? current_->name : currentName_;
        info.requiredSystemVersion = requiredSystemVersion;
        info.keyGeneration = observedKeyGeneration_;
        info.requiredHosText = reqText;
        info.consoleHosText = curText;
        if (hosWarnCallback_(info)) {
            hosWarnApproved_ = true;
            log_msg("[install] user approved HOS version warning for '%s'\n",
                    packageName_.c_str());
            return true;
        }
        error_ = "Requires Horizon OS " + reqText + " or newer (console is " +
                 curText + ").";
        return false;
    }

    bool handleVerificationFailure(const NcaVerifyFailure& failure) {
        log_msg("[install] NCA verification failed mode=%s pkg='%s' nca='%s': %s\n",
                ncaVerifyModeName(verifyMode_), failure.packageName.c_str(),
                failure.ncaName.c_str(), failure.detail.c_str());
        if (verifyMode_ == NcaVerifyMode::Off || verifyOverrideApproved_)
            return true;
        if (verifyMode_ == NcaVerifyMode::Block) {
            error_ = failure.detail;
            return false;
        }
        if (verifyWarnCallback_) {
            if (verifyWarnCallback_(failure)) {
                verifyOverrideApproved_ = true;
                log_msg("[install] user approved unverified NCA override for '%s'\n",
                        packageName_.c_str());
                return true;
            }
            error_ = failure.detail;
            return false;
        }
        return true;
    }

    bool verifyBufferedNcaHeader() {
        ensureHeaderKeyLoaded();
        if (!headerKey_.valid) {
            if (verifyMode_ == NcaVerifyMode::Block) {
                NcaVerifyFailure failure;
                failure.kind = NcaVerifyFailureKind::MissingHeaderKey;
                failure.packageName = packageName_;
                failure.ncaName = current_ ? current_->name : currentName_;
                failure.detail =
                    "NCA header signature verification requires header_key in "
                    "sdmc:/switch/prod.keys.";
                return handleVerificationFailure(failure);
            }
            if (!missingKeyLogged_) {
                missingKeyLogged_ = true;
                log_msg("[install] warning: header_key unavailable in "
                        "sdmc:/switch/prod.keys — skipping NCA header "
                        "signature check (content-ID hash check active)\n");
            }
            return true;
        }
        const NcaVerifyFailure failure = verifyEncryptedNcaHeader(
            headerBuf_.data(), headerKey_, packageName_,
            current_ ? current_->name : currentName_,
            rsaModulusOverrideSet_ ? rsaModulusOverride_.data() : nullptr);
        if (failure.failed())
            return handleVerificationFailure(failure);
        log_msg("[install] NCA header signature OK '%s'\n",
                current_ ? current_->name.c_str() : currentName_.c_str());
        return true;
    }

    std::string root_;
    NcmStorageId storageId_;
    const char* targetName_;
    std::string taskId_;
    std::string packageName_;
    std::string currentName_;
    std::string auxiliaryKind_;
    std::string error_;
    // mutable: the ncm IPC wrappers take a non-const handle even for pure
    // queries (freeSpaceBytes() is logically const).
    mutable NcmContentStorage storage_ {};
    NcmContentMetaDatabase database_ {};
    NcmContentMetaKey committedKey_ {};
    std::vector<Content> contents_;
    std::vector<uint8_t> ticket_;
    std::vector<uint8_t> certificate_;
    std::vector<uint8_t> auxiliary_;
    std::vector<NsExtContentStorageMetaKey> previousRecords_;
    Content* current_ = nullptr;
    Sha256Context sha_ {};
    ParsedMeta earlyMeta_;
    bool earlyMetaValid_ = false;
    // Delta ids shouldSkipFile actually dropped (PERF_PLAN 7.5) — recorded so
    // commitPackage can tell "skipped" apart from "streamed late" / "absent".
    mutable std::vector<NcmContentId> skippedDeltaIds_;
    uint64_t auxiliaryExpected_ = 0;
    uint64_t ignoredRemaining_ = 0;
    std::vector<uint8_t> writeStage_;
    uint64_t writeStageOffset_ = 0;
    uint64_t expected_ = 0;
    uint64_t installed_ = 0;
    uint64_t applicationId_ = 0;
    uint32_t telemetryGeneration_ = 0;
    uint64_t packageStartedMs_ = 0;
    uint64_t telemetryFileStartedMs_ = 0;
    uint64_t telemetryLastMs_ = 0;
    uint64_t telemetryLastStallLogMs_ = 0;
    uint64_t telemetryWriteBytes_ = 0;
    uint64_t telemetryNcmUs_ = 0;
    uint64_t telemetryShaUs_ = 0;
    uint64_t telemetryNcmMaxUs_ = 0;
    uint32_t telemetryWriteCalls_ = 0;
    uint64_t telemetryTotalWriteBytes_ = 0;
    uint64_t telemetryTotalExistingBytes_ = 0;
    uint64_t telemetryTotalNcmUs_ = 0;
    uint64_t telemetryTotalShaUs_ = 0;
    uint64_t telemetryTotalNcmMaxUs_ = 0;
    uint32_t telemetryTotalWriteCalls_ = 0;
    bool active_ = false;
    bool hashActive_ = false;
    bool metaCommitted_ = false;
    bool applicationRecordTouched_ = false;
    // F5: only the first NCM failure of a package becomes a [diagnostic].
    bool ncmDiagnosticSent_ = false;
    NcaVerifyMode verifyMode_ = NcaVerifyMode::Off;
    NcaVerifyWarnCallback verifyWarnCallback_;
    NcaHeaderKey headerKey_;
    bool headerKeyLoaded_ = false;
    bool headerKeyOverrideSet_ = false;
    std::array<uint8_t, 256> rsaModulusOverride_ {};
    bool rsaModulusOverrideSet_ = false;
    bool verifyOverrideApproved_ = false;
    bool missingKeyLogged_ = false;
    HosCompatWarnCallback hosWarnCallback_;
    unsigned hosOverrideMajor_ = 0;
    unsigned hosOverrideMinor_ = 0;
    unsigned hosOverrideMicro_ = 0;
    bool hosWarnApproved_ = false;
    uint32_t observedRequiredSystemVersion_ = 0;
    uint8_t observedKeyGeneration_ = 0;
    std::array<uint8_t, kNcaHeaderVerifyBytes> headerBuf_ {};
    size_t headerBufFilled_ = 0;
    bool headerChecked_ = false;
};

} // namespace

std::unique_ptr<InstallBackend> createInstallBackend(
    const std::string& workingRoot, InstallStorageTarget target) {
    return std::make_unique<SwitchInstallBackend>(workingRoot, target);
}

namespace {

int storageSlotIndex(uint8_t storageId) {
    if (storageId == NcmStorageId_SdCard)
        return 0;
    if (storageId == NcmStorageId_BuiltInUser)
        return 1;
    return -1;
}

NcmStorageId slotStorageId(int slot) {
    return slot == 0 ? NcmStorageId_SdCard : NcmStorageId_BuiltInUser;
}

bool queryApplicationContentMetaKeys(uint64_t applicationId,
                                     bool& found,
                                     std::vector<NsExtContentStorageMetaKey>& records,
                                     std::string& error) {
    found = false;
    records.clear();
    std::vector<NsApplicationRecord> applications;
    if (!loadApplicationRecordPages(applications,
            [&](size_t offset, std::vector<NsApplicationRecord>& page,
                size_t& written) {
                s32 outCount = 0;
                const Result listRc = nsListApplicationRecord(
                    page.data(), static_cast<s32>(page.size()),
                    static_cast<s32>(offset), &outCount);
                if (R_FAILED(listRc)) {
                    error = resultError("Unable to list installed applications", listRc);
                    return false;
                }
                if (outCount < 0) {
                    error = "Application record count is invalid.";
                    return false;
                }
                written = static_cast<size_t>(outCount);
                return true;
            })) {
        if (error.empty())
            error = "Application listing is incomplete.";
        return false;
    }
    found = std::any_of(applications.begin(), applications.end(),
        [applicationId](const NsApplicationRecord& rec) {
            return rec.application_id == applicationId;
        });
    if (!found)
        return true;

    if (!loadApplicationRecordPages(records,
            [&](size_t offset, std::vector<NsExtContentStorageMetaKey>& page,
                size_t& written) {
                u32 outCount = 0;
                const Result listRc = nsextListApplicationRecordContentMeta(
                    offset, applicationId, page.data(), page.size(), &outCount);
                if (R_FAILED(listRc)) {
                    error = resultError("Unable to read application content metadata", listRc);
                    return false;
                }
                written = outCount;
                return true;
            })) {
        if (error.empty())
            error = "Application content metadata listing is incomplete.";
        return false;
    }
    return true;
}

} // namespace

bool inspectInstalledTitleFootprint(const std::string& workingRoot,
                                    uint64_t applicationId,
                                    TitleStorageFootprint& out,
                                    std::string& error) {
    (void)workingRoot;
    out = TitleStorageFootprint {};
    error.clear();
    if (applicationId == 0) {
        error = "Invalid application ID.";
        return false;
    }
    bool found = false;
    std::vector<NsExtContentStorageMetaKey> records;
    if (!queryApplicationContentMetaKeys(applicationId, found, records, error))
        return false;
    if (!found || records.empty())
        return true;

    out.found = true;
    out.metaRecordCount = static_cast<uint32_t>(records.size());

    std::array<NcmStoragePair, 2> storages;
    std::array<std::vector<NcmContentId>, 2> seenIds;
    for (const auto& record : records) {
        const int slot = storageSlotIndex(record.storage_id);
        if (slot < 0)
            continue;
        if (slot == 0)
            out.hasSdContent = true;
        else
            out.hasNandContent = true;

        if (!storages[slot].dbOpen &&
            !storages[slot].open(slotStorageId(slot), error)) {
            return false;
        }
        std::vector<NcmContentInfo> infos;
        if (!listMetaContentInfos(storages[slot].database, record.meta_key,
                                  infos, error)) {
            return false;
        }
        for (const auto& info : infos) {
            if (containsContentId(seenIds[slot], info.content_id))
                continue;
            seenIds[slot].push_back(info.content_id);
            uint64_t bytes = 0;
            ncmContentInfoSizeToU64(&info, &bytes);
            out.totalBytes += bytes;
            if (info.content_type == NcmContentType_Control)
                out.controlBytes += bytes;
            ++out.contentCount;
        }
    }
    out.reclaimableBytes = out.totalBytes;
    return true;
}

bool removeTitleContentPreservingSaves(const std::string& workingRoot,
                                       uint64_t applicationId,
                                       uint64_t* freedBytes,
                                       std::string& error) {
    (void)workingRoot;
    if (freedBytes)
        *freedBytes = 0;
    error.clear();
    if (applicationId == 0) {
        error = "Invalid application ID.";
        return false;
    }

    bool found = false;
    std::vector<NsExtContentStorageMetaKey> records;
    if (!queryApplicationContentMetaKeys(applicationId, found, records, error))
        return false;
    if (!found)
        return true;

    std::array<NcmStoragePair, 2> storages;
    std::array<std::vector<NcmContentMetaKey>, 2> keysBySlot;
    std::array<std::vector<NcmContentId>, 2> candidatesBySlot;

    for (const auto& record : records) {
        const int slot = storageSlotIndex(record.storage_id);
        if (slot < 0)
            continue;
        if (!storages[slot].dbOpen &&
            !storages[slot].open(slotStorageId(slot), error)) {
            return false;
        }
        keysBySlot[slot].push_back(record.meta_key);
        std::vector<NcmContentInfo> infos;
        if (!listMetaContentInfos(storages[slot].database, record.meta_key,
                                  infos, error)) {
            return false;
        }
        for (const auto& info : infos)
            candidatesBySlot[slot].push_back(info.content_id);
    }

    const Result delRecRc = nsextDeleteApplicationRecord(applicationId);
    if (R_FAILED(delRecRc)) {
        error = resultError("Unable to remove application record", delRecRc);
        return false;
    }

    uint64_t removed = 0;
    for (int slot = 0; slot < 2; ++slot) {
        if (keysBySlot[slot].empty())
            continue;
        for (const auto& key : keysBySlot[slot]) {
            bool has = false;
            Result rc = ncmContentMetaDatabaseHas(&storages[slot].database, &has, &key);
            if (R_FAILED(rc)) {
                error = resultError("Unable to verify title metadata", rc);
                return false;
            }
            if (has) {
                rc = ncmContentMetaDatabaseRemove(&storages[slot].database, &key);
                if (R_FAILED(rc)) {
                    error = resultError("Unable to remove title metadata", rc);
                    return false;
                }
            }
        }
        const Result commitRc = ncmContentMetaDatabaseCommit(&storages[slot].database);
        if (R_FAILED(commitRc)) {
            error = resultError("Unable to commit title metadata removal", commitRc);
            return false;
        }
        if (!deleteOrphanedContents(storages[slot].database,
                                    storages[slot].storage,
                                    candidatesBySlot[slot],
                                    &removed, error)) {
            return false;
        }
    }

    if (freedBytes)
        *freedBytes = removed;
    return true;
}

} // namespace pipensx::install

#endif
