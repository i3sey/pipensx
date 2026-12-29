#include "app/ssl_patcher.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace pipensx;

namespace {

std::vector<uint8_t> readBinaryFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    assert(in.good());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
}

void writeLe32(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void placeWords(std::vector<uint8_t>& text, size_t off,
                const std::vector<uint32_t>& words) {
    for (size_t i = 0; i < words.size(); ++i)
        writeLe32(text, off + i * 4, words[i]);
}

// Build a synthetic ssl .text image with the exact verified AArch64 sequences
// from HOS 23.0-23.5 (A60F1784...) or HOS 23.6.0 (FCBFCD48...), including the
// known false-positive movz x8,#3 + movk x8,#1,lsl#32 sites and the decoy
// add x0,x21,#0x40; add x1,x29,#0x18 site.
std::vector<uint8_t> buildRealisticSslText(size_t ca1Off,
                                           size_t ca2Off,
                                           size_t pkiOff) {
    std::vector<uint8_t> text(0x110000, 0x1F); // fill with non-matching bytes
    // Fill with AArch64 NOP (0xD503201F) so instruction alignment is clean.
    for (size_t off = 0; off < text.size(); off += 4)
        writeLe32(text, off, 0xD503201Fu);

    // Known false positives from real HOS 23.x ssl binary (must be ignored!).
    for (size_t fpOff : {size_t(0xDB044), size_t(0xDC260), size_t(0xDC3E0)}) {
        placeWords(text, fpOff, {
            0xD2800068u, // movz x8, #3
            0xF2C00028u, // movk x8, #1, lsl #32
            0xF9048A68u, // str  x8, [x19, #0x910]
        });
    }

    // Known decoy for PKI site at 0x10be88 (different prologue & epilogue).
    placeWords(text, 0x10BE80, {
        0x910102A0u, // add x0, x21, #0x40
        0x910063A1u, // add x1, x29, #0x18
        0x94000100u, // bl ...
        0x340001A0u, // cbz w0, +0x34
    });

    // Real CA#1 site (exact HOS 23.0-23.6 instructions around ca1Off):
    placeWords(text, ca1Off - 0x10, {
        0x12800008u, // movn w8, #0
        0x91051289u, // add  x9, x20, #0x144
        0xF9001E9Fu, // str  xzr, [x20, #0x38]
        0xB9004288u, // str  w8, [x20, #0x40]
        0xD2800068u, // movz x8, #0x3             <-- CA#1
        0x91066280u, // add  x0, x20, #0x198
        0xF2C00028u, // movk x8, #0x1, lsl #32
        0x2A1F03E1u, // mov  w1, wzr
        0xF900CA9Fu, // str  xzr, [x20, #0x190]
        0xF9000128u, // str  x8, [x9]
    });

    // Real CA#2 + CA#3 site (exact HOS 23.0-23.6 instructions):
    placeWords(text, ca2Off - 0x08, {
        0x12000688u, // and  w8, w20, #3
        0x71000D1Fu, // cmp  w8, #3
        0x540000A0u, // b.eq +0x14                <-- CA#2
    });
    placeWords(text, ca2Off + 0x14, {
        0x362001D4u, // tbz  w20, #4, +0x38       (lands at ca2Off + 0x4c)
        0x528002A8u, // movz w8, #0x15
        0x0A080288u, // and  w8, w20, w8
        0x7100551Fu, // cmp  w8, #0x15
    });
    placeWords(text, ca2Off + 0x4C, {
        0x12001688u, // and  w8, w20, #0x3f
        0xAA1303E0u, // mov  x0, x19
        0xB9014668u, // str  w8, [x19, #0x144]    <-- CA#3 (ca2Off + 0x54)
    });

    // Real PKI site (exact HOS 23.0-23.6 instructions):
    placeWords(text, pkiOff - 0x14, {
        0xB4000320u, // cbz  x0, +0x64
        0xAA0003E2u, // mov  x2, x0
        0x910102A0u, // add  x0, x21, #0x40
        0x910063A1u, // add  x1, x29, #0x18
        0x97FFEABC,  // bl   ImportClientPki
        0x34000400u, // cbz  w0, +0x80            <-- PKI
    });
    placeWords(text, pkiOff + 0x80, {
        0xF9400FA8u, // ldr  x8, [x29, #0x18]
        0xAA1F03E0u, // mov  x0, xzr
        0xF9000268u, // str  x8, [x19]
    });

    return text;
}

std::vector<uint8_t> wrapNsoUncompressed(const uint8_t buildId[32],
                                         const std::vector<uint8_t>& text) {
    std::vector<uint8_t> nso(0x100 + text.size(), 0);
    std::memcpy(nso.data(), "NSO0", 4);
    writeLe32(nso, 0x0C, 0u); // uncompressed
    writeLe32(nso, 0x10, 0x100u);
    writeLe32(nso, 0x14, 0u);
    writeLe32(nso, 0x18, static_cast<uint32_t>(text.size()));
    std::memcpy(nso.data() + 0x40, buildId, 32);
    writeLe32(nso, 0x60, static_cast<uint32_t>(text.size()));
    std::memcpy(nso.data() + 0x100, text.data(), text.size());
    return nso;
}

void testExactIpsMatchForHos230And236() {
    // 1. HOS 23.0-23.5 (A60F17844E189167A4E4768F9F15ACF0A9619384)
    {
        const uint8_t bid[32] = {
            0xA6, 0x0F, 0x17, 0x84, 0x4E, 0x18, 0x91, 0x67,
            0xA4, 0xE4, 0x76, 0x8F, 0x9F, 0x15, 0xAC, 0xF0,
            0xA9, 0x61, 0x93, 0x84,
        };
        assert(formatSslBuildId(bid) == "A60F17844E189167A4E4768F9F15ACF0A9619384");
        assert(padSslBuildId64(formatSslBuildId(bid)) ==
               "A60F17844E189167A4E4768F9F15ACF0A9619384000000000000000000000000");

        const auto text = buildRealisticSslText(0x1080E8, 0x109134, 0x10C024);
        const auto nso = wrapNsoUncompressed(bid, text);

        GeneratedSslPatches gen;
        std::string err;
        assert(generateSslPatchesFromNso(nso, gen, err));
        assert(gen.buildId == "A60F17844E189167A4E4768F9F15ACF0A9619384");
        assert(gen.caOffset1 == 0x1081E8u);
        assert(gen.caOffset2 == 0x109234u);
        assert(gen.caOffset3 == 0x109288u);
        assert(gen.pkiOffset == 0x10C124u);

        const auto expectedCa = readBinaryFile(
            "resources/native-install/patches/disable_ca_verification/"
            "A60F17844E189167A4E4768F9F15ACF0A9619384.ips");
        const auto expectedPki = readBinaryFile(
            "resources/native-install/patches/ignore_blank_client_pki/"
            "A60F17844E189167A4E4768F9F15ACF0A9619384.ips");
        assert(gen.disableCaIps == expectedCa);
        assert(gen.ignorePkiIps == expectedPki);
    }

    // 2. HOS 23.6.0 (FCBFCD484A9B4B6B6187CBBE4A838E9F064E694E)
    {
        const uint8_t bid[32] = {
            0xFC, 0xBF, 0xCD, 0x48, 0x4A, 0x9B, 0x4B, 0x6B,
            0x61, 0x87, 0xCB, 0xBE, 0x4A, 0x83, 0x8E, 0x9F,
            0x06, 0x4E, 0x69, 0x4E,
        };
        const auto text = buildRealisticSslText(0x1080E8, 0x109134, 0x10C030);
        const auto nso = wrapNsoUncompressed(bid, text);

        GeneratedSslPatches gen;
        std::string err;
        assert(generateSslPatchesFromNso(nso, gen, err));
        assert(gen.buildId == "FCBFCD484A9B4B6B6187CBBE4A838E9F064E694E");
        assert(gen.caOffset1 == 0x1081E8u);
        assert(gen.caOffset2 == 0x109234u);
        assert(gen.caOffset3 == 0x109288u);
        assert(gen.pkiOffset == 0x10C130u);

        const auto expectedCa = readBinaryFile(
            "resources/native-install/patches/disable_ca_verification/"
            "FCBFCD484A9B4B6B6187CBBE4A838E9F064E694E.ips");
        const auto expectedPki = readBinaryFile(
            "resources/native-install/patches/ignore_blank_client_pki/"
            "FCBFCD484A9B4B6B6187CBBE4A838E9F064E694E.ips");
        assert(gen.disableCaIps == expectedCa);
        assert(gen.ignorePkiIps == expectedPki);
    }
}

void testLz4BlockDecompression() {
    // Construct a raw LZ4 block:
    // 4 literal bytes "ABCD", then match offset=4, len=8 (matchLen nibble=4 -> +4=8) -> "ABCDABCDABCD"
    // followed by 2 final literals "XY" (total 14 bytes).
    const std::vector<uint8_t> comp = {
        0x44, 'A', 'B', 'C', 'D', 0x04, 0x00,
        0x20, 'X', 'Y',
    };
    std::vector<uint8_t> out(14, 0);
    std::string err;
    assert(decompressLz4Block(comp.data(), comp.size(), out.data(), out.size(), err));
    assert(std::string(out.begin(), out.end()) == "ABCDABCDABCDXY");

    // Truncated / bad offset must fail cleanly.
    const std::vector<uint8_t> badOffset = {0x10, 'A', 0x05, 0x00};
    std::vector<uint8_t> out2(10, 0);
    assert(!decompressLz4Block(badOffset.data(), badOffset.size(),
                               out2.data(), out2.size(), err));
}

void testRejectsMissingOrAmbiguousPatterns() {
    // Missing sites -> must fail.
    std::vector<uint8_t> emptyText(0x2000, 0);
    GeneratedSslPatches gen;
    std::string err;
    assert(!generateSslPatchesFromText("DEAD0001", 0, emptyText, gen, err));
    assert(err.find("ca1=0") != std::string::npos);

    // Duplicate CA#1 site -> match_count == 2 -> must refuse to generate!
    auto dupText = buildRealisticSslText(0x1080E8, 0x109134, 0x10C030);
    placeWords(dupText, 0x010000, {
        0x12800008u, 0x91051289u, 0xF9001E9Fu, 0xB9004288u,
        0xD2800068u, 0x91066280u, 0xF2C00028u, 0x2A1F03E1u,
        0xF900CA9Fu, 0xF9000128u,
    });
    assert(!generateSslPatchesFromText("DEAD0002", 0, dupText, gen, err));
    assert(err.find("ca1=2") != std::string::npos);
}

} // namespace

int main() {
    testExactIpsMatchForHos230And236();
    testLz4BlockDecompression();
    testRejectsMissingOrAmbiguousPatterns();
    std::cout << "test_ssl_patcher: OK\n";
    return 0;
}
