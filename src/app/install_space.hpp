#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "app_settings.hpp"
#include "download_manager.hpp"
#include "install/install_backend.hpp"

namespace pipensx {

enum class SpaceEstimateCertainty {
    Exact,
    Conservative,
    CompressedUnknown,
};

struct InstallSpaceEstimate {
    uint64_t selectedBytes = 0;
    uint64_t downloadBytes = 0;
    // Installed footprint. NSZ uses the expanded size advertised in its file
    // name, or a conservative fallback when the name has no usable size.
    uint64_t packageBytes = 0;
    uint64_t requiredBytes = 0;
    uint32_t selectedFiles = 0;
    uint32_t packageFiles = 0;
    SpaceEstimateCertainty certainty = SpaceEstimateCertainty::Exact;
    bool overflow = false;
};

inline uint64_t requiredBytesOnInstallTarget(
    const InstallSpaceEstimate& estimate, install::InstallStorageTarget target) {
    // Download caches stay on SD even when packages are installed to NAND.
    return target == install::InstallStorageTarget::SdCard
        ? estimate.requiredBytes : estimate.packageBytes;
}

enum class StoragePoolKind {
    Unknown,
    SdCard,
    Nand,
};

struct StorageSpaceSnapshot {
    uint64_t totalBytes = 0;
    uint64_t freeBytes = 0;
    bool available = false;
    StoragePoolKind pool = StoragePoolKind::Unknown;
    std::string error;
};

enum class InstallSpaceCheckStatus {
    Unknown,
    Enough,
    Insufficient,
};

struct InstallSpaceCheck {
    InstallSpaceCheckStatus status = InstallSpaceCheckStatus::Unknown;
    uint64_t shortfallBytes = 0;
};

InstallSpaceEstimate estimateInstallSpace(
    const TorrentPreview& preview,
    const std::vector<uint8_t>& fileActions,
    TransferMode mode);

// Upgrade an install request to the unified port transaction when the torrent
// is a real port (NRO, or zip/LayeredFS with no packages). Retail dumps with
// extras stay on the requested mode.
TransferMode defaultTransferMode(const TorrentPreview& preview,
                                 TransferMode requestedMode);

std::vector<uint8_t> defaultInstallSelection(
    const TorrentPreview& preview,
    TransferMode mode,
    StreamSelection selection);

InstallSpaceCheck assessInstallSpace(
    const InstallSpaceEstimate& estimate,
    const StorageSpaceSnapshot& storage);

inline uint64_t installTargetSafetyMarginBytes(
    install::InstallStorageTarget target) {
    return target == install::InstallStorageTarget::Nand
        ? install::kNandSafetyMarginBytes
        : 0;
}

// Gate downloadBytes against downloadStorage and packageBytes against
// packageStorage (NAND vs SD when install location differs). Either pool can be
// unavailable without failing the other when that pool needs 0 bytes.
// packageSafetyMarginBytes enforces extra headroom (e.g. kNandSafetyMarginBytes)
// for target storage to protect system integrity.
// Pass samePool explicitly when the caller knows whether both snapshots refer
// to the same physical pool; the 4-argument overload derives samePool from
// StorageSpaceSnapshot::pool (stamped by queryStorageSpace /
// queryInstallStorageSpace) rather than fragile freeBytes equality.
InstallSpaceCheck assessTransferSpace(
    const InstallSpaceEstimate& estimate,
    const StorageSpaceSnapshot& downloadStorage,
    const StorageSpaceSnapshot& packageStorage,
    uint64_t packageSafetyMarginBytes,
    bool samePool);

InstallSpaceCheck assessTransferSpace(
    const InstallSpaceEstimate& estimate,
    const StorageSpaceSnapshot& downloadStorage,
    const StorageSpaceSnapshot& packageStorage,
    uint64_t packageSafetyMarginBytes = 0);

// Coarse guard for the catalog's "fits on SD" filter. The catalog size is the
// download size, not the install size (NSZ packages expand on commit), hence
// "fits" rather than a promise. True when the storage figure is unavailable or
// the entry size is unknown (0) — the filter never hides what it cannot judge.
bool catalogEntryFitsFreeSpace(uint64_t entrySizeBytes,
                               const StorageSpaceSnapshot& storage);

StorageSpaceSnapshot queryStorageSpace(const std::string& path);

// Free space for stream-install commits. On Switch this is nsGetStorageSize for
// SD or BuiltInUser; on PC it falls back to fallbackPath (same as download root).
StorageSpaceSnapshot queryInstallStorageSpace(
    install::InstallStorageTarget target, const std::string& fallbackPath);

// Test seam: makes queryStorageSpace / queryInstallStorageSpace return a fixed
// snapshot instead of hitting nsGetStorageSize/statvfs for deterministic PC tests.
// runner renders the storage meters deterministically. Pass nullptr to restore.
void setStorageSpaceOverride(const StorageSpaceSnapshot* snapshot);

} // namespace pipensx
