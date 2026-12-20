#pragma once

#include "download_manager.hpp"
#include "nx_file_types.hpp"
#include "port_archive_choice.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace pipensx {
namespace {

inline std::string portSelectionLower(std::string value) {
    for (char& ch : value)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    return value;
}

inline std::string torrentLogicalPath(const TorrentPreview& preview,
                                      const TorrentPreview::File& file) {
    return preview.multi ? preview.name + "/" + file.path : file.path;
}

inline std::string portParentPath(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

inline void addPortRoot(std::vector<std::string>& roots,
                        const std::string& root) {
    const std::string folded = portSelectionLower(root);
    for (const std::string& existing : roots)
        if (existing == folded)
            return;
    roots.push_back(folded);
}

inline std::vector<std::string> candidatePortPayloadRoots(
    const TorrentPreview& preview) {
    std::vector<std::string> roots;
    bool packaged = false;
    for (const auto& file : preview.files) packaged = packaged || file.package;
    for (const TorrentPreview::File& file : preview.files) {
        if (file.package || file.cartridge || isPortArchiveName(file.path) ||
            isLayeredFsRomfsPath(file.path) || isLayeredFsExefsPath(file.path) ||
            isLayeredFsCheatsPath(file.path) ||
            isAtmosphereExefsPatchesPath(file.path))
            continue;
        if (packaged && isBundledInstallerNro(file.path))
            continue;
        const std::string logical = torrentLogicalPath(preview, file);
        std::string relative, root;
        const bool switchTree = switchPayloadRelativePath(logical, relative, &root);
        if (!hasNroExtension(file.path) && !(packaged && switchTree)) continue;
        if (!switchTree)
            root = portParentPath(logical);
        addPortRoot(roots, root);
    }
    return roots;
}

inline bool pathUnderPortRoot(const std::string& logical,
                              const std::string& root) {
    const std::string folded = portSelectionLower(logical);
    // An NRO sitting at the torrent root has an empty parent. Treat that
    // the same way archive mapping treats an empty extract root: every
    // non-package file belongs to the payload (`Game.nro` plus `data/…`).
    if (root.empty())
        return true;
    return folded == root || folded.rfind(root + "/", 0) == 0;
}

} // namespace

// Retained for the folder-selection UI and old callers. It describes the
// unambiguous legacy switch/ root, while the unified planner below no longer
// requires that spelling and instead discovers every NRO parent directory.
inline std::string candidatePortRoot(const TorrentPreview& preview) {
    std::vector<std::string> roots;
    for (const TorrentPreview::File& file : preview.files) {
        const std::string logical = torrentLogicalPath(preview, file);
        if (!hasNroExtension(logical))
            continue;
        size_t start = 0;
        while (start < logical.size()) {
            const size_t slash = logical.find('/', start);
            const std::string component = logical.substr(
                start, slash == std::string::npos ? std::string::npos
                                                   : slash - start);
            if (portSelectionLower(component) == "switch") {
                addPortRoot(roots, logical.substr(0, start + component.size()));
                break;
            }
            if (slash == std::string::npos)
                break;
            start = slash + 1;
        }
    }
    return roots.size() == 1 ? roots.front() : std::string();
}

inline bool torrentHasPackageFiles(const TorrentPreview& preview) {
    for (const TorrentPreview::File& file : preview.files)
        if (file.package)
            return true;
    return false;
}

inline bool torrentHasPortArchive(const TorrentPreview& preview) {
    for (const TorrentPreview::File& file : preview.files)
        if (!file.package && !file.cartridge &&
            isPortArchiveName(torrentLogicalPath(preview, file)))
            return true;
    return false;
}

inline bool torrentHasLayeredFsPayload(const TorrentPreview& preview) {
    for (const TorrentPreview::File& file : preview.files)
        if (!file.package && !file.cartridge &&
            (isLayeredFsRomfsPath(torrentLogicalPath(preview, file)) ||
             isLayeredFsCheatsPath(torrentLogicalPath(preview, file))))
            return true;
    return false;
}

inline bool torrentHasInstallableExtras(const TorrentPreview& preview) {
    for (const TorrentPreview::File& file : preview.files)
        if (!file.package && !file.cartridge &&
            extraAcceptsInstallAction(torrentLogicalPath(preview, file)))
            return true;
    return false;
}

// True when a Switch torrent contains conflicting variants that one-tap cannot
// pick safely on its own:
//  1) Multiple base packages (e.g. dual EN/RU NSP variants or multi-game packs).
//  2) Multiple update packages for the same base Title ID (e.g. latest update
//     alongside an older update required for a Russian translation mod).
//  3) XCI/XCZ cartridge base paired with NSP/NSZ update/DLC (no NSP base).
//  4) Multiple LayeredFS files mapping to the same canonical SD path (e.g.
//     ENG/atmosphere/... vs RUS/atmosphere/...).
inline bool torrentHasAmbiguousLayout(const TorrentPreview& preview) {
    size_t basePackageCount = 0;
    size_t nonBasePackageCount = 0;
    bool hasCartridge = false;
    std::vector<uint64_t> updateBaseIds;
    std::vector<std::string> layeredDests;
    for (const TorrentPreview::File& file : preview.files) {
        const std::string logical = torrentLogicalPath(preview, file);
        if (file.cartridge) {
            hasCartridge = true;
            continue;
        }
        if (file.package) {
            const SwitchPackageRole role = classifySwitchPackageRole(logical);
            if (role == SwitchPackageRole::Base) {
                if (++basePackageCount > 1)
                    return true;
            } else {
                ++nonBasePackageCount;
                if (role == SwitchPackageRole::Update) {
                    uint64_t tid = 0;
                    if (extractSwitchTitleId(logical, &tid)) {
                        const uint64_t baseId = tid & ~0xFFFULL;
                        if (std::find(updateBaseIds.begin(), updateBaseIds.end(), baseId) !=
                            updateBaseIds.end()) {
                            return true;
                        }
                        updateBaseIds.push_back(baseId);
                    }
                }
            }
            continue;
        }
        std::string dest;
        if (isLayeredFsRomfsPath(logical, nullptr, nullptr, &dest) ||
            isLayeredFsCheatsPath(logical, &dest)) {
            const std::string folded = portSelectionLower(dest);
            if (std::find(layeredDests.begin(), layeredDests.end(), folded) !=
                layeredDests.end()) {
                return true;
            }
            layeredDests.push_back(folded);
        }
    }
    if (hasCartridge && basePackageCount == 0 && nonBasePackageCount > 0)
        return true;
    return false;
}

inline bool isTorrentFileInstallable(const TorrentPreview& preview, size_t fileIndex) {
    if (fileIndex >= preview.files.size())
        return false;
    const auto& file = preview.files[fileIndex];
    if (file.package)
        return true;
    if (file.cartridge)
        return false;
    const std::string logical = torrentLogicalPath(preview, file);
    if (extraAcceptsInstallAction(file.path) || extraAcceptsInstallAction(logical))
        return true;
    const std::vector<std::string> roots = candidatePortPayloadRoots(preview);
    for (const std::string& root : roots) {
        if (pathUnderPortRoot(logical, root))
            return true;
    }
    return false;
}

// Explicit forwarder/recomp labels plus a homebrew payload identify a
// native game with an unrelated homebrew extra. Inspect package basenames,
// not release directories; every package must belong to the port bundle.
inline bool torrentHasLabeledPortForwarders(const TorrentPreview& preview) {
    bool found = false;
    for (const auto& file : preview.files) {
        if (!file.package)
            continue;
        const size_t slash = file.path.find_last_of("/\\");
        const std::string name = portSelectionLower(file.path.substr(
            slash == std::string::npos ? 0 : slash + 1));
        if (name.find("(port)") == std::string::npos &&
            name.find("[port]") == std::string::npos &&
            name.find("(forwarder)") == std::string::npos &&
            name.find("[forwarder]") == std::string::npos &&
            name.find("recomp") == std::string::npos)
            return false;
        found = true;
    }
    return found && !candidatePortPayloadRoots(preview).empty();
}

// True homebrew ports have an NRO (and maybe a zip). A retail dump plus a
// rusifikator zip or LayeredFS tree is still a game torrent — stream-install
// the NSP and leave extras optional. Zip/LayeredFS-only torrents stay ports.
inline bool torrentPortLayoutDetected(const TorrentPreview& preview) {
    if (!candidatePortPayloadRoots(preview).empty())
        return true;
    if (torrentHasPackageFiles(preview))
        return false;
    return torrentHasPortArchive(preview) ||
           torrentHasLayeredFsPayload(preview);
}

// Detail-card one-tap uses the resolved files, not the catalog tab.
inline bool cardOneTapUsesPortInstall(const TorrentPreview& preview) {
    if (torrentHasPackageFiles(preview)) {
        if (torrentHasLabeledPortForwarders(preview)) return true;
        // An NRO plus small NSP launchers is a homebrew bundle even without
        // a (port) label. Large native packages retain smart stream selection.
        if (candidatePortPayloadRoots(preview).empty()) return false;
        for (const auto& file : preview.files)
            if (file.cartridge || (file.package &&
                (file.compressed || file.length == 0 || file.length > 16 * 1024 * 1024)))
                return false;
        return true;
    }
    return torrentPortLayoutDetected(preview);
}

inline bool pathIsExefsPatch(const TorrentPreview& preview,
                            const TorrentPreview::File& file) {
    if (file.package || file.cartridge)
        return false;
    const std::string logical = torrentLogicalPath(preview, file);
    return isLayeredFsExefsPath(file.path) ||
           isLayeredFsExefsPath(logical) ||
           isAtmosphereExefsPatchesPath(file.path) ||
           isAtmosphereExefsPatchesPath(logical);
}

inline bool torrentHasExefsPatches(const TorrentPreview& preview) {
    for (const TorrentPreview::File& file : preview.files)
        if (pathIsExefsPatch(preview, file))
            return true;
    return false;
}

// Picker opt-in. Turns every exefs member to Install, or back to Skip when
// they are already all selected. Other rows are left alone. One-tap never
// calls this.
inline void toggleExefsPatchActions(const TorrentPreview& preview,
                                   std::vector<uint8_t>& actions) {
    bool any = false;
    bool enable = false;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        if (!pathIsExefsPatch(preview, preview.files[i]))
            continue;
        any = true;
        const uint8_t action = i < actions.size()
            ? actions[i]
            : static_cast<uint8_t>(FileAction::Skip);
        if (action != static_cast<uint8_t>(FileAction::Install))
            enable = true;
    }
    if (!any)
        return;
    if (actions.size() < preview.files.size())
        actions.resize(preview.files.size(),
                       static_cast<uint8_t>(FileAction::Skip));
    const uint8_t next = static_cast<uint8_t>(
        enable ? FileAction::Install : FileAction::Skip);
    for (size_t i = 0; i < preview.files.size(); ++i)
        if (pathIsExefsPatch(preview, preview.files[i]))
            actions[i] = next;
}

inline std::vector<uint8_t> selectPortPayloadActions(
    const TorrentPreview& preview, const std::string& legacyRoot = {}) {
    std::vector<uint8_t> mask(preview.files.size(),
                              static_cast<uint8_t>(FileAction::Skip));
    std::vector<std::string> roots = candidatePortPayloadRoots(preview);
    if (roots.empty() && !legacyRoot.empty())
        addPortRoot(roots, legacyRoot);
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const TorrentPreview::File& file = preview.files[i];
        if (file.package || file.cartridge)
            continue;
        const std::string logical = torrentLogicalPath(preview, file);
        bool selected = isPortArchiveName(logical) ||
                        isLayeredFsRomfsPath(logical) ||
                        isLayeredFsCheatsPath(logical);
        for (const std::string& root : roots)
            selected = selected || pathUnderPortRoot(logical, root);
        if (selected)
            mask[i] = static_cast<uint8_t>(FileAction::Download);
    }
    return mask;
}

inline std::vector<bool> portInstallableFiles(const TorrentPreview& preview) {
    const auto roots = candidatePortPayloadRoots(preview);
    std::vector<bool> installable(preview.files.size(), false);
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const auto& file = preview.files[i];
        if (file.cartridge) continue;
        const std::string logical = torrentLogicalPath(preview, file);
        installable[i] = file.package || extraAcceptsInstallAction(logical);
        for (const auto& root : roots)
            if (pathUnderPortRoot(logical, root)) { installable[i] = true; break; }
    }
    return installable;
}

inline void installPortApplication(const TorrentPreview& preview, size_t index,
                                    std::vector<uint8_t>& actions) {
    if (index >= preview.files.size() || !hasNroExtension(preview.files[index].path)) return;
    const auto logical = torrentLogicalPath(preview, preview.files[index]);
    std::string relative, root;
    if (!switchPayloadRelativePath(logical, relative, &root)) root = portParentPath(logical);
    actions.resize(preview.files.size(), static_cast<uint8_t>(FileAction::Skip));
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const auto& file = preview.files[i];
        const auto path = torrentLogicalPath(preview, file);
        if (!file.package && !file.cartridge && !isLayeredFsRomfsPath(path) &&
            !isLayeredFsExefsPath(path) && !isLayeredFsCheatsPath(path) &&
            !isAtmosphereExefsPatchesPath(path) &&
            pathUnderPortRoot(path, portSelectionLower(root)))
            actions[i] = static_cast<uint8_t>(FileAction::Install);
    }
}

// Install is consent to deployment. Port packages stay on disk until the
// payload stage completes; the transfer mode keeps them out of streaming.
inline std::vector<uint8_t> selectPortInstallActions(
    const TorrentPreview& preview) {
    std::vector<uint8_t> mask = selectPortPayloadActions(preview);
    const auto installable = portInstallableFiles(preview);
    std::vector<std::string> primaryArchives;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const std::string key = portArchiveChoiceKey(preview.files[i].path, false);
        if (!key.empty() && mask[i] != static_cast<uint8_t>(FileAction::Skip))
            primaryArchives.push_back(key);
    }
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const std::string key = portArchiveChoiceKey(preview.files[i].path, true);
        if (!key.empty() && std::find(primaryArchives.begin(), primaryArchives.end(), key) != primaryArchives.end())
            mask[i] = static_cast<uint8_t>(FileAction::Skip);
    }
    bool hasPrimaryTree = false;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const auto& file = preview.files[i];
        if (file.package || file.cartridge || isPortArchiveName(file.path))
            continue;
        const std::string logical = torrentLogicalPath(preview, file);
        std::string relative, root;
        if (switchPayloadRelativePath(logical, relative, &root)) {
            const std::string rootBase = preview.multi ? preview.name : "";
            if (portSelectionLower(root) == portSelectionLower(rootBase))
                hasPrimaryTree = true;
        }
    }
    if (hasPrimaryTree) {
        for (size_t i = 0; i < preview.files.size(); ++i) {
            const auto& file = preview.files[i];
            if (file.package || file.cartridge || isPortArchiveName(file.path))
                continue;
            const std::string logical = torrentLogicalPath(preview, file);
            std::string relative, root;
            if (switchPayloadRelativePath(logical, relative, &root)) {
                const auto slash = root.find_last_of("/\\");
                const std::string dir = slash == std::string::npos ? root : root.substr(slash + 1);
                if (isPortLanguageName(dir))
                    mask[i] = static_cast<uint8_t>(FileAction::Skip);
            }
        }
    }
    size_t selected = 0;
    for (size_t i = 0; i < preview.files.size(); ++i) {
        const TorrentPreview::File& file = preview.files[i];
        if (file.package) {
            mask[i] = static_cast<uint8_t>(FileAction::Install);
        } else if (file.cartridge) {
            mask[i] = static_cast<uint8_t>(FileAction::Skip);
        }
        if (mask[i] != static_cast<uint8_t>(FileAction::Skip)) {
            if (installable[i])
                mask[i] = static_cast<uint8_t>(FileAction::Install);
            ++selected;
        }
    }
    if (selected == 0) {
        for (uint8_t& action : mask)
            action = static_cast<uint8_t>(FileAction::Download);
    }
    return mask;
}

// True when the picker selection is an NRO (or zip/LayeredFS-only) port
// transaction. Retail NSP + zip/LayeredFS stays StreamInstall: packages are
// streamed and extras deploy afterwards.
inline bool selectionIsPortTransaction(const TorrentPreview& preview,
                                       const std::vector<uint8_t>& actions,
                                       size_t* packageCount = nullptr) {
    size_t packages = 0;
    bool payload = false;
    const bool portBundle = cardOneTapUsesPortInstall(preview);
    bool selectedPackages = false;
    for (size_t i = 0; i < actions.size() && i < preview.files.size(); ++i)
        selectedPackages |= preview.files[i].package &&
                            actions[i] == static_cast<uint8_t>(FileAction::Install);
    const auto roots = candidatePortPayloadRoots(preview);
    for (size_t i = 0; i < actions.size() && i < preview.files.size(); ++i) {
        if (actions[i] != static_cast<uint8_t>(FileAction::Install))
            continue;
        const TorrentPreview::File& file = preview.files[i];
        if (file.package) {
            ++packages;
            continue;
        }
        if (file.cartridge)
            continue;
        std::string switchRelative;
        const bool isAtmoExtra =
            isLayeredFsRomfsPath(file.path) || isLayeredFsExefsPath(file.path) ||
            isLayeredFsCheatsPath(file.path) ||
            isAtmosphereExefsPatchesPath(file.path);
        const bool switchPayload = portBundle && !isAtmoExtra &&
            switchPayloadRelativePath(file.path, switchRelative);
        if (hasNroExtension(file.path) || switchPayload ||
            (!selectedPackages && (isDeployableExtraPath(file.path) ||
                                   isLayeredFsExefsPath(file.path) ||
                                   isAtmosphereExefsPatchesPath(file.path))))
            payload = true;
        if (!isAtmoExtra)
            for (const auto& root : roots)
                if (pathUnderPortRoot(torrentLogicalPath(preview, file), root))
                    payload = true;
    }
    if (packageCount)
        *packageCount = packages;
    return payload;
}

} // namespace pipensx
