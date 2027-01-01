#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pipensx {

struct InstalledTitle {
    uint64_t applicationId = 0;
    std::string titleId;
    std::string name;
    std::string publisher;
    // Installed title version as a decimal string: the title version of the
    // installed Patch content meta read from ncm (0 when no patch is
    // installed). Compared against the metadata index's latestVersion by the
    // game-update check; empty when the ncm read is unavailable.
    std::string version;
    std::string iconPath;
    // NACP display_version ("1.26.30"), empty when the control data read
    // failed. Shown next to the decimal patch version so a pre-update
    // dialog can state what is actually installed (B6: BOTW/Broforce).
    std::string displayVersion;
    // True when <sdRoot>/atmosphere/contents/<base title id>/ exists and is
    // non-empty (LayeredFS romfs/exefs/cheats). An update can silently break
    // such a title when the mod targets the old version.
    bool hasLayeredFsMods = false;
    // True when installed content is an archive restore stub built with the
    // "pnxarch" NACP category. Archived stubs are omitted from titleIds()/contains().
    bool isArchived = false;
    // True when NcmContentMetaType_Application exists in NCM (or when NCM
    // metadata was unavailable); false for natively-archived, gamecard-only,
    // or patch-only records so native installs do not pass updateOnly (cmd85).
    bool hasBaseApplication = true;
};

class InstalledTitleService {
public:
    explicit InstalledTitleService(std::string rootPath);

    bool refresh(std::string& error);
    // Signals any in-flight or waiting refresh() calls to abort promptly during
    // app shutdown (BUG-108). Safe to call from any thread.
    void requestCancel();
    bool isCancelRequested() const {
        return cancelRequested_.load(std::memory_order_acquire);
    }
    bool uninstall(const std::string& titleId, std::string& error);
    bool uninstall(const std::string& titleId, std::string& error,
                   std::string& refreshError);
    bool contains(const std::string& titleId) const;
    bool isArchived(const std::string& titleId) const;
    bool hasInstalledBase(const std::string& titleId) const;
    bool containsInstalledOrArchived(const std::string& titleId) const;
    bool containsDlc(const std::string& titleId) const;
    void invalidateCachedIcon(const std::string& titleId);
    bool readControlIcon(const std::string& titleId,
                         std::vector<uint8_t>& jpegOut,
                         std::string& error) const;

    std::vector<InstalledTitle> titles() const;
    // Normalized title-id snapshot copied under one lock for bulk lookups.
    std::unordered_set<std::string> titleIds() const;
    std::vector<std::string> dlcTitleIds() const;
    size_t dlcCountForBase(const std::string& titleId) const;
    uint64_t generation() const;
    const std::string& rootPath() const { return rootPath_; }
    // Golden-runner seam: the PC shim reports an empty library, but the
    // installed-populated screen needs rows to pin the update chips. Replaces
    // the enumerated set like a refresh would (generation bumps).
    void injectTitles(std::vector<InstalledTitle> titles);
    void injectDlcTitleIds(std::vector<std::string> dlcTitleIds);

    // Updates set bit 11 (…800); DLC lives in the low 12 bits from …1000.
    // Masking those bits maps every variant onto the base application id.
    static uint64_t nxBaseApplicationId(uint64_t applicationId) {
        return applicationId & ~0x1FFFULL;
    }

    static std::string formatTitleId(uint64_t applicationId) {
        char text[17];
        std::snprintf(text, sizeof(text), "%016llX",
                      static_cast<unsigned long long>(applicationId));
        return text;
    }
    static bool parseTitleId(const std::string& titleId,
                             uint64_t& applicationId) {
        if (titleId.size() != 16)
            return false;
        uint64_t value = 0;
        for (char c : titleId) {
            int digit = -1;
            if (c >= '0' && c <= '9')
                digit = c - '0';
            else if (c >= 'a' && c <= 'f')
                digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F')
                digit = c - 'A' + 10;
            if (digit < 0)
                return false;
            value = (value << 4) | static_cast<uint64_t>(digit);
        }
        applicationId = value;
        return true;
    }

private:
    std::string rootPath_;
    std::string iconRoot_;
    std::mutex refreshMutex_;
    std::mutex refreshStateMutex_;
    std::condition_variable refreshCv_;
    bool refreshInFlight_ = false;
    uint64_t refreshSeq_ = 0;
    bool lastRefreshOk_ = false;
    std::string lastRefreshError_;
    std::atomic<bool> cancelRequested_{false};
    mutable std::mutex mutex_;
    std::vector<InstalledTitle> titles_;
    std::unordered_set<std::string> titleIds_;
    std::unordered_set<std::string> archivedTitleIds_;
    std::unordered_set<std::string> installedBaseIds_;
    std::unordered_set<std::string> dlcTitleIds_;
    uint64_t generation_ = 0;
};

// Maps an application id onto the Patch content-meta version string used by
// game-update checks. Empty when the ncm scan was incomplete (CheckError);
// "0" when the scan succeeded and no patch is installed.
inline std::string installedPatchVersionString(
    uint64_t applicationId,
    const std::unordered_map<uint64_t, uint32_t>& patchVersions,
    bool patchMetaComplete) {
    if (!patchMetaComplete)
        return {};
    const auto patch = patchVersions.find(applicationId | 0x800ULL);
    return patch == patchVersions.end() ? "0"
                                        : std::to_string(patch->second);
}

// Content-meta revisions are decimal counters, not display versions.
inline bool parseTitleVersionDecimal(const std::string& text, uint64_t& out) {
    if (text.empty())
        return false;
    uint64_t value = 0;
    for (unsigned char c : text) {
        if (c < '0' || c > '9')
            return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

inline std::string formatTitleVersion(const std::string& decimal) {
    uint64_t value = 0;
    if (!parseTitleVersionDecimal(decimal, value))
        return {};
    return "v" + std::to_string(value);
}

inline bool titleVersionIsNewer(const std::string& latest,
                                const std::string& installed) {
    uint64_t latestValue = 0;
    uint64_t installedValue = 0;
    return parseTitleVersionDecimal(latest, latestValue) &&
           parseTitleVersionDecimal(installed, installedValue) &&
           latestValue > installedValue;
}

// SD layout for LayeredFS mods: <sdRoot>/atmosphere/contents/<TITLEID>/.
// Pure string build; the caller scans the result. The title id is
// normalised onto the base application id first, so a Patch id (…800) still
// finds the mods installed under the base id (…000). Empty when the title
// id is not a 16-hex id. C++17, no filesystem dependency.
inline std::string layeredFsModDirForTitle(const std::string& sdRoot,
                                            const std::string& titleId) {
    uint64_t parsed = 0;
    if (!InstalledTitleService::parseTitleId(titleId, parsed))
        return {};
    const std::string base = InstalledTitleService::formatTitleId(
        InstalledTitleService::nxBaseApplicationId(parsed));
    std::string root = sdRoot;
    while (!root.empty() && root.back() == '/')
        root.pop_back();
    if (root.empty())
        return {};
    return root + "/atmosphere/contents/" + base;
}

// Copies display_version out of a raw NACP char field. The field may lack a
// NUL when it fills all 16 bytes; trailing NULs and anything after the
// first NUL are dropped. Empty when the field is all NUL/empty.
inline std::string nacpDisplayVersionString(const char* field, size_t size) {
    if (!field || size == 0)
        return {};
    size_t length = 0;
    while (length < size && field[length] != '\0')
        ++length;
    // Trim trailing spaces some titles pad with.
    while (length > 0 &&
           (field[length - 1] == ' ' || field[length - 1] == '\0'))
        --length;
    return std::string(field, length);
}

// Prefer the NACP display version; retain the content-meta revision for
// identifying the installed patch, e.g. "3.0.5 (v1376256)".
inline std::string formatInstalledVersionLabel(
    const std::string& decimalVersion, const std::string& displayVersion) {
    const std::string revision = formatTitleVersion(decimalVersion);
    if (!revision.empty() && !displayVersion.empty())
        return displayVersion + " (" + revision + ")";
    if (!revision.empty())
        return revision;
    return displayVersion;
}

// True when a directory exists and holds at least one entry besides "."
// and "..". Implemented in installed_title_service.cpp (POSIX opendir so
// the Switch and PC builds share it); false on any error, including
// ENOENT (no mods installed).
bool directoryHasEntries(const std::string& path);

// True when <sdRoot>/atmosphere/contents/<base title id>/ exists and is
// non-empty. False for a malformed title id or any filesystem error.
bool titleHasLayeredFsMods(const std::string& sdRoot,
                            const std::string& titleId);

} // namespace pipensx
