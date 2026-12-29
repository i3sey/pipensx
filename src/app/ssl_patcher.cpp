#include "ssl_patcher.hpp"

extern "C" {
#include "../core/util.h"
}

#ifdef __SWITCH__
#include <switch.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace pipensx {
namespace {

constexpr size_t kNsoHeaderSize = 0x100;
constexpr uint32_t kNsoFlagTextCompressed = 0x1u;
constexpr uint32_t kMaxNsoTextSize = 32u * 1024u * 1024u;

uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::vector<uint8_t> encodeLe32(uint32_t v) {
    return {
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8) & 0xFFu),
        static_cast<uint8_t>((v >> 16) & 0xFFu),
        static_cast<uint8_t>((v >> 24) & 0xFFu),
    };
}

int32_t signExtend(uint32_t val, int bits) {
    const uint32_t mask = 1u << (bits - 1);
    return static_cast<int32_t>((val ^ mask) - mask);
}

bool matchCa1Site(const uint32_t* w, size_t count, size_t i,
                  uint32_t& patchedInsnOut) {
    // Target: movz xRd, #0x3  (0xD2800060 | rd)
    if (i < 4 || i + 5 >= count)
        return false;
    const uint32_t insn = w[i];
    if ((insn & 0xFFFFFFE0u) != 0xD2800060u)
        return false;
    const uint32_t rd = insn & 0x1Fu;

    // Context before: movn w?, #0 AND add xR2, xBase, #0x144 (verify_option offset).
    bool hasMovnZero = false;
    bool hasAdd144 = false;
    uint32_t addrReg = 0;
    for (size_t k = i - 4; k < i; ++k) {
        if ((w[k] & 0xFFFFFFE0u) == 0x12800000u)
            hasMovnZero = true;
        // add xR2, xBase, #0x144: 0x91051000 | (rn << 5) | rd
        if ((w[k] & 0xFFFFFC00u) == 0x91051000u) {
            hasAdd144 = true;
            addrReg = w[k] & 0x1Fu;
        }
    }
    if (!hasMovnZero || !hasAdd144)
        return false;

    // Context after: movk xRd, #0x1, lsl #32 AND mov w1, wzr AND str xRd, [xAddrReg].
    const uint32_t expectedMovk = 0xF2C00020u | rd;
    const uint32_t expectedStr = 0xF9000000u | (addrReg << 5) | rd;
    bool hasMovk = false;
    bool hasMovW1Z = false;
    bool hasStr = false;
    for (size_t k = i + 1; k <= i + 5; ++k) {
        if (w[k] == expectedMovk)
            hasMovk = true;
        if (w[k] == 0x2A1F03E1u) // mov w1, wzr
            hasMovW1Z = true;
        if (w[k] == expectedStr)
            hasStr = true;
    }
    if (!hasMovk || !hasMovW1Z || !hasStr)
        return false;

    // Patch: movz xRd, #0  (0xD2800000 | rd)
    patchedInsnOut = 0xD2800000u | rd;
    return true;
}

bool matchCa2AndCa3Site(const uint32_t* w, size_t count, size_t j,
                        uint32_t& patchedCa2InsnOut,
                        size_t& ca3IndexOut,
                        uint32_t& patchedCa3InsnOut) {
    // Window around j:
    //   j-2: and wR, wOpt, #3        ((insn & 0xFFFFFC00) == 0x12000400)
    //   j-1: cmp wR, #3              ((insn & 0xFFFFFC1F) == 0x71000C1F)
    //   j+0: b.eq <t>                ((insn & 0xFF00001F) == 0x54000000)
    //   t+0: tbz wOpt, #4, <k>       ((insn & 0xFFF80000) == 0x36200000)
    //   t+1: movz w?, #0x15          ((insn & 0xFFFFFFE0) == 0x528002A0)
    //   k+0: and wK, wOpt, #0x3f     ((insn & 0xFFFFFC00) == 0x12001400)
    //   k+1..k+3: str wK, [xBase, #0x144] ((insn & 0xFFFFFC00) == 0xB9014400)
    if (j < 2 || j + 2 >= count)
        return false;

    const uint32_t insnAnd = w[j - 2];
    const uint32_t insnCmp = w[j - 1];
    const uint32_t insnBeq = w[j];

    if ((insnAnd & 0xFFFFFC00u) != 0x12000400u)
        return false;
    if ((insnCmp & 0xFFFFFC1Fu) != 0x71000C1Fu)
        return false;
    if ((insnBeq & 0xFF00001Fu) != 0x54000000u)
        return false;

    const uint32_t tmpReg = insnAnd & 0x1Fu;
    const uint32_t optReg = (insnAnd >> 5) & 0x1Fu;
    const uint32_t cmpReg = (insnCmp >> 5) & 0x1Fu;
    if (tmpReg != cmpReg)
        return false;

    const int32_t beqRel = signExtend((insnBeq >> 5) & 0x7FFFFu, 19);
    if (beqRel <= 0 || beqRel > 32)
        return false;
    const size_t t = j + static_cast<size_t>(beqRel);
    if (t + 3 >= count)
        return false;

    const uint32_t insnTbz = w[t];
    if ((insnTbz & 0xFFF80000u) != 0x36200000u)
        return false;
    if ((insnTbz & 0x1Fu) != optReg)
        return false;

    // Verify the bitmask check (0x15 = CA|HostName|Date) right after tbz.
    bool hasMov15 = false;
    bool hasCmp15 = false;
    for (size_t m = t + 1; m <= t + 4 && m < count; ++m) {
        if ((w[m] & 0xFFFFFFE0u) == 0x528002A0u)
            hasMov15 = true;
        if ((w[m] & 0xFFFFFC1Fu) == 0x7100541Fu)
            hasCmp15 = true;
    }
    if (!hasMov15 || !hasCmp15)
        return false;

    const int32_t tbzRel = signExtend((insnTbz >> 5) & 0x3FFFu, 14);
    if (tbzRel <= 0 || tbzRel > 64)
        return false;
    const size_t k = t + static_cast<size_t>(tbzRel);
    if (k + 4 >= count)
        return false;

    const uint32_t insnMask3f = w[k];
    if ((insnMask3f & 0xFFFFFC00u) != 0x12001400u)
        return false;
    if (((insnMask3f >> 5) & 0x1Fu) != optReg)
        return false;
    const uint32_t storeReg = insnMask3f & 0x1Fu;

    // Locate str wStoreReg, [xBase, #0x144] right after k.
    size_t ca3Idx = 0;
    for (size_t m = k + 1; m <= k + 4 && m < count; ++m) {
        if ((w[m] & 0xFFFFFC00u) == 0xB9014400u &&
            (w[m] & 0x1Fu) == storeReg) {
            ca3Idx = m;
            break;
        }
    }
    if (ca3Idx == 0)
        return false;

    const size_t deltaToK = k - j;
    const size_t deltaToCa3 = ca3Idx - j;
    if (deltaToK < 4 || deltaToK > 64 || deltaToCa3 <= deltaToK || deltaToCa3 > 68)
        return false;

    // Patch CA#2: b +(k - j)  (0x14000000 | imm26)
    patchedCa2InsnOut = 0x14000000u | (static_cast<uint32_t>(deltaToK) & 0x03FFFFFFu);
    ca3IndexOut = ca3Idx;
    // Patch CA#3: movz wStoreReg, #0  (0x52800000 | storeReg)
    patchedCa3InsnOut = 0x52800000u | storeReg;
    return true;
}

bool matchPkiSite(const uint32_t* w, size_t count, size_t p,
                  uint32_t& patchedInsnOut) {
    // Window around p:
    //   p-5: cbz x0, <skip>           ((insn & 0xFF00001F) == 0xB4000000)
    //   p-4: mov x2, x0               (0xAA0003E2)
    //   p-3: add x0, x?, #0x40        ((insn & 0xFFFFFC1F) == 0x91010000)
    //   p-2: add x1, x29, #imm        ((insn & 0xFFC003FF) == 0x910003A1)
    //   p-1: bl <ImportClientPki>     ((insn & 0xFC000000) == 0x94000000)
    //   p+0: cbz w0, <ok_target>      ((insn & 0xFF00001F) == 0x34000000)
    //   ok_target+0: ldr xR, [x29, #imm]
    //   ok_target+1: mov x0, xzr (or mov w0, wzr)
    //   ok_target+2: str xR, [x?, #0]
    if (p < 5 || p + 1 >= count)
        return false;

    const uint32_t insnCbzW0 = w[p];
    if ((insnCbzW0 & 0xFF00001Fu) != 0x34000000u)
        return false;
    if ((w[p - 1] & 0xFC000000u) != 0x94000000u)
        return false;
    if ((w[p - 2] & 0xFFC003FFu) != 0x910003A1u)
        return false;
    if ((w[p - 3] & 0xFFFFFC1Fu) != 0x91010000u)
        return false;
    if (w[p - 4] != 0xAA0003E2u)
        return false;
    if ((w[p - 5] & 0xFF00001Fu) != 0xB4000000u)
        return false;

    const uint32_t stackOff = (w[p - 2] >> 10) & 0xFFFu;
    if ((stackOff & 7u) != 0)
        return false;

    const int32_t rel = signExtend((insnCbzW0 >> 5) & 0x7FFFFu, 19);
    if (rel <= 2 || rel > 0x100)
        return false;
    const size_t q = p + static_cast<size_t>(rel);
    if (q + 2 >= count)
        return false;

    // Verify ok_target epilogue: ldr xR, [x29, #stackOff]; mov x0/w0, #0; str xR, [x?, #0]
    const uint32_t expectedLdrBase =
        0xF9400000u | ((stackOff / 8u) << 10) | (29u << 5);
    if ((w[q] & 0xFFFFFFE0u) != expectedLdrBase)
        return false;
    const uint32_t loadedReg = w[q] & 0x1Fu;

    const uint32_t insnZero = w[q + 1];
    if (insnZero != 0xAA1F03E0u && insnZero != 0x2A1F03E0u)
        return false;

    const uint32_t insnStr = w[q + 2];
    if ((insnStr & 0xFFFFFC00u) != 0xF9000000u ||
        (insnStr & 0x1Fu) != loadedReg)
        return false;

    // Patch: b +rel  (0x14000000 | imm26)
    patchedInsnOut = 0x14000000u | (static_cast<uint32_t>(rel) & 0x03FFFFFFu);
    return true;
}

#ifdef __SWITCH__
bool readNsoFromSslProgram(std::vector<uint8_t>& out,
                           size_t maxBytes,
                           std::string& error) {
    out.clear();
    error.clear();

    Result rc = ncmInitialize();
    if (R_FAILED(rc)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "ncmInitialize failed (0x%08x).", rc);
        error = buf;
        return false;
    }

    NcmContentMetaDatabase db{};
    rc = ncmOpenContentMetaDatabase(&db, NcmStorageId_BuiltInSystem);
    if (R_FAILED(rc)) {
        ncmExit();
        char buf[112];
        std::snprintf(buf, sizeof(buf),
                      "ncmOpenContentMetaDatabase(System) failed (0x%08x).", rc);
        error = buf;
        return false;
    }

    NcmContentMetaKey metaKey{};
    rc = ncmContentMetaDatabaseGetLatestContentMetaKey(
        &db, &metaKey, kSslSysmoduleProgramId);
    if (R_FAILED(rc)) {
        ncmContentMetaDatabaseClose(&db);
        ncmExit();
        char buf[112];
        std::snprintf(buf, sizeof(buf),
                      "Unable to locate ssl content meta (0x%08x).", rc);
        error = buf;
        return false;
    }

    NcmContentInfo infos[8]{};
    s32 written = 0;
    rc = ncmContentMetaDatabaseListContentInfo(&db, &written, infos, 8, &metaKey, 0);
    ncmContentMetaDatabaseClose(&db);
    if (R_FAILED(rc) || written <= 0) {
        ncmExit();
        char buf[112];
        std::snprintf(buf, sizeof(buf),
                      "Unable to list ssl content info (0x%08x).", rc);
        error = buf;
        return false;
    }

    bool foundProgram = false;
    NcmContentId programContentId{};
    for (s32 i = 0; i < written; ++i) {
        if (infos[i].content_type == NcmContentType_Program) {
            programContentId = infos[i].content_id;
            foundProgram = true;
            break;
        }
    }
    if (!foundProgram) {
        ncmExit();
        error = "ssl Program NCA not found in BuiltInSystem.";
        return false;
    }

    NcmContentStorage cs{};
    rc = ncmOpenContentStorage(&cs, NcmStorageId_BuiltInSystem);
    if (R_FAILED(rc)) {
        ncmExit();
        char buf[112];
        std::snprintf(buf, sizeof(buf),
                      "ncmOpenContentStorage(System) failed (0x%08x).", rc);
        error = buf;
        return false;
    }

    char ncaPath[FS_MAX_PATH]{};
    rc = ncmContentStorageGetPath(&cs, ncaPath, sizeof(ncaPath), &programContentId);
    ncmContentStorageClose(&cs);
    ncmExit();
    if (R_FAILED(rc) || ncaPath[0] == '\0') {
        char buf[112];
        std::snprintf(buf, sizeof(buf),
                      "ncmContentStorageGetPath failed (0x%08x).", rc);
        error = buf;
        return false;
    }

    rc = fsldrInitialize();
    if (R_FAILED(rc)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "fsldrInitialize failed (0x%08x).", rc);
        error = buf;
        return false;
    }

    FsCodeInfo codeInfo{};
    FsFileSystem codeFs{};
    rc = fsldrOpenCodeFileSystem(&codeInfo, kSslSysmoduleProgramId,
                                 NcmStorageId_BuiltInSystem, ncaPath,
                                 FsContentAttributes_None, &codeFs);
    fsldrExit();
    if (R_FAILED(rc)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "fsldrOpenCodeFileSystem(ssl) failed (0x%08x).", rc);
        error = buf;
        return false;
    }

    FsFile mainFile{};
    rc = fsFsOpenFile(&codeFs, "/main", FsOpenMode_Read, &mainFile);
    if (R_FAILED(rc)) {
        fsFsClose(&codeFs);
        char buf[96];
        std::snprintf(buf, sizeof(buf),
                      "Unable to open ssl /main NSO (0x%08x).", rc);
        error = buf;
        return false;
    }

    s64 fileSize = 0;
    rc = fsFileGetSize(&mainFile, &fileSize);
    if (R_FAILED(rc) || fileSize < static_cast<s64>(kNsoHeaderSize) ||
        fileSize > static_cast<s64>(kMaxNsoTextSize)) {
        fsFileClose(&mainFile);
        fsFsClose(&codeFs);
        char buf[112];
        std::snprintf(buf, sizeof(buf),
                      "Unexpected ssl /main size=%lld (0x%08x).",
                      static_cast<long long>(fileSize), rc);
        error = buf;
        return false;
    }

    const size_t toRead =
        (maxBytes > 0 && static_cast<size_t>(fileSize) > maxBytes)
            ? maxBytes
            : static_cast<size_t>(fileSize);
    out.resize(toRead);
    size_t offset = 0;
    while (offset < toRead) {
        u64 chunkRead = 0;
        const u64 want = std::min<u64>(toRead - offset, 256u * 1024u);
        rc = fsFileRead(&mainFile, static_cast<s64>(offset),
                        out.data() + offset, want, FsReadOption_None, &chunkRead);
        if (R_FAILED(rc) || chunkRead == 0) {
            fsFileClose(&mainFile);
            fsFsClose(&codeFs);
            out.clear();
            char buf[112];
            std::snprintf(buf, sizeof(buf),
                          "Failed reading ssl /main NSO (0x%08x).", rc);
            error = buf;
            return false;
        }
        offset += static_cast<size_t>(chunkRead);
    }

    fsFileClose(&mainFile);
    fsFsClose(&codeFs);
    return true;
}
#endif

} // namespace

std::string formatSslBuildId(const uint8_t moduleId[32]) {
    size_t len = 32;
    while (len > 0 && moduleId[len - 1] == 0)
        --len;
    if (len == 0)
        return {};
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(moduleId[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[moduleId[i] & 0x0Fu]);
    }
    return out;
}

std::string padSslBuildId64(const std::string& buildId) {
    if (buildId.empty() || buildId.size() >= 64)
        return buildId;
    std::string padded = buildId;
    padded.append(64 - padded.size(), '0');
    return padded;
}

bool decompressLz4Block(const uint8_t* src, size_t srcSize,
                        uint8_t* dst, size_t dstSize,
                        std::string& error) {
    error.clear();
    if (!src || !dst) {
        error = "Invalid LZ4 buffer.";
        return false;
    }
    size_t ip = 0;
    size_t op = 0;
    while (ip < srcSize) {
        const uint8_t token = src[ip++];
        size_t litLen = static_cast<size_t>(token >> 4);
        if (litLen == 15) {
            uint8_t b = 255;
            while (b == 255) {
                if (ip >= srcSize) {
                    error = "Truncated LZ4 literal length.";
                    return false;
                }
                b = src[ip++];
                litLen += b;
            }
        }
        if (ip + litLen > srcSize || op + litLen > dstSize) {
            error = "LZ4 literal copy exceeds bounds.";
            return false;
        }
        if (litLen > 0) {
            std::memcpy(dst + op, src + ip, litLen);
            ip += litLen;
            op += litLen;
        }
        if (ip == srcSize)
            break;

        if (ip + 2 > srcSize) {
            error = "Truncated LZ4 match offset.";
            return false;
        }
        const size_t offset = static_cast<size_t>(src[ip]) |
                              (static_cast<size_t>(src[ip + 1]) << 8);
        ip += 2;
        if (offset == 0 || offset > op) {
            error = "Invalid LZ4 match offset.";
            return false;
        }

        size_t matchLen = static_cast<size_t>(token & 0x0Fu);
        if (matchLen == 15) {
            uint8_t b = 255;
            while (b == 255) {
                if (ip >= srcSize) {
                    error = "Truncated LZ4 match length.";
                    return false;
                }
                b = src[ip++];
                matchLen += b;
            }
        }
        matchLen += 4;
        if (op + matchLen > dstSize) {
            error = "LZ4 match exceeds output buffer.";
            return false;
        }
        for (size_t k = 0; k < matchLen; ++k) {
            dst[op] = dst[op - offset];
            ++op;
        }
    }
    if (op != dstSize) {
        error = "LZ4 output size mismatch.";
        return false;
    }
    return true;
}

bool extractNsoTextSection(const std::vector<uint8_t>& nsoBytes,
                           ParsedNsoText& out,
                           std::string& error) {
    out = ParsedNsoText{};
    error.clear();
    if (nsoBytes.size() < kNsoHeaderSize) {
        error = "NSO0 binary is smaller than header.";
        return false;
    }
    if (std::memcmp(nsoBytes.data(), "NSO0", 4) != 0) {
        error = "Invalid NSO0 magic.";
        return false;
    }

    const uint32_t flags = readLe32(nsoBytes.data() + 0x0C);
    const uint32_t textFileOff = readLe32(nsoBytes.data() + 0x10);
    const uint32_t textMemOff = readLe32(nsoBytes.data() + 0x14);
    const uint32_t textDecompSize = readLe32(nsoBytes.data() + 0x18);
    const uint32_t textCompSize = readLe32(nsoBytes.data() + 0x60);

    out.buildId = formatSslBuildId(nsoBytes.data() + 0x40);
    if (out.buildId.empty()) {
        error = "NSO0 header has empty Build ID.";
        return false;
    }
    if (textDecompSize == 0 || textDecompSize > kMaxNsoTextSize ||
        (textDecompSize & 3u) != 0) {
        error = "Unexpected NSO0 .text size.";
        return false;
    }

    out.textMemOffset = textMemOff;
    out.text.resize(textDecompSize);

    if ((flags & kNsoFlagTextCompressed) != 0) {
        if (textCompSize == 0 ||
            static_cast<uint64_t>(textFileOff) + textCompSize > nsoBytes.size()) {
            error = "NSO0 compressed .text out of bounds.";
            return false;
        }
        if (!decompressLz4Block(nsoBytes.data() + textFileOff, textCompSize,
                                out.text.data(), out.text.size(), error)) {
            out = ParsedNsoText{};
            return false;
        }
    } else {
        if (static_cast<uint64_t>(textFileOff) + textDecompSize > nsoBytes.size()) {
            error = "NSO0 uncompressed .text out of bounds.";
            return false;
        }
        std::memcpy(out.text.data(), nsoBytes.data() + textFileOff, textDecompSize);
    }
    return true;
}

std::vector<uint8_t> encodeIps32(const std::vector<IpsPatchRecord>& records) {
    std::vector<uint8_t> sorted = {};
    std::vector<IpsPatchRecord> ordered = records;
    std::sort(ordered.begin(), ordered.end(),
              [](const IpsPatchRecord& a, const IpsPatchRecord& b) {
                  return a.offset < b.offset;
              });

    sorted.insert(sorted.end(), {'I', 'P', 'S', '3', '2'});
    for (const auto& rec : ordered) {
        const uint32_t off = rec.offset;
        const uint16_t len = static_cast<uint16_t>(rec.data.size());
        sorted.push_back(static_cast<uint8_t>((off >> 24) & 0xFFu));
        sorted.push_back(static_cast<uint8_t>((off >> 16) & 0xFFu));
        sorted.push_back(static_cast<uint8_t>((off >> 8) & 0xFFu));
        sorted.push_back(static_cast<uint8_t>(off & 0xFFu));
        sorted.push_back(static_cast<uint8_t>((len >> 8) & 0xFFu));
        sorted.push_back(static_cast<uint8_t>(len & 0xFFu));
        sorted.insert(sorted.end(), rec.data.begin(), rec.data.end());
    }
    sorted.insert(sorted.end(), {'E', 'E', 'O', 'F'});
    return sorted;
}

bool generateSslPatchesFromText(const std::string& buildId,
                                uint32_t textMemOffset,
                                const std::vector<uint8_t>& text,
                                GeneratedSslPatches& out,
                                std::string& error) {
    out = GeneratedSslPatches{};
    error.clear();
    if (buildId.empty()) {
        error = "Missing ssl Build ID.";
        return false;
    }
    if (text.size() < 64 || (text.size() & 3u) != 0) {
        error = "Invalid ssl .text buffer.";
        return false;
    }

    const size_t wordCount = text.size() / 4;
    std::vector<uint32_t> words(wordCount);
    for (size_t i = 0; i < wordCount; ++i)
        words[i] = readLe32(text.data() + i * 4);

    size_t ca1Hits = 0;
    size_t ca1Idx = 0;
    uint32_t ca1Patch = 0;

    size_t ca2Hits = 0;
    size_t ca2Idx = 0;
    size_t ca3Idx = 0;
    uint32_t ca2Patch = 0;
    uint32_t ca3Patch = 0;

    size_t pkiHits = 0;
    size_t pkiIdx = 0;
    uint32_t pkiPatch = 0;

    for (size_t i = 0; i < wordCount; ++i) {
        uint32_t patched = 0;
        if (matchCa1Site(words.data(), wordCount, i, patched)) {
            ++ca1Hits;
            ca1Idx = i;
            ca1Patch = patched;
        }
        uint32_t patched2 = 0;
        uint32_t patched3 = 0;
        size_t foundCa3 = 0;
        if (matchCa2AndCa3Site(words.data(), wordCount, i,
                               patched2, foundCa3, patched3)) {
            ++ca2Hits;
            ca2Idx = i;
            ca3Idx = foundCa3;
            ca2Patch = patched2;
            ca3Patch = patched3;
        }
        uint32_t patchedPki = 0;
        if (matchPkiSite(words.data(), wordCount, i, patchedPki)) {
            ++pkiHits;
            pkiIdx = i;
            pkiPatch = patchedPki;
        }
    }

    if (ca1Hits != 1 || ca2Hits != 1 || pkiHits != 1) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "SSL pattern mismatch for %s (ca1=%zu ca23=%zu pki=%zu).",
                      buildId.c_str(), ca1Hits, ca2Hits, pkiHits);
        error = buf;
        return false;
    }

    const uint32_t baseOff =
        static_cast<uint32_t>(kNsoHeaderSize) + textMemOffset;
    out.buildId = buildId;
    out.caOffset1 = baseOff + static_cast<uint32_t>(ca1Idx * 4);
    out.caOffset2 = baseOff + static_cast<uint32_t>(ca2Idx * 4);
    out.caOffset3 = baseOff + static_cast<uint32_t>(ca3Idx * 4);
    out.pkiOffset = baseOff + static_cast<uint32_t>(pkiIdx * 4);

    out.disableCaIps = encodeIps32({
        {out.caOffset1, encodeLe32(ca1Patch)},
        {out.caOffset2, encodeLe32(ca2Patch)},
        {out.caOffset3, encodeLe32(ca3Patch)},
    });
    out.ignorePkiIps = encodeIps32({
        {out.pkiOffset, encodeLe32(pkiPatch)},
    });
    return true;
}

bool generateSslPatchesFromNso(const std::vector<uint8_t>& nsoBytes,
                               GeneratedSslPatches& out,
                               std::string& error) {
    ParsedNsoText parsed;
    if (!extractNsoTextSection(nsoBytes, parsed, error))
        return false;
    return generateSslPatchesFromText(parsed.buildId, parsed.textMemOffset,
                                      parsed.text, out, error);
}

bool detectConsoleSslBuildId(std::string& buildIdOut, std::string& error) {
    buildIdOut.clear();
    error.clear();
#ifdef __SWITCH__
    // Primary path: query the live ssl process via pm:dmnt + ldr:dmnt.
    if (R_SUCCEEDED(pmdmntInitialize())) {
        u64 pid = 0;
        const Result pidRc = pmdmntGetProcessId(&pid, kSslSysmoduleProgramId);
        pmdmntExit();
        if (R_SUCCEEDED(pidRc) && pid != 0 && R_SUCCEEDED(ldrDmntInitialize())) {
            LoaderModuleInfo modules[16]{};
            s32 count = 0;
            const Result modRc =
                ldrDmntGetProcessModuleInfo(pid, modules, 16, &count);
            ldrDmntExit();
            if (R_SUCCEEDED(modRc) && count > 0) {
                // Module 0 is rtld; module 1 is main when present. Fallback to
                // the largest module with a non-empty Build ID.
                int bestIdx = -1;
                if (count >= 2 && modules[1].size >= 0x40000 &&
                    !formatSslBuildId(modules[1].build_id).empty()) {
                    bestIdx = 1;
                } else {
                    u64 bestSize = 0;
                    for (s32 i = 0; i < count; ++i) {
                        if (!formatSslBuildId(modules[i].build_id).empty() &&
                            modules[i].size >= bestSize) {
                            bestSize = modules[i].size;
                            bestIdx = i;
                        }
                    }
                }
                if (bestIdx >= 0) {
                    buildIdOut = formatSslBuildId(modules[bestIdx].build_id);
                    log_msg("[ssl_patcher] detected ssl build_id=%s via ldr:dmnt (modules=%d idx=%d)\n",
                            buildIdOut.c_str(), count, bestIdx);
                    return true;
                }
            }
        }
    }

    // Fallback path: read the first 0x100 bytes of ssl /main NSO via NCM + fsp-ldr.
    std::vector<uint8_t> header;
    if (readNsoFromSslProgram(header, kNsoHeaderSize, error) &&
        header.size() >= kNsoHeaderSize &&
        std::memcmp(header.data(), "NSO0", 4) == 0) {
        buildIdOut = formatSslBuildId(header.data() + 0x40);
        if (!buildIdOut.empty()) {
            log_msg("[ssl_patcher] detected ssl build_id=%s via NCM+fsp-ldr\n",
                    buildIdOut.c_str());
            return true;
        }
    }
    if (error.empty())
        error = "Unable to detect ssl Build ID.";
    return false;
#else
    error = "SSL Build ID detection is only available on Switch.";
    return false;
#endif
}

bool readConsoleSslMainNso(std::vector<uint8_t>& nsoBytesOut,
                           std::string& error) {
#ifdef __SWITCH__
    return readNsoFromSslProgram(nsoBytesOut, 0, error);
#else
    nsoBytesOut.clear();
    error = "Reading ssl NSO is only available on Switch.";
    return false;
#endif
}

} // namespace pipensx
