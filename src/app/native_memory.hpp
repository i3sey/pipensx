#pragma once
#include <cstdint>

namespace pipensx {

inline constexpr bool supportsNativeBackground(unsigned hosMajor) {
    return hosMajor >= 23;
}

// Measured static exefs footprint with on-demand dual-memlet NCZ arena (6.42 MiB rounded up).
// Reserve covers the measured ~3.04 MiB System Pool vs ResourceLimit offset on
// HOS 23.6.0 plus ~5 MiB real ResourceLimit headroom (~70x observed runtime delta).
inline constexpr uint64_t kNativeFootprintBytes = 8ULL << 20;
inline constexpr uint64_t kNativeReserveBytes = 8ULL << 20;
inline constexpr uint64_t kNativeSysmoduleMinFreeRamBytes =
    kNativeFootprintBytes + kNativeReserveBytes;

struct NativeRamCheckResult {
    bool checked;
    bool sufficient;
    uint64_t freeBytes;
    uint64_t requiredBytes;
};

// Only an unchanged live binary can reuse its allocation. Never credit an
// older process on replacement. Stop it and sample the pool again.
inline NativeRamCheckResult evaluateNativeSystemRam(bool valid, uint64_t freeBytes,
                                                    bool sameBinaryRunning) {
    const auto required = sameBinaryRunning ? kNativeReserveBytes : kNativeSysmoduleMinFreeRamBytes;
    return {valid, valid && freeBytes >= required, freeBytes, required};
}

} // namespace pipensx
