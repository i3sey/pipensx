#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pipensx {

struct MspManifest {
    std::string titleId;   // Uppercase 16-hex target Title ID (required)
    std::string version;   // Optional decimal version string
    std::string patchset;  // Optional folder name under atmosphere/exefs_patches/
};

struct MspEntry {
    std::string name;
    uint64_t offset = 0;   // Relative to start of PFS0 data section
    uint64_t size = 0;
    std::string destinationRelative; // SD-root-relative path (no leading '/')
};

struct MspInspectResult {
    bool ok = false;
    MspManifest manifest;
    uint64_t dataOffset = 0;
    std::vector<MspEntry> entries;
    std::vector<std::string> skippedEntries;
    std::string error;
};

struct MspInstallResult {
    bool ok = false;
    MspManifest manifest;
    std::vector<std::string> installedPaths;
    std::vector<std::string> skippedEntries;
    uint64_t bytesWritten = 0;
    std::string error;
};

// Parse plain-text key=value manifest embedded inside an .msp PFS0 container.
bool parseMspManifest(const std::string& text, MspManifest& out,
                      std::string& error);

// Map a single PFS0 entry filename inside an .msp mod package to its
// Atmosphere SD-root-relative destination path.
// Returns true for installable mod payloads, false for metadata/unsupported
// entries (manifest, icon.jpg, unknown names, or unsafe filenames).
bool mapMspEntryDestination(const std::string& entryName,
                            const MspManifest& manifest,
                            std::string& destRelativeOut);

// Header-only inspection (reads PFS0 header + manifest only; never loads large
// payload entries such as romfs.bin into RAM).
bool inspectMspFile(const std::string& mspPath, MspInspectResult& out);

// Stream-extract mapped .msp payloads into <sdRoot>/atmosphere/... using
// bounded buffers and atomic temp-file replacement (Switch FAT32-safe).
bool installMspFile(const std::string& mspPath, const std::string& sdRoot,
                    const std::function<bool()>& cancelled,
                    MspInstallResult& out,
                    const std::function<void(uint64_t bytesDelta)>& onProgress = {});

// Derive SD root from DownloadManager's workingRoot (e.g.
// "sdmc:/switch/pipensx" -> "sdmc:").
std::string deriveSdRootFromWorkingRoot(const std::string& workingRoot);

} // namespace pipensx
