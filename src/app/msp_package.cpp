#include "msp_package.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "../core/util.h"
}

namespace pipensx {
namespace {

constexpr uint32_t kMaxMspFiles = 256;
constexpr uint32_t kMaxMspStringTable = 64u * 1024u;
constexpr uint64_t kMaxMspManifestBytes = 64u * 1024u;
constexpr size_t kCopyChunkBytes = 256u * 1024u;

std::string toLowerAscii(const std::string& value) {
    std::string out = value;
    for (char& ch : out)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::string trimAscii(const std::string& value) {
    size_t start = 0;
    while (start < value.size() &&
           std::isspace(static_cast<unsigned char>(value[start])))
        ++start;
    size_t end = value.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(value[end - 1])))
        --end;
    return value.substr(start, end - start);
}

bool isValidHexTitleId(const std::string& value) {
    if (value.size() != 16)
        return false;
    for (unsigned char ch : value) {
        if (!std::isxdigit(ch))
            return false;
    }
    return true;
}

std::string toUpperAscii(const std::string& value) {
    std::string out = value;
    for (char& ch : out)
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return out;
}

bool isSafeFlatName(const std::string& name) {
    if (name.empty() || name == "." || name == "..")
        return false;
    for (unsigned char ch : name) {
        if (ch < 0x20 || ch == '/' || ch == '\\' || ch == ':' ||
            ch == '*' || ch == '?' || ch == '"' || ch == '<' ||
            ch == '>' || ch == '|') {
            return false;
        }
    }
    return true;
}

bool isSafePatchsetName(const std::string& name) {
    if (name.empty() || name == "." || name == "..")
        return false;
    for (unsigned char ch : name) {
        const bool ok = (ch >= 'A' && ch <= 'Z') ||
                        (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') ||
                        ch == '_' || ch == '-' || ch == '.';
        if (!ok)
            return false;
    }
    return true;
}

bool isExefsPayloadName(const std::string& lowerName) {
    static const char* const kNames[] = {
        "rtld",    "main",    "main.npdm", "sdk",
        "compat0", "compat1", "compat2",   "compat3", "compat4",
        "compat5", "compat6", "compat7",   "compat8", "compat9",
        "subsdk0", "subsdk1", "subsdk2",   "subsdk3", "subsdk4",
        "subsdk5", "subsdk6", "subsdk7",   "subsdk8", "subsdk9",
    };
    for (const char* name : kNames) {
        if (lowerName == name)
            return true;
    }
    return false;
}

bool endsWithIps(const std::string& lowerName) {
    return lowerName.size() > 4 &&
           lowerName.compare(lowerName.size() - 4, 4, ".ips") == 0;
}

uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readLe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    return v;
}

std::string joinPath(const std::string& base, const std::string& rel) {
    std::string b = base;
    while (!b.empty() && b.back() == '/')
        b.pop_back();
    if (b.empty())
        return rel;
    return b + "/" + rel;
}

bool ensureParentDir(const std::string& filePath) {
    const size_t slash = filePath.find_last_of('/');
    if (slash == std::string::npos)
        return true;
    const std::string dir = filePath.substr(0, slash);
    if (dir.empty())
        return true;
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
        return true;
    size_t pos = 0;
    while (pos < dir.size()) {
        const size_t next = dir.find('/', pos + 1);
        const std::string part =
            next == std::string::npos ? dir : dir.substr(0, next);
        if (!part.empty() && part != "/" && part.back() != ':')
            mkdir(part.c_str(), 0755);
        if (next == std::string::npos)
            break;
        pos = next;
    }
    return stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool commitTempFile(const std::string& tmpPath, const std::string& destPath,
                    std::string& error) {
    if (rename(tmpPath.c_str(), destPath.c_str()) != 0) {
        // Switch FAT32 fsdev rejects rename() over an existing file.
        unlink(destPath.c_str());
        if (rename(tmpPath.c_str(), destPath.c_str()) != 0) {
            unlink(tmpPath.c_str());
            error = "Unable to commit mod file: " + destPath;
            return false;
        }
    }
    return true;
}

struct RawPfs0Entry {
    std::string name;
    uint64_t offset = 0;
    uint64_t size = 0;
};

bool readPfs0Header(std::ifstream& in, uint64_t fileSize,
                    uint64_t& dataOffsetOut,
                    std::vector<RawPfs0Entry>& entriesOut,
                    std::string& error) {
    entriesOut.clear();
    dataOffsetOut = 0;
    if (fileSize < 16) {
        error = "MSP file is too small to be a valid PFS0 container.";
        return false;
    }
    uint8_t header[16]{};
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(header), 16);
    if (!in.good()) {
        error = "Unable to read MSP header.";
        return false;
    }
    if (std::memcmp(header, "PFS0", 4) != 0) {
        error = "MSP file is not a valid PFS0 container.";
        return false;
    }
    const uint32_t numFiles = readLe32(header + 4);
    const uint32_t stringTableSize = readLe32(header + 8);
    if (numFiles == 0 || numFiles > kMaxMspFiles) {
        error = "MSP container has an invalid file count.";
        return false;
    }
    if (stringTableSize == 0 || stringTableSize > kMaxMspStringTable) {
        error = "MSP container has an invalid string table size.";
        return false;
    }
    const uint64_t tableBytes = static_cast<uint64_t>(numFiles) * 24ull;
    const uint64_t dataOffset = 16ull + tableBytes + stringTableSize;
    if (dataOffset > fileSize) {
        error = "MSP header extends past end of file.";
        return false;
    }

    std::vector<uint8_t> table(static_cast<size_t>(tableBytes));
    in.read(reinterpret_cast<char*>(table.data()),
            static_cast<std::streamsize>(table.size()));
    std::vector<char> strings(stringTableSize);
    in.read(strings.data(), static_cast<std::streamsize>(strings.size()));
    if (!in.good()) {
        error = "Unable to read MSP entry table.";
        return false;
    }

    const uint64_t dataSize = fileSize - dataOffset;
    entriesOut.reserve(numFiles);
    for (uint32_t i = 0; i < numFiles; ++i) {
        const uint8_t* ep = table.data() + static_cast<size_t>(i) * 24;
        const uint64_t relOffset = readLe64(ep);
        const uint64_t entrySize = readLe64(ep + 8);
        const uint32_t nameOffset = readLe32(ep + 16);
        if (nameOffset >= stringTableSize) {
            error = "MSP entry has an invalid string-table offset.";
            return false;
        }
        if (relOffset > dataSize || entrySize > dataSize - relOffset) {
            error = "MSP entry extends past end of file.";
            return false;
        }
        const void* nul = std::memchr(strings.data() + nameOffset, '\0',
                                      stringTableSize - nameOffset);
        if (!nul) {
            error = "MSP entry filename is not null-terminated.";
            return false;
        }
        const char* namePtr = strings.data() + nameOffset;
        RawPfs0Entry entry;
        entry.name.assign(namePtr,
                          static_cast<const char*>(nul) - namePtr);
        entry.offset = relOffset;
        entry.size = entrySize;
        entriesOut.push_back(std::move(entry));
    }
    dataOffsetOut = dataOffset;
    return true;
}

} // namespace

bool parseMspManifest(const std::string& text, MspManifest& out,
                      std::string& error) {
    out = MspManifest{};
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        const std::string rawLine =
            end == std::string::npos ? text.substr(pos)
                                     : text.substr(pos, end - pos);
        const std::string line = trimAscii(rawLine);
        if (!line.empty() && line[0] != '#' && line[0] != ';') {
            const size_t eq = line.find('=');
            if (eq != std::string::npos) {
                const std::string key = toLowerAscii(trimAscii(line.substr(0, eq)));
                const std::string val = trimAscii(line.substr(eq + 1));
                if (key == "titleid" || key == "title_id") {
                    out.titleId = toUpperAscii(val);
                } else if (key == "version") {
                    out.version = val;
                } else if (key == "patchset") {
                    out.patchset = val;
                }
            }
        }
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }

    if (!isValidHexTitleId(out.titleId)) {
        error = "MSP manifest is missing a valid 16-hex titleid.";
        return false;
    }
    if (!out.patchset.empty() && !isSafePatchsetName(out.patchset)) {
        error = "MSP manifest contains an invalid patchset name.";
        return false;
    }
    return true;
}

bool mapMspEntryDestination(const std::string& entryName,
                            const MspManifest& manifest,
                            std::string& destRelativeOut) {
    destRelativeOut.clear();
    if (!isValidHexTitleId(manifest.titleId) || !isSafeFlatName(entryName))
        return false;
    const std::string tid = toUpperAscii(manifest.titleId);
    const std::string lower = toLowerAscii(entryName);

    if (lower == "manifest" || lower == "icon.jpg")
        return false;

    if (lower == "romfs.bin") {
        destRelativeOut = "atmosphere/contents/" + tid + "/romfs.bin";
        return true;
    }
    if (lower == "exefs.nsp") {
        destRelativeOut = "atmosphere/contents/" + tid + "/exefs.nsp";
        return true;
    }
    if (lower == "config.ini") {
        destRelativeOut = "atmosphere/contents/" + tid + "/config.ini";
        return true;
    }
    if (isExefsPayloadName(lower)) {
        destRelativeOut = "atmosphere/contents/" + tid + "/exefs/" + lower;
        return true;
    }
    if (endsWithIps(lower)) {
        std::string patchset = manifest.patchset;
        if (patchset.empty())
            patchset = "msp_" + tid;
        if (!isSafePatchsetName(patchset))
            return false;
        destRelativeOut = "atmosphere/exefs_patches/" + patchset + "/" + entryName;
        return true;
    }
    return false;
}

bool inspectMspFile(const std::string& mspPath, MspInspectResult& out) {
    out = MspInspectResult{};
    struct stat st{};
    if (stat(mspPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        out.error = "MSP file does not exist.";
        return false;
    }
    const uint64_t fileSize = static_cast<uint64_t>(st.st_size);
    std::ifstream in(mspPath, std::ios::binary);
    if (!in) {
        out.error = "Unable to open MSP file.";
        return false;
    }

    uint64_t dataOffset = 0;
    std::vector<RawPfs0Entry> rawEntries;
    if (!readPfs0Header(in, fileSize, dataOffset, rawEntries, out.error))
        return false;

    const RawPfs0Entry* manifestEntry = nullptr;
    for (const auto& entry : rawEntries) {
        if (toLowerAscii(entry.name) == "manifest") {
            manifestEntry = &entry;
            break;
        }
    }
    if (!manifestEntry) {
        out.error = "MSP container is missing a manifest file.";
        return false;
    }
    if (manifestEntry->size == 0 || manifestEntry->size > kMaxMspManifestBytes) {
        out.error = "MSP manifest size is invalid.";
        return false;
    }

    std::string manifestText(static_cast<size_t>(manifestEntry->size), '\0');
    in.seekg(static_cast<std::streamoff>(dataOffset + manifestEntry->offset),
             std::ios::beg);
    in.read(&manifestText[0],
            static_cast<std::streamsize>(manifestEntry->size));
    if (!in.good()) {
        out.error = "Unable to read MSP manifest.";
        return false;
    }
    if (!parseMspManifest(manifestText, out.manifest, out.error))
        return false;

    out.dataOffset = dataOffset;
    for (const auto& raw : rawEntries) {
        if (toLowerAscii(raw.name) == "manifest")
            continue;
        std::string dest;
        if (mapMspEntryDestination(raw.name, out.manifest, dest)) {
            MspEntry mapped;
            mapped.name = raw.name;
            mapped.offset = raw.offset;
            mapped.size = raw.size;
            mapped.destinationRelative = std::move(dest);
            out.entries.push_back(std::move(mapped));
        } else {
            out.skippedEntries.push_back(raw.name);
        }
    }

    if (out.entries.empty()) {
        out.error = "MSP container has no installable mod files.";
        return false;
    }
    out.ok = true;
    return true;
}

bool installMspFile(const std::string& mspPath, const std::string& sdRoot,
                    const std::function<bool()>& cancelled,
                    MspInstallResult& out,
                    const std::function<void(uint64_t bytesDelta)>& onProgress) {
    out = MspInstallResult{};
    if (sdRoot.empty()) {
        out.error = "Target SD root is empty.";
        return false;
    }
    MspInspectResult inspected;
    if (!inspectMspFile(mspPath, inspected)) {
        out.error = inspected.error;
        return false;
    }

    std::ifstream in(mspPath, std::ios::binary);
    if (!in) {
        out.error = "Unable to open MSP file for extraction.";
        return false;
    }

    out.manifest = inspected.manifest;
    out.skippedEntries = inspected.skippedEntries;
    std::vector<uint8_t> buffer(kCopyChunkBytes);

    for (const auto& entry : inspected.entries) {
        if (cancelled && cancelled()) {
            out.error = "Cancelled.";
            return false;
        }
        const std::string destPath =
            joinPath(sdRoot, entry.destinationRelative);
        if (!ensureParentDir(destPath)) {
            out.error = "Unable to create mod directory for " + destPath;
            return false;
        }
        const std::string tmpPath = destPath + ".pipensx.tmp";
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            out.error = "Unable to write mod file: " + destPath;
            return false;
        }

        in.seekg(static_cast<std::streamoff>(inspected.dataOffset + entry.offset),
                 std::ios::beg);
        uint64_t remaining = entry.size;
        while (remaining > 0) {
            if (cancelled && cancelled()) {
                ofs.close();
                unlink(tmpPath.c_str());
                out.error = "Cancelled.";
                return false;
            }
            const size_t chunk = static_cast<size_t>(
                std::min<uint64_t>(remaining, buffer.size()));
            in.read(reinterpret_cast<char*>(buffer.data()),
                    static_cast<std::streamsize>(chunk));
            if (!in.good()) {
                ofs.close();
                unlink(tmpPath.c_str());
                out.error = "Failed reading MSP payload: " + entry.name;
                return false;
            }
            ofs.write(reinterpret_cast<const char*>(buffer.data()),
                      static_cast<std::streamsize>(chunk));
            if (!ofs.good()) {
                ofs.close();
                unlink(tmpPath.c_str());
                out.error = "Failed writing mod file: " + destPath;
                return false;
            }
            remaining -= chunk;
            out.bytesWritten += chunk;
            if (onProgress)
                onProgress(chunk);
        }
        ofs.close();
        if (!ofs) {
            unlink(tmpPath.c_str());
            out.error = "Failed closing mod file: " + destPath;
            return false;
        }
        if (!commitTempFile(tmpPath, destPath, out.error))
            return false;
        out.installedPaths.push_back(destPath);
        log_msg("[msp] installed %s -> %s (%llu bytes)\n",
                entry.name.c_str(), destPath.c_str(),
                static_cast<unsigned long long>(entry.size));
    }

    out.ok = true;
    return true;
}

std::string deriveSdRootFromWorkingRoot(const std::string& workingRoot) {
    if (workingRoot.empty())
        return {};
    std::string clean = workingRoot;
    while (!clean.empty() && clean.back() == '/')
        clean.pop_back();
    if (clean.compare(0, 6, "sdmc:/") == 0 || clean == "sdmc:")
        return "sdmc:";
    const std::string suffix = "/switch/pipensx";
    if (clean.size() > suffix.size() &&
        clean.compare(clean.size() - suffix.size(), suffix.size(), suffix) == 0)
        return clean.substr(0, clean.size() - suffix.size());
    return clean;
}

} // namespace pipensx
