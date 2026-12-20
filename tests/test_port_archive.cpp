#include "../src/app/port_archive.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <zlib.h>

namespace fs = std::filesystem;
using namespace pipensx;

namespace {

void writeFile(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

bool run(const std::string& cmd) {
    return std::system(cmd.c_str()) == 0;
}

std::string buildStoredRar4(
    const std::vector<std::pair<std::string, std::string>>& entries) {
    auto put16 = [](std::string& dst, uint16_t v) {
        dst.push_back(static_cast<char>(v & 0xFFu));
        dst.push_back(static_cast<char>((v >> 8) & 0xFFu));
    };
    auto put32 = [](std::string& dst, uint32_t v) {
        dst.push_back(static_cast<char>(v & 0xFFu));
        dst.push_back(static_cast<char>((v >> 8) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 16) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 24) & 0xFFu));
    };
    auto crc16Of = [](const std::string& body) -> uint16_t {
        const uLong c = ::crc32(0L, reinterpret_cast<const Bytef*>(body.data()),
                                static_cast<uInt>(body.size()));
        return static_cast<uint16_t>(c & 0xFFFFu);
    };

    std::string out;
    // RAR4 signature
    const unsigned char sig[7] = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00};
    out.append(reinterpret_cast<const char*>(sig), sizeof(sig));

    // Main archive header (type 0x73, size 13)
    {
        std::string hdr;
        hdr.push_back(static_cast<char>(0x73));
        put16(hdr, 0x0000);
        put16(hdr, 13);
        put16(hdr, 0);
        put32(hdr, 0);
        put16(out, crc16Of(hdr));
        out += hdr;
    }

    // Stored file headers (type 0x74, method 0x30)
    for (const auto& kv : entries) {
        const std::string& name = kv.first;
        const std::string& data = kv.second;
        const uint16_t hdrSize = static_cast<uint16_t>(32 + name.size());
        const uint32_t fileCrc = static_cast<uint32_t>(
            ::crc32(0L, reinterpret_cast<const Bytef*>(data.data()),
                    static_cast<uInt>(data.size())));
        std::string hdr;
        hdr.push_back(static_cast<char>(0x74));
        put16(hdr, 0x8000); // LONG_BLOCK
        put16(hdr, hdrSize);
        put32(hdr, static_cast<uint32_t>(data.size()));
        put32(hdr, static_cast<uint32_t>(data.size()));
        hdr.push_back(0x03); // Unix host OS
        put32(hdr, fileCrc);
        put32(hdr, 0x50210000u); // DOS timestamp
        hdr.push_back(20);       // UNP_VER 2.0
        hdr.push_back(0x30);     // Store
        put16(hdr, static_cast<uint16_t>(name.size()));
        put32(hdr, 0x000081A4u); // regular file mode
        hdr += name;
        put16(out, crc16Of(hdr));
        out += hdr;
        out += data;
    }

    // End-of-archive header (type 0x7B, size 7)
    {
        std::string hdr;
        hdr.push_back(static_cast<char>(0x7B));
        put16(hdr, 0x4000);
        put16(hdr, 7);
        put16(out, crc16Of(hdr));
        out += hdr;
    }
    return out;
}

} // namespace

int main() {
    assert(portArchiveSolidFitsRam(0, 0));
    assert(!portArchiveSolidFitsRam(100, kPortArchiveSolidRamReserveBytes));

    const fs::path root = "/tmp/pipensx-port-archive";
    fs::remove_all(root);
    fs::create_directories(root / "src/game");
    fs::create_directories(root / "src/other");
    fs::create_directories(root / "out");

    const std::string payload(2 * 1024 * 1024 + 123, 'P');
    const std::string small = "hello-port";
    const std::string nro = "NRO-PAYLOAD";
    writeFile(root / "src/game/game.nro", nro);
    writeFile(root / "src/game/data.bin", payload);
    writeFile(root / "src/game/readme.txt", small);
    writeFile(root / "src/other/skip.bin", std::string(64 * 1024, 'X'));

    const fs::path archive = root / "game-data.7z";
    // Solid LZMA2 so extract takes the streaming path (>1 MiB folder).
    assert(run("cd '" + (root / "src").string() +
               "' && 7z a -t7z -m0=LZMA2 -ms=on '" + archive.string() +
               "' game other >/dev/null"));

    PortArchiveProbe probe;
    assert(probePortArchive(archive.string(), probe));
    assert(probe.ok);
    assert(probe.kind == PortArchiveKind::PortNro);
    assert(probe.switchFiles == 3);
    assert(probe.layeredFiles == 0);
    assert(probe.unpackBytes == nro.size() + payload.size() + small.size());
    assert(probe.files[0].rfind("game/", 0) == 0);
    assert(probe.maxSolidBlockBytes >= payload.size());

    std::atomic<bool> cancelled{false};
    std::string error;
    uint64_t progressed = 0;
    assert(extractPortArchive(
        archive.string(), (root / "out").string(), cancelled,
        [&](uint64_t n) { progressed += n; }, nullptr, error));
    assert(error.empty());
    assert(progressed == nro.size() + payload.size() + small.size());
    assert(readFile(root / "out/game/game.nro") == nro);
    assert(readFile(root / "out/game/data.bin") == payload);
    assert(readFile(root / "out/game/readme.txt") == small);
    assert(!fs::exists(root / "out/../other/skip.bin"));
    assert(!fs::exists(root / "out/other/skip.bin"));

    // The loose launcher wins without dropping unique archived assets.
    fs::create_directories(root / "merge");
    writeFile(root / "merge/game/game.nro", "new-loose-launcher");
    progressed = 0;
    assert(extractPortArchive(
        archive.string(), (root / "merge").string(), (root / "merge").string(),
        cancelled, [&](uint64_t n) { progressed += n; }, nullptr, error,
        {"switch:game/game.nro"}));
    assert(readFile(root / "merge/game/game.nro") == "new-loose-launcher");
    assert(readFile(root / "merge/game/data.bin") == payload);
    assert(progressed == payload.size() + small.size());

    // A second extraction must report a conflict instead of replacing files
    // that may now contain user configuration or saves.
    progressed = 0;
    error.clear();
    assert(!extractPortArchive(
        archive.string(), (root / "out").string(), cancelled,
        [&](uint64_t n) { progressed += n; }, nullptr, error));
    assert(!error.empty());
    assert(readFile(root / "out/game/data.bin") == payload);

    const fs::path layeredRoot = root / "layered";
    fs::create_directories(
        layeredRoot / "src/atmosphere/contents/0100B00B51230000/romfs");
    const std::string loc = "RU-TEXT";
    writeFile(layeredRoot /
                  "src/atmosphere/contents/0100B00B51230000/romfs/loc.txt",
              loc);
    const fs::path layeredZip = layeredRoot / "rusifikator.zip";
    assert(run("cd '" + (layeredRoot / "src").string() +
               "' && 7z a -tzip '" + layeredZip.string() +
               "' atmosphere >/dev/null"));
    PortArchiveProbe layered;
    assert(probePortArchive(layeredZip.string(), layered));
    assert(layered.ok);
    assert(layered.kind == PortArchiveKind::LayeredFs);
    assert(layered.switchFiles == 0);
    assert(layered.layeredFiles == 1);
    assert(layered.files.size() == 1);
    assert(layered.files[0] ==
           "atmosphere/contents/0100B00B51230000/romfs/loc.txt");
    assert(!layered.destinationSdRoot.empty() &&
           layered.destinationSdRoot[0] != 0);
    const fs::path layeredOut = layeredRoot / "sd";
    error.clear();
    assert(extractPortArchive(layeredZip.string(),
                              (layeredRoot / "switch").string(),
                              layeredOut.string(), cancelled, nullptr, nullptr,
                              error));
    assert(error.empty());
    assert(readFile(layeredOut /
                    "atmosphere/contents/0100B00B51230000/romfs/loc.txt") ==
           loc);
    assert(!fs::exists(layeredRoot / "switch/atmosphere"));

    const fs::path mixedRoot = root / "mixed";
    fs::create_directories(mixedRoot / "src/data");
    fs::create_directories(
        mixedRoot / "src/atmosphere/contents/0100B00B51230000/romfs");
    writeFile(mixedRoot / "src/Game.nro", nro);
    writeFile(mixedRoot / "src/data/x.bin", "DATA");
    writeFile(mixedRoot / "src/atmosphere/contents/0100B00B51230000/romfs/loc.txt",
              loc);
    const fs::path mixedZip = mixedRoot / "mixed.zip";
    assert(run("cd '" + (mixedRoot / "src").string() +
               "' && 7z a -tzip '" + mixedZip.string() +
               "' Game.nro data atmosphere >/dev/null"));
    PortArchiveProbe mixed;
    assert(probePortArchive(mixedZip.string(), mixed));
    assert(mixed.ok);
    assert(mixed.kind == PortArchiveKind::Mixed);
    assert(mixed.switchFiles == 2);
    assert(mixed.layeredFiles == 1);
    const fs::path mixedSwitch = mixedRoot / "switch";
    const fs::path mixedSd = mixedRoot / "sd";
    error.clear();
    assert(extractPortArchive(mixedZip.string(), mixedSwitch.string(),
                              mixedSd.string(), cancelled, nullptr, nullptr,
                              error));
    assert(error.empty());
    assert(readFile(mixedSwitch / "Game.nro") == nro);
    assert(readFile(mixedSwitch / "data/x.bin") == "DATA");
    assert(readFile(mixedSd /
                    "atmosphere/contents/0100B00B51230000/romfs/loc.txt") ==
           loc);
    assert(!fs::exists(mixedSwitch / "atmosphere"));

    PortArchiveProbe junk;
    const fs::path junkZip = root / "junk.zip";
    assert(run("cd '" + (root / "src/other").string() +
               "' && 7z a -tzip '" + junkZip.string() +
               "' skip.bin >/dev/null"));
    assert(!probePortArchive(junkZip.string(), junk));
    assert(!junk.ok);
    assert(junk.kind == PortArchiveKind::None);

    const fs::path manualSeven = root / "manual-data.7z";
    assert(run("cd '" + (root / "src/other").string() + "' && 7z a -t7z '" + manualSeven.string() + "' skip.bin >/dev/null"));
    PortArchiveProbe manual;
    assert(probePortArchive(manualSeven.string(), manual, "/ports/manual"));
    assert(manual.sourceFiles == std::vector<std::string>{"skip.bin"});
    assert(manual.files == std::vector<std::string>{"ports/manual/skip.bin"});
    assert(manual.destinationSdRoot == std::vector<uint8_t>{1});
    const fs::path manualRoot = root / "manual-sd";
    fs::create_directories(manualRoot / "switch");
    error.clear();
    assert(extractPortArchive(manualSeven.string(), (manualRoot / "switch").string(), manualRoot.string(),
                             cancelled, nullptr, nullptr, error, {}, "/ports/manual"));
    assert(readFile(manualRoot / "ports/manual/skip.bin") == readFile(root / "src/other/skip.bin"));
    assert(!probePortArchive(manualSeven.string(), manual, "/switch/pipensx"));

    // BUG-078: streaming ZIP extraction (>256 KiB multi-chunk stored +
    // deflated payloads, skipped entries seeked past, 0-byte entries, and
    // mid-stream cancellation cleanup).
    {
        const fs::path zipRoot = root / "zip-stream";
        fs::create_directories(zipRoot / "src/game");
        fs::create_directories(zipRoot / "src/other");

        // Build >1 MiB non-trivial patterned data so both stored and deflated
        // paths exercise multiple 256 KiB streaming buffer refills/flushes.
        std::string largeData(1100 * 1024 + 37, '\0');
        uint32_t rng = 0x12345678u;
        for (size_t i = 0; i < largeData.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            largeData[i] = static_cast<char>((i & 3) == 0 ? (rng >> 24) : (i & 0x7f));
        }
        std::string skippedData(600 * 1024, 'S');

        writeFile(zipRoot / "src/game/game.nro", nro);
        writeFile(zipRoot / "src/game/large.pak", largeData);
        writeFile(zipRoot / "src/game/empty.dat", "");
        writeFile(zipRoot / "src/other/ignored.bin", skippedData);

        const fs::path storedZip = zipRoot / "stored.zip";
        assert(run("cd '" + (zipRoot / "src").string() +
                   "' && 7z a -tzip -mx=0 '" + storedZip.string() +
                   "' other game >/dev/null"));
        const fs::path deflatedZip = zipRoot / "deflated.zip";
        assert(run("cd '" + (zipRoot / "src").string() +
                   "' && 7z a -tzip -mx=5 '" + deflatedZip.string() +
                   "' other game >/dev/null"));

        for (const auto& item :
             std::vector<std::pair<fs::path, std::string>>{
                 {storedZip, "out-stored"},
                 {deflatedZip, "out-deflated"},
             }) {
            const fs::path outDir = zipRoot / item.second;
            fs::create_directories(outDir);
            PortArchiveProbe zipProbe;
            assert(probePortArchive(item.first.string(), zipProbe));
            assert(zipProbe.ok && zipProbe.kind == PortArchiveKind::PortNro);
            assert(zipProbe.switchFiles == 3);

            uint64_t streamedBytes = 0;
            size_t progressCalls = 0;
            error.clear();
            cancelled.store(false);
            assert(extractPortArchive(
                item.first.string(), outDir.string(), cancelled,
                [&](uint64_t n) {
                    streamedBytes += n;
                    ++progressCalls;
                },
                nullptr, error));
            assert(error.empty());
            assert(streamedBytes == nro.size() + largeData.size());
            assert(progressCalls >= 4); // Multiple <=256 KiB chunks streamed.
            assert(readFile(outDir / "game/game.nro") == nro);
            assert(readFile(outDir / "game/large.pak") == largeData);
            assert(fs::exists(outDir / "game/empty.dat"));
            assert(readFile(outDir / "game/empty.dat").empty());
            assert(!fs::exists(outDir / "other/ignored.bin"));
        }

        // Mid-stream cancellation must abort cleanly and remove temp files.
        const fs::path cancelDir = zipRoot / "out-cancel";
        fs::create_directories(cancelDir);
        std::atomic<bool> cancelMid{false};
        uint64_t cancelBytes = 0;
        error.clear();
        assert(!extractPortArchive(
            deflatedZip.string(), cancelDir.string(), cancelMid,
            [&](uint64_t n) {
                cancelBytes += n;
                if (cancelBytes >= 256 * 1024)
                    cancelMid.store(true);
            },
            nullptr, error));
        assert(error == "Cancelled.");
        assert(!fs::exists(cancelDir / "game/large.pak"));
        assert(!fs::exists(cancelDir / "game/large.pak.pipensx-part"));
    }

    // RAR4 port + LayeredFS + cheats probing, extraction, and overwrite refusal.
    {
        const fs::path rarRoot = root / "rar-port";
        const fs::path rarFile = rarRoot / "switch.rar";
        const std::string cheatText = "[60 FPS]\n04000000 00123456 00000001\n";
        writeFile(rarFile, buildStoredRar4({
            {"switch/demo/demo.nro", nro},
            {"atmosphere/contents/0100B00B51230000/romfs/loc.txt", loc},
            {"atmosphere/contents/0100B00B51230000/cheats/1234.txt", cheatText},
            {"extras/readme.txt", "ignored"},
        }));

        PortArchiveProbe rarProbe;
        assert(probePortArchive(rarFile.string(), rarProbe));
        assert(rarProbe.ok);
        assert(rarProbe.kind == PortArchiveKind::Mixed);
        assert(rarProbe.switchFiles == 1);
        assert(rarProbe.layeredFiles == 2);
        assert(rarProbe.files.size() == 3);

        const fs::path rarSwitch = rarRoot / "switch";
        const fs::path rarSd = rarRoot / "sd";
        fs::create_directories(rarSwitch);
        fs::create_directories(rarSd);
        uint64_t rarBytes = 0;
        error.clear();
        cancelled.store(false);
        assert(extractPortArchive(
            rarFile.string(), rarSwitch.string(), rarSd.string(), cancelled,
            [&](uint64_t n) { rarBytes += n; }, nullptr, error));
        assert(error.empty());
        assert(rarBytes == nro.size() + loc.size() + cheatText.size());
        assert(readFile(rarSwitch / "demo/demo.nro") == nro);
        assert(readFile(rarSd / "atmosphere/contents/0100B00B51230000/romfs/loc.txt") == loc);
        assert(readFile(rarSd / "atmosphere/contents/0100B00B51230000/cheats/1234.txt") == cheatText);
        assert(!fs::exists(rarSwitch / "extras/readme.txt"));

        // Second extraction must refuse to overwrite existing destination files.
        writeFile(rarSwitch / "demo/demo.nro", "USER-EDITED");
        error.clear();
        assert(!extractPortArchive(
            rarFile.string(), rarSwitch.string(), rarSd.string(), cancelled,
            nullptr, nullptr, error));
        assert(!error.empty());
        assert(readFile(rarSwitch / "demo/demo.nro") == "USER-EDITED");

        // Real compressed RAR5 fixture with manual destination directory.
        const fs::path rar5Fixture = "tests/fixtures/retro/rar5-compressed.rar";
        if (fs::exists(rar5Fixture)) {
            PortArchiveProbe rar5Probe;
            assert(probePortArchive(rar5Fixture.string(), rar5Probe, "/ports/rar5"));
            assert(rar5Probe.ok && !rar5Probe.files.empty());
            const fs::path rar5Sd = rarRoot / "rar5-sd";
            fs::create_directories(rar5Sd / "switch");
            error.clear();
            assert(extractPortArchive(
                rar5Fixture.string(), (rar5Sd / "switch").string(), rar5Sd.string(),
                cancelled, nullptr, nullptr, error, {}, "/ports/rar5"));
            assert(error.empty());
            assert(fs::exists(rar5Sd / rar5Probe.files[0]));
        }
    }

    fs::remove_all(root);
    std::cout << "port archive tests passed\n";
    return 0;
}
