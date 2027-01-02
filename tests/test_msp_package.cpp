#include "app/debrid_transfer.hpp"
#include "app/msp_package.hpp"
#include "app/nx_file_types.hpp"
#include "app/ultranx_provider.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace pipensx;

namespace {

void appendLe32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
}

void appendLe64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
}

std::vector<uint8_t> buildSyntheticPfs0(
    const std::vector<std::pair<std::string, std::string>>& files) {
    std::string stringTable;
    std::vector<uint32_t> nameOffsets;
    std::vector<uint64_t> dataOffsets;
    uint64_t cursor = 0;
    for (const auto& kv : files) {
        nameOffsets.push_back(static_cast<uint32_t>(stringTable.size()));
        stringTable.append(kv.first);
        stringTable.push_back('\0');
        dataOffsets.push_back(cursor);
        cursor += kv.second.size();
    }

    std::vector<uint8_t> out;
    out.insert(out.end(), {'P', 'F', 'S', '0'});
    appendLe32(out, static_cast<uint32_t>(files.size()));
    appendLe32(out, static_cast<uint32_t>(stringTable.size()));
    appendLe32(out, 0);
    for (size_t i = 0; i < files.size(); ++i) {
        appendLe64(out, dataOffsets[i]);
        appendLe64(out, static_cast<uint64_t>(files[i].second.size()));
        appendLe32(out, nameOffsets[i]);
        appendLe32(out, 0);
    }
    out.insert(out.end(), stringTable.begin(), stringTable.end());
    for (const auto& kv : files) {
        out.insert(out.end(), kv.second.begin(), kv.second.end());
    }
    return out;
}

void writeBytes(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    assert(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    assert(ofs.good());
}

std::string readTextFile(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    assert(ifs.is_open());
    return std::string(std::istreambuf_iterator<char>(ifs),
                       std::istreambuf_iterator<char>());
}

bool fileExists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

void testManifestAndMapping() {
    assert(isMspModName("Rus Lang Mod.msp"));
    assert(isMspModName("MOD.MSP"));
    assert(!isMspModName("game.nsz"));

    MspManifest m;
    std::string err;
    assert(parseMspManifest(
        "# comment\r\n"
        "titleid=0100d3f008746000\r\n"
        "version=65536\r\n"
        "patchset=kpnp_russ\r\n",
        m, err));
    assert(m.titleId == "0100D3F008746000");
    assert(m.version == "65536");
    assert(m.patchset == "kpnp_russ");

    MspManifest bad;
    assert(!parseMspManifest("version=65536\n", bad, err));
    assert(!parseMspManifest("titleid=not_hex\n", bad, err));
    assert(!parseMspManifest("titleid=0100D3F008746000\npatchset=../evil\n", bad, err));

    std::string dest;
    assert(mapMspEntryDestination("romfs.bin", m, dest));
    assert(dest == "atmosphere/contents/0100D3F008746000/romfs.bin");
    assert(mapMspEntryDestination("exefs.nsp", m, dest));
    assert(dest == "atmosphere/contents/0100D3F008746000/exefs.nsp");
    assert(mapMspEntryDestination("main.npdm", m, dest));
    assert(dest == "atmosphere/contents/0100D3F008746000/exefs/main.npdm");
    assert(mapMspEntryDestination("subsdk0", m, dest));
    assert(dest == "atmosphere/contents/0100D3F008746000/exefs/subsdk0");
    assert(mapMspEntryDestination("config.ini", m, dest));
    assert(dest == "atmosphere/contents/0100D3F008746000/config.ini");
    assert(mapMspEntryDestination("DEAD.ips", m, dest));
    assert(dest == "atmosphere/exefs_patches/kpnp_russ/DEAD.ips");

    // Default patchset when omitted in manifest.
    MspManifest noPatchset{"0100D3F008746000", "", ""};
    assert(mapMspEntryDestination("BEEF.ips", noPatchset, dest));
    assert(dest == "atmosphere/exefs_patches/msp_0100D3F008746000/BEEF.ips");

    // Metadata and unsafe/unknown entries are never mapped.
    assert(!mapMspEntryDestination("manifest", m, dest));
    assert(!mapMspEntryDestination("icon.jpg", m, dest));
    assert(!mapMspEntryDestination("../escape.bin", m, dest));
    assert(!mapMspEntryDestination("sub/romfs.bin", m, dest));
    assert(!mapMspEntryDestination("random.txt", m, dest));

    assert(deriveSdRootFromWorkingRoot("sdmc:/switch/pipensx") == "sdmc:");
    assert(deriveSdRootFromWorkingRoot("/tmp/card/switch/pipensx") == "/tmp/card");
}

void testInspectAndInstall() {
    char tmpl[] = "/tmp/pipensx_msp_test_XXXXXX";
    char* dir = mkdtemp(tmpl);
    assert(dir != nullptr);
    const std::string root(dir);
    const std::string mspPath = root + "/mod.msp";
    const std::string sdRoot = root + "/sd";

    const auto pfs0 = buildSyntheticPfs0({
        {"manifest", "titleid=01006ac025aac000\npatchset=rus_patch\n"},
        {"romfs.bin", "ROMFS_PAYLOAD_BYTES"},
        {"main", "EXEFS_MAIN"},
        {"1234ABCD.ips", "IPS_PATCH"},
        {"config.ini", "[mod]\nenabled=1\n"},
        {"icon.jpg", "FAKE_JPG"},
        {"../evil.bin", "SHOULD_SKIP"},
    });
    writeBytes(mspPath, pfs0);

    MspInspectResult insp;
    assert(inspectMspFile(mspPath, insp));
    assert(insp.ok);
    assert(insp.manifest.titleId == "01006AC025AAC000");
    assert(insp.entries.size() == 4);
    assert(insp.skippedEntries.size() == 2); // icon.jpg, ../evil.bin

    uint64_t reported = 0;
    MspInstallResult inst;
    assert(installMspFile(mspPath, sdRoot, [] { return false; }, inst,
                          [&](uint64_t delta) { reported += delta; }));
    assert(inst.ok);
    assert(inst.installedPaths.size() == 4);
    assert(reported == inst.bytesWritten);
    assert(readTextFile(sdRoot + "/atmosphere/contents/01006AC025AAC000/romfs.bin") ==
           "ROMFS_PAYLOAD_BYTES");
    assert(readTextFile(sdRoot + "/atmosphere/contents/01006AC025AAC000/exefs/main") ==
           "EXEFS_MAIN");
    assert(readTextFile(sdRoot + "/atmosphere/exefs_patches/rus_patch/1234ABCD.ips") ==
           "IPS_PATCH");
    assert(readTextFile(sdRoot + "/atmosphere/contents/01006AC025AAC000/config.ini") ==
           "[mod]\nenabled=1\n");
    assert(!fileExists(sdRoot + "/atmosphere/contents/01006AC025AAC000/icon.jpg"));
    assert(!fileExists(sdRoot + "/evil.bin"));

    // Corrupt non-PFS0 file must fail cleanly.
    const std::string badPath = root + "/bad.msp";
    writeBytes(badPath, {'N', 'O', 'T', '_', 'P', 'F', 'S', '0',
                         0, 0, 0, 0, 0, 0, 0, 0});
    MspInspectResult badInsp;
    assert(!inspectMspFile(badPath, badInsp));
    assert(!badInsp.ok);
}

void testDebridTransferMspInstallAndDownloadOnly() {
    char tmpl[] = "/tmp/pipensx_msp_debrid_XXXXXX";
    char* dir = mkdtemp(tmpl);
    assert(dir != nullptr);
    const std::string root(dir);

    const auto pfs0 = buildSyntheticPfs0({
        {"manifest", "titleid=01006AC025AAC000\n"},
        {"romfs.bin", "DEBRID_MSP_ROMFS"},
    });
    const uint64_t modSize = static_cast<uint64_t>(pfs0.size());

    UltraNxTransport transport = [&](const UltraNxHttpRequest& req,
                                     UltraNxHttpResponse& resp,
                                     std::string& /*err*/) {
        if (req.url.find("/games/by_title_id/01006AC025AAC000") !=
            std::string::npos) {
            resp.status = 200;
            resp.body =
                R"({"title_id":"01006AC025AAC000","name":{"en":"Marsupilami 2"},"files":{"has_base":false,"has_update":false,"has_dlcs":false,"dlcs":[],"has_mods":true,"mods_size":)" +
                std::to_string(modSize) +
                R"(,"mods":[{"name":"Rus Lang Mod.msp","size":)" +
                std::to_string(modSize) +
                R"(,"resource_id":"mod-1:abc","extension":"msp"}]}})";
            return true;
        }
        if (req.url.find("/games/download/01006AC025AAC000/mod-1%3Aabc") !=
            std::string::npos) {
            resp.status = 302;
            resp.location = "https://cdn.ultranx.ru/tmp/rus.msp";
            return true;
        }
        resp.status = 404;
        return true;
    };

    RangeFetcher fetcher = [&](const std::string& /*url*/, uint64_t offset,
                               uint64_t endExclusive,
                               const std::function<bool(const uint8_t*, size_t)>& sink,
                               const std::function<bool()>& /*cancelled*/,
                               std::string& /*err*/) {
        const uint64_t end = endExclusive == 0
                                 ? modSize
                                 : std::min<uint64_t>(endExclusive, modSize);
        if (offset >= end)
            return true;
        return sink(pfs0.data() + offset, static_cast<size_t>(end - offset));
    };

    UltraNxCredentials creds{"device_tok_ok", "XAW123456"};
    UltraNxProvider provider(creds, transport);
    DebridTransfer transfer(provider, fetcher);

    // 1) StreamInstall with FileAction::Install extracts to sdRoot and cleans temp .msp.
    {
        DebridTaskSpec spec;
        spec.taskId = "task-msp-install";
        spec.debridId = "01006AC025AAC000";
        spec.dataPath = root + "/dl_install";
        spec.workingRoot = root + "/work";
        spec.sdRoot = root + "/sd_install";
        spec.mode = TransferMode::StreamInstall;
        spec.fileSelection = {static_cast<uint8_t>(FileAction::Install)};

        std::string debridIdOut, err;
        uint32_t committed = 0;
        const DebridRunResult res = transfer.run(
            spec, [] { return false; },
            [&](const DebridProgress& p) { committed = p.packagesInstalled; },
            debridIdOut, err);
        assert(res == DebridRunResult::Finished);
        assert(committed == 1);
        assert(readTextFile(spec.sdRoot +
                            "/atmosphere/contents/01006AC025AAC000/romfs.bin") ==
               "DEBRID_MSP_ROMFS");
        assert(!fileExists(spec.dataPath + "/Rus Lang Mod.msp"));
    }

    // 2) DownloadOnly keeps the raw .msp file without extracting.
    {
        DebridTaskSpec spec;
        spec.taskId = "task-msp-download";
        spec.debridId = "01006AC025AAC000";
        spec.dataPath = root + "/dl_only";
        spec.workingRoot = root + "/work";
        spec.sdRoot = root + "/sd_only";
        spec.mode = TransferMode::DownloadOnly;
        spec.fileSelection = {static_cast<uint8_t>(FileAction::Download)};

        std::string debridIdOut, err;
        const DebridRunResult res = transfer.run(
            spec, [] { return false; }, [](const DebridProgress&) {},
            debridIdOut, err);
        assert(res == DebridRunResult::Finished);
        assert(fileExists(spec.dataPath + "/Rus Lang Mod.msp"));
        assert(!fileExists(spec.sdRoot +
                           "/atmosphere/contents/01006AC025AAC000/romfs.bin"));
    }
}

void testMspConflictAndRank() {
    assert(packageInstallRank("Base [01000A10041EA000][v0].nsz") <
           packageInstallRank("Update [01000A10041EA800][v327680].nsz"));
    assert(packageInstallRank("Update [01000A10041EA800][v327680].nsz") <
           packageInstallRank("Skyrim Fixes Part 1.msp"));

    char tmpl[] = "/tmp/pipensx_msp_conflict_XXXXXX";
    char* dir = mkdtemp(tmpl);
    assert(dir != nullptr);
    const std::string root(dir);
    const std::vector<uint8_t> modA = buildSyntheticPfs0({
        {"manifest", "titleid=01000A10041EA000\n"},
        {"romfs.bin", "MOD_A"},
    });
    const std::vector<uint8_t> modB = buildSyntheticPfs0({
        {"manifest", "titleid=01000A10041EA000\n"},
        {"romfs.bin", "MOD_B"},
    });

    UltraNxTransport unxTransport = [&](const UltraNxHttpRequest& req,
                                        UltraNxHttpResponse& resp,
                                        std::string& /*err*/) {
        if (req.url.find("/games/by_title_id/01000A10041EA000") !=
            std::string::npos) {
            resp.status = 200;
            resp.body =
                std::string(R"({"title_id":"01000A10041EA000","name":{"en":"Skyrim"},)") +
                R"("files":{"has_base":false,"has_update":false,"dlcs":[])" +
                R"(,"mods":[{"name":"ModA.msp","size":)" + std::to_string(modA.size()) +
                R"(,"resource_id":"mod-1:a","extension":"msp"},)" +
                R"({"name":"ModB.msp","size":)" + std::to_string(modB.size()) +
                R"(,"resource_id":"mod-2:b","extension":"msp"}]}})";
            return true;
        }
        if (req.url.find("mod-1%3Aa") != std::string::npos) {
            resp.status = 302;
            resp.location = "https://cdn.ultranx.ru/tmp/a.msp";
            return true;
        }
        if (req.url.find("mod-2%3Ab") != std::string::npos) {
            resp.status = 302;
            resp.location = "https://cdn.ultranx.ru/tmp/b.msp";
            return true;
        }
        resp.status = 404;
        return true;
    };

    RangeFetcher fetcher = [&](const std::string& url, uint64_t offset,
                               uint64_t end,
                               const std::function<bool(const uint8_t*, size_t)>& sink,
                               const std::function<bool()>&, std::string&) {
        const auto& blob = url.find("a.msp") != std::string::npos ? modA : modB;
        const uint64_t clampedEnd =
            end == 0 ? blob.size() : std::min<uint64_t>(end, blob.size());
        if (offset >= clampedEnd)
            return true;
        return sink(blob.data() + offset, static_cast<size_t>(clampedEnd - offset));
    };

    UltraNxProvider provider(UltraNxCredentials{"tok", "APP-1"}, unxTransport);
    DebridTransfer transfer(provider, fetcher);
    DebridTaskSpec spec;
    spec.taskId = "task-msp-conflict";
    spec.debridId = "01000A10041EA000";
    spec.dataPath = root + "/dl";
    spec.workingRoot = root + "/work";
    spec.sdRoot = root + "/sd";
    spec.mode = TransferMode::StreamInstall;
    spec.fileSelection = {
        static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Install),
    };
    std::string debridIdOut, err;
    uint32_t committed = 0;
    const DebridRunResult res = transfer.run(
        spec, [] { return false; },
        [&](const DebridProgress& p) { committed = p.packagesInstalled; },
        debridIdOut, err);
    assert(res == DebridRunResult::Finished);
    assert(committed == 2);
    assert(readTextFile(spec.sdRoot +
                        "/atmosphere/contents/01000A10041EA000/romfs.bin") ==
           "MOD_B");
}

} // namespace

int main() {
    testManifestAndMapping();
    testInspectAndInstall();
    testDebridTransferMspInstallAndDownloadOnly();
    testMspConflictAndRank();
    std::printf("test_msp_package: ok\n");
    return 0;
}
