#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pipensx {

inline constexpr uint64_t kSslSysmoduleProgramId = 0x0100000000000024ULL;

struct SslPatchStatus {
    std::string detectedBuildId;
    bool caPatchInstalled = false;
    bool pkiPatchInstalled = false;
    bool caBundledInRomfs = false;
    bool pkiBundledInRomfs = false;
    bool canGenerateOnDevice = false;
    bool generatedOnDevice = false;

    bool bothInstalled() const {
        return caPatchInstalled && pkiPatchInstalled;
    }

    bool bothBundled() const {
        return caBundledInRomfs && pkiBundledInRomfs;
    }
};

struct ParsedNsoText {
    std::string buildId;
    uint32_t textMemOffset = 0;
    std::vector<uint8_t> text;
};

struct IpsPatchRecord {
    uint32_t offset = 0;
    std::vector<uint8_t> data;
};

struct GeneratedSslPatches {
    std::string buildId;
    std::vector<uint8_t> disableCaIps;
    std::vector<uint8_t> ignorePkiIps;
    uint32_t caOffset1 = 0;
    uint32_t caOffset2 = 0;
    uint32_t caOffset3 = 0;
    uint32_t pkiOffset = 0;
};

// Format a 32-byte NSO module_id / LoaderModuleInfo::build_id into uppercase
// hex with trailing zero bytes trimmed (e.g., 40 hex chars for standard 20-byte
// GNU build IDs). Returns empty string if all 32 bytes are zero.
std::string formatSslBuildId(const uint8_t moduleId[32]);

// Pad a trimmed uppercase build ID out to 64 uppercase hex chars with '0'
// (legacy Atmosphère IPS naming convention).
std::string padSslBuildId64(const std::string& buildId);

// Decompress a raw LZ4 block (as used by Switch NSO0 segments).
bool decompressLz4Block(const uint8_t* src, size_t srcSize,
                        uint8_t* dst, size_t dstSize,
                        std::string& error);

// Parse an NSO0 binary and extract its Build ID + uncompressed .text section.
bool extractNsoTextSection(const std::vector<uint8_t>& nsoBytes,
                           ParsedNsoText& out,
                           std::string& error);

// Encode IPS patch records in IPS32 format ("IPS32" + records + "EEOF").
std::vector<uint8_t> encodeIps32(const std::vector<IpsPatchRecord>& records);

// Locate all 3 disable_ca_verification sites + 1 ignore_blank_client_pki site
// in an uncompressed AArch64 ssl .text section. Fails unless every site has
// match_count == 1 and passes structural control-flow invariants.
bool generateSslPatchesFromText(const std::string& buildId,
                                uint32_t textMemOffset,
                                const std::vector<uint8_t>& text,
                                GeneratedSslPatches& out,
                                std::string& error);

// Convenience wrapper: parse NSO0 + decompress .text + generate both IPS32
// patches.
bool generateSslPatchesFromNso(const std::vector<uint8_t>& nsoBytes,
                               GeneratedSslPatches& out,
                               std::string& error);

// Detect the running console's ssl (0100000000000024) Build ID via ldr:dmnt
// (falling back to NCM + fsp-ldr NSO header). Returns false on PC builds.
bool detectConsoleSslBuildId(std::string& buildIdOut, std::string& error);

// Read the console's ssl (0100000000000024) ExeFS /main NSO via NCM + fsp-ldr
// for on-device dynamic IPS generation when RomFS lacks a bundled patch.
bool readConsoleSslMainNso(std::vector<uint8_t>& nsoBytesOut,
                           std::string& error);

} // namespace pipensx
