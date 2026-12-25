#pragma once

// Horizon OS firmware & NCA MasterKey compatibility helpers shared across
// app/game_update_install.cpp, install_backend_switch.cpp, and PC unit tests.
//
// Authoritative NCA keyGeneration mapping sources:
//  1. SwitchBrew Wiki — NCA Header (0x206 KeyGenerationOld, 0x220 KeyGeneration):
//     https://switchbrew.org/wiki/NCA
//  2. Atmosphère — libraries/libexosphere/include/exosphere/pkg1/pkg1_key_generation.hpp
//     (ams::pkg1::KeyGeneration, 0-indexed master_key_XX) and
//     libraries/libstratosphere/source/fssystem/fssystem_nca_header.cpp
//     (NcaHeader::GetProperKeyGeneration() = std::max(key_generation, key_generation_2)).
//
// Note: HOS 2.0.0 did NOT introduce a new master key; master_key_01 (NCA
// keyGeneration 0x02) was introduced in HOS 3.0.0. From HOS 13.0.0 (0x0D)
// through HOS 23.0.0 (0x17), NCA keyGeneration numerically equals the HOS major.

#include <cstdint>
#include <string>

namespace pipensx::install {

inline uint32_t makeHosSystemVersion(unsigned major, unsigned minor,
                                     unsigned micro) {
    return ((major & 0x3Fu) << 26) | ((minor & 0x3Fu) << 20) |
           ((micro & 0x0Fu) << 16);
}

inline std::string formatHosVersionTriple(unsigned major, unsigned minor,
                                          unsigned micro) {
    if (major == 0)
        return {};
    return std::to_string(major) + "." + std::to_string(minor) + "." +
           std::to_string(micro);
}

inline std::string formatHosSystemVersion(uint32_t requiredSystemVersion) {
    if (requiredSystemVersion == 0)
        return {};
    const unsigned major = (requiredSystemVersion >> 26) & 0x3Fu;
    const unsigned minor = (requiredSystemVersion >> 20) & 0x3Fu;
    const unsigned micro = (requiredSystemVersion >> 16) & 0x0Fu;
    if (major == 0 && minor == 0 && micro == 0)
        return {};
    return std::to_string(major) + "." + std::to_string(minor) + "." +
           std::to_string(micro);
}

inline bool hosRequiresNewerFirmware(uint32_t requiredSystemVersion,
                                     unsigned hosMajor, unsigned hosMinor,
                                     unsigned hosMicro) {
    if (requiredSystemVersion == 0 || hosMajor == 0)
        return false;
    const unsigned reqMajor = (requiredSystemVersion >> 26) & 0x3Fu;
    const unsigned reqMinor = (requiredSystemVersion >> 20) & 0x3Fu;
    const unsigned reqMicro = (requiredSystemVersion >> 16) & 0x0Fu;
    if (reqMajor != hosMajor)
        return reqMajor > hosMajor;
    if (reqMinor != hosMinor)
        return reqMinor > hosMinor;
    return reqMicro > hosMicro;
}

// Maps NCA header keyGeneration = max(hdr[0x206], hdr[0x220]) to the minimum
// HOS version that possesses that MasterKey. Returns 0 for keyGeneration 0/1
// (MasterKey 00 / HOS 1.0.0) or invalid/out-of-range values (>= 64, e.g. 0xFF).
inline uint32_t minHosVersionForNcaKeyGen(uint8_t keyGeneration) {
    switch (keyGeneration) {
        case 0x00:
        case 0x01: return 0;                                // master_key_00 (1.0.0)
        case 0x02: return makeHosSystemVersion(3, 0, 0);    // master_key_01
        case 0x03: return makeHosSystemVersion(3, 0, 1);    // master_key_02
        case 0x04: return makeHosSystemVersion(4, 0, 0);    // master_key_03
        case 0x05: return makeHosSystemVersion(5, 0, 0);    // master_key_04
        case 0x06: return makeHosSystemVersion(6, 0, 0);    // master_key_05
        case 0x07: return makeHosSystemVersion(6, 2, 0);    // master_key_06
        case 0x08: return makeHosSystemVersion(7, 0, 0);    // master_key_07
        case 0x09: return makeHosSystemVersion(8, 1, 0);    // master_key_08
        case 0x0A: return makeHosSystemVersion(9, 0, 0);    // master_key_09
        case 0x0B: return makeHosSystemVersion(9, 1, 0);    // master_key_0a
        case 0x0C: return makeHosSystemVersion(12, 1, 0);   // master_key_0b
        case 0x0D: return makeHosSystemVersion(13, 0, 0);   // master_key_0c
        case 0x0E: return makeHosSystemVersion(14, 0, 0);   // master_key_0d
        case 0x0F: return makeHosSystemVersion(15, 0, 0);   // master_key_0e
        case 0x10: return makeHosSystemVersion(16, 0, 0);   // master_key_0f
        case 0x11: return makeHosSystemVersion(17, 0, 0);   // master_key_10
        case 0x12: return makeHosSystemVersion(18, 0, 0);   // master_key_11
        case 0x13: return makeHosSystemVersion(19, 0, 0);   // master_key_12
        case 0x14: return makeHosSystemVersion(20, 0, 0);   // master_key_13
        case 0x15: return makeHosSystemVersion(21, 0, 0);   // master_key_14
        case 0x16: return makeHosSystemVersion(22, 0, 0);   // master_key_15
        case 0x17: return makeHosSystemVersion(23, 0, 0);   // master_key_16
        default:
            if (keyGeneration >= 64)
                return 0; // 0xFF = invalid / corrupt header byte
            // From 13.0.0 (0x0D) through 23.0.0 (0x17), keyGeneration == HOS major.
            return makeHosSystemVersion(static_cast<unsigned>(keyGeneration), 0, 0);
    }
}

inline uint8_t maxNcaKeyGenForHos(unsigned hosMajor, unsigned hosMinor,
                                  unsigned hosMicro) {
    if (hosMajor == 0)
        return 0;
    const uint32_t current = makeHosSystemVersion(hosMajor, hosMinor, hosMicro);
    uint8_t best = 1;
    for (uint8_t kg = 2; kg < 64; ++kg) {
        const uint32_t minHos = minHosVersionForNcaKeyGen(kg);
        if (minHos != 0 && minHos <= current)
            best = kg;
    }
    return best;
}

} // namespace pipensx::install
