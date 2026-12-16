#include "app/install_space.hpp"
#include "app/nx_file_types.hpp"
#include "app/port_selection.hpp"

#include <cassert>
#include <cstdio>

using namespace pipensx;

int main() {
    {
        constexpr uint64_t gib = 1ULL << 30;
        TorrentPreview preview;
        preview.files = {
            {"base (10 GB).nsz", 6 * gib, true, true, false},
            {"update (2 GB).nsz", gib, true, true, false},
            {"dlc.nsp", gib, true, false, false},
        };
        const auto estimate = estimateInstallSpace(preview, {
            static_cast<uint8_t>(FileAction::Skip),
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
        }, TransferMode::StreamInstall);
        assert(estimate.selectedBytes == gib);
        assert(estimate.packageBytes == 2 * gib);
        assert(estimate.certainty == SpaceEstimateCertainty::Conservative);
        assert(requiredBytesOnInstallTarget(estimate,
            install::InstallStorageTarget::SdCard) == 3 * gib);
        assert(requiredBytesOnInstallTarget(estimate,
            install::InstallStorageTarget::Nand) == 2 * gib);

        const auto download = estimateInstallSpace(preview, {},
                                                   TransferMode::DownloadOnly);
        assert(download.selectedBytes == 8 * gib);
        assert(download.packageBytes == 0);
        assert(requiredBytesOnInstallTarget(download,
            install::InstallStorageTarget::SdCard) == 8 * gib);
    }

    {
        TorrentPreview preview;
        preview.files = {
            {"game.nsp", 1024, true, false, false},
            {"readme.txt", 256, false, false, false},
        };

        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, {}, TransferMode::DownloadOnly);

        assert(estimate.selectedFiles == 2);
        assert(estimate.selectedBytes == 1280);
        assert(estimate.downloadBytes == 1280);
        assert(estimate.packageBytes == 0);
        assert(estimate.requiredBytes == 1280);
        assert(estimate.certainty == SpaceEstimateCertainty::Exact);
        assert(!estimate.overflow);
    }

    {
        TorrentPreview preview;
        preview.files = {
            {"game.nsp", 1024, true, false, false},
            {"readme.txt", 256, false, false, false},
        };
        std::vector<uint8_t> selection = defaultInstallSelection(
            preview, TransferMode::StreamInstall,
            StreamSelection::PackagesOnly);
        assert((selection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
        }));

        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, selection, TransferMode::StreamInstall);
        assert(estimate.selectedFiles == 1);
        assert(estimate.packageFiles == 1);
        assert(estimate.requiredBytes == 1024);
        assert(estimate.certainty == SpaceEstimateCertainty::Conservative);
    }

    {
        TorrentPreview preview;
        preview.multi = true;
        preview.name = "port-bundle";
        preview.files = {
            {"game.nsp", 1024, true, false, false},
            {"switch/game/game.nro", 256, false, false, false},
            {"switch/game/config.json", 128, false, false, false},
            {"readme.txt", 64, false, false, false},
        };
        const TransferMode mode = defaultTransferMode(
            preview, TransferMode::StreamInstall);
        assert(mode == TransferMode::PortInstall);
        std::vector<uint8_t> selection = defaultInstallSelection(
            preview, mode, StreamSelection::PackagesOnly);
        assert((selection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
        }));

        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, selection, TransferMode::PortInstall);
        assert(estimate.selectedFiles == 3);
        assert(estimate.packageFiles == 1);
        assert(estimate.downloadBytes == 1408);
        assert(estimate.packageBytes == 1024);
        assert(estimate.requiredBytes == 2432);
    }

    {
        TorrentPreview preview;
        preview.files = {
            {"game.nsp", 1024, true, false, false},
            {"Game/Game.nro", 256, false, false, false},
        };
        const std::vector<uint8_t> actions = {
            static_cast<uint8_t>(FileAction::Download),
            static_cast<uint8_t>(FileAction::Download),
        };
        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, actions, TransferMode::PortInstall);
        assert(estimate.packageFiles == 1);
        assert(estimate.downloadBytes == 1280);
        assert(estimate.packageBytes == 1024);
        assert(estimate.requiredBytes == 2304);
        estimate = estimateInstallSpace(preview, {1, 2}, TransferMode::PortInstall);
        assert(estimate.packageFiles == 0);
        assert(estimate.downloadBytes == 1280);
        assert(estimate.packageBytes == 0);
        assert(estimate.requiredBytes == 1280);
    }

    // A retail dump plus a payload archive is still stream-install: the zip
    // is an extra, not a reason to treat the torrent as a port.
    {
        TorrentPreview preview;
        preview.files = {
            {"game.nsp", 1024, true, false, false},
            {"switch.7z", 512, false, false, false},
        };
        const TransferMode mode = defaultTransferMode(
            preview, TransferMode::StreamInstall);
        assert(mode == TransferMode::StreamInstall);
        std::vector<uint8_t> selection = defaultInstallSelection(
            preview, mode, StreamSelection::PackagesOnly);
        assert((selection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
        }));
    }

    {
        TorrentPreview preview;
        preview.files = {
            {"game.nsp", 1024, true, false, false},
            {"readme.txt", 256, false, false, false},
        };
        std::vector<uint8_t> actions = {
            static_cast<uint8_t>(FileAction::Download),
            static_cast<uint8_t>(FileAction::Skip),
        };

        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, actions, TransferMode::DownloadOnly);
        assert(estimate.selectedFiles == 1);
        assert(estimate.packageFiles == 0);
        assert(estimate.downloadBytes == 1024);
        assert(estimate.packageBytes == 0);
        assert(estimate.requiredBytes == 1024);
        assert(estimate.certainty == SpaceEstimateCertainty::Exact);
    }

    {
        TorrentPreview preview;
        preview.files = {
            {"compressed.nsz", 900, true, true, false},
        };
        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, {}, TransferMode::StreamInstall);
        assert(estimate.selectedBytes == 900);
        assert(estimate.packageBytes == 2700);
        assert(estimate.downloadBytes == 900);
        assert(estimate.requiredBytes == 3600);
        assert(estimate.certainty ==
               SpaceEstimateCertainty::CompressedUnknown);

        StorageSpaceSnapshot storage;
        storage.available = true;
        storage.freeBytes = 800;
        InstallSpaceCheck check = assessInstallSpace(estimate, storage);
        assert(check.status == InstallSpaceCheckStatus::Insufficient);
        assert(check.shortfallBytes == 2800);

        storage.freeBytes = 4000;
        check = assessInstallSpace(estimate, storage);
        assert(check.status == InstallSpaceCheckStatus::Enough);
    }

    // Scene-style NSZ names advertise the expanded install footprint. The
    // selection meter must use it instead of the compressed torrent length.
    {
        constexpr uint64_t gib = 1ULL << 30;
        const uint64_t expanded = 13 * gib + (48 * gib + 50) / 100;
        TorrentPreview preview;
        preview.files = {{
            "The Legend of Zelda Breath of the Wild "
            "[01007EF00011E000][v0] (13.48 GB).nsz",
            8 * gib, true, true, false,
        }};

        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, {}, TransferMode::StreamInstall);
        assert(estimate.selectedBytes == 8 * gib);
        assert(estimate.downloadBytes == 8 * gib);
        assert(estimate.packageBytes == expanded);
        assert(estimate.requiredBytes == expanded + 8 * gib);
        assert(estimate.certainty == SpaceEstimateCertainty::Conservative);

        estimate = estimateInstallSpace(
            preview, {}, TransferMode::DownloadOnly);
        assert(estimate.downloadBytes == 8 * gib);
        assert(estimate.packageBytes == 0);
        assert(estimate.requiredBytes == 8 * gib);
        assert(estimate.certainty == SpaceEstimateCertainty::Exact);
    }

    // Known and unknown NSZ sizes are handled per file. In particular, the
    // fallback must not multiply the NSP or the named NSZ a second time.
    {
        TorrentPreview preview;
        preview.files = {
            {"plain.nsp", 1000, true, false, false},
            {"named (2 KB).nsz", 900, true, true, false},
            {"unknown.nsz", 100, true, true, false},
        };
        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, {}, TransferMode::StreamInstall);
        assert(estimate.packageBytes == 1000 + 2048 + 300);
        assert(estimate.downloadBytes == 1000);
        assert(estimate.requiredBytes == estimate.packageBytes + 1000);
        assert(estimate.certainty ==
               SpaceEstimateCertainty::CompressedUnknown);
    }

    // Never trust a rounded name to claim less space than the NSZ itself.
    {
        TorrentPreview preview;
        preview.files = {
            {"rounded (1 MB).nsz", 2ULL << 20, true, true, false},
        };
        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, {}, TransferMode::StreamInstall);
        assert(estimate.packageBytes == 2ULL << 20);
        assert(estimate.certainty == SpaceEstimateCertainty::Conservative);
    }

    // Malformed names retain the conservative fallback, including overflow.
    {
        TorrentPreview preview;
        preview.files = {
            {"bad (many GB).nsz", 10, true, true, false},
        };
        InstallSpaceEstimate estimate = estimateInstallSpace(
            preview, {}, TransferMode::StreamInstall);
        assert(estimate.packageBytes == 30);
        assert(estimate.certainty ==
               SpaceEstimateCertainty::CompressedUnknown);

        preview.files[0].length = UINT64_MAX / 2;
        estimate = estimateInstallSpace(
            preview, {}, TransferMode::StreamInstall);
        assert(estimate.overflow);
        assert(estimate.packageBytes == UINT64_MAX);
    }

    {
        InstallSpaceEstimate estimate;
        estimate.downloadBytes = 500;
        estimate.packageBytes = 1000;
        estimate.requiredBytes = 1500;
        StorageSpaceSnapshot sd;
        sd.available = true;
        sd.freeBytes = 2000;
        StorageSpaceSnapshot nand;
        nand.available = true;
        nand.freeBytes = 800;
        InstallSpaceCheck check = assessTransferSpace(estimate, sd, nand);
        assert(check.status == InstallSpaceCheckStatus::Insufficient);
        assert(check.shortfallBytes == 200);

        nand.freeBytes = 1000;
        check = assessTransferSpace(estimate, sd, nand);
        assert(check.status == InstallSpaceCheckStatus::Enough);
    }

    {
        // NAND safety margin guard (P0-2)
        assert(pipensx::install::kNandSafetyMarginBytes == 512ULL * 1024 * 1024);
        assert(installTargetSafetyMarginBytes(
                   pipensx::install::InstallStorageTarget::Nand) ==
               pipensx::install::kNandSafetyMarginBytes);
        assert(installTargetSafetyMarginBytes(
                   pipensx::install::InstallStorageTarget::SdCard) == 0);

        InstallSpaceEstimate estimate;
        estimate.downloadBytes = 0;
        estimate.packageBytes = 1000;
        estimate.requiredBytes = 1000;
        StorageSpaceSnapshot sd;
        sd.available = true;
        sd.freeBytes = 10000;
        StorageSpaceSnapshot nand;
        nand.available = true;

        // Exactly packageBytes free: enough without margin, insufficient with margin
        nand.freeBytes = 1000;
        InstallSpaceCheck checkWithoutMargin =
            assessTransferSpace(estimate, sd, nand, 0);
        assert(checkWithoutMargin.status == InstallSpaceCheckStatus::Enough);

        InstallSpaceCheck checkWithMargin = assessTransferSpace(
            estimate, sd, nand, pipensx::install::kNandSafetyMarginBytes);
        assert(checkWithMargin.status == InstallSpaceCheckStatus::Insufficient);
        assert(checkWithMargin.shortfallBytes ==
               pipensx::install::kNandSafetyMarginBytes);

        // Package + margin - 1 byte -> shortfall of 1 byte
        nand.freeBytes = 1000 + pipensx::install::kNandSafetyMarginBytes - 1;
        checkWithMargin = assessTransferSpace(
            estimate, sd, nand, pipensx::install::kNandSafetyMarginBytes);
        assert(checkWithMargin.status == InstallSpaceCheckStatus::Insufficient);
        assert(checkWithMargin.shortfallBytes == 1);

        // Package + margin -> exactly enough
        nand.freeBytes = 1000 + pipensx::install::kNandSafetyMarginBytes;
        checkWithMargin = assessTransferSpace(
            estimate, sd, nand, pipensx::install::kNandSafetyMarginBytes);
        assert(checkWithMargin.status == InstallSpaceCheckStatus::Enough);
        assert(checkWithMargin.shortfallBytes == 0);
    }

    // Explicit samePool / StoragePoolKind handling (BUG-073 M6):
    // Concurrent SD writes shifting freeBytes by 1 cluster between two queries
    // must NOT break shared-pool accounting, and separate SD/NAND pools with
    // coincidentally equal sizes must NOT be falsely combined.
    {
        InstallSpaceEstimate estimate;
        estimate.downloadBytes = 10ULL << 30;
        estimate.packageBytes = 15ULL << 30;
        estimate.requiredBytes = 25ULL << 30;

        StorageSpaceSnapshot sd1;
        sd1.available = true;
        sd1.pool = StoragePoolKind::SdCard;
        sd1.totalBytes = 128ULL << 30;
        sd1.freeBytes = 20ULL << 30;

        StorageSpaceSnapshot sd2 = sd1;
        sd2.freeBytes = (20ULL << 30) - 32768; // 1 FAT32 cluster drift

        InstallSpaceCheck sharedDrift = assessTransferSpace(estimate, sd1, sd2);
        assert(sharedDrift.status == InstallSpaceCheckStatus::Insufficient);
        assert(sharedDrift.shortfallBytes == (5ULL << 30) + 32768);

        // Separate pools with identical totalBytes & freeBytes fit independently.
        StorageSpaceSnapshot nand = sd1;
        nand.pool = StoragePoolKind::Nand;
        InstallSpaceCheck distinctEqual = assessTransferSpace(estimate, sd1, nand);
        assert(distinctEqual.status == InstallSpaceCheckStatus::Enough);
        assert(distinctEqual.shortfallBytes == 0);

        // Explicit 5-argument samePool parameter overrides pool tags.
        InstallSpaceCheck forcedSame =
            assessTransferSpace(estimate, sd1, nand, 0, true);
        assert(forcedSame.status == InstallSpaceCheckStatus::Insufficient);
        assert(forcedSame.shortfallBytes == 5ULL << 30);

        InstallSpaceCheck forcedDistinct =
            assessTransferSpace(estimate, sd1, sd2, 0, false);
        assert(forcedDistinct.status == InstallSpaceCheckStatus::Enough);
    }

    // catalogEntryFitsFreeSpace: the catalog "fits on SD" filter must never
    // hide an entry it cannot judge.
    {
        StorageSpaceSnapshot storage;
        storage.available = true;
        storage.freeBytes = 1000;

        assert(catalogEntryFitsFreeSpace(999, storage));
        assert(catalogEntryFitsFreeSpace(1000, storage)); // exactly full fits
        assert(!catalogEntryFitsFreeSpace(1001, storage));
        assert(catalogEntryFitsFreeSpace(0, storage));    // size unknown

        StorageSpaceSnapshot unavailable;
        unavailable.available = false;
        unavailable.freeBytes = 0;
        assert(catalogEntryFitsFreeSpace(1ULL << 40, unavailable));
    }

    assert(classifySwitchPath("game.nsp") == SwitchPathKind::Package);
    assert(classifySwitchPath("rus.zip") == SwitchPathKind::Archive);
    assert(classifySwitchPath(
               "atmosphere/contents/0100B00B51230000/romfs/a") ==
           SwitchPathKind::LayeredFsRomfs);
    assert(classifySwitchPath("readme.txt") == SwitchPathKind::Junk);
    assert(isDeployableExtraPath("rusifikator.7z"));
    assert(!isDeployableExtraPath("readme.nfo"));

    {
        TorrentPreview preview;
        preview.files = {
            {"game.nsp", 1024, true, false, false},
            {"rus.zip", 512, false, false, false},
        };
        const std::vector<uint8_t> hybrid = {
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Download),
        };
        size_t packages = 0;
        assert(!selectionIsPortTransaction(preview, hybrid, &packages));
        assert(packages == 1);
        const std::vector<uint8_t> port = {
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Install),
        };
        preview.files = {
            {"switch/Game/Game.nro", 256, false, false, false},
            {"forwarder.nsp", 1024, true, false, false},
        };
        assert(selectionIsPortTransaction(preview, port, &packages));
        assert(packages == 1);
        const auto mask = selectPortInstallActions(preview);
        assert(mask[0] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[1] == static_cast<uint8_t>(FileAction::Install));
    }

    std::puts("install space tests passed");
    return 0;
}
