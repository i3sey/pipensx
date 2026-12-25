#include "app/download_source_policy.hpp"
#include "app/game_update_install.hpp"
#include "app/nx_file_types.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using pipensx::CatalogEntry;
using pipensx::FileAction;
using pipensx::TorrentPreview;

TorrentPreview::File package(const std::string& path, uint64_t length = 0) {
    TorrentPreview::File file;
    file.path = path;
    file.length = length;
    file.package = true;
    return file;
}

TorrentPreview::File plain(const std::string& path) {
    TorrentPreview::File file;
    file.path = path;
    file.package = false;
    return file;
}

void expectActions(const TorrentPreview& preview,
                   const std::string& latestVersion,
                   const std::vector<uint8_t>& expected,
                   const std::string& titleId = {}) {
    const std::vector<uint8_t> actions =
        pipensx::selectUpdateFiles(preview, latestVersion, titleId);
    assert(actions.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
        assert(actions[i] == expected[i]);
}

void expectSmartActions(const TorrentPreview& preview, bool titleInstalled,
                        const std::string& installedVersion,
                        const std::string& latestVersion,
                        const std::string& titleId,
                        const std::vector<uint8_t>& expected,
                        const std::vector<std::string>& installedDlcIds = {}) {
    const std::vector<uint8_t> actions = pipensx::selectSmartInstallFiles(
        preview, titleInstalled, installedVersion, latestVersion, titleId,
        installedDlcIds);
    assert(actions.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
        assert(actions[i] == expected[i]);
}

void testExactVersionTagIsTheUpdate() {
    TorrentPreview preview;
    preview.files = {package("Game [0100AAAA00B00000].nsp"),
                     package("Game Update [v131072].nsp"),
                     package("Game DLC 1.nsp"),
                     plain("readme.txt")};
    expectActions(preview, "131072", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

// The regression from the Switch log: a mod bundle named
// "TagNX exeFS Mod (1.26.30)/Minecraft [0100D71004694800][v9895936].nsp"
// next to the real "Minecraft [0100D71004694800][v10092544].nsp" must not be
// treated as the update.
void testModBundleWithOlderVersionTagIsExcluded() {
    TorrentPreview preview;
    preview.files = {package("Minecraft [0100D71004694800][v10092544].nsp"),
                     package("TagNX exeFS Mod (1.26.30)/"
                             "Minecraft [0100D71004694800][v9895936].nsp"),
                     plain("readme.txt")};
    expectActions(preview, "10092544", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

void testExactVersionWinsOverOtherTags() {
    TorrentPreview preview;
    preview.files = {package("Game Update [v131072].nsp"),
                     package("Game [v999999].nsp")};
    expectActions(preview, "131072", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

void testMultipleFilesWithTheVersionAreAllReported() {
    TorrentPreview preview;
    preview.files = {package("Game Update [v131072].nsp"),
                     package("Mods/Game Update [v131072].nsp"),
                     package("Game [v0].nsp")};
    const std::vector<size_t> matches =
        pipensx::updateVersionMatches(preview, "131072");
    assert(matches.size() == 2);
    assert(matches[0] == 0 && matches[1] == 1);
    // The default mask installs both; the caller shows a chooser instead.
    expectActions(preview, "131072", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

void testNoVersionMatches() {
    TorrentPreview preview;
    preview.files = {package("Game Update [v131072].nsp"),
                     package("Game [v0].nsp")};
    assert(pipensx::updateVersionMatches(preview, "131073").empty());
    assert(pipensx::updateVersionMatches(preview, "").empty());
    assert(pipensx::updateVersionMatches(preview, "0").empty());
}

// strtoull("1.2.3") would yield 1 and match a [v1] package; only strict
// decimal versions may match.
void testNonDecimalVersionNeverMatches() {
    TorrentPreview preview;
    preview.files = {package("Game Update [v1].nsp"),
                     package("Game Update [v131072].nsp")};
    assert(pipensx::updateVersionMatches(preview, "1.2.3").empty());
    assert(pipensx::updateVersionMatches(preview, " 131072").empty());
    assert(pipensx::updateVersionMatches(preview, "v131072").empty());
    assert(pipensx::updateVersionMatches(preview, "99999999999999999999").empty());
}

void testUnknownVersionPrefersHighestTag() {
    TorrentPreview preview;
    preview.files = {package("Game Update [v131072].nsp"),
                     package("Game [v999999].nsp"),
                     package("Game DLC 1.nsp")};
    expectActions(preview, "131073", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

void testMarkerFallbackWithoutTags() {
    TorrentPreview preview;
    preview.files = {package("GAME.UPDATE.v1.2.0.nsz"),
                     package("game_upd_v1.1.0.nsz"),
                     package("Game.PATCH.v2.0.0.nsp")};
    expectActions(preview, "", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
    });
}

void testFallsBackToAllSkipWhenNothingMatches() {
    TorrentPreview preview;
    preview.files = {package("Game [v0].nsp"),
                     package("Game DLC 1.nsp"),
                     plain("readme.txt")};
    expectActions(preview, "131072", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

void testComboDumpDoesNotSelectOtherTitlePatch() {
    TorrentPreview preview;
    preview.files = {
        package("Super Mario Galaxy [0100AAAA00000000][v0].nsp"),
        package("Super Mario Galaxy [0100AAAA00000800][v131072].nsp"),
        package("Super Mario Galaxy 2 [0100BBBB00000000][v0].nsp"),
        package("Super Mario Galaxy 2 [0100BBBB00000800][v327680].nsp")};
    expectSmartActions(preview, true, "0", "131072", "0100AAAA00000000", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    });
    // Catalog latestVersion for another title is ignored; the patch actually
    // in this torrent for A (v131072) is what one-tap installs.
    expectSmartActions(preview, true, "0", "327680", "0100AAAA00000000", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    });
    expectActions(preview, "327680", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
    }, "0100BBBB00000000");
}

void testSameVersionDifferentTitleIdUsesTitleId() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000000][v131072].nsp"),
        package("Mods/Other [0100BBBB00000000][v131072].nsp"),
        plain("readme.txt")};
    expectActions(preview, "131072", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    }, "0100AAAA00000000");
}

void testSmartInstallIncludesApplicableDlc() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000000][v0].nsp"),
        package("Game Update [0100AAAA00000000][v131072].nsp"),
        package("Game DLC 1 [0100AAAA00001001].nsp"),
        package("Other Game DLC [0100BBBB00001001].nsp"),
        plain("readme.txt")};
    expectSmartActions(preview, false, "", "131072", "0100AAAA00000000", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

void testSmartInstallSkipsBaseWhenInstalledButKeepsDlc() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000000][v0].nsp"),
        package("Game Update [0100AAAA00000000][v131072].nsp"),
        package("Game DLC 1 [0100AAAA00001001].nsp"),
        package("Game DLC 2 [0100AAAA00001002].nsp")};
    expectSmartActions(preview, true, "131072", "131072", "0100AAAA00000000", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
    }, {"0100AAAA00001002"});
}

void testSmartInstallLeavesUnknownPackagesSkipped() {
    TorrentPreview preview;
    preview.files = {package("Game DLC 1.nsp"),
                     package("Game [0100AAAA00000000][v0].nsp")};
    expectSmartActions(preview, false, "", "", "0100AAAA00000000", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
    });
}

void testUpdateRecheckSettled() {
    using pipensx::DownloadStatus;
    assert(pipensx::updateRecheckSettled(false, DownloadStatus::Downloading));
    assert(!pipensx::updateRecheckSettled(true, DownloadStatus::Downloading));
    assert(!pipensx::updateRecheckSettled(true, DownloadStatus::Installing));
    assert(pipensx::updateRecheckSettled(true, DownloadStatus::Installed));
    assert(pipensx::updateRecheckSettled(true, DownloadStatus::Completed));
    assert(pipensx::updateRecheckSettled(true, DownloadStatus::Error));
    assert(pipensx::updateRecheckSettled(true, DownloadStatus::Removing));
}

void testEmptyPreviewYieldsEmptyActions() {
    TorrentPreview preview;
    assert(pipensx::selectUpdateFiles(preview, "131072").empty());
    assert(pipensx::updateVersionMatches(preview, "131072").empty());
}

void testSelectFilesInstallsExactlyThePicks() {
    TorrentPreview preview;
    preview.files = {package("A.nsp"),
                     package("B.nsp"),
                     plain("readme.txt")};
    const std::vector<uint8_t> actions = pipensx::selectFiles(preview, {1});
    assert(actions.size() == 3);
    assert(actions[0] == static_cast<uint8_t>(FileAction::Skip));
    assert(actions[1] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[2] == static_cast<uint8_t>(FileAction::Skip));
}

void testSmartInstallMissingTitleInstallsPackagesOnly() {
    TorrentPreview preview;
    preview.files = {package("Game [0100AAAA00000000][v0].nsp"),
                     package("Game Update [0100AAAA00000000][v131072].nsp"),
                     plain("readme.txt")};
    const std::vector<uint8_t> actions = pipensx::selectSmartInstallFiles(
        preview, false, "", "131072", "0100AAAA00000000");
    assert(actions.size() == 3);
    assert(actions[0] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[1] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[2] == static_cast<uint8_t>(FileAction::Skip));
}

void testSmartInstallMissingTitleSkipsDlcPackages() {
    TorrentPreview preview;
    preview.files = {package("Game [0100AAAA00000000][v0].nsp"),
                     package("Game Update [0100AAAA00000000][v131072].nsp"),
                     package("DLC [0100AAAA00000001][v131072].nsp")};
    const std::vector<uint8_t> actions = pipensx::selectSmartInstallFiles(
        preview, false, "", "131072", "0100AAAA00000000");
    assert(actions.size() == 3);
    assert(actions[0] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[1] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[2] == static_cast<uint8_t>(FileAction::Skip));
}

void testSmartInstallSkipsSameTitleMods() {
    TorrentPreview preview;
    preview.files = {package("Game [0100AAAA00000000][v0].nsp"),
                     package("Game Update [0100AAAA00000000][v131072].nsp"),
                     package("Mods/Cheat [0100AAAA00000000][v131072].nsp")};
    const std::vector<uint8_t> actions = pipensx::selectSmartInstallFiles(
        preview, false, "", "131072", "0100AAAA00000000");
    assert(actions.size() == 3);
    assert(actions[0] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[1] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[2] == static_cast<uint8_t>(FileAction::Skip));
}

void testSmartInstallInstalledTitleInstallsOnlyNewerUpdate() {
    TorrentPreview preview;
    preview.files = {package("Game [0100AAAA00000000][v0].nsp"),
                     package("Game Update [0100AAAA00000000][v131072].nsp"),
                     package("DLC [0100AAAA00000001][v131072].nsp")};
    const std::vector<uint8_t> actions = pipensx::selectSmartInstallFiles(
        preview, true, "65536", "131072", "0100AAAA00000000");
    assert(actions.size() == 3);
    assert(actions[0] == static_cast<uint8_t>(FileAction::Skip));
    assert(actions[1] == static_cast<uint8_t>(FileAction::Install));
    assert(actions[2] == static_cast<uint8_t>(FileAction::Skip));
}

void testSmartInstallInstalledTitleSkipsSameOrUnknownVersion() {
    TorrentPreview preview;
    preview.files = {package("Game [0100AAAA00000000][v0].nsp"),
                     package("Game Update [0100AAAA00000000][v131072].nsp")};
    const std::vector<uint8_t> same = pipensx::selectSmartInstallFiles(
        preview, true, "131072", "131072", "0100AAAA00000000");
    const std::vector<uint8_t> unknown = pipensx::selectSmartInstallFiles(
        preview, true, "", "131072", "0100AAAA00000000");
    assert(same.size() == 2 && unknown.size() == 2);
    assert(same[0] == static_cast<uint8_t>(FileAction::Skip));
    assert(same[1] == static_cast<uint8_t>(FileAction::Skip));
    assert(unknown[0] == static_cast<uint8_t>(FileAction::Skip));
    assert(unknown[1] == static_cast<uint8_t>(FileAction::Skip));
}

void testSmartInstallInstalledTitleUsesHighestInTorrent() {
    TorrentPreview preview;
    preview.files = {package("Game [0100AAAA00000000][v0].nsp"),
                     package("Game Update [0100AAAA00000000][v131073].nsp")};
    const std::vector<uint8_t> actions = pipensx::selectSmartInstallFiles(
        preview, true, "65536", "131072", "0100AAAA00000000");
    assert(actions.size() == 2);
    assert(actions[0] == static_cast<uint8_t>(FileAction::Skip));
    assert(actions[1] == static_cast<uint8_t>(FileAction::Install));
}

// Scene BOTW-style names: Patch title id …800, not the base …000. DLC must
// stay DLC even when its [vN] is also non-zero.
void testSmartInstallMatchesPatchTitleId() {
    TorrentPreview preview;
    preview.files = {
        package("Zelda [01007EF00011E000][v0] (13.48 GB).nsz"),
        package("Zelda [01007EF00011E800][v1114112] (0.94 GB).nsz"),
        package("Zelda DLC [01007EF00011F001][v196608] (1.30 GB).nsz"),
        package("Zelda DLC [01007EF00011F002][v196608].nsp")};
    expectSmartActions(preview, true, "0", "1114112", "01007EF00011E000", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
    });
    expectActions(preview, "1114112", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    }, "01007EF00011E000");
}

void testSmartInstallUsesBundledPatchVersionWhenLatestEmpty() {
    TorrentPreview preview;
    preview.files = {
        package("Zelda [01007EF00011E000][v0].nsz"),
        package("Zelda [01007EF00011E800][v1114112].nsz"),
        package("Zelda DLC [01007EF00011F001][v196608].nsz")};
    expectSmartActions(preview, true, "0", "", "01007EF00011E000", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
    });
}

void testSmartInstallPicksLargestDuplicateDlc() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000000][v0].nsp", 100),
        package("Game [0100AAAA00000800][v131072].nsp", 50),
        package("29 DLC/DLC [0100AAAA00001001][v0].nsp", 121120),
        package("Unsorted/[0100AAAA00001001][v0][DLC].nsp", 105632),
        package("Unsorted/[0100AAAA00001002][v0][DLC].nsp", 105632)};
    expectSmartActions(preview, false, "", "65536", "0100AAAA00000000", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
    });
}

void testSmartInstallInfersBundleWithoutCatalogId() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000000][v0].nsp", 100),
        package("Game [0100AAAA00000800][v131072].nsp", 50),
        package("DLC [0100AAAA00001001][v196608].nsp", 200)};
    const uint8_t install = static_cast<uint8_t>(FileAction::Install);
    expectSmartActions(preview, false, "", "", "", {install, install, install});
    for (auto& file : preview.files)
        file.path = "Game Base + Update + DLC/" + file.path;
    expectSmartActions(preview, false, "", "", "", {install, install, install});
    preview.files.push_back(package("Other [0100BBBB00000000][v0].nsp"));
    const uint8_t skip = static_cast<uint8_t>(FileAction::Skip);
    expectSmartActions(preview, false, "", "", "", {skip, skip, skip, skip});
}

void testSmartInstallRecognizesUntaggedPatch() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000000][v0].nsp"),
        package("Game [0100AAAA00000800].nsp"),
        package("DLC [0100AAAA00001001].nsp")};
    const uint8_t install = static_cast<uint8_t>(FileAction::Install);
    const uint8_t skip = static_cast<uint8_t>(FileAction::Skip);
    expectSmartActions(preview, false, "", "", "0100AAAA00000000",
                       {install, install, install});
    // No version means no evidence that this patch upgrades an existing game.
    expectSmartActions(preview, true, "131072", "", "0100AAAA00000000",
                       {skip, skip, install});
    preview.files[1].path = "Game Update [v131072].nsp";
    expectSmartActions(preview, false, "", "", "0100AAAA00000000",
                       {install, install, install});
    // An ID-free patch in a multi-game collection remains ambiguous.
    preview.files.push_back(package("Other [0100BBBB00000000][v0].nsp"));
    expectSmartActions(preview, false, "", "", "0100AAAA00000000",
                       {install, skip, install, skip});
}

void testSmartInstallPrefersTorrentPatchOverStaleCatalog() {
    TorrentPreview preview;
    preview.files = {
        package("Game [01002C9022770000][v0].nsz", 7000000000ull),
        package("Old Russian/Game [01002C9022770800][v262144].nsz", 600000000),
        package("Russian Language Text Mod/Game [01002C9022770800][v327680].nsz",
                500000000),
        package("Game [01002C9022770800][v393216].nsz", 569408383),
        plain("Russian Language Text Mod/atmosphere.7z")};
    expectSmartActions(preview, false, "", "327680", "01002C9022770000", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

void testOverlappingPatchesAreConflicts() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000000][v0].nsp"),
        package("Game [0100AAAA00000800][v131072].nsp"),
        package("Game [0100AAAA00000800][v196608].nsp"),
        package("DLC [0100AAAA00001001][v0].nsp")};
    const std::vector<uint8_t> selected = {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
    };
    const std::vector<uint8_t> conflicts =
        pipensx::overlappingSelectionConflicts(preview, selected);
    assert(conflicts.size() == 4);
    assert(conflicts[0] == 0);
    assert(conflicts[1] == 1);
    assert(conflicts[2] == 1);
    assert(conflicts[3] == 0);
}

void testOverlappingDownloadsAreNotConflicts() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00000800][v131072].nsp"),
        package("Game [0100AAAA00000800][v196608].nsp"),
        package("DLC [0100AAAA00001001][v0].nsp")};
    const std::vector<uint8_t> selected = {
        static_cast<uint8_t>(FileAction::Download),
        static_cast<uint8_t>(FileAction::Download),
        static_cast<uint8_t>(FileAction::Install),
    };
    const std::vector<uint8_t> conflicts =
        pipensx::overlappingSelectionConflicts(preview, selected);
    assert(conflicts.size() == 3);
    assert(conflicts[0] == 0);
    assert(conflicts[1] == 0);
    assert(conflicts[2] == 0);
}

void testOverlappingDuplicateDlcAreConflicts() {
    TorrentPreview preview;
    preview.files = {
        package("Named/DLC [0100AAAA00001001][v0].nsp", 121),
        package("Unsorted/[0100AAAA00001001][v0][DLC].nsp", 103),
        package("Unsorted/[0100AAAA00001002][v0][DLC].nsp", 103)};
    const std::vector<uint8_t> selected = {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
    };
    const std::vector<uint8_t> conflicts =
        pipensx::overlappingSelectionConflicts(preview, selected);
    assert(conflicts.size() == 3);
    assert(conflicts[0] == 1);
    assert(conflicts[1] == 1);
    assert(conflicts[2] == 0);
}

void testMagnetPrefersCatalogEntry() {
    CatalogEntry entry;
    entry.infoHash = "E21269D03D34B557F63CE915DEA14F765C9C9798";
    entry.magnetUri = "magnet:?xt=urn:btih:E21269D03D34B557F63CE915DEA14F765C9C9798&tr=http://bt.t-ru.org/ann?magnet";
    assert(pipensx::updateMagnetFor("E21269D03D34B557F63CE915DEA14F765C9C9798",
                                    &entry) == entry.magnetUri);
    CatalogEntry noMagnet;
    noMagnet.infoHash = "E21269D03D34B557F63CE915DEA14F765C9C9798";
    assert(pipensx::updateMagnetFor("E21269D03D34B557F63CE915DEA14F765C9C9798",
                                    &noMagnet) ==
           "magnet:?xt=urn:btih:E21269D03D34B557F63CE915DEA14F765C9C9798"
           "&tr=http://bt.t-ru.org/ann?magnet");
}

void testMagnetFallsBackToRuTrackerMagnetWhenNoCatalogEntry() {
    assert(pipensx::updateMagnetFor("e21269d03d34b557f63ce915dea14f765c9c9798",
                                    nullptr) ==
           "magnet:?xt=urn:btih:e21269d03d34b557f63ce915dea14f765c9c9798"
           "&tr=http://bt.t-ru.org/ann?magnet");
}

void testSkippedExtraNotice() {
    TorrentPreview preview;
    preview.files = {
        package("Game [0100AAAA00B00000][v0].nsp"),
        plain("readme.txt"),
        plain("rusifikator.zip"),
        plain("atmosphere/contents/0100AAAA00B00000/romfs/a.dat"),
        plain("contents/0100AAAA00B00000/exefs/main.npdm"),
        plain("voice.rar"),
        plain("Русский/text.txt"),
        plain("forwarder.nro"),
    };
    const uint8_t install = static_cast<uint8_t>(FileAction::Install);
    const uint8_t skip = static_cast<uint8_t>(FileAction::Skip);
    const uint8_t download = static_cast<uint8_t>(FileAction::Download);
    assert(pipensx::skippedExtraNotice(
               preview, {install, skip, skip, skip, skip, skip, skip, skip}) ==
           pipensx::SkippedExtraNotice::Installable);
    assert(pipensx::selectionSkipsExtraFiles(
        preview, {install, skip, skip, skip, skip, skip, skip, skip}));
    // Notes and a loose translation folder are not installed (rar is now installable).
    assert(pipensx::skippedExtraNotice(
               preview,
               {install, skip, download, download, download, download, skip,
                download}) == pipensx::SkippedExtraNotice::NotInstalled);
    assert(pipensx::skippedExtraNotice(
               preview,
               {install, download, download, download, download, download,
                download, download}) == pipensx::SkippedExtraNotice::None);
    // No package is installing, so this is not the one-tap extras toast.
    assert(pipensx::skippedExtraNotice(
               preview, {skip, skip, skip, skip, skip, skip, skip, skip}) ==
           pipensx::SkippedExtraNotice::None);
    assert(pipensx::skippedExtraNotice(
               preview,
               {install, download, download, download, skip, download,
                download, download}) ==
           pipensx::SkippedExtraNotice::Installable);
    assert(pipensx::skippedExtraNotice(
               preview,
               {install, download, skip, download, download, download,
                download, download}) ==
           pipensx::SkippedExtraNotice::Installable);
    assert(pipensx::skippedExtraNotice(
               preview,
               {install, download, download, download, download, download,
                download, skip}) == pipensx::SkippedExtraNotice::Installable);
}

void testUtf8TruncateBoundary() {
    const std::string cyr = "\xD0\xB0\xD0\xB1\xD0\xB2";  // "абв"
    assert(pipensx::utf8TruncateBoundary(cyr, 99) == cyr.size());
    assert(pipensx::utf8TruncateBoundary(cyr, 4) == 4);  // whole "аб"
    assert(pipensx::utf8TruncateBoundary(cyr, 3) == 2);  // mid "б" -> "а"
    assert(pipensx::utf8TruncateBoundary(cyr, 2) == 2);
    assert(pipensx::utf8TruncateBoundary(cyr, 1) == 0);
    assert(pipensx::utf8TruncateBoundary(cyr, 0) == 0);
    const std::string single = "\xC3\xA0";  // "à" as two bytes
    assert(pipensx::utf8TruncateBoundary(single, 2) == 2);
    assert(pipensx::utf8TruncateBoundary(single, 1) == 0);
    assert(pipensx::utf8TruncateBoundary("abc", 2) == 2);
    assert(pipensx::utf8TruncateBoundary("", 0) == 0);
}

// --- B6 update guard: BOTW/Broforce mocks ---
// BOTW scene shape: base …000 installed at patch 0, update …800 at
// revision 1114112, LayeredFS mods present. The preflight must state the
// installed→target transition and raise the mods warning.
void testPreflightBotwWithMods() {
    pipensx::InstalledTitle installed;
    installed.titleId = "01007EF00011E000";
    installed.version = "0";
    installed.displayVersion = "1.0.0";
    installed.hasLayeredFsMods = true;
    const pipensx::UpdatePreflight pre =
        pipensx::describeUpdatePreflight(installed, "1114112", true);
    assert(pre.titleInstalled);
    assert(pre.installedXyz == "v0");
    assert(pre.targetXyz == "v1114112");
    assert(pre.displayVersion == "1.0.0");
    assert(pre.hasMods);
    assert(pre.versionKnown());
    assert(pre.warnMods());
}

// Broforce shape: patch revision 131072 updated to 196608, no mods. The
// preflight states the transition without a mods warning; the HOS
// requirement (when the CNMT stamps one) classifies as NeedsNewHos.
void testPreflightBroforceWithoutMods() {
    pipensx::InstalledTitle installed;
    installed.titleId = "01000000000B00CE";
    installed.version = "131072";
    installed.displayVersion = "1.0.1";
    installed.hasLayeredFsMods = false;
    const pipensx::UpdatePreflight pre =
        pipensx::describeUpdatePreflight(installed, "196608", true);
    assert(pre.installedXyz == "v131072");
    assert(pre.targetXyz == "v196608");
    assert(pre.versionKnown());
    assert(!pre.warnMods());
}

void testPreflightUnknownVersionStillWarnsMods() {
    pipensx::InstalledTitle installed;
    installed.titleId = "01007EF00011E000";
    installed.version = "";
    installed.hasLayeredFsMods = true;
    const pipensx::UpdatePreflight pre =
        pipensx::describeUpdatePreflight(installed, "1114112", true);
    assert(pre.installedXyz.empty());
    assert(!pre.versionKnown());
    assert(pre.warnMods());
}

void testPreflightNotInstalledNeverWarns() {
    pipensx::InstalledTitle installed;
    installed.titleId = "01007EF00011E000";
    installed.version = "0";
    installed.hasLayeredFsMods = true;
    const pipensx::UpdatePreflight pre =
        pipensx::describeUpdatePreflight(installed, "1114112", false);
    assert(!pre.warnMods());
}

void testRequiredHosVersionFormat() {
    assert(pipensx::formatRequiredHosVersion(0).empty());
    assert(pipensx::formatRequiredHosVersion(
               pipensx::makeRequiredSystemVersion(19, 0, 0)) == "19.0.0");
    assert(pipensx::formatRequiredHosVersion(
               pipensx::makeRequiredSystemVersion(18, 1, 0)) == "18.1.0");
}

void testUpdateRequiresNewerHos() {
    const uint32_t need19 =
        pipensx::makeRequiredSystemVersion(19, 0, 0);
    assert(!pipensx::updateRequiresNewerHos(0, 18, 1, 0));
    assert(pipensx::updateRequiresNewerHos(need19, 18, 1, 0));
    assert(!pipensx::updateRequiresNewerHos(need19, 19, 0, 0));
    assert(!pipensx::updateRequiresNewerHos(need19, 20, 0, 0));
    const uint32_t need181 =
        pipensx::makeRequiredSystemVersion(18, 1, 0);
    assert(pipensx::updateRequiresNewerHos(need181, 18, 0, 0));
    assert(!pipensx::updateRequiresNewerHos(need181, 18, 1, 0));
}

void testClassifyModConflict() {
    using pipensx::UpdateFailureHint;
    assert(pipensx::classifyUpdateFailure("Some install error", true, 0,
                                           20, 1, 0) ==
           UpdateFailureHint::ModConflict);
    assert(pipensx::classifyUpdateFailure("Some install error", false, 0,
                                           20, 1, 0) ==
           UpdateFailureHint::None);
    assert(pipensx::classifyUpdateFailure("", true, 0, 20, 1, 0) ==
           UpdateFailureHint::ModConflict);
}

void testClassifyNeedsNewHos() {
    using pipensx::UpdateFailureHint;
    const uint32_t need19 =
        pipensx::makeRequiredSystemVersion(19, 0, 0);
    assert(pipensx::classifyUpdateFailure("", false, need19, 18, 1, 0) ==
           UpdateFailureHint::NeedsNewHos);
    assert(pipensx::classifyUpdateFailure("", false, need19, 19, 0, 0) ==
           UpdateFailureHint::None);
}

void testClassifySigPatchesWins() {
    using pipensx::UpdateFailureHint;
    const uint32_t need19 =
        pipensx::makeRequiredSystemVersion(19, 0, 0);
    const std::string ticket =
        "Title ticket import failed (0x00000291). ES signature patches "
        "(sys-patch) may be missing or outdated for this firmware.";
    // Even with mods and a firmware requirement, the ticket error names
    // the fix, so it wins.
    assert(pipensx::classifyUpdateFailure(ticket, true, need19, 18, 1, 0) ==
           UpdateFailureHint::SigPatches);
    assert(pipensx::classifyUpdateFailure("failed with 0x291", false, 0,
                                           20, 1, 0) ==
           UpdateFailureHint::SigPatches);
    assert(pipensx::classifyUpdateFailure("missing sys-patch", false, 0,
                                           20, 1, 0) ==
           UpdateFailureHint::SigPatches);
}

void testFormatFailureHint() {
    using pipensx::UpdateFailureHint;
    assert(pipensx::formatUpdateFailureHint(UpdateFailureHint::None, "17.0.0",
                                             0)
               .empty());
    const std::string mods = pipensx::formatUpdateFailureHint(
        UpdateFailureHint::ModConflict, "17.0.0", 0);
    assert(mods.find("17.0.0") != std::string::npos);
    assert(mods.find("atmosphere/contents") != std::string::npos);
    const uint32_t need19 =
        pipensx::makeRequiredSystemVersion(19, 0, 0);
    const std::string hos = pipensx::formatUpdateFailureHint(
        UpdateFailureHint::NeedsNewHos, "3.0.0", need19);
    assert(hos.find("3.0.0") != std::string::npos);
    assert(hos.find("19.0.0") != std::string::npos);
    const std::string sig = pipensx::formatUpdateFailureHint(
        UpdateFailureHint::SigPatches, "", 0);
    assert(sig.find("0x291") != std::string::npos);
}

void testInstalledVersionLabel() {
    using pipensx::formatInstalledVersionLabel;
    assert(formatInstalledVersionLabel("65536", "1.0.1") ==
           "1.0.1 (v65536)");
    assert(formatInstalledVersionLabel("1376256", "3.0.5") ==
           "3.0.5 (v1376256)");
    assert(formatInstalledVersionLabel("393216", "1.2.1") ==
           "1.2.1 (v393216)");
    assert(formatInstalledVersionLabel("327680", "1.0.6") ==
           "1.0.6 (v327680)");
    assert(formatInstalledVersionLabel("0", "1.0.0") == "1.0.0 (v0)");
    assert(formatInstalledVersionLabel("65536", "") == "v65536");
    assert(formatInstalledVersionLabel("", "1.0.1") == "1.0.1");
    assert(formatInstalledVersionLabel("", "").empty());
    assert(formatInstalledVersionLabel("junk", "").empty());
    assert(formatInstalledVersionLabel("junk", "1.0") == "1.0");
}

void testLayeredFsModDir() {
    using pipensx::layeredFsModDirForTitle;
    assert(layeredFsModDirForTitle("sdmc:/", "01007EF00011E000") ==
           "sdmc:/atmosphere/contents/01007EF00011E000");
    // Patch id (…800) normalises onto the base id mods live under.
    assert(layeredFsModDirForTitle("sdmc:/", "01007EF00011E800") ==
           "sdmc:/atmosphere/contents/01007EF00011E000");
    // Lowercase input still maps onto the canonical uppercase dir.
    assert(layeredFsModDirForTitle("sdmc:/", "01007ef00011e000") ==
           "sdmc:/atmosphere/contents/01007EF00011E000");
    assert(layeredFsModDirForTitle("sdmc:/", "not-a-title").empty());
    assert(layeredFsModDirForTitle("", "01007EF00011E000").empty());
}

void testNacpDisplayVersionString() {
    using pipensx::nacpDisplayVersionString;
    char field[16] = {};
    std::memcpy(field, "1.26.30", 7);
    assert(nacpDisplayVersionString(field, sizeof(field)) == "1.26.30");
    char empty[16] = {};
    assert(nacpDisplayVersionString(empty, sizeof(empty)).empty());
    assert(nacpDisplayVersionString(nullptr, 16).empty());
    assert(nacpDisplayVersionString(field, 0).empty());
    // Full-width field without a NUL still reads whole.
    char full[16];
    std::memset(full, 'A', sizeof(full));
    assert(nacpDisplayVersionString(full, sizeof(full)) ==
           std::string(16, 'A'));
}

void testPackageInstallRank() {
    using pipensx::packageInstallRank;
    assert(packageInstallRank(
               "Minecraft [0100D71004694000][v0].nsp") == 0);
    assert(packageInstallRank(
               "Minecraft [0100D71004694800][v10420224].nsp") == 1);
    assert(packageInstallRank(
               "Dispatch [01008BA02525A000][v0].nsp") == 0);
    assert(packageInstallRank(
               "Dispatch [01008BA02525A800][v589824].nsp") == 1);
    assert(packageInstallRank(
               "Dispatch [DLC HR Violations Pack] [01008BA02525B003][v0].nsp") == 0);
    assert(packageInstallRank("readme.txt") == 2);
}

// Regression: a game whose title embeds "patch" as a substring (e.g. "Dispatch")
// must not have its base package skipped by smart install or misranked as an update.
void testGameTitleContainingPatchWordNotTreatedAsUpdate() {
    TorrentPreview preview;
    preview.files = {
        package("Dispatch [01008BA02525A000][v0].nsp", 6775089740ull),
        package("Dispatch [01008BA02525A800][v589824].nsp", 4973543501ull),
        package("Dispatch [DLC HR Violations Pack] [01008BA02525B003][v0].nsp", 2890916ull),
        plain("Russian Voice Mod/ReadMe_Rus.txt"),
        plain("Russian Voice Mod/atmosphere/contents/01008BA02525A000/romfs/voice.bank"),
    };
    expectSmartActions(preview, false, "", "589824", "01008BA02525A000", {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

// A game title embedding "mod" (e.g. "Modern Combat") must not be classified as a mod.
void testGameTitleContainingModWordNotTreatedAsMod() {
    TorrentPreview preview;
    preview.files = {
        package("Modern Combat Blackout [0100123400000000][v0].nsp"),
        package("Modern Combat Blackout [0100123400000800][v131072].nsp"),
        package("Mods/Cheat.nsp"),
    };
    expectSmartActions(preview, true, "0", "131072", "0100123400000000", {
        static_cast<uint8_t>(FileAction::Skip),
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip),
    });
}

} // namespace

void testHosCompatibilityAndKeyGeneration() {
    using pipensx::HosCompatVerdict;
    using pipensx::evaluateHosCompatibility;
    using pipensx::makeRequiredSystemVersion;
    using pipensx::maxKeyGenerationForHos;
    using pipensx::minHosVersionForKeyGeneration;
    using pipensx::parseRequiredHosFromNote;

    // MasterKey -> min HOS mapping (verified against SwitchBrew NCA + Atmosphère pkg1_key_generation.hpp).
    assert(minHosVersionForKeyGeneration(0) == 0);
    assert(minHosVersionForKeyGeneration(1) == 0);
    assert(minHosVersionForKeyGeneration(2) ==
           makeRequiredSystemVersion(3, 0, 0));
    assert(minHosVersionForKeyGeneration(3) ==
           makeRequiredSystemVersion(3, 0, 1));
    assert(minHosVersionForKeyGeneration(12) ==
           makeRequiredSystemVersion(12, 1, 0));
    assert(minHosVersionForKeyGeneration(13) ==
           makeRequiredSystemVersion(13, 0, 0));
    assert(minHosVersionForKeyGeneration(18) ==
           makeRequiredSystemVersion(18, 0, 0));
    assert(minHosVersionForKeyGeneration(19) ==
           makeRequiredSystemVersion(19, 0, 0));
    assert(minHosVersionForKeyGeneration(20) ==
           makeRequiredSystemVersion(20, 0, 0));
    assert(minHosVersionForKeyGeneration(21) ==
           makeRequiredSystemVersion(21, 0, 0));
    assert(minHosVersionForKeyGeneration(22) ==
           makeRequiredSystemVersion(22, 0, 0));
    assert(minHosVersionForKeyGeneration(23) ==
           makeRequiredSystemVersion(23, 0, 0));
    assert(minHosVersionForKeyGeneration(0xFF) == 0);

    // Console HOS -> max supported keyGeneration
    assert(maxKeyGenerationForHos(18, 1, 0) == 18);
    assert(maxKeyGenerationForHos(19, 0, 1) == 19);
    assert(maxKeyGenerationForHos(20, 0, 0) == 20);
    assert(maxKeyGenerationForHos(21, 0, 0) == 21);
    assert(maxKeyGenerationForHos(22, 0, 0) == 22);
    assert(maxKeyGenerationForHos(23, 0, 0) == 23);

    // Hard block on NCA keyGeneration > console max
    const auto blocked = evaluateHosCompatibility(
        makeRequiredSystemVersion(19, 0, 0), /*ncaKeyGen=*/19, 18, 1, 0);
    assert(blocked.verdict == HosCompatVerdict::BlockKeyGeneration);
    assert(blocked.requiredHosText == "19.0.0");
    assert(blocked.consoleHosText == "18.1.0");

    // HOS 20.0.0 must NOT be blocked by keygen 20 (master_key_13), only by 21 (master_key_14).
    assert(evaluateHosCompatibility(0, /*ncaKeyGen=*/20, 20, 0, 0).verdict ==
           HosCompatVerdict::Ok);
    const auto blocked21 = evaluateHosCompatibility(0, /*ncaKeyGen=*/21, 20, 0, 0);
    assert(blocked21.verdict == HosCompatVerdict::BlockKeyGeneration);
    assert(blocked21.requiredHosText == "21.0.0");

    // Warn on CNMT required_system_version > console HOS when keygen fits
    const auto warned = evaluateHosCompatibility(
        makeRequiredSystemVersion(19, 0, 1), /*ncaKeyGen=*/18, 18, 1, 0);
    assert(warned.verdict == HosCompatVerdict::WarnCnmtVersion);
    assert(warned.requiredHosText == "19.0.1");
    assert(warned.consoleHosText == "18.1.0");

    // OK when console satisfies both
    const auto ok = evaluateHosCompatibility(
        makeRequiredSystemVersion(18, 1, 0), /*ncaKeyGen=*/18, 19, 0, 1);
    assert(ok.verdict == HosCompatVerdict::Ok);

    // Note parser extracts firmware requirements conservatively
    assert(parseRequiredHosFromNote("FW 19.0.1+ / 60fps") ==
           makeRequiredSystemVersion(19, 0, 1));
    assert(parseRequiredHosFromNote("HOS 20.0.0") ==
           makeRequiredSystemVersion(20, 0, 0));
    assert(parseRequiredHosFromNote("60fps docked 1080p") == 0);
}

void testDownloadSourcePolicy() {
    using pipensx::AppSettingsData;
    using pipensx::DebridProviderKind;
    using pipensx::InstallSourceAction;
    using pipensx::InstallSourceContext;
    using pipensx::InstallSourceEmptyReason;
    using pipensx::UltraNxSourcePreference;
    using pipensx::planInstallSources;
    using pipensx::primarySourceDisplayName;

    // Real backend display names (never generic "Torrent")
    {
        AppSettingsData s;
        s.torrentingEnabled = true;
        assert(std::string(primarySourceDisplayName(s)) == "P2P");
        s.torrentingEnabled = false;
        s.debridProvider = DebridProviderKind::TorrServer;
        assert(std::string(primarySourceDisplayName(s)) == "TorrServer");
        s.debridProvider = DebridProviderKind::TorBox;
        assert(std::string(primarySourceDisplayName(s)) == "TorBox");
        s.debridProvider = DebridProviderKind::RealDebrid;
        assert(std::string(primarySourceDisplayName(s)) == "Real-Debrid");
        s.debridProvider = DebridProviderKind::AllDebrid;
        assert(std::string(primarySourceDisplayName(s)) == "AllDebrid");
    }

    // Direct P2P without eShop or notUltraNX -> single P2P in-app, NO eShop option
    {
        InstallSourceContext ctx;
        ctx.settings.torrentingEnabled = true;
        ctx.settings.nativeBackgroundInstall = false;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.size() == 1);
        assert(plan.options[0].action == InstallSourceAction::InAppPrimary);
        assert(plan.options[0].backendName == "P2P");
        assert(!plan.hasEshopOption());
    }

    // Debrid (TorBox) without eShop or notUltraNX -> single TorBox in-app, NO eShop
    {
        InstallSourceContext ctx;
        ctx.settings.torrentingEnabled = false;
        ctx.settings.debridProvider = DebridProviderKind::TorBox;
        ctx.settings.nativeBackgroundInstall = false;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.size() == 1);
        assert(plan.options[0].action == InstallSourceAction::InAppPrimary);
        assert(plan.options[0].backendName == "TorBox");
        assert(!plan.hasEshopOption());
    }

    // Full app (BUG-092 Q8=A): TorrServer + notUltraNX + nativeBackgroundInstall + Ask
    // -> compact 2 HOME options (not 4); in-app stays reachable via forcePicker ("Choose files").
    {
        InstallSourceContext ctx;
        ctx.settings.torrentingEnabled = false;
        ctx.settings.debridProvider = DebridProviderKind::TorrServer;
        ctx.settings.torrserverUrl = "http://192.168.1.10:8090";
        ctx.settings.nativeBackgroundInstall = true;
        ctx.settings.ultraNxEnabled = true;
        ctx.settings.ultraNxPreference = UltraNxSourcePreference::Ask;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        ctx.ultraNxAvailableForTitle = true;
        ctx.ultraNxAuthenticated = true;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.size() == 2);
        assert(plan.options[0].action == InstallSourceAction::NativeEshopUltraNx);
        assert(plan.options[0].backendName == "notUltraNX");
        assert(plan.options[0].isEshopBackground);
        assert(plan.options[1].action == InstallSourceAction::NativeEshopTorrServer);
        assert(plan.options[1].backendName == "TorrServer");
        assert(plan.options[1].isEshopBackground);

        // With forcePicker=true ("Choose files"), offers the 2 in-app options.
        ctx.forcePicker = true;
        const auto pickerPlan = planInstallSources(ctx);
        assert(pickerPlan.options.size() == 2);
        assert(pickerPlan.options[0].action == InstallSourceAction::InAppUltraNx);
        assert(!pickerPlan.options[0].isEshopBackground);
        assert(pickerPlan.options[1].action == InstallSourceAction::InAppPrimary);
        assert(!pickerPlan.options[1].isEshopBackground);
    }

    // Full app (BUG-092 Q8=A): PreferUltraNx strictly honors notUltraNX without appending TorrServer/P2P.
    for (bool useTorrServer : {false, true}) {
        InstallSourceContext ctx;
        ctx.settings.torrentingEnabled = !useTorrServer;
        ctx.settings.debridProvider = useTorrServer
            ? DebridProviderKind::TorrServer
            : DebridProviderKind::TorBox;
        ctx.settings.torrserverUrl = "http://192.168.1.10:8090";
        ctx.settings.nativeBackgroundInstall = true;
        ctx.settings.ultraNxEnabled = true;
        ctx.settings.ultraNxPreference = UltraNxSourcePreference::PreferUltraNx;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        ctx.ultraNxAvailableForTitle = true;
        ctx.ultraNxAuthenticated = true;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.size() == 1);
        assert(plan.options[0].action == InstallSourceAction::NativeEshopUltraNx);
    }

    // Full app (BUG-092 Q9=A): P2P or Cloud Debrid with stale saved torrserverUrl
    // MUST NOT offer TorrServer HOME even when nativeBackgroundInstall is true.
    for (bool isP2P : {true, false}) {
        InstallSourceContext ctx;
        ctx.settings.torrentingEnabled = isP2P;
        ctx.settings.debridProvider = DebridProviderKind::RealDebrid;
        ctx.settings.torrserverUrl = "http://stale-torrserver.local";
        ctx.settings.nativeBackgroundInstall = true;
        ctx.settings.ultraNxEnabled = true;
        ctx.settings.ultraNxPreference = UltraNxSourcePreference::Ask;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        ctx.ultraNxAvailableForTitle = true;
        ctx.ultraNxAuthenticated = false;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.size() == 2);
        assert(plan.options[0].action == InstallSourceAction::InAppPrimary);
        assert(!plan.options[0].requiresSignIn);
        assert(plan.options[1].action == InstallSourceAction::InAppUltraNx);
        assert(plan.options[1].requiresSignIn);
        assert(plan.defaultOptionIndex() == 0);
        assert(!plan.hasEshopOption());
    }

    // eShop mode: TorrServer + notUltraNX (authenticated) + Ask -> offers both eShop sources.
    {
        InstallSourceContext ctx;
        ctx.eshopMode = true;
        ctx.settings.torrserverUrl = "http://192.168.1.10:8090";
        ctx.settings.ultraNxEnabled = true;
        ctx.settings.ultraNxPreference = UltraNxSourcePreference::Ask;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        ctx.ultraNxAvailableForTitle = true;
        ctx.ultraNxAuthenticated = true;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.size() == 2);
        assert(plan.options[0].action == InstallSourceAction::NativeEshopUltraNx);
        assert(plan.options[1].action == InstallSourceAction::NativeEshopTorrServer);
    }

    // eShop mode (BUG-092 Q8=A): TorrServer ready + notUltraNX enabled but signed out ->
    // symmetrically includes notUltraNX (requiresSignIn=true) below working TorrServer.
    {
        InstallSourceContext ctx;
        ctx.eshopMode = true;
        ctx.settings.torrserverUrl = "http://192.168.1.10:8090";
        ctx.settings.ultraNxEnabled = true;
        ctx.settings.ultraNxPreference = UltraNxSourcePreference::Ask;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        ctx.ultraNxAvailableForTitle = true;
        ctx.ultraNxAuthenticated = false;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.size() == 2);
        assert(plan.options[0].action == InstallSourceAction::NativeEshopTorrServer);
        assert(!plan.options[0].requiresSignIn);
        assert(plan.options[1].action == InstallSourceAction::NativeEshopUltraNx);
        assert(plan.options[1].requiresSignIn);
        assert(plan.defaultOptionIndex() == 0);
    }

    // eShop mode empty reason distinction (BUG-092):
    // 1. Title has catalog torrent, TorrServer URL is missing -> NeedsTorrServerUrl.
    {
        InstallSourceContext ctx;
        ctx.eshopMode = true;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = true;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.empty());
        assert(plan.needsTorrServerUrl);
        assert(!plan.noEshopSource);
        assert(plan.emptyReason() == InstallSourceEmptyReason::NeedsTorrServerUrl);
    }
    // 2. Title has NO catalog torrent and NO notUltraNX (even if TorrServer URL is empty)
    //    -> NoEshopSource, NOT false NeedsTorrServerUrl!
    {
        InstallSourceContext ctx;
        ctx.eshopMode = true;
        ctx.hasTitleId = true;
        ctx.hasCatalogTorrent = false;
        const auto plan = planInstallSources(ctx);
        assert(plan.options.empty());
        assert(!plan.needsTorrServerUrl);
        assert(plan.noEshopSource);
        assert(plan.emptyReason() == InstallSourceEmptyReason::NoEshopSource);
    }
}

int main() {
    testExactVersionTagIsTheUpdate();
    testModBundleWithOlderVersionTagIsExcluded();
    testExactVersionWinsOverOtherTags();
    testMultipleFilesWithTheVersionAreAllReported();
    testNoVersionMatches();
    testNonDecimalVersionNeverMatches();
    testUnknownVersionPrefersHighestTag();
    testMarkerFallbackWithoutTags();
    testFallsBackToAllSkipWhenNothingMatches();
    testSameVersionDifferentTitleIdUsesTitleId();
    testComboDumpDoesNotSelectOtherTitlePatch();
    testSmartInstallIncludesApplicableDlc();
    testSmartInstallSkipsBaseWhenInstalledButKeepsDlc();
    testSmartInstallLeavesUnknownPackagesSkipped();
    testUpdateRecheckSettled();
    testEmptyPreviewYieldsEmptyActions();
    testSelectFilesInstallsExactlyThePicks();
    testSmartInstallMissingTitleInstallsPackagesOnly();
    testSmartInstallMissingTitleSkipsDlcPackages();
    testSmartInstallSkipsSameTitleMods();
    testSmartInstallInstalledTitleInstallsOnlyNewerUpdate();
    testSmartInstallInstalledTitleSkipsSameOrUnknownVersion();
    testSmartInstallInstalledTitleUsesHighestInTorrent();
    testSmartInstallMatchesPatchTitleId();
    testSmartInstallUsesBundledPatchVersionWhenLatestEmpty();
    testSmartInstallPicksLargestDuplicateDlc();
    testSmartInstallInfersBundleWithoutCatalogId();
    testSmartInstallRecognizesUntaggedPatch();
    testSmartInstallPrefersTorrentPatchOverStaleCatalog();
    testOverlappingPatchesAreConflicts();
    testOverlappingDownloadsAreNotConflicts();
    testOverlappingDuplicateDlcAreConflicts();
    testMagnetPrefersCatalogEntry();
    testMagnetFallsBackToRuTrackerMagnetWhenNoCatalogEntry();
    testSkippedExtraNotice();
    testUtf8TruncateBoundary();
    testPreflightBotwWithMods();
    testPreflightBroforceWithoutMods();
    testPreflightUnknownVersionStillWarnsMods();
    testPreflightNotInstalledNeverWarns();
    testRequiredHosVersionFormat();
    testUpdateRequiresNewerHos();
    testClassifyModConflict();
    testClassifyNeedsNewHos();
    testClassifySigPatchesWins();
    testFormatFailureHint();
    testInstalledVersionLabel();
    testLayeredFsModDir();
    testNacpDisplayVersionString();
    testPackageInstallRank();
    testGameTitleContainingPatchWordNotTreatedAsUpdate();
    testGameTitleContainingModWordNotTreatedAsMod();
    testHosCompatibilityAndKeyGeneration();
    testDownloadSourcePolicy();
    std::puts("update file selection tests passed");
    return 0;
}
