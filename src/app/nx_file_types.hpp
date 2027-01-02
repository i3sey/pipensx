#pragma once

#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>

namespace pipensx {

// Preserve an explicitly supplied switch/ tree, including sibling data
// directories; release wrappers above it are not destination directories.
inline bool switchPayloadRelativePath(const std::string& path,
                                      std::string& relative,
                                      std::string* root = nullptr) {
    std::string normalized = path;
    for (char& ch : normalized)
        if (ch == '\\') ch = '/';
    size_t start = 0;
    while (start < normalized.size()) {
        const size_t slash = normalized.find('/', start);
        if (slash == std::string::npos) break;
        std::string component = normalized.substr(start, slash - start);
        for (char& ch : component)
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (component == "switch" && slash + 1 < normalized.size()) {
            relative = normalized.substr(slash + 1);
            if (root) *root = normalized.substr(0, slash);
            return true;
        }
        start = slash + 1;
    }
    return false;
}

// Case-insensitive test that `name` ends with the 4-character extension
// `ext4` (e.g. ".nsp"). Shared by every Switch file-name classifier so the
// recognized extensions live in exactly one place.
inline bool hasFileExtension(const std::string& name, const char* ext4) {
    if (name.size() < 4)
        return false;
    const size_t base = name.size() - 4;
    for (int i = 0; i < 4; ++i)
        if (static_cast<char>(std::tolower(
                static_cast<unsigned char>(name[base + i]))) != ext4[i])
            return false;
    return true;
}

// Installable NSP/NSZ package.
inline bool isPackageName(const std::string& name) {
    return hasFileExtension(name, ".nsp") || hasFileExtension(name, ".nsz");
}

// XCI/XCZ cartridge dump.
inline bool isCartridgeName(const std::string& name) {
    return hasFileExtension(name, ".xci") || hasFileExtension(name, ".xcz");
}

// DBI/notUltraNX .msp mod container (PFS0 holding manifest + romfs.bin /
// exefs.nsp / exefs files / .ips patches / config.ini / icon.jpg).
inline bool isMspModName(const std::string& name) {
    return hasFileExtension(name, ".msp");
}

// Zstd-compressed installable package (.nsz). Used for space estimation,
// where a compressed package has an unknown expanded size.
inline bool isCompressedName(const std::string& name) {
    return hasFileExtension(name, ".nsz") || hasFileExtension(name, ".xcz");
}

// Multi-volume RAR parts (e.g. mod.part1.rar, mod.part02.rar) cannot be
// extracted standalone by libarchive and stay Download-only.
inline bool isMultiVolumeRarName(const std::string& path) {
    if (!hasFileExtension(path, ".rar"))
        return false;
    const size_t slash = path.find_last_of("/\\");
    std::string base = path.substr(slash == std::string::npos ? 0 : slash + 1);
    for (char& ch : base)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    const size_t part = base.rfind(".part");
    if (part == std::string::npos || base.size() <= part + 9)
        return false;
    for (size_t i = part + 5; i + 4 < base.size(); ++i)
        if (base[i] < '0' || base[i] > '9')
            return false;
    return true;
}

// Supported port payload archives. Releases use both the conventional
// switch.zip/switch.7z/switch.rar names and game-specific names, so
// classification is by supported extension; the post-download probe confirms
// an NRO payload, an Atmosphere LayeredFS/cheats tree, or both before anything
// is deployed.
inline bool isPortArchiveName(const std::string& path) {
    if (hasFileExtension(path, ".zip"))
        return true;
    if (hasFileExtension(path, ".rar"))
        return !isMultiVolumeRarName(path);
    if (path.size() < 3)
        return false;
    const size_t base = path.size() - 3;
    return path[base] == '.' && path[base + 1] == '7' &&
           static_cast<char>(std::tolower(
               static_cast<unsigned char>(path[base + 2]))) == 'z';
}

inline bool hasNroExtension(const std::string& path) {
    return hasFileExtension(path, ".nro");
}

// Well-known installer/menu homebrew NROs occasionally bundled alongside retail
// NSP/XCI dumps (e.g. switch/Goldleaf.nro). When a torrent already contains
// installable packages, these should not flip the release into port mode.
inline bool isBundledInstallerNro(const std::string& path) {
    if (!hasNroExtension(path))
        return false;
    const size_t slash = path.find_last_of("/\\");
    std::string base = path.substr(slash == std::string::npos ? 0 : slash + 1);
    for (char& ch : base)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    return base == "goldleaf.nro" || base == "dbi.nro" ||
           base == "tinfoil.nro" || base == "awoo.nro" ||
           base == "tinwoo.nro" || base == "atinwoo.nro" ||
           base == "sphaira.nro" || base == "hbmenu.nro";
}

inline bool isSwitchPathComponent(const std::string& value) {
    const char expected[] = "switch";
    if (value.size() != 6)
        return false;
    for (size_t i = 0; i < 6; ++i)
        if (static_cast<char>(std::tolower(
                static_cast<unsigned char>(value[i]))) != expected[i])
            return false;
    return true;
}

inline bool pathContainsSwitchComponent(const std::string& path) {
    size_t start = 0;
    while (start < path.size()) {
        const size_t slash = path.find_first_of("/\\", start);
        const std::string component = path.substr(
            start, slash == std::string::npos ? std::string::npos
                                               : slash - start);
        if (isSwitchPathComponent(component))
            return true;
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return false;
}

inline bool isHexTitleId(const std::string& value) {
    if (value.size() != 16)
        return false;
    for (const unsigned char ch : value)
        if (!std::isxdigit(ch))
            return false;
    return true;
}

inline bool layeredFsComponentEqual(const std::string& value,
                                   const char* expected) {
    size_t i = 0;
    for (; expected[i] != '\0'; ++i) {
        if (i >= value.size() ||
            static_cast<char>(std::tolower(
                static_cast<unsigned char>(value[i]))) != expected[i])
            return false;
    }
    return i == value.size();
}

// `leaf` is "romfs" or "exefs". A match is a member under one of:
//   [prefix/]atmosphere/contents/<16-hex>/leaf/<member>
//   [prefix/]contents/<16-hex>/leaf/<member>
//   [prefix/]titles/<16-hex>/leaf/<member>
// `destination`, when set, is always the SD-relative canonical path
// atmosphere/contents/<title id>/leaf/<member>. `sourceOffset` is the start
// of the recognized root in `path` (useful for the atmosphere spelling,
// where a suffix slice still begins with "atmosphere").
inline bool locateLayeredFsMember(const std::string& path, const char* leaf,
                                  size_t* sourceOffset, std::string* titleId,
                                  std::string* destination) {
    size_t start = 0;
    std::string parts[4];
    size_t partStarts[4] {};
    size_t count = 0;
    while (start < path.size()) {
        const size_t slash = path.find_first_of("/\\", start);
        const std::string component = path.substr(
            start, slash == std::string::npos ? std::string::npos
                                               : slash - start);
        if (component.empty())
            return false;
        if (count < 4) {
            parts[count] = component;
            partStarts[count] = start;
            ++count;
        } else {
            parts[0] = std::move(parts[1]);
            parts[1] = std::move(parts[2]);
            parts[2] = std::move(parts[3]);
            parts[3] = component;
            partStarts[0] = partStarts[1];
            partStarts[1] = partStarts[2];
            partStarts[2] = partStarts[3];
            partStarts[3] = start;
        }
        auto publish = [&](size_t rootIndex, size_t tidIndex,
                           size_t memberStart) {
            if (sourceOffset)
                *sourceOffset = partStarts[rootIndex];
            if (titleId)
                *titleId = parts[tidIndex];
            if (destination) {
                std::string member = path.substr(memberStart);
                for (char& ch : member)
                    if (ch == '\\')
                        ch = '/';
                *destination = "atmosphere/contents/" + parts[tidIndex] +
                               "/" + leaf + "/" + member;
            }
            return true;
        };
        if (count == 4) {
            if (layeredFsComponentEqual(parts[0], "atmosphere") &&
                layeredFsComponentEqual(parts[1], "contents") &&
                isHexTitleId(parts[2]) &&
                layeredFsComponentEqual(parts[3], leaf) &&
                slash != std::string::npos && slash + 1 < path.size())
                return publish(0, 2, slash + 1);
            if ((layeredFsComponentEqual(parts[0], "contents") ||
                 layeredFsComponentEqual(parts[0], "titles") ||
                 layeredFsComponentEqual(parts[0], "atmosphere")) &&
                isHexTitleId(parts[1]) &&
                layeredFsComponentEqual(parts[2], leaf))
                return publish(0, 1, partStarts[3]);
        }
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return false;
}

// Packed LayeredFS root files directly under
//   [prefix/]atmosphere/contents/<16-hex>/(romfs.bin|config.ini)
//   [prefix/](contents|titles)/<16-hex>/(romfs.bin|config.ini)
inline bool locateLayeredFsRootFile(const std::string& path,
                                    size_t* sourceOffset,
                                    std::string* titleId,
                                    std::string* destination) {
    size_t start = 0;
    std::string parts[4];
    size_t partStarts[4] {};
    size_t count = 0;
    while (start < path.size()) {
        const size_t slash = path.find_first_of("/\\", start);
        const std::string component = path.substr(
            start, slash == std::string::npos ? std::string::npos
                                               : slash - start);
        if (component.empty())
            return false;
        if (count < 4) {
            parts[count] = component;
            partStarts[count] = start;
            ++count;
        } else {
            parts[0] = std::move(parts[1]);
            parts[1] = std::move(parts[2]);
            parts[2] = std::move(parts[3]);
            parts[3] = component;
            partStarts[0] = partStarts[1];
            partStarts[1] = partStarts[2];
            partStarts[2] = partStarts[3];
            partStarts[3] = start;
        }
        if (slash == std::string::npos) {
            auto isRootLeaf = [](const std::string& name) {
                return layeredFsComponentEqual(name, "romfs.bin") ||
                       layeredFsComponentEqual(name, "romfs_metadata.bin") ||
                       layeredFsComponentEqual(name, "config.ini");
            };
            if (count == 4 &&
                layeredFsComponentEqual(parts[0], "atmosphere") &&
                layeredFsComponentEqual(parts[1], "contents") &&
                isHexTitleId(parts[2]) && isRootLeaf(parts[3])) {
                if (sourceOffset) *sourceOffset = partStarts[0];
                if (titleId) *titleId = parts[2];
                if (destination)
                    *destination = "atmosphere/contents/" + parts[2] + "/" + parts[3];
                return true;
            }
            if (count >= 3) {
                const size_t base = count - 3;
                if ((layeredFsComponentEqual(parts[base], "contents") ||
                     layeredFsComponentEqual(parts[base], "titles") ||
                     layeredFsComponentEqual(parts[base], "atmosphere")) &&
                    isHexTitleId(parts[base + 1]) && isRootLeaf(parts[base + 2])) {
                    if (sourceOffset) *sourceOffset = partStarts[base];
                    if (titleId) *titleId = parts[base + 1];
                    if (destination)
                        *destination = "atmosphere/contents/" + parts[base + 1] + "/" + parts[base + 2];
                    return true;
                }
            }
            break;
        }
        start = slash + 1;
    }
    return false;
}

// RomFS game data. Also accepts a release that omitted atmosphere/ or used
// the old titles/<tid>/ root, as well as packed romfs.bin and mod config.ini;
// the SD destination is still atmosphere/contents/<tid>/... Executable exefs
// patches are not romfs: they stay out of one-tap and are opted in from the
// file picker.
inline bool isLayeredFsRomfsPath(const std::string& path,
                                 size_t* atmosphereOffset = nullptr,
                                 std::string* titleId = nullptr,
                                 std::string* destination = nullptr) {
    return locateLayeredFsMember(path, "romfs", atmosphereOffset, titleId,
                                 destination) ||
           locateLayeredFsMember(path, "manual_html", atmosphereOffset, titleId,
                                 destination) ||
           locateLayeredFsRootFile(path, atmosphereOffset, titleId,
                                   destination);
}

// Code patch under exefs. Same roots as romfs, canonical destination
// atmosphere/contents/<tid>/exefs/<member>. Not a one-tap extra.
inline bool isLayeredFsExefsPath(const std::string& path,
                                std::string* destination = nullptr,
                                std::string* titleId = nullptr) {
    return locateLayeredFsMember(path, "exefs", nullptr, titleId,
                                 destination);
}

// Atmosphere cheat files under [prefix/](atmosphere/)contents/<tid>/cheats/,
// [prefix/]titles/<tid>/cheats/, or [prefix/]<tid>/cheats/.
inline bool isLayeredFsCheatsPath(const std::string& path,
                                  std::string* destination = nullptr,
                                  std::string* titleId = nullptr) {
    if (locateLayeredFsMember(path, "cheats", nullptr, titleId, destination))
        return true;
    size_t start = 0;
    std::string parts[3];
    size_t partStarts[3] {};
    size_t count = 0;
    while (start < path.size()) {
        const size_t slash = path.find_first_of("/\\", start);
        const std::string component = path.substr(
            start, slash == std::string::npos ? std::string::npos
                                               : slash - start);
        if (component.empty())
            return false;
        if (count < 3) {
            parts[count] = component;
            partStarts[count] = start;
            ++count;
        } else {
            parts[0] = std::move(parts[1]);
            parts[1] = std::move(parts[2]);
            parts[2] = component;
            partStarts[0] = partStarts[1];
            partStarts[1] = partStarts[2];
            partStarts[2] = start;
        }
        if (count == 3 &&
            isHexTitleId(parts[0]) &&
            layeredFsComponentEqual(parts[1], "cheats")) {
            if (titleId)
                *titleId = parts[0];
            if (destination) {
                std::string member = path.substr(partStarts[2]);
                for (char& ch : member)
                    if (ch == '\\')
                        ch = '/';
                *destination = "atmosphere/contents/" + parts[0] +
                               "/cheats/" + member;
            }
            return true;
        }
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return false;
}

// Atmosphere IPS/PCHTXT code patches under:
//   [prefix/]atmosphere/exefs_patches/<name>/<file>
//   [prefix/]sxos/exefs_patches/<name>/<file>
//   [prefix/]exefs_patches/<name>/<file>
// Canonical destination is always atmosphere/exefs_patches/<name>/<file>.
inline bool isAtmosphereExefsPatchesPath(const std::string& path,
                                         std::string* destination = nullptr) {
    size_t start = 0;
    std::string parts[3];
    size_t partStarts[3] {};
    size_t count = 0;
    while (start < path.size()) {
        const size_t slash = path.find_first_of("/\\", start);
        const std::string component = path.substr(
            start, slash == std::string::npos ? std::string::npos
                                               : slash - start);
        if (component.empty())
            return false;
        if (count < 3) {
            parts[count] = component;
            partStarts[count] = start;
            ++count;
        } else {
            parts[0] = std::move(parts[1]);
            parts[1] = std::move(parts[2]);
            parts[2] = component;
            partStarts[0] = partStarts[1];
            partStarts[1] = partStarts[2];
            partStarts[2] = start;
        }
        if (count == 3 &&
            (layeredFsComponentEqual(parts[0], "atmosphere") ||
             layeredFsComponentEqual(parts[0], "sxos")) &&
            layeredFsComponentEqual(parts[1], "exefs_patches") &&
            slash != std::string::npos && slash + 1 < path.size()) {
            if (destination) {
                std::string tail = path.substr(partStarts[1]);
                for (char& ch : tail)
                    if (ch == '\\')
                        ch = '/';
                *destination = "atmosphere/" + tail;
            }
            return true;
        }
        if (count == 3 &&
            layeredFsComponentEqual(parts[0], "exefs_patches")) {
            if (destination) {
                std::string tail = path.substr(partStarts[0]);
                for (char& ch : tail)
                    if (ch == '\\')
                        ch = '/';
                *destination = "atmosphere/" + tail;
            }
            return true;
        }
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return false;
}

inline bool isPortPayloadName(const std::string& path) {
    return isPortArchiveName(path) || pathContainsSwitchComponent(path) ||
           isLayeredFsRomfsPath(path) || isLayeredFsCheatsPath(path);
}

// Name-only extra classification. Zip/7z still need a post-download probe to
// tell an NRO port archive from a LayeredFS rusifikator; junk never deploys.
enum class SwitchPathKind {
    Package,
    Cartridge,
    Nro,
    LayeredFsRomfs,
    Archive,
    Junk,
};

inline SwitchPathKind classifySwitchPath(const std::string& path) {
    if (isPackageName(path))
        return SwitchPathKind::Package;
    if (isCartridgeName(path))
        return SwitchPathKind::Cartridge;
    if (hasNroExtension(path))
        return SwitchPathKind::Nro;
    if (isLayeredFsRomfsPath(path))
        return SwitchPathKind::LayeredFsRomfs;
    if (isPortArchiveName(path))
        return SwitchPathKind::Archive;
    return SwitchPathKind::Junk;
}

inline bool isDeployableExtraPath(const std::string& path) {
    const SwitchPathKind kind = classifySwitchPath(path);
    return kind == SwitchPathKind::LayeredFsRomfs ||
           kind == SwitchPathKind::Archive ||
           isLayeredFsCheatsPath(path);
}

// Extras the picker can mark Install: unpack/copy after the download,
// rather than leaving the file in pipensx/downloads. Readme/nfo stay
// Download-or-Skip only.
inline bool extraAcceptsInstallAction(const std::string& path) {
    const SwitchPathKind kind = classifySwitchPath(path);
    return kind == SwitchPathKind::Nro ||
           kind == SwitchPathKind::LayeredFsRomfs ||
           kind == SwitchPathKind::Archive ||
           isLayeredFsCheatsPath(path) ||
           isLayeredFsExefsPath(path) ||
           isAtmosphereExefsPatchesPath(path);
}

inline bool isRarName(const std::string& name) {
    return hasFileExtension(name, ".rar");
}

inline bool isCompressedArchiveName(const std::string& name) {
    return isPortArchiveName(name) || isRarName(name);
}

inline bool isFilenameWordChar(char c) {
    const unsigned char uc = static_cast<unsigned char>(c);
    return (uc >= 'a' && uc <= 'z') ||
           (uc >= 'A' && uc <= 'Z') ||
           (uc >= '0' && uc <= '9');
}

// Delimited word check for filename tokens. Prevents "Dispatch" or "Patchwork"
// from falsely matching "patch", "Modern Combat" from matching "mod", etc.
inline bool containsDelimitedWord(const std::string& text,
                                  const char* keyword,
                                  size_t kwLen) {
    if (kwLen == 0 || text.size() < kwLen)
        return false;
    size_t pos = 0;
    while ((pos = text.find(keyword, pos)) != std::string::npos) {
        const bool startOk = (pos == 0) || !isFilenameWordChar(text[pos - 1]);
        if (startOk) {
            const size_t endPos = pos + kwLen;
            if (endPos == text.size() || !isFilenameWordChar(text[endPos]))
                return true;
            // Handle English plurals: "updates", "patches", "mods"
            if (kwLen == 6 && std::memcmp(keyword, "update", 6) == 0 &&
                text[endPos] == 's' &&
                (endPos + 1 == text.size() || !isFilenameWordChar(text[endPos + 1])))
                return true;
            if (kwLen == 5 && std::memcmp(keyword, "patch", 5) == 0 &&
                endPos + 1 < text.size() &&
                text[endPos] == 'e' && text[endPos + 1] == 's' &&
                (endPos + 2 == text.size() || !isFilenameWordChar(text[endPos + 2])))
                return true;
            if (kwLen == 3 && std::memcmp(keyword, "mod", 3) == 0 &&
                text[endPos] == 's' &&
                (endPos + 1 == text.size() || !isFilenameWordChar(text[endPos + 1])))
                return true;
        }
        pos += 1;
    }
    return false;
}

// Extract the first 16-hex Nintendo Switch Title ID from a filename/path.
inline bool extractSwitchTitleId(const std::string& path, uint64_t* outId) {
    for (size_t i = 0; i + 16 <= path.size(); ++i) {
        if (i > 0 && isFilenameWordChar(path[i - 1]))
            continue;
        if (i + 16 < path.size() && isFilenameWordChar(path[i + 16]))
            continue;
        uint64_t id = 0;
        bool hex = true;
        for (size_t j = 0; j < 16; ++j) {
            const unsigned char ch = static_cast<unsigned char>(path[i + j]);
            unsigned digit = 0;
            if (ch >= '0' && ch <= '9')
                digit = ch - '0';
            else if (ch >= 'a' && ch <= 'f')
                digit = 10 + (ch - 'a');
            else if (ch >= 'A' && ch <= 'F')
                digit = 10 + (ch - 'A');
            else {
                hex = false;
                break;
            }
            id = (id << 4) | digit;
        }
        const uint64_t highByte = (id >> 56) & 0xFFULL;
        const bool retailId = (id >> 48) == 0x0100ULL;
        const bool forwarderBaseId =
            highByte >= 0x01ULL && highByte <= 0x05ULL &&
            (id & 0xFFFULL) == 0x000ULL;
        if (hex && (retailId || forwarderBaseId)) {
            if (outId)
                *outId = id;
            return true;
        }
    }
    return false;
}

inline bool pathLooksLikeDlcPackage(const std::string& path) {
    uint64_t id = 0;
    if (extractSwitchTitleId(path, &id)) {
        const uint64_t low = id & 0xFFFULL;
        if (low != 0x000ULL && low != 0x800ULL)
            return true;
    }
    std::string lower;
    lower.resize(path.size());
    for (size_t i = 0; i < path.size(); ++i)
        lower[i] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(path[i])));
    return containsDelimitedWord(lower, "dlc", 3);
}

// Patch NSPs are tagged [vN] with N>0, named update/patch, or carry the
// …800 title id. Lower rank installs first so a dump that lists the patch
// before the [v0] base still commits the application package first.
inline bool pathLooksLikeUpdatePackage(const std::string& path) {
    uint64_t id = 0;
    if (extractSwitchTitleId(path, &id) && (id & 0xFFFULL) == 0x800ULL)
        return true;
    std::string lower;
    lower.resize(path.size());
    for (size_t i = 0; i < path.size(); ++i)
        lower[i] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(path[i])));
    // A package tagged [v0] is the base application or DLC, never an update.
    for (size_t i = 0; i + 3 < lower.size(); ++i) {
        if (lower[i] == '[' && lower[i + 1] == 'v' &&
            lower[i + 2] == '0' && lower[i + 3] == ']')
            return false;
    }
    if (containsDelimitedWord(lower, "update", 6) ||
        containsDelimitedWord(lower, "patch", 5) ||
        containsDelimitedWord(lower, "upd", 3))
        return true;
    for (size_t i = 0; i + 2 < lower.size(); ++i) {
        if (lower[i] == '[' && lower[i + 1] == 'v' &&
            lower[i + 2] >= '1' && lower[i + 2] <= '9')
            return true;
    }
    return false;
}

enum class SwitchPackageRole {
    Base,
    Update,
    Dlc,
};

inline SwitchPackageRole classifySwitchPackageRole(const std::string& path) {
    if (pathLooksLikeDlcPackage(path))
        return SwitchPackageRole::Dlc;
    if (pathLooksLikeUpdatePackage(path))
        return SwitchPackageRole::Update;
    return SwitchPackageRole::Base;
}

// Detailed name/path-only role classifier for the autonomous planner and
// offline benchmark harness. Keeps legacy SwitchPathKind callers untouched.
enum class SwitchDetailedPathKind {
    PackageBase,
    PackageUpdate,
    PackageDlc,
    Cartridge,
    Nro,
    LayeredFsRomfs,
    LayeredFsExefs,
    ExefsPatches,
    Cheats,
    ArchiveZip7z,
    ArchiveRar,
    Junk,
};

inline SwitchDetailedPathKind classifySwitchPathDetailed(const std::string& path) {
    if (isPackageName(path)) {
        switch (classifySwitchPackageRole(path)) {
            case SwitchPackageRole::Update: return SwitchDetailedPathKind::PackageUpdate;
            case SwitchPackageRole::Dlc:    return SwitchDetailedPathKind::PackageDlc;
            case SwitchPackageRole::Base:   return SwitchDetailedPathKind::PackageBase;
        }
    }
    if (isCartridgeName(path))
        return SwitchDetailedPathKind::Cartridge;
    if (hasNroExtension(path))
        return SwitchDetailedPathKind::Nro;
    if (isLayeredFsRomfsPath(path))
        return SwitchDetailedPathKind::LayeredFsRomfs;
    if (isLayeredFsExefsPath(path))
        return SwitchDetailedPathKind::LayeredFsExefs;
    if (isAtmosphereExefsPatchesPath(path))
        return SwitchDetailedPathKind::ExefsPatches;
    if (isLayeredFsCheatsPath(path))
        return SwitchDetailedPathKind::Cheats;
    if (isRarName(path))
        return SwitchDetailedPathKind::ArchiveRar;
    if (isPortArchiveName(path))
        return SwitchDetailedPathKind::ArchiveZip7z;
    return SwitchDetailedPathKind::Junk;
}

inline int packageInstallRank(const std::string& path) {
    if (isMspModName(path))
        return 3;
    if (!isPackageName(path))
        return 2;
    return pathLooksLikeUpdatePackage(path) ? 1 : 0;
}

} // namespace pipensx
