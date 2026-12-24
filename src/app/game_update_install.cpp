#include "game_update_install.hpp"
#include "installed_title_service.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <unordered_set>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace pipensx {
namespace {

// Strict decimal parse ("131072"); rejects signs, whitespace and overflow —
// strtoull would happily turn "1.2.3" into 1 and match a [v1] package.
bool parseDecimal(const std::string& text, uint64_t& out) {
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

// First "[vN]" numeric tag in a file name
// ("Minecraft [0100D71004694800][v10092544].nsp" -> 10092544). Returns false
// when the name carries no numeric [vN] tag.
bool fileVersionTag(const std::string& path, uint64_t& value) {
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    for (size_t i = 0; i + 2 < lower.size(); ++i) {
        if (lower[i] == '[' && lower[i + 1] == 'v' &&
            lower[i + 2] >= '0' && lower[i + 2] <= '9') {
            char* end = nullptr;
            const unsigned long long v =
                strtoull(lower.c_str() + i + 2, &end, 10);
            if (end != lower.c_str() + i + 2) {
                value = static_cast<uint64_t>(v);
                return true;
            }
        }
    }
    return false;
}

bool isUpdateFile(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    const std::string filename = slash == std::string::npos ? path : path.substr(slash + 1);
    uint64_t tag = 0;
    if (fileVersionTag(filename, tag) && tag == 0)
        return false;
    std::string lower = filename;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    if (containsDelimitedWord(lower, "update", 6) ||
        containsDelimitedWord(lower, "patch", 5) ||
        containsDelimitedWord(lower, "upd", 3))
        return true;
    // "[vN]" with a non-zero N — release bundles tag the bundled update
    // version in the file name, and the base package usually carries "[v0]".
    for (size_t i = 0; i + 2 < lower.size(); ++i) {
        if (lower[i] == '[' && lower[i + 1] == 'v' &&
            lower[i + 2] >= '1' && lower[i + 2] <= '9')
            return true;
    }
    return false;
}

// Every 16-hex title id embedded in a file path, uppercased.
std::vector<std::string> titleIdsInPath(const std::string& path) {
    std::vector<std::string> ids;
    for (size_t i = 0; i + 16 <= path.size(); ++i) {
        std::string candidate = path.substr(i, 16);
        uint64_t parsed = 0;
        if (InstalledTitleService::parseTitleId(candidate, parsed)) {
            ids.push_back(InstalledTitleService::formatTitleId(parsed));
            i += 15;
        }
    }
    return ids;
}

std::string normalizeNxBaseTitleId(const std::string& titleId) {
    uint64_t parsed = 0;
    if (!InstalledTitleService::parseTitleId(titleId, parsed))
        return {};
    return InstalledTitleService::formatTitleId(
        InstalledTitleService::nxBaseApplicationId(parsed));
}

// Scene releases tag the Patch package with …800, not the base …000.
// DLC (low 12 bits >= 0x1000) shares the base id and must not match here.
bool pathHasBaseOrPatchTitleId(const std::string& path,
                               const std::string& titleId) {
    if (titleId.empty())
        return true;
    const std::string wanted = normalizeNxBaseTitleId(titleId);
    if (wanted.empty())
        return false;
    for (const std::string& id : titleIdsInPath(path)) {
        uint64_t parsed = 0;
        if (!InstalledTitleService::parseTitleId(id, parsed))
            continue;
        if (normalizeNxBaseTitleId(id) != wanted)
            continue;
        const uint64_t low = parsed & 0x1FFFULL;
        if (low == 0 || low == 0x800ULL)
            return true;
    }
    return false;
}

// Base packages keep the application id in the file name (…000), not …800.
bool pathHasTitleId(const std::string& path, const std::string& titleId) {
    if (titleId.empty())
        return true;
    std::string lowerPath = path;
    std::string lowerId = titleId;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    std::transform(lowerId.begin(), lowerId.end(), lowerId.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return lowerPath.find(lowerId) != std::string::npos;
}

bool isBasePackageFile(const TorrentPreview::File& file,
                       const std::string& titleId) {
    if (!file.package || !pathHasTitleId(file.path, titleId) ||
        isUpdateFile(file.path))
        return false;
    uint64_t tag = 0;
    return !fileVersionTag(file.path, tag) || tag == 0;
}

bool isLikelyModPackage(const std::string& path) {
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return containsDelimitedWord(lower, "mod", 3) ||
           lower.find("exefs") != std::string::npos ||
           lower.find("romfs") != std::string::npos;
}

// Missing catalog IDs must not suppress a bundle's DLC. Infer only a single
// application family; a multi-game collection still needs the file chooser.
std::string uniqueBundleTitleId(const TorrentPreview& preview) {
    std::string base;
    for (const auto& file : preview.files) {
        if (!file.package || isLikelyModPackage(file.path))
            continue;
        for (const auto& id : titleIdsInPath(file.path)) {
            const std::string candidate = normalizeNxBaseTitleId(id);
            if (!base.empty() && base != candidate)
                return {};
            base = candidate;
        }
    }
    return base;
}

bool isDlcPackagePath(const std::string& path) {
    bool baseOrPatch = false;
    for (const auto& id : titleIdsInPath(path)) {
        uint64_t parsed = 0;
        if (InstalledTitleService::parseTitleId(id, parsed)) {
            const uint64_t low = parsed & 0x1FFFULL;
            if (low >= 0x1000ULL)
                return true;
            if (low == 0 || low == 0x800ULL)
                baseOrPatch = true;
        }
    }
    if (baseOrPatch)
        return false;
    const size_t slash = path.find_last_of("/\\");
    std::string lower = slash == std::string::npos ? path : path.substr(slash + 1);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return lower.find("dlc") != std::string::npos;
}

bool hasPatchTitleId(const std::string& path) {
    for (const auto& id : titleIdsInPath(path)) {
        uint64_t parsed = 0;
        if (InstalledTitleService::parseTitleId(id, parsed) &&
            (parsed & 0x1FFFULL) == 0x800ULL)
            return true;
    }
    return false;
}

// Prefer a non-mod path, then the larger file, then the earlier index.
size_t pickBestPackage(const TorrentPreview& preview,
                       const std::vector<size_t>& candidates) {
    size_t best = preview.files.size();
    uint64_t bestLen = 0;
    bool bestMod = true;
    for (const size_t i : candidates) {
        if (i >= preview.files.size())
            continue;
        const bool mod = isLikelyModPackage(preview.files[i].path);
        const uint64_t len = preview.files[i].length;
        const bool better =
            best == preview.files.size() ||
            (mod != bestMod && !mod) ||
            (mod == bestMod && len > bestLen) ||
            (mod == bestMod && len == bestLen && i < best);
        if (better) {
            best = i;
            bestLen = len;
            bestMod = mod;
        }
    }
    return best;
}

std::string addOnContentId(const std::string& path,
                           const std::string& wantedBase) {
    if (wantedBase.empty())
        return {};
    for (const std::string& id : titleIdsInPath(path)) {
        if (normalizeNxBaseTitleId(id) != wantedBase)
            continue;
        uint64_t parsed = 0;
        if (!InstalledTitleService::parseTitleId(id, parsed))
            continue;
        if ((parsed & 0x1FFFULL) >= 0x1000ULL)
            return id;
    }
    return {};
}

bool fileInstalling(const std::vector<uint8_t>& actions, size_t i) {
    return i < actions.size() &&
           actions[i] == static_cast<uint8_t>(FileAction::Install);
}

std::unordered_set<std::string> normalizedSet(
    const std::vector<std::string>& values) {
    std::unordered_set<std::string> out;
    out.reserve(values.size());
    for (const std::string& value : values) {
        uint64_t parsed = 0;
        if (InstalledTitleService::parseTitleId(value, parsed))
            out.insert(InstalledTitleService::formatTitleId(parsed));
    }
    return out;
}

} // namespace

std::vector<size_t> updateVersionMatches(const TorrentPreview& preview,
                                         const std::string& latestVersion,
                                         const std::string& titleId) {
    std::vector<size_t> matches;
    uint64_t wanted = 0;
    if (!parseDecimal(latestVersion, wanted) || wanted == 0)
        return matches;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        uint64_t tag = 0;
        if (preview.files[i].package &&
            pathHasBaseOrPatchTitleId(preview.files[i].path, titleId) &&
            fileVersionTag(preview.files[i].path, tag) && tag == wanted)
            matches.push_back(i);
    }
    return matches;
}

std::vector<uint8_t> selectFiles(const TorrentPreview& preview,
                                 const std::vector<size_t>& picks) {
    std::vector<uint8_t> actions(
        preview.files.size(), static_cast<uint8_t>(FileAction::Skip));
    for (const size_t i : picks) {
        if (i < actions.size())
            actions[i] = static_cast<uint8_t>(FileAction::Install);
    }
    return actions;
}

std::vector<uint8_t> selectUpdateFiles(const TorrentPreview& preview,
                                       const std::string& latestVersion,
                                       const std::string& titleId) {
    const std::vector<size_t> matches =
        updateVersionMatches(preview, latestVersion, titleId);
    if (!matches.empty())
        return selectFiles(preview, matches);

    std::vector<size_t> marked;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        if (preview.files[i].package &&
            pathHasBaseOrPatchTitleId(preview.files[i].path, titleId) &&
            isUpdateFile(preview.files[i].path))
            marked.push_back(i);
    }
    if (!marked.empty()) {
        // No exact tag: install only the highest-tagged marked package, so a
        // stray marker cannot drag unrelated packages along.
        uint64_t bestTag = 0;
        bool haveBest = false;
        std::vector<size_t> best;
        for (const size_t i : marked) {
            uint64_t tag = 0;
            const bool hasTag = fileVersionTag(preview.files[i].path, tag);
            if (hasTag) {
                if (!haveBest || tag > bestTag) {
                    bestTag = tag;
                    haveBest = true;
                    best = {i};
                } else if (tag == bestTag) {
                    best.push_back(i);
                }
            } else if (!haveBest) {
                best.push_back(i);
            }
        }
        return selectFiles(preview, best.empty() ? marked : best);
    }

    // Nothing identifiable: leave everything Skip so the chooser opens with
    // no preselection (Continue stays disabled until the user picks).
    return selectFiles(preview, {});
}

std::vector<uint8_t> selectSmartInstallFiles(
    const TorrentPreview& preview,
    bool titleInstalled,
    const std::string& installedVersion,
    const std::string& latestVersion,
    const std::string& titleId,
    const std::vector<std::string>& installedDlcIds) {
    if (preview.files.empty())
        return {};

    std::vector<uint8_t> actions(
        preview.files.size(), static_cast<uint8_t>(FileAction::Skip));

    const std::string bundleTitleId = uniqueBundleTitleId(preview);
    const std::string wantedTitleId = titleId.empty() ? bundleTitleId
                                                     : normalizeNxBaseTitleId(titleId);
    if (!titleId.empty() && wantedTitleId.empty())
        return actions;
    if (titleId.empty() && bundleTitleId.empty()) {
        // An ID-free single package is still useful, but multiple identified
        // applications must never be combined into one inferred selection.
        for (const auto& file : preview.files)
            if (file.package && !isLikelyModPackage(file.path) &&
                !titleIdsInPath(file.path).empty())
                return actions;
    }
    std::vector<size_t> updates;
    uint64_t highestTag = 0;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const auto& file = preview.files[i];
        if (!file.package || isLikelyModPackage(file.path) ||
            isDlcPackagePath(file.path))
            continue;
        const bool matches = pathHasBaseOrPatchTitleId(file.path, wantedTitleId);
        const bool untaggedId = titleIdsInPath(file.path).empty() &&
            !wantedTitleId.empty() && bundleTitleId == wantedTitleId;
        if ((!matches && !untaggedId) ||
            (!isUpdateFile(file.path) && !hasPatchTitleId(file.path)))
            continue;
        updates.push_back(i);
        uint64_t tag = 0;
        if (fileVersionTag(file.path, tag))
            highestTag = std::max(highestTag, tag);
    }
    // Prefer the highest [vN] actually in this torrent so a stale catalog
    // latestVersion cannot pin an older bundled patch (or miss a newer one).
    std::string latest = highestTag > 0 ? std::to_string(highestTag) : std::string{};
    uint64_t latestValue = 0;
    if (!parseDecimal(latest, latestValue) || latestValue == 0) {
        latest = latestVersion;
        latestValue = 0;
        parseDecimal(latest, latestValue);
    }

    if (!titleInstalled) {
        std::vector<size_t> bases;
        for (size_t i = 0; i < preview.files.size(); ++i)
            if (isBasePackageFile(preview.files[i], wantedTitleId) &&
                !isDlcPackagePath(preview.files[i].path) &&
                !hasPatchTitleId(preview.files[i].path))
                bases.push_back(i);
        const size_t base = pickBestPackage(preview, bases);
        if (base < actions.size())
            actions[base] = static_cast<uint8_t>(FileAction::Install);
    }

    uint64_t installed = 0;
    const bool haveInstalled = parseDecimal(installedVersion, installed);
    const bool wantUpdate =
        (!titleInstalled && !updates.empty()) ||
        (latestValue > 0 && titleInstalled && haveInstalled && latestValue > installed);
    if (wantUpdate) {
        updates.erase(std::remove_if(updates.begin(), updates.end(),
            [&](size_t i) {
                uint64_t tag = 0;
                const bool tagged = fileVersionTag(preview.files[i].path, tag);
                return highestTag > 0 ? (!tagged || tag != highestTag)
                                      : (tagged && tag == 0);
            }), updates.end());
        // Without numeric versions multiple patches cannot be ordered safely.
        if (highestTag == 0 && updates.size() > 1)
            updates.clear();
        const size_t picked = pickBestPackage(preview, updates);
        if (picked < actions.size())
            actions[picked] = static_cast<uint8_t>(FileAction::Install);
    }

    // Unique AddOnContent per title id, largest file wins on duplicates.
    const std::string wantedBase = wantedTitleId;
    if (!wantedBase.empty()) {
        const std::unordered_set<std::string> installedDlc =
            normalizedSet(installedDlcIds);
        std::map<std::string, size_t> bestDlc;
        for (size_t i = 0; i < preview.files.size(); ++i) {
            if (!preview.files[i].package)
                continue;
            const std::string id =
                addOnContentId(preview.files[i].path, wantedBase);
            if (id.empty() || installedDlc.count(id) != 0)
                continue;
            const auto found = bestDlc.find(id);
            if (found == bestDlc.end()) {
                bestDlc.emplace(id, i);
                continue;
            }
            const size_t current = found->second;
            const size_t picked =
                pickBestPackage(preview, {current, i});
            found->second = picked;
        }
        for (const auto& entry : bestDlc)
            if (entry.second < actions.size())
                actions[entry.second] = static_cast<uint8_t>(FileAction::Install);
    }

    return actions;
}

std::vector<uint8_t> selectArchiveRestoreFiles(
    const TorrentPreview& preview,
    const std::string& titleId,
    const std::string& targetUpdateVersion,
    const std::vector<std::string>& targetDlcIds) {
    if (preview.files.empty())
        return {};

    std::vector<uint8_t> actions(
        preview.files.size(), static_cast<uint8_t>(FileAction::Skip));

    const std::string bundleTitleId = uniqueBundleTitleId(preview);
    const std::string wantedTitleId = titleId.empty()
        ? bundleTitleId
        : normalizeNxBaseTitleId(titleId);
    if (!titleId.empty() && wantedTitleId.empty())
        return actions;

    // 1. Base game package (always required when restoring an archived game).
    {
        std::vector<size_t> bases;
        for (size_t i = 0; i < preview.files.size(); ++i) {
            if (isBasePackageFile(preview.files[i], wantedTitleId) &&
                !isDlcPackagePath(preview.files[i].path) &&
                !hasPatchTitleId(preview.files[i].path))
                bases.push_back(i);
        }
        // Single-title torrents whose base filename omits the title id.
        if (bases.empty() && !wantedTitleId.empty() &&
            bundleTitleId == wantedTitleId) {
            for (size_t i = 0; i < preview.files.size(); ++i) {
                if (preview.files[i].package &&
                    titleIdsInPath(preview.files[i].path).empty() &&
                    !isUpdateFile(preview.files[i].path) &&
                    !isDlcPackagePath(preview.files[i].path) &&
                    !isLikelyModPackage(preview.files[i].path))
                    bases.push_back(i);
            }
        }
        const size_t base = pickBestPackage(preview, bases);
        if (base < actions.size())
            actions[base] = static_cast<uint8_t>(FileAction::Install);
    }

    // 2. Patch package: only when the archived game had a non-zero update.
    uint64_t wantedVersion = 0;
    const bool wantPatch = parseDecimal(targetUpdateVersion, wantedVersion) &&
                           wantedVersion > 0;
    if (wantPatch) {
        const std::vector<size_t> exact =
            updateVersionMatches(preview, targetUpdateVersion, wantedTitleId);
        if (!exact.empty()) {
            const size_t picked = pickBestPackage(preview, exact);
            if (picked < actions.size())
                actions[picked] = static_cast<uint8_t>(FileAction::Install);
        } else {
            // Exact archived patch is no longer present: fall back to the
            // newest available patch in this torrent.
            std::vector<size_t> updates;
            uint64_t highestTag = 0;
            for (size_t i = 0; i < preview.files.size(); ++i) {
                const auto& file = preview.files[i];
                if (!file.package || isLikelyModPackage(file.path) ||
                    isDlcPackagePath(file.path))
                    continue;
                const bool matches =
                    pathHasBaseOrPatchTitleId(file.path, wantedTitleId);
                const bool untaggedId = titleIdsInPath(file.path).empty() &&
                    !wantedTitleId.empty() && bundleTitleId == wantedTitleId;
                if ((!matches && !untaggedId) ||
                    (!isUpdateFile(file.path) && !hasPatchTitleId(file.path)))
                    continue;
                updates.push_back(i);
                uint64_t tag = 0;
                if (fileVersionTag(file.path, tag))
                    highestTag = std::max(highestTag, tag);
            }
            updates.erase(std::remove_if(updates.begin(), updates.end(),
                [&](size_t i) {
                    uint64_t tag = 0;
                    const bool tagged = fileVersionTag(preview.files[i].path, tag);
                    return highestTag > 0 ? (!tagged || tag != highestTag)
                                          : (tagged && tag == 0);
                }), updates.end());
            if (highestTag == 0 && updates.size() > 1)
                updates.clear();
            const size_t picked = pickBestPackage(preview, updates);
            if (picked < actions.size())
                actions[picked] = static_cast<uint8_t>(FileAction::Install);
        }
    }

    // 3. DLC packages: restore strictly the DLC title IDs that were installed.
    if (!wantedTitleId.empty() && !targetDlcIds.empty()) {
        const std::unordered_set<std::string> wantedDlc =
            normalizedSet(targetDlcIds);
        std::map<std::string, size_t> bestDlc;
        for (size_t i = 0; i < preview.files.size(); ++i) {
            if (!preview.files[i].package)
                continue;
            const std::string id =
                addOnContentId(preview.files[i].path, wantedTitleId);
            if (id.empty() || wantedDlc.count(id) == 0)
                continue;
            const auto found = bestDlc.find(id);
            if (found == bestDlc.end()) {
                bestDlc.emplace(id, i);
                continue;
            }
            found->second = pickBestPackage(preview, {found->second, i});
        }
        for (const auto& entry : bestDlc) {
            if (entry.second < actions.size())
                actions[entry.second] = static_cast<uint8_t>(FileAction::Install);
        }
    }

    return actions;
}

bool smartInstallNeedsChooser(const TorrentPreview& preview,
                              const std::vector<uint8_t>& actions) {
    // ID-free packages could be a patch or DLC. Do not silently queue only
    // the base while leaving an unidentifiable package behind.
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const auto& file = preview.files[i];
        if (file.package && !fileInstalling(actions, i) &&
            !isLikelyModPackage(file.path) && titleIdsInPath(file.path).empty())
            return true;
    }
    return false;
}

std::vector<uint8_t> overlappingSelectionConflicts(
    const TorrentPreview& preview, const std::vector<uint8_t>& actions) {
    std::vector<uint8_t> conflicts(preview.files.size(), 0);
    std::map<std::string, std::vector<size_t>> bases;
    std::map<std::string, std::vector<size_t>> patches;
    std::map<std::string, std::vector<size_t>> dlc;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        if (!preview.files[i].package || !fileInstalling(actions, i))
            continue;
        std::string baseId;
        std::string dlcId;
        for (const std::string& id : titleIdsInPath(preview.files[i].path)) {
            uint64_t parsed = 0;
            if (!InstalledTitleService::parseTitleId(id, parsed))
                continue;
            const uint64_t low = parsed & 0x1FFFULL;
            if (low >= 0x1000ULL)
                dlcId = id;
            else if (low == 0 || low == 0x800ULL)
                baseId = normalizeNxBaseTitleId(id);
        }
        if (!dlcId.empty()) {
            dlc[dlcId].push_back(i);
            continue;
        }
        if (baseId.empty())
            continue;
        if (isBasePackageFile(preview.files[i], baseId))
            bases[baseId].push_back(i);
        else
            patches[baseId].push_back(i);
    }
    auto mark = [&conflicts](const std::vector<size_t>& group) {
        if (group.size() < 2)
            return;
        for (const size_t i : group)
            if (i < conflicts.size())
                conflicts[i] = 1;
    };
    for (const auto& entry : bases)
        mark(entry.second);
    for (const auto& entry : patches)
        mark(entry.second);
    for (const auto& entry : dlc)
        mark(entry.second);
    return conflicts;
}

std::string updateMagnetFor(const std::string& infoHash,
                            const CatalogEntry* entry) {
    if (entry && !entry->magnetUri.empty())
        return entry->magnetUri;
    // The metadata index is RuTracker-derived, and MagnetResolver only
    // accepts RuTracker trackers, so the fallback carries the canonical
    // mirror (resolveToFile bakes all mirrors into the announce list).
    return "magnet:?xt=urn:btih:" + infoHash +
           "&tr=http://bt.t-ru.org/ann?magnet";
}

UpdatePreflight describeUpdatePreflight(const InstalledTitle& installed,
                                         const std::string& latestVersion,
                                         bool titleInstalled) {
    UpdatePreflight pre;
    pre.titleInstalled = titleInstalled;
    pre.installedXyz = formatTitleVersion(installed.version);
    pre.targetXyz = formatTitleVersion(latestVersion);
    pre.displayVersion = installed.displayVersion;
    pre.hasMods = installed.hasLayeredFsMods;
    return pre;
}

std::string formatRequiredHosVersion(uint32_t requiredSystemVersion) {
    if (requiredSystemVersion == 0)
        return {};
    const unsigned major =
        static_cast<unsigned>((requiredSystemVersion >> 26) & 0x3f);
    const unsigned minor =
        static_cast<unsigned>((requiredSystemVersion >> 20) & 0x3f);
    const unsigned micro =
        static_cast<unsigned>((requiredSystemVersion >> 16) & 0xfu);
    return std::to_string(major) + "." + std::to_string(minor) + "." +
           std::to_string(micro);
}

uint32_t makeRequiredSystemVersion(unsigned major, unsigned minor,
                                   unsigned micro) {
    return ((static_cast<uint32_t>(major) & 0x3fu) << 26) |
           ((static_cast<uint32_t>(minor) & 0x3fu) << 20) |
           ((static_cast<uint32_t>(micro) & 0xfu) << 16);
}

bool updateRequiresNewerHos(uint32_t requiredSystemVersion,
                             unsigned hosMajor, unsigned hosMinor,
                             unsigned hosMicro) {
    if (requiredSystemVersion == 0)
        return false;
    const unsigned needMajor =
        static_cast<unsigned>((requiredSystemVersion >> 26) & 0x3f);
    const unsigned needMinor =
        static_cast<unsigned>((requiredSystemVersion >> 20) & 0x3f);
    const unsigned needMicro =
        static_cast<unsigned>((requiredSystemVersion >> 16) & 0xfu);
    if (needMajor != hosMajor)
        return needMajor > hosMajor;
    if (needMinor != hosMinor)
        return needMinor > hosMinor;
    return needMicro > hosMicro;
}

UpdateFailureHint classifyUpdateFailure(const std::string& installError,
                                        bool hasMods,
                                        uint32_t requiredSystemVersion,
                                        unsigned hosMajor, unsigned hosMinor,
                                        unsigned hosMicro) {
    std::string lower = installError;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    // "0x00000291" (ticket) contains "0291"; "0x291" is the short form.
    if (lower.find("0291") != std::string::npos ||
        lower.find("0x291") != std::string::npos ||
        lower.find("sys-patch") != std::string::npos ||
        lower.find("syspatch") != std::string::npos ||
        lower.find("sigpatch") != std::string::npos ||
        lower.find("sig-patch") != std::string::npos ||
        lower.find("signature patch") != std::string::npos)
        return UpdateFailureHint::SigPatches;
    if (updateRequiresNewerHos(requiredSystemVersion, hosMajor, hosMinor,
                               hosMicro))
        return UpdateFailureHint::NeedsNewHos;
    if (hasMods)
        return UpdateFailureHint::ModConflict;
    return UpdateFailureHint::None;
}

std::string formatUpdateFailureHint(UpdateFailureHint hint,
                                    const std::string& targetXyz,
                                    uint32_t requiredSystemVersion) {
    switch (hint) {
    case UpdateFailureHint::ModConflict: {
        std::string text =
            "If the game closes on launch after this update, remove the "
            "mods in atmosphere/contents/ for this title (or update the "
            "mods to match the new version) and try again.";
        if (!targetXyz.empty())
            text = "Update v" + targetXyz + " may conflict with the "
                     "installed mods. " + text;
        return text;
    }
    case UpdateFailureHint::NeedsNewHos: {
        const std::string need =
            formatRequiredHosVersion(requiredSystemVersion);
        if (!need.empty() && !targetXyz.empty())
            return "Update v" + targetXyz + " requires system " + need +
                   ". Update the firmware before launching it.";
        if (!need.empty())
            return "This update requires system " + need +
                   ". Update the firmware before launching it.";
        return "This update needs newer firmware. Update the firmware "
               "before launching it.";
    }
    case UpdateFailureHint::SigPatches:
        return "Title ticket import failed (0x291). Update sys-patch / "
               "sigpatches for this firmware, then reinstall the update.";
    case UpdateFailureHint::None:
    default:
        return {};
    }
}

std::string formatHosTriple(unsigned major, unsigned minor, unsigned micro) {
    if (major == 0)
        return {};
    return std::to_string(major) + "." + std::to_string(minor) + "." +
           std::to_string(micro);
}

uint32_t minHosVersionForKeyGeneration(uint8_t keyGeneration) {
    // Horizon OS NCA keyGeneration -> minimum HOS version table.
    // keyGeneration 0 and 1 both correspond to MasterKey 00 (HOS 1.0.0).
    switch (keyGeneration) {
        case 0:
        case 1:  return 0;
        case 2:  return makeRequiredSystemVersion(2, 0, 0);
        case 3:  return makeRequiredSystemVersion(3, 0, 0);
        case 4:  return makeRequiredSystemVersion(3, 0, 1);
        case 5:  return makeRequiredSystemVersion(4, 0, 0);
        case 6:  return makeRequiredSystemVersion(5, 0, 0);
        case 7:  return makeRequiredSystemVersion(6, 0, 0);
        case 8:  return makeRequiredSystemVersion(6, 2, 0);
        case 9:  return makeRequiredSystemVersion(7, 0, 0);
        case 10: return makeRequiredSystemVersion(8, 1, 0);
        case 11: return makeRequiredSystemVersion(9, 0, 0);
        case 12: return makeRequiredSystemVersion(9, 1, 0);
        case 13: return makeRequiredSystemVersion(12, 1, 0);
        case 14: return makeRequiredSystemVersion(13, 0, 0);
        case 15: return makeRequiredSystemVersion(14, 0, 0);
        case 16: return makeRequiredSystemVersion(15, 0, 0);
        case 17: return makeRequiredSystemVersion(16, 0, 0);
        case 18: return makeRequiredSystemVersion(17, 0, 0);
        case 19: return makeRequiredSystemVersion(18, 0, 0);
        case 20: return makeRequiredSystemVersion(19, 0, 0);
        case 21: return makeRequiredSystemVersion(20, 0, 0);
        case 22: return makeRequiredSystemVersion(21, 0, 0);
        default:
            // Forward-compatible mapping for future major HOS releases.
            return makeRequiredSystemVersion(
                static_cast<unsigned>(keyGeneration - 1), 0, 0);
    }
}

uint8_t maxKeyGenerationForHos(unsigned hosMajor, unsigned hosMinor,
                               unsigned hosMicro) {
    if (hosMajor == 0)
        return 0;
    const uint32_t current =
        makeRequiredSystemVersion(hosMajor, hosMinor, hosMicro);
    uint8_t best = 1;
    // Check known generations 2..32 and pick the highest whose min HOS <= current.
    for (uint8_t kg = 2; kg <= 32; ++kg) {
        const uint32_t minHos = minHosVersionForKeyGeneration(kg);
        if (minHos != 0 && minHos <= current)
            best = kg;
    }
    return best;
}

uint32_t parseRequiredHosFromNote(const std::string& note) {
    if (note.empty())
        return 0;
    std::string lower = note;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    // Look for firmware keyword anchors ("fw", "hos", "ofw", "cfw", "firmware",
    // "прошивка", "система") followed within a short window by X.Y or X.Y.Z.
    static constexpr const char* kAnchors[] = {
        "hos", "ofw", "cfw", "fw", "firmware", "system",
        "\xd0\xbf\xd1\x80\xd0\xbe\xd1\x88\xd0\xb8\xd0\xb2\xd0\xba", // прошивк
        "\xd1\x81\xd0\xb8\xd1\x81\xd1\x82\xd0\xb5\xd0\xbc",         // систем
    };

    auto parseTripleAt = [&](size_t start, size_t limit) -> uint32_t {
        for (size_t i = start; i < limit; ++i) {
            if (!std::isdigit(static_cast<unsigned char>(lower[i])))
                continue;
            // Ensure not mid-number or mid-word (e.g. "60fps" or "1080p").
            if (i > 0 && std::isalnum(static_cast<unsigned char>(lower[i - 1])))
                continue;
            size_t p = i;
            unsigned maj = 0, min = 0, mic = 0;
            while (p < lower.size() &&
                   std::isdigit(static_cast<unsigned char>(lower[p]))) {
                maj = maj * 10 + static_cast<unsigned>(lower[p] - '0');
                ++p;
            }
            if (maj < 1 || maj > 63 || p >= lower.size() || lower[p] != '.')
                continue;
            ++p;
            if (p >= lower.size() ||
                !std::isdigit(static_cast<unsigned char>(lower[p])))
                continue;
            while (p < lower.size() &&
                   std::isdigit(static_cast<unsigned char>(lower[p]))) {
                min = min * 10 + static_cast<unsigned>(lower[p] - '0');
                ++p;
            }
            if (min > 63)
                continue;
            if (p < lower.size() && lower[p] == '.' && p + 1 < lower.size() &&
                std::isdigit(static_cast<unsigned char>(lower[p + 1]))) {
                ++p;
                while (p < lower.size() &&
                       std::isdigit(static_cast<unsigned char>(lower[p]))) {
                    mic = mic * 10 + static_cast<unsigned>(lower[p] - '0');
                    ++p;
                }
                if (mic > 15)
                    continue;
            }
            return makeRequiredSystemVersion(maj, min, mic);
        }
        return 0;
    };

    uint32_t best = 0;
    for (const char* anchor : kAnchors) {
        const std::string needle(anchor);
        size_t pos = 0;
        while ((pos = lower.find(needle, pos)) != std::string::npos) {
            const bool wordStart =
                pos == 0 ||
                !std::isalnum(static_cast<unsigned char>(lower[pos - 1]));
            const size_t after = pos + needle.size();
            if (wordStart) {
                const size_t windowEnd =
                    std::min(lower.size(), after + 24);
                const uint32_t parsed = parseTripleAt(after, windowEnd);
                if (parsed > best)
                    best = parsed;
            }
            pos = after;
        }
    }
    return best;
}

HosCompatibilityResult evaluateHosCompatibility(
    uint32_t cnmtRequiredSystemVersion,
    uint8_t ncaKeyGeneration,
    unsigned hosMajor, unsigned hosMinor, unsigned hosMicro) {
    HosCompatibilityResult out;
    if (hosMajor == 0)
        return out;

    out.consoleHosText = formatHosTriple(hosMajor, hosMinor, hosMicro);

    // 1. NCA keyGeneration exceeding console max MasterKey is a hard block:
    // the console cannot decrypt the NCA at all.
    const uint8_t maxKg = maxKeyGenerationForHos(hosMajor, hosMinor, hosMicro);
    if (ncaKeyGeneration > 1 && ncaKeyGeneration > maxKg) {
        out.verdict = HosCompatVerdict::BlockKeyGeneration;
        out.requiredKeyGeneration = ncaKeyGeneration;
        out.requiredSystemVersion =
            minHosVersionForKeyGeneration(ncaKeyGeneration);
        out.requiredHosText =
            formatRequiredHosVersion(out.requiredSystemVersion);
        return out;
    }

    // 2. CNMT required_system_version > console HOS: warn (in-app zeroes it,
    // while eShop native nim enforces it).
    if (updateRequiresNewerHos(cnmtRequiredSystemVersion, hosMajor, hosMinor,
                               hosMicro)) {
        out.verdict = HosCompatVerdict::WarnCnmtVersion;
        out.requiredSystemVersion = cnmtRequiredSystemVersion;
        out.requiredHosText =
            formatRequiredHosVersion(cnmtRequiredSystemVersion);
        return out;
    }

    return out;
}

void queryConsoleHosVersion(unsigned& major, unsigned& minor, unsigned& micro) {
#ifdef __SWITCH__
    const u32 ver = hosversionGet();
    major = HOSVER_MAJOR(ver);
    minor = HOSVER_MINOR(ver);
    micro = HOSVER_MICRO(ver);
#else
    major = 0;
    minor = 0;
    micro = 0;
#endif
}

} // namespace pipensx
