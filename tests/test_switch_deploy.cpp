#include "../src/app/install_space.hpp"
#include "../src/app/autorun_service.hpp"
#include "../src/app/nx_file_types.hpp"
#include "../src/app/port_archive.hpp"
#include "../src/app/port_selection.hpp"
#include "../src/app/switch_deploy.hpp"
#include <borealis/extern/nlohmann/json.hpp>

#include <atomic>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <thread>
#include <utility>
#include <vector>
#include <zlib.h>

namespace fs = std::filesystem;
using namespace pipensx;

namespace {

std::string bstr(const std::string& value) {
    return std::to_string(value.size()) + ":" + value;
}

void writeFile(const std::string& path, const std::string& bytes) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string nroBytes() {
    std::string bytes(32, '\0');
    std::memcpy(bytes.data() + 0x10, "NRO0", 4);
    return bytes;
}

void append32(std::string& out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        out.push_back(static_cast<char>(value >> (i * 8)));
}

void append64(std::string& out, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i)
        out.push_back(static_cast<char>(value >> (i * 8)));
}

std::string makeTestNsp(const std::string& nca) {
    const std::string name = "00112233445566778899aabbccddeeff.nca";
    std::string out = "PFS0";
    append32(out, 1);
    append32(out, static_cast<uint32_t>(name.size() + 1));
    append32(out, 0);
    append64(out, 0);
    append64(out, nca.size());
    append32(out, 0);
    append32(out, 0);
    out += name;
    out.push_back('\0');
    out += nca;
    return out;
}

void writeCompletedQueue(const std::string& root, const std::string& taskId,
                         const std::string& dataPath, uint64_t total,
                         const std::string& mode = "download",
                         const std::string& status = "completed",
                         uint32_t packageCount = 0,
                         uint32_t packagesDone = 0,
                         const std::string& selection = std::string(2, '\1')) {
    std::string queue = "d5:tasksl";
    queue += "d9:completed" + std::string("i") + std::to_string(total) + "e";
    queue += "4:data" + bstr(dataPath);
    queue += "9:debrid-id" + bstr("ready");
    queue += "5:error" + bstr("");
    queue += "2:id" + bstr(taskId);
    queue += "8:metainfo" + bstr("");
    queue += "4:mode" + bstr(mode);
    queue += "4:name" + bstr("Port release");
    queue += "13:package-counti" + std::to_string(packageCount) +
             "e13:packages-donei" + std::to_string(packagesDone) + "e";
    queue += "11:pieces-donei0e12:pieces-totali0e";
    queue += "8:provider" + bstr("torbox");
    queue += "9:selection" + bstr(selection);
    queue += "6:source" + bstr("debrid");
    queue += "6:status" + bstr(status);
    queue += "5:totali" + std::to_string(total) + "e";
    queue += "16:wanted-completedi" + std::to_string(total) + "e";
    queue += "12:wanted-totali" + std::to_string(total) + "e";
    queue += "ee7:versioni6ee";
    writeFile(root + "/queue.bencode", queue);
}

// Minimal stored (method 0) ZIP writer for the deploy fixture. The harness
// links zlib already (extractZip), so CRC-32 comes from there.
std::string writeStoredZip(
    const std::vector<std::pair<std::string, std::string>>& entries) {
    auto crcOf = [](const std::string& data) {
        return static_cast<uint32_t>(crc32(0L, reinterpret_cast<const Bytef*>(
                                                  data.data()),
                                          static_cast<uInt>(data.size())));
    };
    std::string out;
    auto put16 = [&out](uint16_t value) {
        out.push_back(static_cast<char>(value & 0xff));
        out.push_back(static_cast<char>(value >> 8));
    };
    auto put32 = [&out](uint32_t value) {
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
    };
    std::vector<uint32_t> offsets;
    for (const auto& entry : entries) {
        offsets.push_back(static_cast<uint32_t>(out.size()));
        put32(0x04034b50); // local header
        put16(20);         // version needed
        put16(0);          // flags
        put16(0);          // method: stored
        put16(0);          // mtime
        put16(0);          // mdate
        put32(crcOf(entry.second));
        put32(static_cast<uint32_t>(entry.second.size()));
        put32(static_cast<uint32_t>(entry.second.size()));
        put16(static_cast<uint16_t>(entry.first.size()));
        put16(0); // extra
        out += entry.first;
        out += entry.second;
    }
    const uint32_t directoryOffset = static_cast<uint32_t>(out.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        put32(0x02014b50); // central directory
        put16(20);         // version made by
        put16(20);         // version needed
        put16(0);          // flags
        put16(0);          // method: stored
        put16(0);          // mtime
        put16(0);          // mdate
        put32(crcOf(entries[i].second));
        put32(static_cast<uint32_t>(entries[i].second.size()));
        put32(static_cast<uint32_t>(entries[i].second.size()));
        put16(static_cast<uint16_t>(entries[i].first.size()));
        put16(0); // extra
        put16(0); // comment
        put16(0); // disk
        put16(0); // internal attrs
        put32(0); // external attrs
        put32(offsets[i]);
        out += entries[i].first;
    }
    const uint32_t directorySize =
        static_cast<uint32_t>(out.size()) - directoryOffset;
    put32(0x06054b50); // end of central directory
    put16(0);          // disk
    put16(0);          // directory disk
    put16(static_cast<uint16_t>(entries.size()));
    put16(static_cast<uint16_t>(entries.size()));
    put32(directorySize);
    put32(directoryOffset);
    put16(0); // comment
    return out;
}

// Writes a v1 receipt (no unpacked member list) for the loose files.
void writeV1Receipt(const std::string& root, const std::string& taskId,
                    const std::vector<std::pair<std::string, uint64_t>>& files) {
    std::string blob = "d5:filesl";
    for (const auto& file : files) {
        blob += "d6:digest" + bstr(std::string(32, '\0'));
        blob += "4:path" + bstr(file.first);
        blob += "4:size" + std::string("i") + std::to_string(file.second) +
                "ee";
    }
    blob += "e4:task" + bstr(taskId);
    blob += "7:versioni1ee";
    writeFile(root + "/deployments/" + taskId + ".bencode", blob);
}

// Writes a v2 receipt (unpacked member list, no recorded titles).
void writeV2Receipt(const std::string& root, const std::string& taskId,
                    const std::vector<std::pair<std::string, uint64_t>>& files,
                    const std::vector<std::string>& unpacked) {
    std::string blob = "d5:filesl";
    for (const auto& file : files) {
        blob += "d6:digest" + bstr(std::string(32, '\0'));
        blob += "4:path" + bstr(file.first);
        blob += "4:size" + std::string("i") + std::to_string(file.second) +
                "ee";
    }
    blob += "e4:task" + bstr(taskId);
    blob += "8:unpackedl";
    for (const std::string& path : unpacked)
        blob += bstr(path);
    blob += "e7:versioni2ee";
    writeFile(root + "/deployments/" + taskId + ".bencode", blob);
}

} // namespace

int main() {
    assert(isPortArchiveName("switch.7z"));
    assert(isPortArchiveName("path/to/switch.7z"));
    assert(isPortArchiveName("SWITCH.ZIP"));
    assert(isPortArchiveName("myswitch.7z"));
    assert(isPortArchiveName("switch.rar"));
    assert(!isPortArchiveName("mod.part1.rar"));
    assert(!isPortArchiveName("mod.part02.rar"));
    assert(isMultiVolumeRarName("dir/Game.Part1.RAR"));
    assert(!isMultiVolumeRarName("dir/switch.rar"));
    assert(!isPortArchiveName("switch.tar"));

    // Real-world pilot regressions: bundled installer NRO, forwarder Title IDs,
    // ambiguous multi-update & conflicting LayeredFS variants, exefs_patches & cheats.
    {
        assert(isBundledInstallerNro("switch/Goldleaf.nro"));
        assert(isBundledInstallerNro("DBI.nro"));
        assert(!isBundledInstallerNro("switch/ducktales_nx/ducktales_nx.nro"));

        uint64_t tid = 0;
        assert(extractSwitchTitleId("DuckTales Remastered [05EED4706F38A000][v0].nsp", &tid));
        assert(tid == 0x05EED4706F38A000ULL);
        assert(extractSwitchTitleId("Bloody Roar Extreme [03DB100E7D5E6000][v0].nsp", &tid));
        assert(tid == 0x03DB100E7D5E6000ULL);

        TorrentPreview helltaker;
        helltaker.multi = true;
        helltaker.name = "Helltaker";
        helltaker.files = {
            {"Helltaker [010048454C4C1000][v0].nsp", 50 * 1024 * 1024, true, false, false},
            {"switch/Goldleaf.nro", 2 * 1024 * 1024, false, false, false},
            {"xci/Helltaker.xci", 50 * 1024 * 1024, false, false, true},
        };
        assert(!torrentPortLayoutDetected(helltaker));
        assert(!cardOneTapUsesPortInstall(helltaker));

        TorrentPreview dualUpd;
        dualUpd.multi = true;
        dualUpd.name = "Lunar";
        dualUpd.files = {
            {"Lunar [0100DCD01E9EE000][v0].nsz", 100, true, true, false},
            {"Lunar [0100DCD01E9EE800][v196608].nsz", 50, true, true, false},
            {"Russian Mod/Lunar [0100DCD01E9EE800][v131072].nsz", 50, true, true, false},
        };
        assert(torrentHasAmbiguousLayout(dualUpd));

        TorrentPreview dualLang;
        dualLang.multi = true;
        dualLang.name = "NSO";
        dualLang.files = {
            {"ENG/atmosphere/contents/0100B3C014BDA000/romfs/a.bin", 10, false, false, false},
            {"RUS/atmosphere/contents/0100B3C014BDA000/romfs/a.bin", 10, false, false, false},
        };
        assert(torrentHasAmbiguousLayout(dualLang));

        TorrentPreview exefsPatch;
        exefsPatch.multi = true;
        exefsPatch.name = "Taiko";
        exefsPatch.files = {
            {"Taiko [0100BCA0135A0000][v0].nsp", 100, true, false, false},
            {"Mod/atmosphere/exefs_patches/60fps/1234.pchtxt", 10, false, false, false},
            {"Mod/atmosphere/contents/0100BCA0135A0000/cheats/1234.txt", 10, false, false, false},
        };
        assert(torrentHasExefsPatches(exefsPatch));
        assert(torrentHasInstallableExtras(exefsPatch));
        assert(isDeployableExtraPath("Mod/atmosphere/contents/0100BCA0135A0000/cheats/1234.txt"));
        std::vector<uint8_t> actions(3, static_cast<uint8_t>(FileAction::Skip));
        toggleExefsPatchActions(exefsPatch, actions);
        assert(actions[1] == static_cast<uint8_t>(FileAction::Install));
        assert(actions[2] == static_cast<uint8_t>(FileAction::Skip));

        // 1,247-corpus audit regressions: romfs.bin, config.ini, sxos/exefs_patches,
        // atmosphere/<tid>/romfs, and multiple base packages.
        std::string dest;
        assert(isLayeredFsRomfsPath("Mod/atmosphere/contents/0100D850131B0000/config.ini", nullptr, nullptr, &dest));
        assert(dest == "atmosphere/contents/0100D850131B0000/config.ini");
        assert(isLayeredFsRomfsPath("atmosphere/contents/0100123456789ABC/romfs.bin", nullptr, nullptr, &dest));
        assert(dest == "atmosphere/contents/0100123456789ABC/romfs.bin");
        assert(isLayeredFsRomfsPath("titles/0100123456789ABC/romfs_metadata.bin", nullptr, nullptr, &dest));
        assert(dest == "atmosphere/contents/0100123456789ABC/romfs_metadata.bin");
        assert(isLayeredFsRomfsPath("atmosphere/contents/010049900F546001/manual_html/html-document/index.html", nullptr, nullptr, &dest));
        assert(dest == "atmosphere/contents/010049900F546001/manual_html/html-document/index.html");

        TorrentPreview xciWithUpd;
        xciWithUpd.multi = true;
        xciWithUpd.name = "Cat";
        xciWithUpd.files = {
            {"Cat [0100778022442000][v0].xci", 1000, false, false, true},
            {"Cat [0100778022442800][v65536].nsp", 100, true, false, false},
        };
        assert(torrentHasAmbiguousLayout(xciWithUpd));
        assert(isLayeredFsRomfsPath("atmosphere/0100123456789ABC/romfs/data.bin", nullptr, nullptr, &dest));
        assert(dest == "atmosphere/contents/0100123456789ABC/romfs/data.bin");
        assert(isLayeredFsRomfsPath("atmosphere/0100123456789ABC/romfs.bin", nullptr, nullptr, &dest));
        assert(dest == "atmosphere/contents/0100123456789ABC/romfs.bin");
        assert(isAtmosphereExefsPatchesPath("sxos/exefs_patches/60fps/1234.ips", &dest));
        assert(dest == "atmosphere/exefs_patches/60fps/1234.ips");
        assert(isAtmosphereExefsPatchesPath("exefs_patches/60fps/1234.pchtxt", &dest));
        assert(dest == "atmosphere/exefs_patches/60fps/1234.pchtxt");

        TorrentPreview dualBase;
        dualBase.multi = true;
        dualBase.name = "Dual";
        dualBase.files = {
            {"Game EN [0100111122220000][v0].nsp", 100, true, false, false},
            {"Game RU [0100111122220000][v0].nsp", 100, true, false, false},
        };
        assert(torrentHasAmbiguousLayout(dualBase));
    }

    {
        TorrentPreview preview;
        preview.multi = true;
        preview.name = "Release";
        preview.files = {
            {"switch/MyPort/MyPort.nro", 32, false, false, false},
            {"switch/MyPort/data.bin", 9, false, false, false},
            {"readme.txt", 4, false, false, false},
        };
        assert(candidatePortRoot(preview) == "release/switch");
        assert(torrentPortLayoutDetected(preview));
        const auto mask = selectPortInstallActions(preview);
        assert(mask.size() == 3);
        assert(mask[0] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[1] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[2] == static_cast<uint8_t>(FileAction::Skip));
        assert(portInstallableFiles(preview) == std::vector<bool>({true, true, false}));
        std::vector<uint8_t> picked(3, static_cast<uint8_t>(FileAction::Skip));
        installPortApplication(preview, 0, picked);
        assert(picked == mask);
        assert(!selectionIsPortTransaction(preview, std::vector<uint8_t>(3, 1)));
    }
    {
        TorrentPreview preview;
        preview.files = {
            {"game.nsp", 100, true, false, false},
            {"switch.zip", 50, false, false, false},
            {"notes.txt", 3, false, false, false},
        };
        assert(torrentHasPortArchive(preview));
        assert(!torrentPortLayoutDetected(preview));
        const auto mask = selectPortInstallActions(preview);
        assert(mask[0] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[1] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[2] == static_cast<uint8_t>(FileAction::Skip));
    }
    {
        TorrentPreview preview;
        preview.files = {{"readme.txt", 4, false, false, false}};
        assert(!torrentPortLayoutDetected(preview));
        const auto mask = selectPortInstallActions(preview);
        assert(mask.size() == 1);
        assert(mask[0] == static_cast<uint8_t>(FileAction::Download));
    }
    {
        TorrentPreview preview;
        preview.files = {{"game.nsp", 100, true, false, false},
                         {"translation.zip", 50, false, false, false}};
        assert(selectionIsPortTransaction(preview, {0, 2}));
        assert(selectionIsPortTransaction(preview, {1, 2}));
        assert(!selectionIsPortTransaction(preview, {2, 2}));
        assert(!selectionIsPortTransaction(preview, {1, 1}));
    }
    {
        TorrentPreview preview;
        preview.multi = true;
        preview.name = "GTA V port";
        preview.files = {
            {"atmosphere/contents/0100B00B51230000/romfs/common.rpf",
             100, false, false, false},
            {"atmosphere/contents/0100B00B51230000/romfs/switch/x64.rpf",
             200, false, false, false},
            {"atmosphere/contents/0100B00B51230000/exefs/main.npdm",
             10, false, false, false},
            {"Grand Theft Auto V [0100b00b51230000].nsp",
             50, true, false, false},
            {"readme.txt", 5, false, false, false},
        };
        assert(torrentHasLayeredFsPayload(preview));
        assert(!torrentPortLayoutDetected(preview));
        const auto mask = selectPortInstallActions(preview);
        assert(mask.size() == 5);
        assert(mask[0] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[1] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[2] == static_cast<uint8_t>(FileAction::Skip));
        assert(mask[3] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[4] == static_cast<uint8_t>(FileAction::Skip));
        assert(isLayeredFsRomfsPath(
            "prefix/atmosphere/contents/0100b00b51230000/romfs/a"));
        assert(!isLayeredFsRomfsPath(
            "atmosphere/contents/not-a-title/romfs/a"));
        assert(!isLayeredFsRomfsPath(
            "atmosphere/contents/0100b00b51230000/exefs/a"));
        std::string canonical;
        std::string titleFromPath;
        assert(isLayeredFsRomfsPath(
            "contents/0100b00b51230000/romfs/a", nullptr, &titleFromPath,
            &canonical));
        assert(titleFromPath == "0100b00b51230000");
        assert(canonical ==
               "atmosphere/contents/0100b00b51230000/romfs/a");
        assert(isLayeredFsRomfsPath(
            "pack/titles/0100B00B51230000/romfs/sub/a.bin", nullptr, nullptr,
            &canonical));
        assert(canonical ==
               "atmosphere/contents/0100B00B51230000/romfs/sub/a.bin");
        assert(!isLayeredFsRomfsPath("SaltySD/plugins/x.elf"));
        assert(!isLayeredFsRomfsPath("Русский/readme.txt"));
        assert(isLayeredFsExefsPath(
            "atmosphere/contents/0100b00b51230000/exefs/main.npdm",
            &canonical, &titleFromPath));
        assert(titleFromPath == "0100b00b51230000");
        assert(canonical ==
               "atmosphere/contents/0100b00b51230000/exefs/main.npdm");
        assert(isLayeredFsExefsPath(
            "titles/0100b00b51230000/exefs/main", &canonical));
        assert(canonical ==
               "atmosphere/contents/0100b00b51230000/exefs/main");
        assert(!isLayeredFsExefsPath(
            "atmosphere/contents/0100b00b51230000/romfs/a"));
    }
    {
        TorrentPreview nroOnly;
        nroOnly.files = {{"Game.nro", 32, false, false, false}};
        assert(cardOneTapUsesPortInstall(nroOnly));
        TorrentPreview hybrid;
        hybrid.files = {
            {"game.nsp", 100, true, false, false},
            {"Game.nro", 32, false, false, false},
        };
        assert(torrentPortLayoutDetected(hybrid));
        assert(cardOneTapUsesPortInstall(hybrid));
        TorrentPreview marioPort;
        marioPort.multi = true;
        marioPort.name = "Super Mario World Remastered Plus";
        marioPort.files = {
            {"switch.7z", 55750, false, false, false},
            {"Super Mario World Remastered Plus (port) [0108dc35a9030000].nsp",
             386, true, false, false},
            {"Homebrew (1.0.1)/switch/smwr_nx/smwr.nro",
             5940, false, false, false},
            {"Homebrew (1.0.1)/switch/smwr_nx/data/assets.bin",
             12, false, false, false},
            {"readme.txt", 4, false, false, false},
            {"assets.zip", 10, false, false, false},
        };
        assert(cardOneTapUsesPortInstall(marioPort));
        const auto marioMask = selectPortInstallActions(marioPort);
        assert(marioMask == std::vector<uint8_t>({2, 2, 2, 2, 0, 2}));
        assert(selectionIsPortTransaction(marioPort, marioMask));
        // A native game in the same release must retain the regular flow.
        marioPort.files.push_back({"Other Game.nsp", 32 * 1024 * 1024, true, false, false});
        assert(!cardOneTapUsesPortInstall(marioPort));
        hybrid.name = "Collection (port)";
        hybrid.files[0].length = 32 * 1024 * 1024;
        assert(!cardOneTapUsesPortInstall(hybrid));
        TorrentPreview titledNro;
        titledNro.files = {
            {"Game [0100B00B51230000].nsp", 100, true, false, false},
        };
        assert(!cardOneTapUsesPortInstall(titledNro));
        TorrentPreview oldRoot;
        oldRoot.files = {
            {"contents/0100b00b51230000/romfs/a", 10, false, false, false},
            {"titles/0100b00b51230000/romfs/b", 10, false, false, false},
            {"atmosphere/contents/0100b00b51230000/exefs/main.npdm",
             8, false, false, false},
            {"readme.txt", 2, false, false, false},
        };
        assert(cardOneTapUsesPortInstall(oldRoot));
        const auto mask = selectPortInstallActions(oldRoot);
        assert(mask[0] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[1] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[2] == static_cast<uint8_t>(FileAction::Skip));
        assert(mask[3] == static_cast<uint8_t>(FileAction::Skip));
        std::vector<uint8_t> toggled(oldRoot.files.size(),
                                     static_cast<uint8_t>(FileAction::Skip));
        toggleExefsPatchActions(oldRoot, toggled);
        assert(toggled[0] == static_cast<uint8_t>(FileAction::Skip));
        assert(toggled[2] == static_cast<uint8_t>(FileAction::Install));
        toggleExefsPatchActions(oldRoot, toggled);
        assert(toggled[2] == static_cast<uint8_t>(FileAction::Skip));
    }
    {
        TorrentPreview preview;
        preview.multi = false;
        preview.name = "FlatPort";
        preview.files = {
            {"Game.nro", 32, false, false, false},
            {"data/x.bin", 9, false, false, false},
            {"readme.txt", 4, false, false, false},
        };
        const auto roots = candidatePortPayloadRoots(preview);
        assert(roots.size() == 1);
        assert(roots[0].empty());
        assert(torrentPortLayoutDetected(preview));
        const auto mask = selectPortInstallActions(preview);
        assert(mask.size() == 3);
        assert(mask[0] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[1] == static_cast<uint8_t>(FileAction::Install));
        assert(mask[2] == static_cast<uint8_t>(FileAction::Install));
    }

    assert(portArchiveSolidFitsRam(0, 0));
    assert(portArchiveSolidFitsRam(100, kPortArchiveSolidRamReserveBytes + 100));
    assert(!portArchiveSolidFitsRam(100, kPortArchiveSolidRamReserveBytes + 99));
    assert(!portArchiveSolidFitsRam(1, kPortArchiveSolidRamReserveBytes));

    const std::string root = "/tmp/pipensx-switch-deploy";
    const std::string target = root + "/sd/switch";
    const std::string data = root + "/downloads/task";
    const std::string taskId = "0123456789012345678901234567890123456789";
    fs::remove_all(root);
    fs::create_directories(target);

    const std::string nro = nroBytes();
    const std::string asset = "PORT-DATA";
    const std::string package = "PACKAGE";
    const std::string external = "README";
    writeFile(data + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(data + "/Release/switch/MyPort/data.bin", asset);
    writeFile(data + "/Release/switch/MyPort/update.nsp", package);
    writeFile(data + "/Release/README.txt", external);
    writeCompletedQueue(root, taskId, data,
                        nro.size() + asset.size() + package.size() +
                            external.size());

    TaskFileManifest manifest;
    manifest.taskId = taskId;
    TaskFileRecord nroRecord;
    nroRecord.logicalPath = "Release/switch/MyPort/MyPort.nro";
    nroRecord.localPath = nroRecord.logicalPath;
    nroRecord.size = nro.size();
    manifest.files.push_back(nroRecord);
    TaskFileRecord assetRecord;
    assetRecord.logicalPath = "Release/switch/MyPort/data.bin";
    assetRecord.localPath = assetRecord.logicalPath;
    assetRecord.size = asset.size();
    manifest.files.push_back(assetRecord);
    TaskFileRecord packageRecord;
    packageRecord.logicalPath = "Release/switch/MyPort/update.nsp";
    packageRecord.localPath = packageRecord.logicalPath;
    packageRecord.size = package.size();
    packageRecord.package = true;
    manifest.files.push_back(packageRecord);
    TaskFileRecord externalRecord;
    externalRecord.logicalPath = "Release/README.txt";
    externalRecord.localPath = externalRecord.logicalPath;
    externalRecord.size = external.size();
    manifest.files.push_back(externalRecord);
    std::string error;
    assert(saveTaskFileManifest(root, manifest, error));

    StorageSpaceSnapshot storage;
    storage.available = true;
    storage.totalBytes = 1024 * 1024;
    storage.freeBytes = 1024 * 1024;
    setStorageSpaceOverride(&storage);

    DownloadManager manager(root, false);
    SwitchDeployService deploy(manager, root, target);
    SwitchDeployInspection inspection = deploy.inspect(taskId);
    assert(inspection.canStart());
    assert(inspection.plan.files.size() == 2);
    assert(inspection.plan.ignoredFiles == 2);
    assert(inspection.plan.bytesToCopy == nro.size() + asset.size());
    assert(!switchDeployFullyInstalled(inspection));
    assert(inspection.plan.files[0].destinationRelativePath ==
               "MyPort/MyPort.nro" ||
           inspection.plan.files[1].destinationRelativePath ==
               "MyPort/MyPort.nro");

    storage.freeBytes = 1;
    setStorageSpaceOverride(&storage);
    inspection = deploy.inspect(taskId);
    assert(inspection.problem == SwitchDeployProblem::NoSpace);
    storage.freeBytes = 1024 * 1024;
    setStorageSpaceOverride(&storage);

    writeFile(data + "/Release/switch/MyPort/Data.bin", "A");
    writeFile(data + "/Release/switch/MyPort/data.bin", "B");
    TaskFileInventory collisionInventory;
    collisionInventory.taskId = "collision";
    collisionInventory.rootPath = data;
    collisionInventory.settled = true;
    auto addPresent = [&](TaskFileInventory& inventory,
                          const std::string& logical,
                          const std::string& absolute, uint64_t size) {
        TaskFileInfo file;
        file.logicalPath = logical;
        file.localPath = logical;
        file.absolutePath = absolute;
        file.size = size;
        file.action = TaskFileAction::Download;
        file.state = TaskFileState::Present;
        inventory.files.push_back(std::move(file));
    };
    addPresent(collisionInventory, "Release/switch/MyPort/MyPort.nro",
               data + "/Release/switch/MyPort/MyPort.nro", nro.size());
    addPresent(collisionInventory, "Release/switch/MyPort/Data.bin",
               data + "/Release/switch/MyPort/Data.bin", 1);
    addPresent(collisionInventory, "Release/switch/MyPort/data.bin",
               data + "/Release/switch/MyPort/data.bin", 1);
    TaskFileInventory incomplete = collisionInventory;
    incomplete.completeManifest = false;
    assert(inspectSwitchDeploy(std::move(incomplete), target).problem ==
           SwitchDeployProblem::NotReady);
    collisionInventory.completeManifest = true;
    SwitchDeployInspection collision = inspectSwitchDeploy(
        std::move(collisionInventory), target);
    assert(collision.problem == SwitchDeployProblem::UnsafePath);
    assert(collision.unsafeReason == SwitchDeployUnsafeReason::NameCollision);

    writeFile(data + "/sources/a", "A");
    writeFile(data + "/sources/b", "B");
    TaskFileInventory directoryCollision;
    directoryCollision.taskId = "directory-collision";
    directoryCollision.rootPath = data;
    directoryCollision.settled = true;
    directoryCollision.completeManifest = true;
    addPresent(directoryCollision, "Release/switch/MyPort/MyPort.nro",
               data + "/Release/switch/MyPort/MyPort.nro", nro.size());
    addPresent(directoryCollision, "Release/switch/MyPort/Data/a.bin",
               data + "/sources/a", 1);
    addPresent(directoryCollision, "Release/switch/myport/data/b.bin",
               data + "/sources/b", 1);
    {
        SwitchDeployInspection directory =
            inspectSwitchDeploy(std::move(directoryCollision), target);
        assert(directory.problem == SwitchDeployProblem::UnsafePath);
        assert(directory.unsafeReason ==
               SwitchDeployUnsafeReason::NameCollision);
    }

    TaskFileInventory prefixCollision;
    prefixCollision.taskId = "prefix-collision";
    prefixCollision.rootPath = data;
    prefixCollision.settled = true;
    prefixCollision.completeManifest = true;
    addPresent(prefixCollision, "Release/switch/MyPort/MyPort.nro",
               data + "/Release/switch/MyPort/MyPort.nro", nro.size());
    addPresent(prefixCollision, "Release/switch/MyPort/data",
               data + "/sources/a", 1);
    addPresent(prefixCollision, "Release/switch/MyPort/data/app.bin",
               data + "/sources/b", 1);
    {
        SwitchDeployInspection prefix =
            inspectSwitchDeploy(std::move(prefixCollision), target);
        assert(prefix.problem == SwitchDeployProblem::UnsafePath);
        assert(prefix.unsafeReason == SwitchDeployUnsafeReason::NameCollision);
    }

    TaskFileInventory symlink;
    symlink.taskId = "symlink";
    symlink.rootPath = data;
    symlink.settled = true;
    symlink.completeManifest = true;
    addPresent(symlink, "Release/switch/MyPort/MyPort.nro",
               data + "/Release/switch/MyPort/MyPort.nro", nro.size());
    symlink.files.back().state = TaskFileState::Unsafe;
    {
        SwitchDeployInspection linked =
            inspectSwitchDeploy(std::move(symlink), target);
        assert(linked.problem == SwitchDeployProblem::UnsafePath);
        assert(linked.unsafeReason == SwitchDeployUnsafeReason::Symlink);
    }

    TaskFileInventory appDir;
    appDir.taskId = "appdir";
    appDir.rootPath = data;
    appDir.settled = true;
    appDir.completeManifest = true;
    addPresent(appDir, "pipensx/Game.nro",
               data + "/Release/switch/MyPort/MyPort.nro", nro.size());
    {
        SwitchDeployInspection forbidden =
            inspectSwitchDeploy(std::move(appDir), target);
        assert(forbidden.problem == SwitchDeployProblem::UnsafePath);
        assert(forbidden.unsafeReason ==
               SwitchDeployUnsafeReason::AppDirectory);
    }

    writeFile(data + "/Other/switch/Other/Other.nro", nro);
    TaskFileInventory ambiguous;
    ambiguous.taskId = "ambiguous";
    ambiguous.rootPath = data;
    ambiguous.settled = true;
    ambiguous.completeManifest = true;
    addPresent(ambiguous, "Release/switch/MyPort/MyPort.nro",
               data + "/Release/switch/MyPort/MyPort.nro", nro.size());
    addPresent(ambiguous, "Other/switch/Other/Other.nro",
               data + "/Other/switch/Other/Other.nro", nro.size());
    SwitchDeployInspection multiPort =
        inspectSwitchDeploy(std::move(ambiguous), target);
    assert(multiPort.canStart());
    assert(multiPort.plan.files.size() == 2);

    // Restore the sidecar's source before the real copy.
    writeFile(data + "/Release/switch/MyPort/data.bin", asset);

    assert(deploy.start(taskId, error));
    for (int i = 0; i < 500 && deploy.snapshot().active(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const SwitchDeploySnapshot finished = deploy.snapshot();
    assert(finished.phase == SwitchDeployPhase::Completed);
    assert(finished.filesCopied == 2);
    assert(fs::exists(target + "/MyPort/data.bin"));
    assert(fs::exists(target + "/MyPort/MyPort.nro"));
    assert(deploy.receiptState(taskId) == SwitchDeployReceiptState::Valid);

    inspection = deploy.inspect(taskId);
    assert(inspection.canStart());
    assert(inspection.plan.identicalFiles == 2);
    assert(inspection.plan.bytesToCopy == 0);
    assert(switchDeployFullyInstalled(inspection));

    writeFile(target + "/MyPort/data.bin", "DIFFERENT");
    inspection = deploy.inspect(taskId);
    assert(inspection.problem == SwitchDeployProblem::Conflict);
    assert(inspection.plan.conflictFiles == 1);
    assert(!switchDeployFullyInstalled(inspection));
    assert(deploy.receiptState(taskId) == SwitchDeployReceiptState::Modified);

    deploy.shutdown();

    const std::string recoveryRoot = root + "/recovery";
    const std::string recoveryTarget = recoveryRoot + "/sd/switch";
    const std::string staleTemp =
        recoveryTarget + "/MyPort/file.pipensx-part-deadbeef";
    writeFile(staleTemp, "partial");
    std::string job = "d4:task" + bstr("deadbeef") +
                      "4:temp" + bstr(staleTemp) + "7:versioni1ee";
    writeFile(recoveryRoot + "/deploy-job.bencode", job);
    DownloadManager recoveryManager(recoveryRoot, false);
    {
        SwitchDeployService recovery(recoveryManager, recoveryRoot,
                                     recoveryTarget);
        assert(!fs::exists(staleTemp));
        assert(!fs::exists(recoveryRoot + "/deploy-job.bencode"));
    }

    const std::string streamRoot = root + "/stream";
    const std::string streamData = streamRoot + "/downloads/task";
    const std::string streamTarget = streamRoot + "/sd/switch";
    const std::string streamId = "abcdefabcdefabcdefabcdefabcdefabcdefabcd";
    fs::create_directories(streamTarget);
    writeFile(streamData + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(streamData + "/Release/switch/MyPort/data.bin", asset);
    writeFile(streamData + "/Release/switch/MyPort/update.nsp", package);
    writeFile(streamData + "/Release/README.txt", external);
    writeCompletedQueue(streamRoot, streamId, streamData,
                        nro.size() + asset.size() + package.size() +
                            external.size(),
                        "install", "installed");
    TaskFileManifest streamManifest = manifest;
    streamManifest.taskId = streamId;
    for (TaskFileRecord& file : streamManifest.files)
        if (!file.package)
            file.action = TaskFileAction::Install;
    assert(saveTaskFileManifest(streamRoot, streamManifest, error));
    DownloadManager streamManager(streamRoot, false);
    SwitchDeployService streamDeploy(streamManager, streamRoot, streamTarget);
    SwitchDeployInspection streamInspection = streamDeploy.inspect(streamId);
    assert(streamInspection.canStart());
    assert(streamInspection.plan.files.size() == 2);
    assert(streamManager.beginExternalDeploy(streamId, error));

    const std::string autoRoot = root + "/auto";
    const std::string autoData = autoRoot + "/downloads/task";
    const std::string autoTarget = autoRoot + "/sd/switch";
    const std::string autoId = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    fs::create_directories(autoTarget);
    writeFile(autoData + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(autoData + "/Release/switch/MyPort/data.bin", asset);
    writeFile(autoData + "/Release/switch/MyPort/update.nsp", package);
    writeFile(autoData + "/Release/README.txt", external);
    writeCompletedQueue(autoRoot, autoId, autoData,
                        nro.size() + asset.size() + package.size() +
                            external.size(),
                        "install", "installed");
    TaskFileManifest autoManifest = manifest;
    autoManifest.taskId = autoId;
    for (TaskFileRecord& file : autoManifest.files)
        if (!file.package)
            file.action = TaskFileAction::Install;
    assert(saveTaskFileManifest(autoRoot, autoManifest, error));
    DownloadManager autoManager(autoRoot, false);
    SwitchDeployService autoDeploy(autoManager, autoRoot, autoTarget);
    autoDeploy.scheduleDeployOfferPoll();
    std::optional<SwitchDeployService::PendingOffer> offered;
    for (int i = 0; i < 500 && !offered; ++i) {
        offered = autoDeploy.takePendingDeployOffer();
        if (!offered)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(offered);
    assert(offered->taskId == autoId);
    assert(!offered->autoStart);
    assert(offered->inspection.canStart());
    assert(!autoDeploy.snapshot().active());
    autoDeploy.dismissDeployOffer(autoId);
    assert(!autoDeploy.takePendingDeployOffer());
    // Copy only after explicit confirmation (user accepted the prompt).
    assert(autoDeploy.start(autoId, error, false));
    for (int i = 0; i < 500 && autoDeploy.snapshot().active(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(autoDeploy.snapshot().phase == SwitchDeployPhase::Completed);
    assert(autoDeploy.receiptState(autoId) == SwitchDeployReceiptState::Valid);
    autoDeploy.shutdown();

    const std::string oneTapRoot = root + "/onetap";
    const std::string oneTapData = oneTapRoot + "/downloads/task";
    const std::string oneTapTarget = oneTapRoot + "/sd/switch";
    const std::string oneTapId = "cccccccccccccccccccccccccccccccccccccccc";
    fs::create_directories(oneTapTarget);
    writeFile(oneTapData + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(oneTapData + "/Release/switch/MyPort/data.bin", asset);
    writeFile(oneTapData + "/Release/switch/MyPort/update.nsp", package);
    writeFile(oneTapData + "/Release/README.txt", external);
    writeCompletedQueue(oneTapRoot, oneTapId, oneTapData,
                        nro.size() + asset.size() + package.size() +
                            external.size(),
                        "download", "completed");
    TaskFileManifest oneTapManifest = manifest;
    oneTapManifest.taskId = oneTapId;
    assert(saveTaskFileManifest(oneTapRoot, oneTapManifest, error));
    DownloadManager oneTapManager(oneTapRoot, false);
    SwitchDeployService oneTapDeploy(oneTapManager, oneTapRoot, oneTapTarget);
    assert(oneTapDeploy.armAutoCopy(oneTapId));
    assert(oneTapDeploy.autoCopyArmed(oneTapId));
    oneTapDeploy.scheduleDeployOfferPoll();
    std::optional<SwitchDeployService::PendingOffer> oneTapOffer;
    for (int i = 0; i < 500 && !oneTapOffer; ++i) {
        oneTapOffer = oneTapDeploy.takePendingDeployOffer();
        if (!oneTapOffer)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(oneTapOffer);
    assert(oneTapOffer->taskId == oneTapId);
    assert(oneTapOffer->autoStart);
    assert(oneTapOffer->inspection.canStart());
    assert(oneTapDeploy.snapshot().phase == SwitchDeployPhase::Preparing);
    assert(oneTapDeploy.snapshot().taskId == oneTapId);
    bool oneTapStarted = false;
    for (int i = 0; i < 500 && !oneTapStarted; ++i) {
        oneTapStarted = oneTapDeploy.start(oneTapId, error, false);
        if (!oneTapStarted)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(oneTapStarted);
    oneTapDeploy.dismissDeployOffer(oneTapId);
    const auto afterDismiss = oneTapDeploy.snapshot();
    assert(afterDismiss.active() ||
           afterDismiss.phase == SwitchDeployPhase::Completed);
    for (int i = 0; i < 500 && oneTapDeploy.snapshot().active(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(oneTapDeploy.snapshot().phase == SwitchDeployPhase::Completed);
    oneTapDeploy.shutdown();

    // Deleting the installed files must not restart the copy. A one-tap
    // auto-copy that already ran leaves a receipt; when the user removes the
    // files from /switch afterwards, the next app start must not offer or
    // auto-start the copy again — restoring them is a manual choice.
    const std::string rearmRoot = root + "/rearm";
    const std::string rearmData = rearmRoot + "/downloads/task";
    const std::string rearmTarget = rearmRoot + "/sd/switch";
    const std::string rearmId = "dddddddddddddddddddddddddddddddddddddddd";
    fs::create_directories(rearmTarget);
    writeFile(rearmData + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(rearmData + "/Release/switch/MyPort/data.bin", asset);
    writeFile(rearmData + "/Release/switch/MyPort/update.nsp", package);
    writeFile(rearmData + "/Release/README.txt", external);
    writeCompletedQueue(rearmRoot, rearmId, rearmData,
                        nro.size() + asset.size() + package.size() +
                            external.size(),
                        "install", "installed");
    TaskFileManifest rearmManifest = manifest;
    rearmManifest.taskId = rearmId;
    for (TaskFileRecord& file : rearmManifest.files)
        if (!file.package)
            file.action = TaskFileAction::Install;
    assert(saveTaskFileManifest(rearmRoot, rearmManifest, error));
    DownloadManager rearmManager(rearmRoot, false);
    SwitchDeployService rearmDeploy(rearmManager, rearmRoot, rearmTarget);
    assert(rearmDeploy.armAutoCopy(rearmId));
    rearmDeploy.scheduleDeployOfferPoll();
    std::optional<SwitchDeployService::PendingOffer> rearmOffer;
    for (int i = 0; i < 500 && !rearmOffer; ++i) {
        rearmOffer = rearmDeploy.takePendingDeployOffer();
        if (!rearmOffer)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(rearmOffer);
    assert(rearmOffer->autoStart);
    assert(rearmOffer->inspection.canStart());
    rearmDeploy.dismissDeployOffer(rearmId);
    assert(rearmDeploy.start(rearmId, error, false));
    for (int i = 0; i < 500 && rearmDeploy.snapshot().active(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(rearmDeploy.snapshot().phase == SwitchDeployPhase::Completed);
    assert(rearmDeploy.receiptState(rearmId) == SwitchDeployReceiptState::Valid);
    // The one-tap marker survives until the next offer poll, like on console.
    assert(rearmDeploy.autoCopyArmed(rearmId));
    // User deletes the installed port files from /switch.
    fs::remove_all(rearmTarget + "/MyPort");
    assert(rearmDeploy.receiptState(rearmId) ==
           SwitchDeployReceiptState::Modified);
    rearmDeploy.shutdown();
    {
        // Fresh service = fresh offer bookkeeping, as after an app restart.
        SwitchDeployService fresh(rearmManager, rearmRoot, rearmTarget);
        fresh.scheduleDeployOfferPoll();
        std::optional<SwitchDeployService::PendingOffer> rearmAgain;
        for (int i = 0; i < 500 && !rearmAgain; ++i) {
            rearmAgain = fresh.takePendingDeployOffer();
            if (!rearmAgain)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(!rearmAgain);
        assert(!fresh.autoCopyArmed(rearmId));
    }

    // ------------------------------------------------------------------
    // Receipt v2 + PortUninstallService: a port with loose files and a
    // switch.zip archive.
    const std::string portRoot = root + "/port";
    const std::string portData = portRoot + "/downloads/task";
    const std::string portTarget = portRoot + "/sd/switch";
    const std::string portId = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    fs::create_directories(portTarget);
    const std::string extra1 = "EXTRA-ONE";
    const std::string extra2 = std::string(512, 'E');
    const std::string skipInZip = "SKIP-ME";
    const std::string zipBytes = writeStoredZip({
        {"switch/MyPort/extra1.bin", extra1},
        {"switch/MyPort/sub/extra2.bin", extra2},
        {"other/skip.bin", skipInZip},
    });
    writeFile(portData + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(portData + "/Release/switch/MyPort/data.bin", asset);
    writeFile(portData + "/Release/switch.zip", zipBytes);
    writeCompletedQueue(portRoot, portId, portData,
                        nro.size() + asset.size() + zipBytes.size());
    TaskFileManifest portManifest;
    portManifest.taskId = portId;
    TaskFileRecord portNro = nroRecord;
    portManifest.files.push_back(portNro);
    TaskFileRecord portAsset = assetRecord;
    portManifest.files.push_back(portAsset);
    TaskFileRecord portZip;
    portZip.logicalPath = "Release/switch.zip";
    portZip.localPath = portZip.logicalPath;
    portZip.size = zipBytes.size();
    portManifest.files.push_back(portZip);
    assert(saveTaskFileManifest(portRoot, portManifest, error));
    DownloadManager portManager(portRoot, false);
    SwitchDeployService portDeploy(portManager, portRoot, portTarget);
    PortUninstallService portUninstall(portManager, portRoot, portTarget);
    assert(portUninstall.receiptExists(portId) == false);
    SwitchDeployInspection portInspection = portDeploy.inspect(portId);
    assert(portInspection.canStart());
    assert(portInspection.plan.files.size() == 2);
    assert(portInspection.plan.archives.size() == 1);
    assert(portInspection.plan.archives[0].extractable);
    assert(portDeploy.start(portId, error));
    for (int i = 0; i < 500 && portDeploy.snapshot().active(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(portDeploy.snapshot().phase == SwitchDeployPhase::Completed);
    assert(fs::exists(portTarget + "/MyPort/MyPort.nro"));
    assert(fs::exists(portTarget + "/MyPort/data.bin"));
    assert(fs::exists(portTarget + "/MyPort/extra1.bin"));
    assert(fs::exists(portTarget + "/MyPort/sub/extra2.bin"));
    assert(!fs::exists(portTarget + "/other/skip.bin"));
    // v2 receipt roundtrip: unpacked members are saved and verified on load.
    assert(portDeploy.receiptState(portId) == SwitchDeployReceiptState::Valid);
    assert(portUninstall.receiptExists(portId));
    fs::remove(portTarget + "/MyPort/extra1.bin");
    assert(portDeploy.receiptState(portId) == SwitchDeployReceiptState::Modified);
    writeFile(portTarget + "/MyPort/extra1.bin", extra1);
    assert(portDeploy.receiptState(portId) == SwitchDeployReceiptState::Valid);
    portDeploy.shutdown();

    // The plan drives the dialog: 2 receipt copies + 2 extracted members,
    // the task and its data are still present.
    PortUninstallPlan portPlan;
    assert(portUninstall.plan("0100000000eeee00", {portId}, portPlan));
    assert(portPlan.taskIds == std::vector<std::string>({portId}));
    assert(portPlan.switchFiles.size() == 4);
    assert(portPlan.switchBytes ==
           nro.size() + asset.size() + extra1.size() + extra2.size());
    assert(portPlan.wholeFolders.empty());
    assert(portPlan.hasTask);
    assert(portPlan.taskHasData);

    // Files outside the receipt are not touched: an unknown file inside the
    // port folder survives, the folder itself stays, empty subfolders go.
    writeFile(portTarget + "/MyPort/user-save.bin", "KEEP");
    writeFile(portTarget + "/KeepMe/keep.txt", "KEEP");
    // A regular deployed file replaced with a directory must not be treated
    // as a successful deletion. Keep the receipt and task for a safe retry.
    PortUninstallPlan blockedPlan = portPlan;
    blockedPlan.switchFiles = {"MyPort/blocked.bin"};
    fs::create_directories(portTarget + "/MyPort/blocked.bin");
    PortUninstallReport blockedReport;
    bool shortcutCalled = false;
    assert(!portUninstall.uninstallPort(blockedPlan,
        [&shortcutCalled](std::string&) { shortcutCalled = true; return true; },
        blockedReport));
    assert(!shortcutCalled);
    assert(blockedReport.filesFailed == 1);
    assert(blockedReport.error.find("blocked.bin") != std::string::npos);
    assert(blockedReport.error.find("errno=") != std::string::npos);
    assert(portUninstall.receiptExists(portId));
    assert(portManager.snapshot(portId));
    fs::remove(portTarget + "/MyPort/blocked.bin");

    PortUninstallReport portReport;
    assert(portUninstall.uninstallPort(
        portPlan,
        [](std::string&) { return true; },
        portReport));
    assert(portReport.complete());
    assert(portReport.shortcutRemoved);
    assert(portReport.filesRemoved == 4);
    assert(portReport.filesMissing == 0);
    assert(portReport.filesFailed == 0);
    assert(!fs::exists(portTarget + "/MyPort/MyPort.nro"));
    assert(!fs::exists(portTarget + "/MyPort/data.bin"));
    assert(!fs::exists(portTarget + "/MyPort/extra1.bin"));
    assert(!fs::exists(portTarget + "/MyPort/sub"));
    assert(fs::exists(portTarget + "/MyPort/user-save.bin"));
    assert(fs::exists(portTarget + "/KeepMe/keep.txt"));
    assert(!portManager.snapshot(portId));
    assert(!fs::exists(portData));
    assert(!portUninstall.receiptExists(portId));
    assert(!fs::exists(portRoot + "/deployments/" + portId + ".auto"));
    portManager.shutdown();

    // ------------------------------------------------------------------
    // v1 receipt with the archive still in the task data: the unpacked list
    // is rebuilt from the archive headers.
    const std::string v1Root = root + "/v1";
    const std::string v1Data = v1Root + "/downloads/task";
    const std::string v1Target = v1Root + "/sd/switch";
    const std::string v1Id = "ffffffffffffffffffffffffffffffffffffffff";
    fs::create_directories(v1Target);
    writeFile(v1Data + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(v1Data + "/Release/switch/MyPort/data.bin", asset);
    writeFile(v1Data + "/Release/switch.zip", zipBytes);
    writeCompletedQueue(v1Root, v1Id, v1Data,
                        nro.size() + asset.size() + zipBytes.size());
    TaskFileManifest v1Manifest = portManifest;
    v1Manifest.taskId = v1Id;
    assert(saveTaskFileManifest(v1Root, v1Manifest, error));
    writeV1Receipt(v1Root, v1Id,
                   {{"MyPort/MyPort.nro", nro.size()},
                    {"MyPort/data.bin", asset.size()}});
    // Simulate the deployment the receipt describes.
    writeFile(v1Target + "/MyPort/MyPort.nro", nro);
    writeFile(v1Target + "/MyPort/data.bin", asset);
    writeFile(v1Target + "/MyPort/extra1.bin", extra1);
    writeFile(v1Target + "/MyPort/sub/extra2.bin", extra2);
    DownloadManager v1Manager(v1Root, false);
    PortUninstallService v1Uninstall(v1Manager, v1Root, v1Target);
    assert(v1Uninstall.receiptExists(v1Id));
    PortUninstallPlan v1Plan;
    assert(v1Uninstall.plan("0100000000ffff00", {v1Id}, v1Plan));
    assert(v1Plan.wholeFolders.empty());
    assert(v1Plan.switchFiles.size() == 4);
    assert(v1Plan.switchBytes ==
           nro.size() + asset.size() + extra1.size() + extra2.size());
    assert(v1Uninstall.uninstallPort(
        v1Plan, [](std::string&) { return true; }, portReport));
    assert(portReport.complete());
    assert(!fs::exists(v1Target + "/MyPort"));
    assert(!v1Manager.snapshot(v1Id));
    assert(!v1Uninstall.receiptExists(v1Id));
    v1Manager.shutdown();

    // ------------------------------------------------------------------
    // Old v1 receipt + the archive deleted from the task data: the exact
    // unpacked list is unknowable, so the plan switches to removing the
    // receipt's top-level folders entirely.
    const std::string goneRoot = root + "/v1-gone";
    const std::string goneData = goneRoot + "/downloads/task";
    const std::string goneTarget = goneRoot + "/sd/switch";
    const std::string goneId = "abababababababababababababababababababab";
    fs::create_directories(goneTarget);
    writeFile(goneData + "/Release/switch/MyPort/MyPort.nro", nro);
    writeFile(goneData + "/Release/switch/MyPort/data.bin", asset);
    // No switch.zip: it was deleted from the task data after the copy.
    writeCompletedQueue(goneRoot, goneId, goneData,
                        nro.size() + asset.size());
    TaskFileManifest goneManifest;
    goneManifest.taskId = goneId;
    TaskFileRecord goneNro = nroRecord;
    goneManifest.files.push_back(goneNro);
    TaskFileRecord goneAsset = assetRecord;
    goneManifest.files.push_back(goneAsset);
    TaskFileRecord goneZip;
    goneZip.logicalPath = "Release/switch.zip";
    goneZip.localPath = goneZip.logicalPath;
    goneZip.size = zipBytes.size();
    goneManifest.files.push_back(goneZip);
    assert(saveTaskFileManifest(goneRoot, goneManifest, error));
    writeV1Receipt(goneRoot, goneId,
                   {{"MyPort/MyPort.nro", nro.size()},
                    {"MyPort/data.bin", asset.size()}});
    // The deployed state has files the receipt cannot know about.
    writeFile(goneTarget + "/MyPort/MyPort.nro", nro);
    writeFile(goneTarget + "/MyPort/data.bin", asset);
    writeFile(goneTarget + "/MyPort/mystery.dat", "MYSTERY");
    writeFile(goneTarget + "/KeepMe/keep.txt", "KEEP");
    DownloadManager goneManager(goneRoot, false);
    PortUninstallService goneUninstall(goneManager, goneRoot, goneTarget);
    PortUninstallPlan gonePlan;
    assert(goneUninstall.plan("0100000000abab00", {goneId}, gonePlan));
    assert(gonePlan.wholeFolders ==
           std::vector<std::string>({"MyPort"}));
    assert(gonePlan.switchFiles.empty());
    assert(gonePlan.hasTask);
    // A failing shortcut keeps the receipt: repeating the removal is safe.
    assert(!goneUninstall.uninstallPort(
        gonePlan, [](std::string& error) {
            error = "ns delete failed";
            return false;
        },
        portReport));
    assert(!portReport.complete());
    assert(!portReport.shortcutRemoved);
    assert(fs::exists(goneRoot + "/deployments/" + goneId + ".bencode"));
    assert(!fs::exists(goneTarget + "/MyPort"));
    assert(!goneManager.snapshot(goneId));
    // Second pass: files and task are already gone, shortcut now succeeds —
    // the receipt is dropped only after the full success.
    assert(goneUninstall.plan("0100000000abab00", {goneId}, gonePlan));
    assert(gonePlan.wholeFolders ==
           std::vector<std::string>({"MyPort"}));
    assert(goneUninstall.uninstallPort(
        gonePlan, [](std::string&) { return true; }, portReport));
    assert(portReport.complete());
    assert(fs::exists(goneTarget + "/KeepMe/keep.txt"));
    assert(!goneUninstall.receiptExists(goneId));
    goneManager.shutdown();

    // ------------------------------------------------------------------
    // Receipt v3: the deploy records the bracketed title id of the forwarder
    // package, so Uninstall links the title to its receipt without the
    // metadata index (which covers retail releases only — the very reason a
    // port uninstall used to fall back to a plain shortcut removal).
    const std::string titledRoot = root + "/titled";
    const std::string titledData = titledRoot + "/downloads/task";
    const std::string titledTarget = titledRoot + "/sd/switch";
    const std::string titledId = "f99434b99c431b6229609c2f5755e5d1e5b890ab";
    fs::create_directories(titledTarget);
    writeFile(titledData + "/Release/switch/MyPort/MyPort.nro", nro);
    writeCompletedQueue(titledRoot, titledId, titledData, nro.size());
    TaskFileManifest titledManifest;
    titledManifest.taskId = titledId;
    TaskFileRecord titledNro;
    titledNro.logicalPath = "Release/switch/MyPort/MyPort.nro";
    titledNro.localPath = titledNro.logicalPath;
    titledNro.size = nro.size();
    titledManifest.files.push_back(titledNro);
    TaskFileRecord titledForwarder;
    titledForwarder.logicalPath =
        "Subway Surfers (port) [01d2c0b236000000].nsp";
    titledForwarder.localPath = titledForwarder.logicalPath;
    titledForwarder.size = 2048;
    titledForwarder.package = true;
    titledForwarder.action = TaskFileAction::Install;
    titledManifest.files.push_back(titledForwarder);
    assert(saveTaskFileManifest(titledRoot, titledManifest, error));
    DownloadManager titledManager(titledRoot, false);
    SwitchDeployService titledDeploy(titledManager, titledRoot, titledTarget);
    PortUninstallService titledUninstall(titledManager, titledRoot,
                                         titledTarget);
    SwitchDeployInspection titledInspection = titledDeploy.inspect(titledId);
    assert(titledInspection.canStart());
    assert(titledDeploy.start(titledId, error));
    for (int i = 0; i < 500 && titledDeploy.snapshot().active(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(titledDeploy.snapshot().phase == SwitchDeployPhase::Completed);
    // Completed is published before the worker releases its task lease.
    titledDeploy.shutdown();
    assert(titledDeploy.receiptState(titledId) ==
           SwitchDeployReceiptState::Valid);
    // The receipt carries the title: the plan matches with no metadata
    // hashes, and a different title id does not match.
    PortUninstallPlan titledPlan;
    assert(titledUninstall.plan("01d2c0b236000000", {}, titledPlan));
    assert(titledPlan.taskIds == std::vector<std::string>({titledId}));
    assert(titledPlan.switchFiles.size() == 1);
    PortUninstallPlan otherPlan;
    assert(!titledUninstall.plan("0100000000000000", {}, otherPlan));
    // A full removal through the title-linked plan cleans everything.
    PortUninstallReport titledReport;
    assert(titledUninstall.uninstallPort(
        titledPlan, [](std::string&) { return true; }, titledReport));
    assert(titledReport.complete());
    assert(!fs::exists(titledTarget + "/MyPort"));
    assert(!titledManager.snapshot(titledId));
    assert(!titledUninstall.receiptExists(titledId));
    titledDeploy.shutdown();
    titledManager.shutdown();

    // ------------------------------------------------------------------
    // Receipts written before titles were recorded (v2): the link title →
    // task is recovered from the bracketed id in the forwarder package name
    // inside the task manifest — the exact shape of a deployed port on
    // builds before this fix.
    const std::string legacyRoot = root + "/legacy";
    const std::string legacyData = legacyRoot + "/downloads/task";
    const std::string legacyTarget = legacyRoot + "/sd/switch";
    const std::string legacyId = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    fs::create_directories(legacyTarget);
    writeFile(legacyTarget + "/MyPort/MyPort.nro", nro);
    writeCompletedQueue(legacyRoot, legacyId, legacyData, nro.size());
    TaskFileManifest legacyManifest;
    legacyManifest.taskId = legacyId;
    TaskFileRecord legacyNro;
    legacyNro.logicalPath = "Release/switch/MyPort/MyPort.nro";
    legacyNro.localPath = legacyNro.logicalPath;
    legacyNro.size = nro.size();
    legacyManifest.files.push_back(legacyNro);
    TaskFileRecord legacyForwarder;
    legacyForwarder.logicalPath =
        "Subway Surfers (port) [01d2c0b236000000].nsp";
    legacyForwarder.localPath = legacyForwarder.logicalPath;
    legacyForwarder.size = 2048;
    legacyForwarder.package = true;
    legacyForwarder.action = TaskFileAction::Install;
    legacyManifest.files.push_back(legacyForwarder);
    assert(saveTaskFileManifest(legacyRoot, legacyManifest, error));
    writeV2Receipt(legacyRoot, legacyId,
                   {{"MyPort/MyPort.nro", nro.size()}},
                   {"MyPort/MyPort.nro"});
    DownloadManager legacyManager(legacyRoot, false);
    PortUninstallService legacyUninstall(legacyManager, legacyRoot,
                                         legacyTarget);
    // Matched with no metadata hashes: the forwarder name carries the id.
    PortUninstallPlan legacyPlan;
    assert(legacyUninstall.plan("01D2C0B236000000", {}, legacyPlan));
    assert(legacyPlan.taskIds == std::vector<std::string>({legacyId}));
    assert(legacyPlan.switchFiles.size() == 1);
    // A different title id does not match.
    assert(!legacyUninstall.plan("0100000000000000", {}, legacyPlan));
    legacyManager.shutdown();

    {
        const std::string remapRoot = root + "-remap";
        const std::string remapTarget = remapRoot + "/sd/switch";
        const std::string remapData = remapRoot + "/downloads/remap-task";
        fs::remove_all(remapRoot);
        fs::create_directories(remapTarget);
        const std::string remapNro = nroBytes();
        writeFile(remapData + "/_files/000001_MyPort.nro", remapNro);
        TaskFileInventory remapInventory;
        remapInventory.taskId = "remap-task-id";
        remapInventory.rootPath = remapData;
        remapInventory.settled = true;
        remapInventory.completeManifest = true;
        TaskFileInfo remapFile;
        remapFile.logicalPath =
            "VeryLongReleaseName/switch/MyPort/MyPort.nro";
        remapFile.localPath = "_files/000001_MyPort.nro";
        remapFile.absolutePath = remapData + "/_files/000001_MyPort.nro";
        remapFile.size = remapNro.size();
        remapFile.action = TaskFileAction::Download;
        remapFile.state = TaskFileState::Present;
        remapInventory.files.push_back(std::move(remapFile));
        SwitchDeployInspection remapInspection =
            inspectSwitchDeploy(std::move(remapInventory), remapTarget);
        assert(remapInspection.canStart());
        assert(remapInspection.plan.files.size() == 1);
        assert(remapInspection.plan.files[0].destinationRelativePath ==
               "MyPort/MyPort.nro");
        fs::remove_all(remapRoot);
    }

    {
        const std::string cosmoRoot = root + "-cosmo";
        const std::string cosmoTarget = cosmoRoot + "/sd/switch";
        const std::string cosmoData = cosmoRoot + "/downloads/lain";
        fs::remove_all(cosmoRoot);
        fs::create_directories(cosmoTarget);
        const std::string cosmoNro = nroBytes();
        writeFile(cosmoData + "/_files/000001_LainNX.nro", cosmoNro);
        TaskFileInventory cosmoInventory;
        cosmoInventory.taskId = "lain-cosmo";
        cosmoInventory.rootPath = cosmoData;
        cosmoInventory.settled = true;
        cosmoInventory.completeManifest = true;
        TaskFileInfo ghost;
        ghost.logicalPath =
            "Lain [NSP]/switch/LainNX/.cosmo";
        ghost.localPath = "_files/000000_.cosmo";
        ghost.absolutePath = cosmoData + "/_files/000000_.cosmo";
        ghost.size = 0;
        ghost.action = TaskFileAction::Download;
        ghost.state = TaskFileState::Present;
        cosmoInventory.files.push_back(std::move(ghost));
        TaskFileInfo nro;
        nro.logicalPath = "Lain [NSP]/switch/LainNX/LainNX.nro";
        nro.localPath = "_files/000001_LainNX.nro";
        nro.absolutePath = cosmoData + "/_files/000001_LainNX.nro";
        nro.size = cosmoNro.size();
        nro.action = TaskFileAction::Download;
        nro.state = TaskFileState::Present;
        cosmoInventory.files.push_back(std::move(nro));
        SwitchDeployInspection cosmoInspection =
            inspectSwitchDeploy(std::move(cosmoInventory), cosmoTarget);
        assert(cosmoInspection.canStart());
        assert(cosmoInspection.plan.files.size() == 1);
        assert(cosmoInspection.plan.ignoredFiles == 1);
        assert(cosmoInspection.plan.files[0].destinationRelativePath ==
               "LainNX/LainNX.nro");
        fs::remove_all(cosmoRoot);
    }

    {
        const std::string bonusArchive = data + "/bonus.zip";
        writeFile(bonusArchive, "not a port archive");
        TaskFileInventory archiveInventory;
        archiveInventory.taskId = "archive-without-port";
        archiveInventory.rootPath = data;
        archiveInventory.settled = true;
        archiveInventory.completeManifest = true;
        addPresent(archiveInventory, "bonus.zip", bonusArchive,
                   fs::file_size(bonusArchive));
        SwitchDeployInspection archiveInspection =
            inspectSwitchDeploy(std::move(archiveInventory), target);
        assert(archiveInspection.problem == SwitchDeployProblem::NotAPort);
    }

    {
        const std::string rusPath = data + "/rusifikator.zip";
        const std::string loc = "RU";
        writeFile(rusPath,
                  writeStoredZip(
                      {{"atmosphere/contents/0100B00B51230000/romfs/loc.txt",
                        loc}}));
        TaskFileInventory rusInventory;
        rusInventory.taskId = "nsp-plus-rusifikator";
        rusInventory.rootPath = data;
        rusInventory.settled = true;
        rusInventory.completeManifest = true;
        TaskFileInfo nsp;
        nsp.logicalPath = "game.nsp";
        nsp.size = 4096;
        nsp.package = true;
        nsp.action = TaskFileAction::Install;
        nsp.state = TaskFileState::Installed;
        rusInventory.files.push_back(std::move(nsp));
        addPresent(rusInventory, "rusifikator.zip", rusPath,
                   fs::file_size(rusPath));
        SwitchDeployInspection rusInspection =
            inspectSwitchDeploy(std::move(rusInventory), target);
        assert(rusInspection.canStart());
        assert(rusInspection.plan.layeredFs);
        assert(rusInspection.plan.archives.size() == 1);
        assert(rusInspection.plan.archives[0].extractable);
        assert(!rusInspection.plan.layeredTitleIds.empty());
        std::atomic<bool> cancelled{false};
        std::string extractError;
        const std::string sdRoot = root + "/sd";
        assert(extractPortArchive(rusPath, target, sdRoot, cancelled, nullptr,
                                  nullptr, extractError));
        assert(extractError.empty());
        {
            std::ifstream in(sdRoot + "/atmosphere/contents/"
                                      "0100B00B51230000/romfs/loc.txt",
                             std::ios::binary);
            const std::string got((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
            assert(got == loc);
        }
        assert(rusInspection.plan.archives[0].kind ==
               PortArchiveKind::LayeredFs);
        assert(rusInspection.plan.archives[0].layeredFiles == 1);
        assert(rusInspection.plan.archives[0].switchFiles == 0);
    }

    {
        const std::string flatRoot = root + "-flat-nro";
        const std::string flatTarget = flatRoot + "/sd/switch";
        const std::string flatData = flatRoot + "/downloads/flat";
        fs::remove_all(flatRoot);
        fs::create_directories(flatTarget);
        const std::string flatNro = nroBytes();
        writeFile(flatData + "/Game.nro", flatNro);
        writeFile(flatData + "/data/x.bin", "DATA");
        writeFile(flatData + "/readme.txt", "HI");
        TaskFileInventory flatInventory;
        flatInventory.taskId = "flat-nro-data";
        flatInventory.rootPath = flatData;
        flatInventory.settled = true;
        flatInventory.completeManifest = true;
        addPresent(flatInventory, "Game.nro", flatData + "/Game.nro",
                   flatNro.size());
        addPresent(flatInventory, "data/x.bin", flatData + "/data/x.bin", 4);
        addPresent(flatInventory, "readme.txt", flatData + "/readme.txt", 2);
        SwitchDeployInspection flatInspection =
            inspectSwitchDeploy(std::move(flatInventory), flatTarget);
        assert(flatInspection.canStart());
        assert(flatInspection.plan.files.size() == 3);
        bool sawNro = false;
        bool sawData = false;
        bool sawReadme = false;
        for (const SwitchDeployEntry& entry : flatInspection.plan.files) {
            if (entry.destinationRelativePath == "Game.nro")
                sawNro = true;
            if (entry.destinationRelativePath == "data/x.bin")
                sawData = true;
            if (entry.destinationRelativePath == "readme.txt")
                sawReadme = true;
        }
        assert(sawNro && sawData && sawReadme);
        fs::remove_all(flatRoot);
    }

    {
        const std::string mixedPath = data + "/mixed-port.zip";
        const std::string mixedNro = nroBytes();
        const std::string mixedLoc = "RU-MIX";
        writeFile(mixedPath,
                  writeStoredZip(
                      {{"Game.nro", mixedNro},
                       {"data/x.bin", "DATA"},
                       {"atmosphere/contents/0100B00B51230000/romfs/loc.txt",
                        mixedLoc}}));
        TaskFileInventory mixedInventory;
        mixedInventory.taskId = "mixed-nro-layeredfs-zip";
        mixedInventory.rootPath = data;
        mixedInventory.settled = true;
        mixedInventory.completeManifest = true;
        addPresent(mixedInventory, "mixed-port.zip", mixedPath,
                   fs::file_size(mixedPath));
        const std::string mixedSd = root + "/sd-mixed";
        const std::string mixedSwitch = mixedSd + "/switch";
        fs::create_directories(mixedSwitch);
        SwitchDeployInspection mixedInspection =
            inspectSwitchDeploy(std::move(mixedInventory), mixedSwitch);
        assert(mixedInspection.canStart());
        assert(mixedInspection.plan.archives.size() == 1);
        assert(mixedInspection.plan.archives[0].extractable);
        assert(mixedInspection.plan.archives[0].kind ==
               PortArchiveKind::Mixed);
        assert(mixedInspection.plan.archives[0].switchFiles == 2);
        assert(mixedInspection.plan.archives[0].layeredFiles == 1);
        assert(mixedInspection.plan.layeredFs);
        std::atomic<bool> mixedCancelled{false};
        std::string mixedError;
        assert(extractPortArchive(mixedPath, mixedSwitch, mixedSd,
                                  mixedCancelled, nullptr, nullptr,
                                  mixedError));
        assert(mixedError.empty());
        assert(fs::exists(mixedSwitch + "/Game.nro"));
        assert(fs::exists(mixedSwitch + "/data/x.bin"));
        assert(!fs::exists(mixedSwitch + "/atmosphere"));
        {
            std::ifstream in(mixedSd + "/atmosphere/contents/"
                                       "0100B00B51230000/romfs/loc.txt",
                             std::ios::binary);
            const std::string got((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
            assert(got == mixedLoc);
        }
    }

    {
        TaskFileInventory nszInventory;
        nszInventory.taskId = "nsz-only";
        nszInventory.rootPath = data;
        nszInventory.settled = true;
        nszInventory.completeManifest = true;
        TaskFileInfo nszFile;
        nszFile.logicalPath = "Plants_vs_Zombies.nsz";
        nszFile.localPath = "_files/000000_Plants_vs_Zombies.nsz";
        nszFile.absolutePath = data + "/_files/000000_Plants_vs_Zombies.nsz";
        nszFile.size = 1024;
        nszFile.package = true;
        nszFile.action = TaskFileAction::Download;
        nszFile.state = TaskFileState::Present;
        nszInventory.files.push_back(std::move(nszFile));
        SwitchDeployInspection nszInspection =
            inspectSwitchDeploy(std::move(nszInventory), target);
        assert(nszInspection.problem == SwitchDeployProblem::NotAPort);
    }

    {
        TaskFileInventory mixedInventory;
        mixedInventory.taskId = "nsp-plus-data";
        mixedInventory.rootPath = data;
        mixedInventory.settled = true;
        mixedInventory.completeManifest = true;
        TaskFileInfo nspFile;
        nspFile.logicalPath = "Laingame.nsp";
        nspFile.localPath = "_files/000000_Laingame.nsp";
        nspFile.size = 4096;
        nspFile.package = true;
        nspFile.action = TaskFileAction::Install;
        nspFile.state = TaskFileState::Installed;
        mixedInventory.files.push_back(std::move(nspFile));
        TaskFileInfo dataFile;
        dataFile.logicalPath = "roms/LAIN.BIN";
        dataFile.localPath = "_files/000001_LAIN.BIN";
        dataFile.size = 1024;
        dataFile.action = TaskFileAction::Download;
        dataFile.state = TaskFileState::Present;
        mixedInventory.files.push_back(std::move(dataFile));
        SwitchDeployInspection mixedInspection =
            inspectSwitchDeploy(std::move(mixedInventory), target);
        assert(mixedInspection.problem == SwitchDeployProblem::LayoutNotFound);
    }

    // A main archive plus an optional Russian alternative is not a split
    // archive. Original-port mode uses the main payload; retail/default mode
    // retains its strict collision checks. Standalone alternatives still work.
    {
        const std::string choiceData = root + "/archive-choice/data";
        const std::string choiceTarget = root + "/archive-choice/sd/switch";
        fs::create_directories(choiceData);
        fs::create_directories(choiceTarget);
        const auto mainZip = writeStoredZip({{"switch/nfsu2x/nfsu2x.nro", nroBytes()},
                                            {"switch/nfsu2x/game/streamed.dat", "original-data"}});
        const auto rusZip = writeStoredZip({{"switch/nfsu2x/nfsu2x.nro", nroBytes()},
                                           {"switch/nfsu2x/game/streamed.dat", "russian-data"}});
        writeFile(choiceData + "/main.zip", mainZip);
        writeFile(choiceData + "/rus.zip", rusZip);
        TaskFileInventory choice;
        choice.taskId = "archive-choice"; choice.rootPath = choiceData;
        choice.settled = choice.completeManifest = true;
        addPresent(choice, "Release/switch.zip", choiceData + "/main.zip", mainZip.size());
        addPresent(choice, "Release/Switch_RussMod.zip", choiceData + "/rus.zip", rusZip.size());
        const auto strict = inspectSwitchDeploy(choice, choiceTarget);
        assert(strict.problem == SwitchDeployProblem::UnsafePath);
        const auto original = inspectSwitchDeploy(choice, choiceTarget, false, true);
        assert(original.canStart() && original.plan.archives.size() == 1);
        assert(original.plan.archives[0].sourceRelativePath == "Release/switch.zip");
        std::atomic<bool> cancel{false}; std::string choiceError;
        assert(extractPortArchive(original.plan.archives[0].sourcePath, choiceTarget, cancel, nullptr, nullptr, choiceError));
        std::ifstream originalData(choiceTarget + "/nfsu2x/game/streamed.dat", std::ios::binary);
        assert(std::string(std::istreambuf_iterator<char>(originalData), {}) == "original-data");
        const auto otherTarget = root + "/archive-choice/standalone/switch";
        fs::create_directories(otherTarget);
        choice.files[0].action = TaskFileAction::Skip;
        const auto standalone = inspectSwitchDeploy(choice, otherTarget, false, true);
        assert(standalone.canStart() && standalone.plan.archives.size() == 1);
        assert(standalone.plan.archives[0].sourceRelativePath == "Release/Switch_RussMod.zip");
        assert(portArchiveChoiceKey("Other/switch_russmod.7z", true) !=
               portArchiveChoiceKey("Release/switch.7z", false));
        assert(portArchiveChoiceKey("Release/switch_extra.7z", true).empty());
    }

    // Unified port transaction: packages are downloaded to disk, payload is
    {
        const auto manualData = root + "/manual-layout/data";
        const auto manualSd = root + "/manual-layout/sd";
        const auto manualSwitch = manualSd + "/switch";
        fs::create_directories(manualData); fs::create_directories(manualSwitch);
        const auto zip = writeStoredZip({{"data/nested/asset.bin", "ASSET"}});
        writeFile(manualData + "/assets.zip", zip);
        writeFile(manualData + "/settings.ini", "CFG");
        TaskFileInventory inv;
        inv.taskId = "manual-layout"; inv.rootPath = manualData;
        inv.settled = inv.completeManifest = true;
        addPresent(inv, "Extras/assets.zip", manualData + "/assets.zip", zip.size());
        addPresent(inv, "Other/settings.ini", manualData + "/settings.ini", 3);
        PortLayoutRules rules{{"Extras/assets.zip", {true, "/switch/custom"}},
                              {"Other/settings.ini", {true, "/ports/config"}}};
        const auto automatic = inspectSwitchDeploy(inv, manualSwitch, false, true);
        assert(!automatic.canStart());
        const auto plan = inspectSwitchDeploy(inv, manualSwitch, false, true, rules);
        assert(plan.canStart() && plan.plan.archives.size() == 1 && plan.plan.files.size() == 1);
        assert(plan.plan.archives[0].destinationRelativePaths[0] == "custom/data/nested/asset.bin");
        assert(plan.plan.files[0].destinationPath == manualSd + "/ports/config/settings.ini");
        assert(plan.plan.files[0].target == SwitchDeployTarget::SdRoot);
        PortArchiveProbe preview;
        assert(probePortArchive(manualData + "/assets.zip", preview, "/switch/custom"));
        assert(preview.sourceFiles[0] == "data/nested/asset.bin");
        assert(preview.files[0] == "custom/data/nested/asset.bin");
        std::atomic<bool> cancelled{false}; std::string error;
        assert(extractPortArchive(manualData + "/assets.zip", manualSwitch, manualSd,
            cancelled, nullptr, nullptr, error, {}, "/switch/custom"));
        std::ifstream bytes(manualSwitch + "/custom/data/nested/asset.bin");
        assert(std::string(std::istreambuf_iterator<char>(bytes), {}) == "ASSET");
        rules["Extras/assets.zip"].enabled = false;
        const auto onlyLoose = inspectSwitchDeploy(inv, manualSwitch, false, true, rules);
        assert(onlyLoose.canStart() && onlyLoose.plan.archives.empty() && onlyLoose.plan.files.size() == 1);
        PortLayoutRules conflictRules{{"Extras/assets.zip", {true, "/ports/existing"}},
                                      {"Other/settings.ini", {false, ""}}};
        writeFile(manualSd + "/ports/existing/data/nested/asset.bin", "KEEP-ME");
        const auto existing = inspectSwitchDeploy(inv, manualSwitch, false, true, conflictRules);
        assert(existing.problem == SwitchDeployProblem::Conflict);
        std::ifstream kept(manualSd + "/ports/existing/data/nested/asset.bin");
        assert(std::string(std::istreambuf_iterator<char>(kept), {}) == "KEEP-ME");
        for (const auto& collision : {
            writeStoredZip({{"data", "FILE"}, {"data/child.bin", "CHILD"}}),
            writeStoredZip({{"Data/a.bin", "A"}, {"data/b.bin", "B"}})}) {
            writeFile(manualData + "/collision.zip", collision);
            auto collisionInventory = inv;
            collisionInventory.files[0].absolutePath = manualData + "/collision.zip";
            collisionInventory.files[0].size = collision.size();
            conflictRules["Extras/assets.zip"].directory = "/switch/collision";
            assert(inspectSwitchDeploy(collisionInventory, manualSwitch, false, true, conflictRules).problem == SwitchDeployProblem::UnsafePath);
        }
        for (const auto& bad : {"/../outside", "/switch/PIPENSX/cache", "sdmc:/switch/foo", "/a\\b"}) {
            rules["Other/settings.ini"].directory = bad;
            assert(!inspectSwitchDeploy(inv, manualSwitch, false, true, rules).canStart());
        }
        const auto unsafeZip = writeStoredZip({{"../escape.bin", "NO"}});
        writeFile(manualData + "/unsafe.zip", unsafeZip);
        assert(!probePortArchive(manualData + "/unsafe.zip", preview, "/switch/custom"));
        assert(!fs::exists(manualSd + "/escape.bin"));
        // The panel's saved layout survives reconstruction and prevents auto-copy.
        const auto app = root + "/manual-service";
        const std::string id = "abcdefabcdefabcdefabcdefabcdefabcdefabcd";
        fs::create_directories(app);
        const auto serviceData = app + "/downloads/" + id;
        fs::create_directories(serviceData);
        writeFile(serviceData + "/assets.zip", zip);
        writeFile(serviceData + "/settings.ini", "CFG");
        writeCompletedQueue(app, id, serviceData, zip.size() + 3, "port", "completed", 0, 0);
        TaskFileManifest manifest; manifest.taskId = id;
        TaskFileRecord archiveRecord;
        archiveRecord.logicalPath = "Extras/assets.zip"; archiveRecord.localPath = "assets.zip";
        archiveRecord.size = zip.size(); manifest.files.push_back(archiveRecord);
        TaskFileRecord looseRecord;
        looseRecord.logicalPath = "Other/settings.ini"; looseRecord.localPath = "settings.ini";
        looseRecord.size = 3; manifest.files.push_back(looseRecord);
        assert(saveTaskFileManifest(app, manifest, error));
        DownloadManager manager(app, false);
        const std::string payload = R"({"files":[{"source":"Extras/assets.zip","enabled":true,"directory":"/ports/newplace"},{"source":"Other/settings.ini","enabled":false,"directory":""}]})";
        std::string reply;
        // A completed port, including an old auto-copy marker, must not copy
        // anything or install packages until every choice is saved in the panel.
        for (int restart = 0; restart < 2; ++restart) {
            SwitchDeployService waiting(manager, app, manualSwitch);
            assert(waiting.armAutoCopy(id));
            assert(!waiting.start(id, error));
            assert(!waiting.start(id, error, true, true)); // No bypass without saved rules.
            waiting.scheduleDeployOfferPoll();
            waiting.shutdown(); // Joins the poll before checking its outcome.
            assert(!waiting.takePendingDeployOffer());
            assert(!fs::exists(manualSd + "/ports/newplace/data/nested/asset.bin"));
            assert(manager.snapshot(id)->status == DownloadStatus::Completed);
        }
        {
            SwitchDeployService service(manager, app, manualSwitch);
            assert(service.remotePortRequest("get", id, "", reply, error));
            auto state = nlohmann::json::parse(reply);
            assert(state["reviewRequired"] == true && state["canStart"] == false);
            assert(!service.remotePortRequest("start", id, "{}", reply, error));
            const auto partial = R"({"files":[{"source":"Extras/assets.zip","enabled":true,"directory":"/ports/newplace"}]})";
            assert(!service.remotePortRequest("save", id, partial, reply, error));
            assert(!fs::exists(app + "/port-layout-" + id + ".json"));
            // A partial layout from an older release also needs a new review.
            writeFile(app + "/port-layout-" + id + ".json",
                R"({"version":1,"files":[{"source":"Extras/assets.zip","enabled":true,"directory":"/ports/newplace"}]})");
            assert(service.remotePortRequest("get", id, "", reply, error));
            state = nlohmann::json::parse(reply);
            assert(state["reviewRequired"] == true && state["canStart"] == false);
            assert(!service.remotePortRequest("start", id, "{}", reply, error));
            fs::remove(app + "/port-layout-" + id + ".json");
            assert(service.remotePortRequest("preview", id, payload, reply, error));
            assert(reply.find("/ports/newplace/data/nested/asset.bin") != std::string::npos);
            assert(!fs::exists(app + "/port-layout-" + id + ".json"));
            assert(service.remotePortRequest("save", id, payload, reply, error));
            state = nlohmann::json::parse(reply);
            assert(state["reviewRequired"] == false && state["canStart"] == true);
            assert(fs::exists(app + "/port-layout-" + id + ".json"));
            assert(!service.start(id, error)); // Requires deliberate panel start.
            assert(service.remotePortRequest("folders", "", R"({"path":"/"})", reply, error));
            assert(reply.find("\"path\":\"/\"") != std::string::npos);
            assert(reply.find("\"/switch\"") != std::string::npos);
            assert(reply.find("\"/ports\"") != std::string::npos);
            assert(service.remotePortRequest("folders", "", R"({"path":"/switch"})", reply, error));
            assert(reply.find("/switch/custom") != std::string::npos);
            assert(service.remotePortRequest("folders", "", R"({"path":"/switch/custom"})", reply, error));
            assert(reply.find("\"path\":\"/switch/custom\"") != std::string::npos);
            fs::create_directory_symlink(root, manualSd + "/switch/outside-link");
            assert(!service.remotePortRequest("folders", "", R"({"path":"/switch/outside-link"})", reply, error));
            assert(!service.remotePortRequest("folders", "", R"({"path":"/../outside"})", reply, error));
        }
        {
            SwitchDeployService restored(manager, app, manualSwitch);
            assert(restored.inspect(id).canStart());
            assert(restored.remotePortRequest("start", id, "{}", reply, error));
            for (int i = 0; i < 500 && restored.snapshot().active(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            assert(restored.snapshot().phase == SwitchDeployPhase::Completed);
            assert(fs::exists(manualSd + "/ports/newplace/data/nested/asset.bin"));
            assert(restored.receiptState(id) == SwitchDeployReceiptState::Valid);
            assert(!fs::exists(manualSd + "/ports/config/settings.ini"));
            assert(!restored.remotePortRequest("save", id, payload, reply, error));
            writeFile(manualSd + "/ports/newplace/data/nested/asset.bin", "CHANGED");
            assert(restored.receiptState(id) == SwitchDeployReceiptState::Modified);
        }
        manager.shutdown();
        const auto nativeApp = root + "/manual-native-guard";
        fs::create_directories(nativeApp);
        const auto nativeData = nativeApp + "/downloads/" + id;
        fs::create_directories(nativeData);
        writeCompletedQueue(nativeApp, id, nativeData, zip.size() + 3, "install", "completed", 0, 0);
        DownloadManager nativeManager(nativeApp, false);
        SwitchDeployService nativeService(nativeManager, nativeApp, manualSwitch);
        assert(!nativeService.remotePortRequest("get", id, "", reply, error));
        assert(!nativeService.remotePortRequest("save", id, payload, reply, error));
        assert(!fs::exists(nativeApp + "/port-layout-" + id + ".json"));
        nativeManager.shutdown();
    }

    // Unified port transaction: packages are downloaded to disk, payload is
    // committed first, and only then is the local NSP fed to the installer.
    {
        const std::string txRoot = root + "/transaction";
        const std::string txData = txRoot + "/downloads/task";
        const std::string txTarget = txRoot + "/sd/switch";
        const std::string txId =
            "1234512345123451234512345123451234512345";
        fs::create_directories(txTarget);
        const std::string txNro = nroBytes();
        const std::string txPackage = makeTestNsp(std::string(4096, 'N'));
        const std::string badPackage(txPackage.size(), 'X');
        const std::string txNroPath =
            "Release/Homebrew (1.0.1)/switch/smwr_nx/smwr.nro";
        writeFile(txData + "/" + txNroPath, txNro);
        writeFile(txData + "/Release/Forwarder.nsp", badPackage);
        const std::string txArchive = writeStoredZip({
            {"switch/smwr_nx/smwr.nro", "old bundled NRO"},
            {"switch/smwr_nx/data/required.bin", "required-assets"},
        });
        writeFile(txData + "/Release/switch.zip", txArchive);
        const std::string txSibling = "shared-data";
        const std::string txSiblingPath = "Release/Homebrew (1.0.1)/switch/shared/data.bin";
        writeFile(txData + "/" + txSiblingPath, txSibling);
        const std::string txAssetZip = writeStoredZip({{"textures/image.bin", "packed-textures"}});
        const std::string txAssetPath = "Release/Homebrew (1.0.1)/switch/smwr_nx/data/textures.zip";
        writeFile(txData + "/" + txAssetPath, txAssetZip);
        writeCompletedQueue(txRoot, txId, txData,
                            txNro.size() + txPackage.size() + txArchive.size() +
                                txSibling.size() + txAssetZip.size(),
                            "port", "completed", 1, 0);
        TaskFileManifest txManifest;
        txManifest.taskId = txId;
        TaskFileRecord txNroFile;
        txNroFile.logicalPath = txNroPath;
        txNroFile.localPath = txNroFile.logicalPath;
        txNroFile.size = txNro.size();
        txManifest.files.push_back(txNroFile);
        TaskFileRecord txPackageFile;
        txPackageFile.logicalPath = "Release/Forwarder.nsp";
        txPackageFile.localPath = txPackageFile.logicalPath;
        txPackageFile.size = txPackage.size();
        txPackageFile.package = true;
        txPackageFile.action = TaskFileAction::Download;
        txManifest.files.push_back(txPackageFile);
        for (const auto& extra : std::vector<std::pair<std::string, uint64_t>>{
                 {"Release/switch.zip", txArchive.size()}, {txSiblingPath, txSibling.size()},
                 {txAssetPath, txAssetZip.size()}}) {
            TaskFileRecord file;
            file.logicalPath = file.localPath = extra.first;
            file.size = extra.second;
            txManifest.files.push_back(file);
        }
        assert(saveTaskFileManifest(txRoot, txManifest, error));
        DownloadManager txManager(txRoot, false);
        assert(txManager.snapshot(txId)->mode == TransferMode::PortInstall);
        SwitchDeployService txDeploy(txManager, txRoot, txTarget);
        SwitchDeployInspection txInspection = txDeploy.inspect(txId);
        assert(txInspection.canStart());
        assert(txInspection.plan.packages.size() == 1);
        assert(txInspection.plan.files.size() == 3);
        assert(txInspection.plan.archives.size() == 1);
        assert(txInspection.plan.archives[0].excludedDestinations ==
               std::vector<std::string>({"switch:smwr_nx/smwr.nro"}));
        assert(std::any_of(txInspection.plan.files.begin(), txInspection.plan.files.end(),
                          [](const SwitchDeployEntry& file) {
                              return file.destinationRelativePath == "smwr_nx/smwr.nro";
                          }));

        // Package failure keeps the deployed payload and its receipt. A retry
        // must skip payload deployment and resume at the package stage.
        assert(!txDeploy.start(txId, error));
        nlohmann::json txRules = nlohmann::json::array();
        for (const auto& file : txManifest.files)
            txRules.push_back({{"source", file.logicalPath}, {"enabled", true}, {"directory", ""}});
        std::string txReply;
        assert(txDeploy.remotePortRequest("save", txId,
            nlohmann::json{{"files", txRules}}.dump(), txReply, error));
        assert(txDeploy.remotePortRequest("start", txId, "{}", txReply, error));
        for (int i = 0; i < 500 && txDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(txDeploy.snapshot().phase == SwitchDeployPhase::Failed);
        auto txTask = txManager.snapshot(txId);
        assert(txTask && txTask->status == DownloadStatus::Completed);
        assert(txTask->packagesInstalled == 0);
        assert(!txTask->error.empty());
        assert(fs::exists(txTarget + "/smwr_nx/smwr.nro"));
        auto readTxFile = [](const std::string& path) {
            std::ifstream in(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        assert(readTxFile(txTarget + "/smwr_nx/smwr.nro") == txNro);
        assert(readTxFile(txTarget + "/smwr_nx/data/required.bin") == "required-assets");
        assert(readTxFile(txTarget + "/shared/data.bin") == txSibling);
        assert(readTxFile(txTarget + "/smwr_nx/data/textures.zip") == txAssetZip);
        assert(txDeploy.receiptState(txId) == SwitchDeployReceiptState::Valid);

        writeFile(txData + "/Release/Forwarder.nsp", txPackage);
        txInspection = txDeploy.inspect(txId);
        assert(txInspection.canStart());
        assert(txInspection.plan.files.empty());
        assert(txInspection.plan.archives.empty());
        assert(txInspection.plan.packages.size() == 1);
        assert(txDeploy.remotePortRequest("start", txId, "{}", txReply, error));
        for (int i = 0; i < 500 && txDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(txDeploy.snapshot().phase == SwitchDeployPhase::Completed);
        txTask = txManager.snapshot(txId);
        assert(txTask && txTask->status == DownloadStatus::Installed);
        assert(txTask->packagesInstalled == 1);
        txDeploy.shutdown();
        txManager.shutdown();
    }

    // An NRO directly under switch/ must not produce switch/switch/.
    // Sibling data paths are preserved, and archive case collisions stop.
    {
        const std::string directData = root + "/direct-switch/data";
        const std::string directTarget = root + "/direct-switch/sd/switch";
        const std::string directNro = nroBytes();
        writeFile(directData + "/Launcher.nro", directNro);
        writeFile(directData + "/data.bin", "assets");
        fs::create_directories(directTarget);
        TaskFileInventory direct;
        direct.taskId = "direct-switch";
        direct.rootPath = directData;
        direct.settled = direct.completeManifest = true;
        addPresent(direct, "Homebrew/switch/Launcher.nro", directData + "/Launcher.nro", directNro.size());
        addPresent(direct, "Homebrew/switch/assets/data.bin", directData + "/data.bin", 6);
        auto directInspection = inspectSwitchDeploy(direct, directTarget);
        assert(directInspection.canStart());
        assert(directInspection.plan.files.size() == 2);
        for (const auto& file : directInspection.plan.files)
            assert(file.destinationRelativePath == "Launcher.nro" ||
                   file.destinationRelativePath == "assets/data.bin");
        TaskFileInventory embedded = direct;
        embedded.files.erase(embedded.files.begin()); // NSP embeds the executable.
        const std::string embeddedNsp = makeTestNsp("embedded-program");
        writeFile(directData + "/Recomp.nsp", embeddedNsp);
        addPresent(embedded, "Recomp.nsp", directData + "/Recomp.nsp", embeddedNsp.size());
        embedded.files.back().package = true;
        auto embeddedInspection = inspectSwitchDeploy(embedded, directTarget);
        assert(embeddedInspection.canStart());
        assert(embeddedInspection.plan.packages.size() == 1);
        assert(embeddedInspection.plan.files.size() == 1);
        assert(embeddedInspection.plan.files[0].destinationRelativePath == "assets/data.bin");
        const std::string collidingZip = writeStoredZip({{"switch/launcher.nro", directNro}});
        writeFile(directData + "/switch.zip", collidingZip);
        addPresent(direct, "switch.zip", directData + "/switch.zip", collidingZip.size());
        directInspection = inspectSwitchDeploy(direct, directTarget);
        assert(directInspection.problem == SwitchDeployProblem::UnsafePath);
        assert(directInspection.unsafeReason == SwitchDeployUnsafeReason::NameCollision);
    }

    // FAT32 stores logical files above 4 GiB as DBI split folders. The
    // LayeredFS planner accepts the folder as one payload file (the atomic
    // rename preserves Horizon's archive attribute) rather than rejecting it
    // as a directory or deploying its 00/01 parts as separate RomFS files.
    {
        constexpr uint64_t splitPart = 0xFFFF0000u;
        constexpr uint64_t splitSize = 0x100000000ull;
        const std::string splitRoot = root + "/layered-split";
        const std::string splitTarget = splitRoot + "/sd/switch";
        const std::string splitSource = splitRoot +
            "/downloads/task/Release/atmosphere/contents/"
            "0100B00B51230000/romfs/common.rpf";
        fs::create_directories(splitSource);
        writeFile(splitSource + "/00", "");
        writeFile(splitSource + "/01", "");
        fs::resize_file(splitSource + "/00", splitPart);
        fs::resize_file(splitSource + "/01", splitSize - splitPart);
        fs::create_directories(splitTarget);
        TaskFileInventory splitInventory;
        splitInventory.taskId = "layered-split";
        splitInventory.rootPath = splitRoot + "/downloads/task";
        splitInventory.settled = true;
        splitInventory.completeManifest = true;
        addPresent(splitInventory,
                   "Release/atmosphere/contents/0100B00B51230000/"
                   "romfs/common.rpf",
                   splitSource, splitSize);
        SwitchDeployInspection splitInspection =
            inspectSwitchDeploy(std::move(splitInventory), splitTarget);
        assert(splitInspection.canStart());
        assert(splitInspection.plan.files.size() == 1);
        assert(splitInspection.plan.files[0].moveSource);
        assert(splitInspection.plan.bytesToMove == splitSize);
        fs::remove_all(splitRoot);
    }

    // contents/ and titles/ romfs roots deploy at the canonical Atmosphere
    // path. An exefs member deploys only when it was selected for download.
    {
        const std::string altRoot = root + "/layered-alt";
        const std::string altData = altRoot + "/downloads/task";
        const std::string altTarget = altRoot + "/sd/switch";
        fs::create_directories(altTarget);
        const std::string contentsLogical =
            "Release/contents/0100b00b51230000/romfs/common.rpf";
        const std::string titlesLogical =
            "Release/titles/0100B00B51230000/romfs/sub/voice.bin";
        const std::string exefsLogical =
            "Release/atmosphere/contents/0100b00b51230000/exefs/main.npdm";
        writeFile(altData + "/" + contentsLogical, "ROM");
        writeFile(altData + "/" + titlesLogical, "VOICE");
        writeFile(altData + "/" + exefsLogical, "NPDM");
        TaskFileInventory altInventory;
        altInventory.taskId = "layered-alt";
        altInventory.rootPath = altData;
        altInventory.settled = true;
        altInventory.completeManifest = true;
        addPresent(altInventory, contentsLogical,
                   altData + "/" + contentsLogical, 3);
        addPresent(altInventory, titlesLogical,
                   altData + "/" + titlesLogical, 5);
        addPresent(altInventory, exefsLogical,
                   altData + "/" + exefsLogical, 4);
        altInventory.files[2].action = TaskFileAction::Skip;
        SwitchDeployInspection altInspection =
            inspectSwitchDeploy(std::move(altInventory), altTarget);
        assert(altInspection.canStart());
        assert(altInspection.plan.layeredFs);
        assert(altInspection.plan.files.size() == 2);
        assert(altInspection.plan.files[0].destinationRelativePath ==
                   "atmosphere/contents/0100b00b51230000/romfs/common.rpf" ||
               altInspection.plan.files[1].destinationRelativePath ==
                   "atmosphere/contents/0100b00b51230000/romfs/common.rpf");
        bool sawTitles = false;
        bool sawExefs = false;
        for (const SwitchDeployEntry& entry : altInspection.plan.files) {
            if (entry.destinationRelativePath ==
                "atmosphere/contents/0100B00B51230000/romfs/sub/voice.bin")
                sawTitles = true;
            if (entry.destinationRelativePath.find("exefs") !=
                std::string::npos)
                sawExefs = true;
            assert(entry.target == SwitchDeployTarget::SdRoot);
        }
        assert(sawTitles);
        assert(!sawExefs);
        fs::remove_all(altRoot);
    }

    // Atmosphere LayeredFS + NSP transaction: every RomFS member is selected,
    // moved (not copied) to the SD root, tied to the package CNMT title id,
    // and recorded with its destination root for exact uninstall.
    {
        const std::string layeredRoot = root + "/layered";
        const std::string layeredData = layeredRoot + "/downloads/task";
        const std::string layeredTarget = layeredRoot + "/sd/switch";
        const std::string layeredSd = layeredRoot + "/sd";
        const std::string layeredId =
            "9876598765987659876598765987659876598765";
        const std::string titleId = "0100B00B51230000";
        const std::string common = "COMMON-RPF";
        const std::string switchAsset = "SWITCH-ASSET";
        const std::string layeredPackage =
            makeTestNsp(std::string(1024, 'L'));
        fs::create_directories(layeredTarget);
        writeFile(layeredData +
                      "/Release/atmosphere/contents/" + titleId +
                      "/romfs/common.rpf",
                  common);
        writeFile(layeredData +
                      "/Release/atmosphere/contents/" + titleId +
                      "/romfs/switch/data.rpf",
                  switchAsset);
        writeFile(layeredData + "/GTA V [" + titleId + "].nsp",
                  layeredPackage);
        writeCompletedQueue(layeredRoot, layeredId, layeredData,
                            common.size() + switchAsset.size() +
                                layeredPackage.size(),
                            "port", "completed", 1, 0);
        TaskFileManifest layeredManifest;
        layeredManifest.taskId = layeredId;
        auto addLayered = [&](const std::string& logical, uint64_t size,
                              bool packageFile = false) {
            TaskFileRecord record;
            record.logicalPath = logical;
            record.localPath = logical;
            record.size = size;
            record.package = packageFile;
            record.action = TaskFileAction::Download;
            layeredManifest.files.push_back(std::move(record));
        };
        addLayered("Release/atmosphere/contents/" + titleId +
                       "/romfs/common.rpf",
                   common.size());
        addLayered("Release/atmosphere/contents/" + titleId +
                       "/romfs/switch/data.rpf",
                   switchAsset.size());
        addLayered("GTA V [" + titleId + "].nsp",
                   layeredPackage.size(), true);
        assert(saveTaskFileManifest(layeredRoot, layeredManifest, error));
        writeFile(layeredSd + "/config/sys-clk/config.ini",
                  "[0100B00B51230000]\nhandheld_cpu=1785\n");

        DownloadManager layeredManager(layeredRoot, false);
        SwitchDeployService layeredDeploy(layeredManager, layeredRoot,
                                           layeredTarget);
        PortUninstallService layeredUninstall(layeredManager, layeredRoot,
                                               layeredTarget);
        storage.freeBytes = 0; // Moving needs no second payload-sized pool.
        setStorageSpaceOverride(&storage);
        SwitchDeployInspection layeredInspection =
            layeredDeploy.inspect(layeredId);
        assert(layeredInspection.canStart());
        assert(layeredInspection.plan.layeredFs);
        assert(layeredInspection.plan.files.size() == 2);
        assert(layeredInspection.plan.bytesToCopy == 0);
        assert(layeredInspection.plan.bytesToMove ==
               common.size() + switchAsset.size());
        assert(layeredInspection.plan.performanceToolDetected);
        assert(layeredInspection.plan.performanceProfileDetected);
        for (const SwitchDeployEntry& entry : layeredInspection.plan.files) {
            assert(entry.target == SwitchDeployTarget::SdRoot);
            assert(entry.moveSource);
            assert(entry.destinationRelativePath.rfind(
                       "atmosphere/contents/" + titleId + "/romfs/", 0) == 0);
        }

        // Translations overlap by filename: matching romfs files are
        // overwritten, foreign mods in the same tree are left in place.
        const std::string unknown = layeredSd + "/atmosphere/contents/" +
            titleId + "/romfs/user-mod.rpf";
        writeFile(unknown, "KEEP-MOD");
        writeFile(layeredSd + "/atmosphere/contents/" + titleId +
                      "/romfs/common.rpf",
                  "OLD-COMMON");
        layeredInspection = layeredDeploy.inspect(layeredId);
        assert(layeredInspection.canStart());
        assert(layeredInspection.plan.layeredForeignFiles >= 1);
        assert(layeredInspection.plan.layeredOverwriteFiles >= 1);
        bool sawOverwrite = false;
        for (const SwitchDeployEntry& entry : layeredInspection.plan.files) {
            if (entry.destinationRelativePath.find("common.rpf") !=
                std::string::npos)
                sawOverwrite =
                    entry.state == SwitchDeployEntryState::WillOverwrite;
        }
        assert(sawOverwrite);

        assert(!layeredDeploy.start(layeredId, error));
        nlohmann::json layeredRules = nlohmann::json::array();
        for (const auto& file : layeredManifest.files)
            layeredRules.push_back({{"source", file.logicalPath}, {"enabled", true}, {"directory", ""}});
        std::string layeredReply;
        assert(layeredDeploy.remotePortRequest("save", layeredId,
            nlohmann::json{{"files", layeredRules}}.dump(), layeredReply, error));
        assert(layeredDeploy.remotePortRequest("start", layeredId, "{}", layeredReply, error));
        for (int i = 0; i < 500 && layeredDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(layeredDeploy.snapshot().phase == SwitchDeployPhase::Completed);
        const std::string deployedCommon =
            layeredSd + "/atmosphere/contents/" + titleId +
            "/romfs/common.rpf";
        const std::string deployedSwitch =
            layeredSd + "/atmosphere/contents/" + titleId +
            "/romfs/switch/data.rpf";
        assert(fs::exists(deployedCommon));
        assert(fs::exists(deployedSwitch));
        {
            std::ifstream in(deployedCommon, std::ios::binary);
            const std::string got((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
            assert(got == common);
        }
        assert(fs::exists(unknown));
        assert(!fs::exists(layeredData +
                           "/Release/atmosphere/contents/" + titleId +
                           "/romfs/common.rpf"));
        assert(fs::exists(layeredData + "/GTA V [" + titleId + "].nsp"));
        assert(layeredDeploy.receiptState(layeredId) ==
               SwitchDeployReceiptState::Valid);
        const auto layeredTask = layeredManager.snapshot(layeredId);
        assert(layeredTask && layeredTask->status == DownloadStatus::Installed);
        assert(layeredTask->packagesInstalled == 1);

        // Completed publishes the result before the worker's lease destructor
        // runs. Join before uninstalling the task that owns those files.
        layeredDeploy.shutdown();

        PortUninstallPlan layeredPlan;
        assert(layeredUninstall.plan(titleId, {}, layeredPlan));
        assert(layeredPlan.switchFiles.empty());
        assert(layeredPlan.sdRootFiles.size() == 2);
        assert(layeredPlan.sdRootBytes == common.size() + switchAsset.size());
        PortUninstallReport layeredReport;
        assert(layeredUninstall.uninstallPort(
            layeredPlan, [](std::string&) { return true; }, layeredReport));
        assert(layeredReport.complete());
        assert(!fs::exists(deployedCommon));
        assert(!fs::exists(deployedSwitch));
        assert(fs::exists(layeredSd + "/atmosphere/contents/" + titleId +
                          "/romfs/user-mod.rpf"));
        layeredManager.shutdown();
    }

    // Crash recovery reverses an atomic move that landed before its receipt.
    {
        const std::string recoveryRoot = root + "/move-recovery";
        const std::string recoveryTarget = recoveryRoot + "/sd/switch";
        const std::string recoverySource =
            recoveryRoot + "/downloads/task/Release/file.rpf";
        const std::string recoveryDestination =
            recoveryRoot + "/sd/atmosphere/contents/0100B00B51230000/"
                           "romfs/file.rpf";
        fs::create_directories(recoveryTarget);
        writeFile(recoveryDestination, "RECOVER");
        std::string moveJob = "d5:filesl";
        moveJob += "d4:dest" + bstr(recoveryDestination);
        moveJob += "4:sizei7e";
        moveJob += "6:source" + bstr(recoverySource) + "ee";
        moveJob += "4:task" + bstr("move-recovery");
        moveJob += "7:versioni1ee";
        writeFile(recoveryRoot + "/deploy-move-job.bencode", moveJob);
        DownloadManager recoveryManager(recoveryRoot, false);
        {
            SwitchDeployService recovery(recoveryManager, recoveryRoot,
                                         recoveryTarget);
            assert(fs::exists(recoverySource));
            assert(!fs::exists(recoveryDestination));
            assert(!fs::exists(recoveryRoot +
                               "/deploy-move-job.bencode"));
        }
        recoveryManager.shutdown();
    }

    // Issue #99: Automatic PortInstall with nested folder hierarchies (e.g. nfsmw-nx)
    // must be deployable with manual approval from UI without web panel layout rules,
    // and mkdirs must recursively create all parent directories without failing on mount prefixes.
    {
        assert(mkdirs(root + "/nested-mkdirs/a/b/c/d"));
        assert(fs::is_directory(root + "/nested-mkdirs/a/b/c/d"));
        assert(mkdirs(root + "/nested-mkdirs/a/b/c/d/"));
        assert(mkdirs("/"));

        const std::string portRoot = root + "/issue-99-port";
        const std::string portData = portRoot + "/downloads/task";
        const std::string portTarget = portRoot + "/sd/switch";
        const std::string portId = "9999999999999999999999999999999999999999";
        fs::create_directories(portTarget);
        const std::string movieData = "MOVIE-CONTENT";
        const std::string xexData = "DEFAULT-XEX-CONTENT";
        writeFile(portData + "/switch/nfsmw-nx/nfsmw.nro", nro);
        writeFile(portData + "/switch/nfsmw-nx/game_root/default.xex", xexData);
        writeFile(portData + "/switch/nfsmw-nx/game_root/Movies/attract_movie.wmv", movieData);
        writeCompletedQueue(portRoot, portId, portData,
                            nro.size() + xexData.size() + movieData.size(), "port", "completed");
        TaskFileManifest portManifest;
        portManifest.taskId = portId;
        TaskFileRecord nroRec;
        nroRec.logicalPath = "switch/nfsmw-nx/nfsmw.nro";
        nroRec.localPath = nroRec.logicalPath;
        nroRec.size = nro.size();
        portManifest.files.push_back(nroRec);
        TaskFileRecord xexRec;
        xexRec.logicalPath = "switch/nfsmw-nx/game_root/default.xex";
        xexRec.localPath = xexRec.logicalPath;
        xexRec.size = xexData.size();
        portManifest.files.push_back(xexRec);
        TaskFileRecord movieRec;
        movieRec.logicalPath = "switch/nfsmw-nx/game_root/Movies/attract_movie.wmv";
        movieRec.localPath = movieRec.logicalPath;
        movieRec.size = movieData.size();
        portManifest.files.push_back(movieRec);
        assert(saveTaskFileManifest(portRoot, portManifest, error));

        DownloadManager portManager(portRoot, false);
        SwitchDeployService portDeploy(portManager, portRoot, portTarget);
        setStorageSpaceOverride(nullptr);
        SwitchDeployInspection portInspection = portDeploy.inspect(portId);
        assert(portInspection.canStart());
        assert(portInspection.plan.files.size() == 3);

        // Unapproved start (e.g. background poll) must not start without confirmation
        assert(!portDeploy.start(portId, error));
        assert(error == "This port waits for installation from the web panel.");

        // Manual approval from UI (SwitchDeployPreviewActivity) must start and succeed
        assert(portDeploy.start(portId, error, true, true));
        for (int i = 0; i < 500 && portDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(portDeploy.snapshot().phase == SwitchDeployPhase::Completed);

        assert(fs::exists(portTarget + "/nfsmw-nx/nfsmw.nro"));
        assert(fs::exists(portTarget + "/nfsmw-nx/game_root/default.xex"));
        assert(fs::exists(portTarget + "/nfsmw-nx/game_root/Movies/attract_movie.wmv"));
        assert(portDeploy.receiptState(portId) == SwitchDeployReceiptState::Valid);
        portDeploy.shutdown();
        portManager.shutdown();
    }

    // Explicit Install actions survive restart and authorize automatic deployment;
    // Download files in the same application tree and packages remain untouched.
    {
        const auto app = root + "/automatic-port";
        const auto data = app + "/downloads/task";
        const auto target = app + "/sd/switch";
        const std::string id(40, 'a');
        const auto archive = writeStoredZip({{"switch/Auto/packed.bin", "PACKED"}});
        const auto package = makeTestNsp(std::string(4096, 'N'));
        const std::vector<std::pair<std::string, std::string>> files = {
            {"switch/Auto/Game.nro", nro},
            {"switch/Auto/data.bin", "DATA"},
            {"assets.zip", archive},
            {"switch/Auto/optional.bin", "KEEP-IN-DOWNLOADS"},
            {"Forwarder.nsp", package},
            {"Download-only.nsp", package},
        };
        TaskFileManifest manifest;
        manifest.taskId = id;
        uint64_t total = 0;
        for (size_t i = 0; i < files.size(); ++i) {
            writeFile(data + "/" + files[i].first, files[i].second);
            TaskFileRecord file;
            file.logicalPath = file.localPath = files[i].first;
            file.size = files[i].second.size();
            file.action = i == 3 || i == 5 ? TaskFileAction::Download : TaskFileAction::Install;
            file.package = i >= 4;
            manifest.files.push_back(file);
            total += file.size;
        }
        fs::create_directories(target);
        writeCompletedQueue(app, id, data, total, "port", "completed", 1, 0,
                            std::string("\2\2\2\1\2\1", 6));
        assert(saveTaskFileManifest(app, manifest, error));
        DownloadManager manager(app, false);
        SwitchDeployService deploy(manager, app, target);
        const auto plan = deploy.inspect(id);
        assert(plan.canStart());
        assert(plan.plan.files.size() == 2);
        assert(plan.plan.archives.size() == 1);
        assert(plan.plan.packages.size() == 1);
        assert(plan.plan.packages[0].sourceRelativePath == "Forwarder.nsp");
        deploy.scheduleDeployOfferPoll();
        std::optional<SwitchDeployService::PendingOffer> offer;
        for (int i = 0; i < 500 && !offer; ++i) {
            offer = deploy.takePendingDeployOffer();
            if (!offer)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(offer && offer->autoStart && offer->taskId == id);
        assert(deploy.start(id, error));
        for (int i = 0; i < 500 && deploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(deploy.snapshot().phase == SwitchDeployPhase::Completed);
        assert(fs::exists(target + "/Auto/Game.nro"));
        assert(fs::exists(target + "/Auto/data.bin"));
        assert(fs::exists(target + "/Auto/packed.bin"));
        assert(!fs::exists(target + "/Auto/optional.bin"));
        assert(fs::exists(data + "/switch/Auto/optional.bin"));
        assert(fs::exists(data + "/Download-only.nsp"));
        assert(manager.snapshot(id)->packagesInstalled == 1);
        assert(deploy.receiptState(id) == SwitchDeployReceiptState::Valid);
        deploy.shutdown();
        manager.shutdown();
    }

    // AutoRun receipts survive restart and identify the entire game directory.
    {
        const auto sd = root + "/autorun-sd";
        const auto app = sd + "/switch/pipensx";
        const auto target = sd + "/switch";
        const std::string id(40, 'a');
        const auto game = autorunGamesPath(sd) + "/Example";
        writeFile(game + "/game.exe", "portable executable");
        writeCompletedQueue(app, id, game, 19, "autorun");
        AutorunProfile profile;
        profile.title = "Example";
        profile.targetFolder = "Example";
        profile.executable = "game.exe";
        profile.coverUrl = "https://example.invalid/cover.png";
        assert(saveAutorunProfile(app, id, profile, error));
        AutorunProfile loaded;
        assert(loadAutorunProfile(app, id, loaded, error));
        assert(loaded.coverUrl == profile.coverUrl);
        DownloadManager manager(app, false);
        {
            SwitchDeployService service(manager, app, target);
            service.scheduleDeployOfferPoll();
            std::optional<SwitchDeployService::PendingOffer> offer;
            for (int i = 0; i < 500 && !offer; ++i) {
                offer = service.takePendingDeployOffer();
                if (!offer) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            assert(offer && offer->autorunPostDeploy);
            assert(service.receiptState(id) == SwitchDeployReceiptState::Valid);
            service.dismissDeployOffer(id);
        }
        {
            SwitchDeployService service(manager, app, target);
            service.scheduleDeployOfferPoll();
            service.shutdown();
            assert(!service.takePendingDeployOffer());
        }
        const auto titleId = generateAutorunTitleId(profile.title);
        assert(createAutorunForwarderConfig(sd, titleId, profile.title,
            profile.targetFolder, profile.executable, error));
        assert(applySysClkProfile(sd, titleId, SysClkProfile{}, error));
        writeFile(game + "/saves/new.sav", "created after installation");
        writeFile(autorunGamesPath(sd) + "/Neighbour/keep", "unrelated game");
        assert(registerGameInLauncherLibrary(sd,
            autorunGamesPath(sd) + "/Neighbour/other.exe", ""));
        PortUninstallService uninstall(manager, app, target);
        PortUninstallPlan plan;
        assert(uninstall.plan(autorunTitleIdToString(titleId), {}, plan));
        assert(plan.wholeFolders.size() == 1);
        PortUninstallReport report;
        assert(uninstall.uninstallPort(plan, [](std::string&) { return true; }, report));
        assert(!fs::exists(game));
        assert(!manager.snapshot(id));
        assert(!hasSysClkProfile(sd, titleId));
        assert(!fs::exists(autorunForwarderConfigPath(sd, titleId)));
        assert(fs::exists(autorunGamesPath(sd) + "/Neighbour/keep"));
        std::ifstream library(autorunWineRoot(sd) + "/launcher-library-v2.ini");
        const std::string libraryText((std::istreambuf_iterator<char>(library)), {});
        assert(libraryText.find("/Example/game.exe") == std::string::npos);
        assert(libraryText.find("/Neighbour/other.exe") != std::string::npos);
        assert(!fs::exists(autorunDesktopPath(sd) + "/Example.lnk"));
        assert(uninstall.uninstallPort(plan, [](std::string&) { return true; }, report));
        manager.shutdown();
    }

    // Heuristic analysis & 3-state file installability test:
    {
        TorrentPreview preview;
        preview.name = "MyAwesomePort";
        preview.multi = true;
        preview.files = {
            {"switch/MyAwesomePort/MyAwesomePort.nro", 1024, false, false, false},
            {"switch/MyAwesomePort/data/levels.pak", 2048, false, false, false},
            {"switch/MyAwesomePort/config.ini", 256, false, false, false},
            {"forwarder.nsp", 4096, true, false, false},
            {"readme.txt", 128, false, false, false},
            {"info.nfo", 64, false, false, false},
        };

        assert(isTorrentFileInstallable(preview, 0)); // NRO
        assert(isTorrentFileInstallable(preview, 1)); // port data file
        assert(isTorrentFileInstallable(preview, 2)); // port config file
        assert(isTorrentFileInstallable(preview, 3)); // NSP forwarder
        assert(!isTorrentFileInstallable(preview, 4)); // readme.txt (junk outside)
        assert(!isTorrentFileInstallable(preview, 5)); // info.nfo (junk outside)
    }

    // Auto-deploy for armed port installation without web panel blocker:
    {
        const std::string portRoot = root + "/armed-port";
        const std::string portData = portRoot + "/downloads/task";
        const std::string portTarget = portRoot + "/sd/switch";
        const std::string portId = "8888888888888888888888888888888888888888";
        fs::create_directories(portTarget);
        writeFile(portData + "/switch/testport/testport.nro", nro);
        writeCompletedQueue(portRoot, portId, portData, nro.size(), "port", "completed");
        TaskFileManifest portManifest;
        portManifest.taskId = portId;
        TaskFileRecord nroRec;
        nroRec.logicalPath = "switch/testport/testport.nro";
        nroRec.localPath = nroRec.logicalPath;
        nroRec.size = nro.size();
        nroRec.action = TaskFileAction::Install;
        portManifest.files.push_back(nroRec);
        assert(saveTaskFileManifest(portRoot, portManifest, error));

        DownloadManager portManager(portRoot, false);
        SwitchDeployService portDeploy(portManager, portRoot, portTarget);
        assert(portDeploy.armAutoCopy(portId));
        assert(portDeploy.autoCopyArmed(portId));

        // When autoCopy is armed by the user UI, start must succeed without web panel error:
        assert(portDeploy.start(portId, error));
        for (int i = 0; i < 500 && portDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(portDeploy.snapshot().phase == SwitchDeployPhase::Completed);
        assert(fs::exists(portTarget + "/testport/testport.nro"));
        portDeploy.shutdown();
        portManager.shutdown();
    }

    // Port with alternative language overlay directory overriding base files:
    {
        const std::string portRoot = root + "/overlay-port";
        const std::string portData = portRoot + "/downloads/task";
        const std::string portTarget = portRoot + "/sd/switch";
        const std::string portId = "7777777777777777777777777777777777777777";
        fs::create_directories(portTarget);
        writeFile(portData + "/switch/testport/testport.nro", nro);
        writeFile(portData + "/switch/testport/data/lang.pak", "english_base_data");
        writeFile(portData + "/russian/switch/testport/data/lang.pak", "russian_translated_data");
        writeCompletedQueue(portRoot, portId, portData, nro.size() + 40, "port", "completed");

        TaskFileManifest portManifest;
        portManifest.taskId = portId;
        TaskFileRecord rec1;
        rec1.logicalPath = "switch/testport/testport.nro";
        rec1.localPath = rec1.logicalPath;
        rec1.size = nro.size();
        rec1.action = TaskFileAction::Install;
        portManifest.files.push_back(rec1);

        TaskFileRecord rec2;
        rec2.logicalPath = "switch/testport/data/lang.pak";
        rec2.localPath = rec2.logicalPath;
        rec2.size = std::string("english_base_data").size();
        rec2.action = TaskFileAction::Install;
        portManifest.files.push_back(rec2);

        TaskFileRecord rec3;
        rec3.logicalPath = "russian/switch/testport/data/lang.pak";
        rec3.localPath = rec3.logicalPath;
        rec3.size = std::string("russian_translated_data").size();
        rec3.action = TaskFileAction::Install;
        portManifest.files.push_back(rec3);
        assert(saveTaskFileManifest(portRoot, portManifest, error));

        DownloadManager portManager(portRoot, false);
        SwitchDeployService portDeploy(portManager, portRoot, portTarget);
        auto inspection = portDeploy.inspect(portId);
        assert(inspection.canStart());
        assert(inspection.problem == SwitchDeployProblem::None);
        assert(inspection.plan.files.size() == 2); // NRO + 1 overridden pak
        assert(inspection.plan.ignoredFiles == 1); // 1 base pak ignored in favor of russian

        assert(portDeploy.armAutoCopy(portId));
        assert(portDeploy.start(portId, error));
        for (int i = 0; i < 500 && portDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(portDeploy.snapshot().phase == SwitchDeployPhase::Completed);
        assert(fs::exists(portTarget + "/testport/testport.nro"));
        std::ifstream resultFile(portTarget + "/testport/data/lang.pak");
        std::string content((std::istreambuf_iterator<char>(resultFile)), {});
        assert(content == "russian_translated_data"); // Russian translation took precedence

        portDeploy.shutdown();
        portManager.shutdown();
    }

    // Conflict overwrite: overwriteConflicts=false fails and preserves existing
    // files; overwriteConflicts=true enforces space check and replaces both
    // loose and archive /switch files.
    {
        const std::string portRoot = root + "/conflict-overwrite";
        const std::string portData = portRoot + "/downloads/task";
        const std::string portTarget = portRoot + "/sd/switch";
        const std::string portId = "6666666666666666666666666666666666666666";
        const std::string archive =
            writeStoredZip({{"switch/ConflictPort/packed.bin", "NEW-PACKED"}});
        const std::string newData = "NEW-DATA";
        fs::create_directories(portTarget);
        writeFile(portData + "/switch/ConflictPort/ConflictPort.nro", nro);
        writeFile(portData + "/switch/ConflictPort/data.bin", newData);
        writeFile(portData + "/assets.zip", archive);
        writeFile(portTarget + "/ConflictPort/data.bin", "OLD-DATA");
        writeFile(portTarget + "/ConflictPort/packed.bin", "OLD-PACKED");
        writeCompletedQueue(portRoot, portId, portData,
                            nro.size() + newData.size() + archive.size(),
                            "port", "completed", 0, 0,
                            std::string(3, '\2'));

        TaskFileManifest portManifest;
        portManifest.taskId = portId;
        for (const auto& item :
             std::vector<std::pair<std::string, uint64_t>>{
                 {"switch/ConflictPort/ConflictPort.nro", nro.size()},
                 {"switch/ConflictPort/data.bin", newData.size()},
                 {"assets.zip", archive.size()},
             }) {
            TaskFileRecord rec;
            rec.logicalPath = item.first;
            rec.localPath = item.first;
            rec.size = item.second;
            rec.action = TaskFileAction::Install;
            portManifest.files.push_back(rec);
        }
        assert(saveTaskFileManifest(portRoot, portManifest, error));

        auto readText = [](const std::string& path) {
            std::ifstream in(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };

        DownloadManager portManager(portRoot, false);
        {
            SwitchDeployService pollDeploy(portManager, portRoot, portTarget);
            pollDeploy.scheduleDeployOfferPoll();
            pollDeploy.shutdown();
            const auto offer = pollDeploy.takePendingDeployOffer();
            assert(offer && offer->autoStart && offer->taskId == portId);
            assert(offer->inspection.problem == SwitchDeployProblem::Conflict);
            assert(switchDeployOffersCopy(offer->inspection.problem));
        }

        SwitchDeployService portDeploy(portManager, portRoot, portTarget);
        const auto inspection = portDeploy.inspect(portId);
        assert(inspection.problem == SwitchDeployProblem::Conflict);
        assert(inspection.plan.conflictFiles == 2);

        // Without overwriteConflicts, PortInstall refuses to start and preserves files.
        assert(!portDeploy.start(portId, error, true, true, false));
        assert(readText(portTarget + "/ConflictPort/data.bin") == "OLD-DATA");
        assert(readText(portTarget + "/ConflictPort/packed.bin") == "OLD-PACKED");

        // With overwriteConflicts=true and insufficient free space, run() fails with NoSpace.
        StorageSpaceSnapshot tightStorage;
        tightStorage.available = true;
        tightStorage.totalBytes = 1024;
        tightStorage.freeBytes = 1;
        setStorageSpaceOverride(&tightStorage);
        assert(portDeploy.start(portId, error, true, true, true));
        for (int i = 0; i < 500 && portDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(portDeploy.snapshot().phase == SwitchDeployPhase::Failed);
        assert(portDeploy.snapshot().problem == SwitchDeployProblem::NoSpace);
        assert(readText(portTarget + "/ConflictPort/data.bin") == "OLD-DATA");
        assert(readText(portTarget + "/ConflictPort/packed.bin") == "OLD-PACKED");
        setStorageSpaceOverride(nullptr);

        // With overwriteConflicts=true and sufficient space, both files are overwritten.
        assert(portDeploy.start(portId, error, true, true, true));
        for (int i = 0; i < 500 && portDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(portDeploy.snapshot().phase == SwitchDeployPhase::Completed);
        assert(portDeploy.snapshot().problem == SwitchDeployProblem::None);
        assert(readText(portTarget + "/ConflictPort/data.bin") == newData);
        assert(readText(portTarget + "/ConflictPort/packed.bin") == "NEW-PACKED");
        assert(portDeploy.receiptState(portId) == SwitchDeployReceiptState::Valid);
        portDeploy.shutdown();
        portManager.shutdown();
    }

    // DownloadOnly conflict fails in worker without overwriteConflicts and succeeds with it.
    {
        const std::string dlRoot = root + "/conflict-download-only";
        const std::string dlData = dlRoot + "/downloads/task";
        const std::string dlTarget = dlRoot + "/sd/switch";
        const std::string dlId = "5555555555555555555555555555555555555555";
        const std::string newData = "NEW-DOWNLOAD-DATA";
        fs::create_directories(dlTarget);
        writeFile(dlData + "/switch/DlPort/DlPort.nro", nro);
        writeFile(dlData + "/switch/DlPort/data.bin", newData);
        writeFile(dlTarget + "/DlPort/data.bin", "OLD-DOWNLOAD-DATA");
        writeCompletedQueue(dlRoot, dlId, dlData,
                            nro.size() + newData.size(),
                            "download", "completed");

        TaskFileManifest dlManifest;
        dlManifest.taskId = dlId;
        for (const auto& item :
             std::vector<std::pair<std::string, uint64_t>>{
                 {"switch/DlPort/DlPort.nro", nro.size()},
                 {"switch/DlPort/data.bin", newData.size()},
             }) {
            TaskFileRecord rec;
            rec.logicalPath = item.first;
            rec.localPath = item.first;
            rec.size = item.second;
            dlManifest.files.push_back(rec);
        }
        assert(saveTaskFileManifest(dlRoot, dlManifest, error));

        auto readText = [](const std::string& path) {
            std::ifstream in(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };

        DownloadManager dlManager(dlRoot, false);
        SwitchDeployService dlDeploy(dlManager, dlRoot, dlTarget);
        assert(dlDeploy.inspect(dlId).problem == SwitchDeployProblem::Conflict);

        assert(dlDeploy.start(dlId, error, true, true, false));
        for (int i = 0; i < 500 && dlDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(dlDeploy.snapshot().phase == SwitchDeployPhase::Failed);
        assert(dlDeploy.snapshot().problem == SwitchDeployProblem::Conflict);
        assert(readText(dlTarget + "/DlPort/data.bin") == "OLD-DOWNLOAD-DATA");

        assert(dlDeploy.start(dlId, error, true, true, true));
        for (int i = 0; i < 500 && dlDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(dlDeploy.snapshot().phase == SwitchDeployPhase::Completed);
        assert(dlDeploy.snapshot().problem == SwitchDeployProblem::None);
        assert(readText(dlTarget + "/DlPort/data.bin") == newData);
        dlDeploy.shutdown();
        dlManager.shutdown();
    }

    // BUG-059: precomputed inspection passed to start() avoids redundant main-thread
    // inspection and destination-directory cache handles multi-file fresh ports.
    {
        const std::string fastRoot = root + "/precomputed-many-files";
        const std::string fastData = fastRoot + "/downloads/task";
        const std::string fastTarget = fastRoot + "/sd/switch";
        const std::string fastId = "6666666666666666666666666666666666666666";
        fs::create_directories(fastTarget);
        writeFile(fastData + "/switch/ManyPort/ManyPort.nro", nro);
        TaskFileManifest fastManifest;
        fastManifest.taskId = fastId;
        auto addRec = [&](const std::string& rel, uint64_t sz) {
            TaskFileRecord rec;
            rec.logicalPath = rel;
            rec.localPath = rel;
            rec.size = sz;
            rec.action = TaskFileAction::Install;
            fastManifest.files.push_back(rec);
        };
        addRec("switch/ManyPort/ManyPort.nro", nro.size());
        uint64_t totalBytes = nro.size();
        for (int i = 0; i < 60; ++i) {
            const std::string rel =
                "switch/ManyPort/assets/sub" + std::to_string(i % 6) +
                "/item_" + std::to_string(i) + ".bin";
            const std::string payload = "asset-" + std::to_string(i);
            writeFile(fastData + "/" + rel, payload);
            addRec(rel, payload.size());
            totalBytes += payload.size();
        }
        writeCompletedQueue(fastRoot, fastId, fastData, totalBytes,
                            "port", "completed");
        assert(saveTaskFileManifest(fastRoot, fastManifest, error));

        DownloadManager fastManager(fastRoot, false);
        SwitchDeployService fastDeploy(fastManager, fastRoot, fastTarget);
        const auto inspection = fastDeploy.inspect(fastId);
        assert(inspection.canStart());
        assert(inspection.plan.files.size() == 61);
        assert(fastDeploy.start(fastId, error, true, true, false, &inspection));
        for (int i = 0; i < 500 && fastDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(fastDeploy.snapshot().phase == SwitchDeployPhase::Completed);
        assert(fs::exists(fastTarget + "/ManyPort/ManyPort.nro"));
        assert(fs::exists(fastTarget + "/ManyPort/assets/sub5/item_59.bin"));
        fastDeploy.shutdown();
        fastManager.shutdown();
    }

    // BUG-064: resumed deploy credits already-deployed identical files in
    // filesCopied / bytesCopied / totalFiles / totalBytes instead of starting at 0.
    {
        const std::string resRoot = root + "/resume-identical-credit";
        const std::string resData = resRoot + "/downloads/task";
        const std::string resTarget = resRoot + "/sd/switch";
        const std::string resId = "7777777777777777777777777777777777777777";
        const std::string extra = "remaining-payload-bytes";
        fs::create_directories(resTarget + "/ResPort");
        writeFile(resData + "/switch/ResPort/ResPort.nro", nro);
        writeFile(resData + "/switch/ResPort/extra.bin", extra);
        // Pre-populate the NRO identically in destination to simulate partial prior deploy.
        writeFile(resTarget + "/ResPort/ResPort.nro", nro);
        writeCompletedQueue(resRoot, resId, resData, nro.size() + extra.size(),
                            "port", "completed");
        TaskFileManifest resManifest;
        resManifest.taskId = resId;
        for (const auto& item :
             std::vector<std::pair<std::string, uint64_t>>{
                 {"switch/ResPort/ResPort.nro", nro.size()},
                 {"switch/ResPort/extra.bin", extra.size()},
             }) {
            TaskFileRecord rec;
            rec.logicalPath = item.first;
            rec.localPath = item.first;
            rec.size = item.second;
            rec.action = TaskFileAction::Install;
            resManifest.files.push_back(rec);
        }
        assert(saveTaskFileManifest(resRoot, resManifest, error));

        DownloadManager resManager(resRoot, false);
        SwitchDeployService resDeploy(resManager, resRoot, resTarget);
        const auto inspection = resDeploy.inspect(resId);
        assert(inspection.canStart());
        assert(inspection.plan.identicalFiles == 1);
        assert(resDeploy.start(resId, error, true, true, false, &inspection));
        for (int i = 0; i < 500 && resDeploy.snapshot().active(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const auto snap = resDeploy.snapshot();
        assert(snap.phase == SwitchDeployPhase::Completed);
        assert(snap.identicalFiles == 1);
        assert(snap.totalFiles == 2);
        assert(snap.filesCopied == 2);
        assert(snap.totalBytes == nro.size() + extra.size());
        assert(snap.bytesCopied == nro.size() + extra.size());
        resDeploy.shutdown();
        resManager.shutdown();
    }

    // BUG-076: idle scheduleDeployOfferPoll() skips redundant worker spawns
    // until queue/offer generation changes, and shutdown() rejects new starts.
    {
        const std::string idleRoot = root + "/idle-poll-and-shutdown";
        const std::string idleTarget = idleRoot + "/sd/switch";
        fs::create_directories(idleTarget);
        DownloadManager idleManager(idleRoot, false);
        SwitchDeployService idleDeploy(idleManager, idleRoot, idleTarget);

        // First poll runs once.
        idleDeploy.scheduleDeployOfferPoll();
        assert(idleDeploy.deployOfferPollCount() == 1);
        for (int i = 0; i < 200; ++i) {
            // Repeated idle polls while generation is unchanged must not spawn
            // another poll worker.
            idleDeploy.scheduleDeployOfferPoll();
            if (idleDeploy.deployOfferPollCount() > 1)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        assert(idleDeploy.deployOfferPollCount() == 1);

        // Changing deploy offer state (armAutoCopy) advances offer generation
        // so the next poll runs.
        assert(idleDeploy.armAutoCopy("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
        idleDeploy.scheduleDeployOfferPoll();
        assert(idleDeploy.deployOfferPollCount() == 2);

        // After shutdown(), start(), scheduleDeployOfferPoll(), and
        // remotePortRequest() are rejected cleanly.
        idleDeploy.shutdown();
        assert(idleDeploy.armAutoCopy("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"));
        idleDeploy.scheduleDeployOfferPoll();
        assert(idleDeploy.deployOfferPollCount() == 2);

        std::string shutdownErr;
        assert(!idleDeploy.start("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                                 shutdownErr));
        assert(!shutdownErr.empty());
        std::string reply;
        shutdownErr.clear();
        assert(!idleDeploy.remotePortRequest("get",
                                             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                                             "", reply, shutdownErr));
        assert(!shutdownErr.empty());
        idleManager.shutdown();
    }

    // Standalone atmosphere/exefs_patches/<name>/<file> (no titleId/romfs)
    // must still mark plan.layeredFs = true so StreamInstall auto-deploy fires.
    {
        const std::string epRoot = root + "/exefs-patches-only";
        const std::string epTarget = epRoot + "/sd/switch";
        const std::string srcFile = epRoot + "/dl/Mod/atmosphere/exefs_patches/60fps/1234.pchtxt";
        fs::create_directories(epTarget);
        writeFile(srcFile, "@enabled\n00123456 00000001\n");

        TaskFileInventory inv;
        inv.taskId = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
        inv.rootPath = epRoot + "/dl";
        inv.settled = true;
        inv.completeManifest = true;
        TaskFileInfo f;
        f.logicalPath = "Mod/atmosphere/exefs_patches/60fps/1234.pchtxt";
        f.absolutePath = srcFile;
        f.size = fs::file_size(srcFile);
        f.action = TaskFileAction::Install;
        f.state = TaskFileState::Present;
        inv.files.push_back(std::move(f));

        const SwitchDeployInspection insp =
            inspectSwitchDeploy(std::move(inv), epTarget, true);
        assert(insp.canStart());
        assert(insp.plan.layeredFs);
        assert(insp.plan.files.size() == 1);
        assert(insp.plan.files[0].destinationRelativePath ==
               "atmosphere/exefs_patches/60fps/1234.pchtxt");
    }

    storage.freeBytes = 1024 * 1024;
    setStorageSpaceOverride(nullptr);
    fs::remove_all(root);
    std::cout << "switch deploy tests passed\n";
    return 0;
}
