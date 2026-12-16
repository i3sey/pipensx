// Tests for InstallJournal bencode serialize/load (IMPROVEMENT_PLAN F-B).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

#include "install/install_journal.hpp"

using pipensx::install::InstallJournal;
using pipensx::install::PackageStreamState;

namespace {

InstallJournal makeSample() {
    InstallJournal journal;
    journal.packageId = "magnet:?xt=urn:btih:00112233445566778899";
    journal.packageSize = 123456789;
    journal.compressed = true;
    journal.backendState = std::string("opaque\0blob\xff", 12);

    PackageStreamState& s = journal.state;
    s.consumed = 987654;
    s.headerSize = 208;
    s.dataPosition = 987000;
    s.currentInputRemaining = 4096;
    s.entryIndex = 1;
    s.fileOpen = true;
    s.skipped = false;
    s.decoderPresent = true;
    s.decoderHeaderReady = true;
    s.blockMode = true;
    s.outputSize = 5000000;
    s.outputPosition = 2500000;
    s.blockSize = 65536;
    s.nextBlock = 38;
    s.entries.push_back({0, 700000, "00112233445566778899aabbccddeeff.ncz"});
    s.entries.push_back({700000, 300, "meta.cnmt.nca"});
    PackageStreamState::Section section;
    section.offset = 0x4000;
    section.size = 4980000;
    section.cryptoType = 3;
    for (size_t i = 0; i < 16; ++i) {
        section.key[i] = static_cast<uint8_t>(i * 13 + 7);
        section.counter[i] = static_cast<uint8_t>(i * 5 + 3);
    }
    s.sections.push_back(section);
    section.offset = 0x4000 + 4980000;
    section.size = 20000;
    section.cryptoType = 1;
    section.key.fill(0);
    section.counter.fill(0);
    s.sections.push_back(section);
    s.blockSizes = {65536, 65210, 64000, 12345};
    return journal;
}

void expectEqual(const InstallJournal& a, const InstallJournal& b) {
    assert(a.packageId == b.packageId);
    assert(a.packageSize == b.packageSize);
    assert(a.compressed == b.compressed);
    assert(a.backendState == b.backendState);
    const PackageStreamState& x = a.state;
    const PackageStreamState& y = b.state;
    assert(x.consumed == y.consumed);
    assert(x.headerSize == y.headerSize);
    assert(x.dataPosition == y.dataPosition);
    assert(x.currentInputRemaining == y.currentInputRemaining);
    assert(x.entryIndex == y.entryIndex);
    assert(x.fileOpen == y.fileOpen);
    assert(x.skipped == y.skipped);
    assert(x.decoderPresent == y.decoderPresent);
    assert(x.decoderHeaderReady == y.decoderHeaderReady);
    assert(x.blockMode == y.blockMode);
    assert(x.outputSize == y.outputSize);
    assert(x.outputPosition == y.outputPosition);
    assert(x.blockSize == y.blockSize);
    assert(x.nextBlock == y.nextBlock);
    assert(x.entries.size() == y.entries.size());
    for (size_t i = 0; i < x.entries.size(); ++i) {
        assert(x.entries[i].offset == y.entries[i].offset);
        assert(x.entries[i].size == y.entries[i].size);
        assert(x.entries[i].name == y.entries[i].name);
    }
    assert(x.sections.size() == y.sections.size());
    for (size_t i = 0; i < x.sections.size(); ++i) {
        assert(x.sections[i].offset == y.sections[i].offset);
        assert(x.sections[i].size == y.sections[i].size);
        assert(x.sections[i].cryptoType == y.sections[i].cryptoType);
        assert(x.sections[i].key == y.sections[i].key);
        assert(x.sections[i].counter == y.sections[i].counter);
    }
    assert(x.blockSizes == y.blockSizes);
}

void testRoundtrip() {
    InstallJournal journal = makeSample();
    std::string blob = journal.serialize();
    InstallJournal loaded;
    assert(loaded.load(blob.data(), blob.size()));
    expectEqual(journal, loaded);
}

void testRoundtripDefaults() {
    InstallJournal journal;  // all defaults, empty vectors
    std::string blob = journal.serialize();
    InstallJournal loaded;
    loaded.packageId = "stale";  // must be overwritten
    assert(loaded.load(blob.data(), blob.size()));
    expectEqual(journal, loaded);
}

void testTruncationNeverLoads() {
    std::string blob = makeSample().serialize();
    for (size_t size = 0; size < blob.size(); ++size) {
        InstallJournal loaded;
        assert(!loaded.load(blob.data(), size));
    }
}

void testRejectsMalformed() {
    std::string blob = makeSample().serialize();
    {
        // Trailing garbage.
        std::string bad = blob + "x";
        InstallJournal loaded;
        assert(!loaded.load(bad.data(), bad.size()));
    }
    {
        // Wrong version.
        std::string bad = blob;
        size_t pos = bad.rfind("1:vi1e");
        assert(pos != std::string::npos);
        bad[pos + 4] = '2';
        InstallJournal loaded;
        assert(!loaded.load(bad.data(), bad.size()));
    }
    {
        // Boolean out of range.
        std::string bad = blob;
        size_t pos = bad.find("10:compressedi1e");
        assert(pos != std::string::npos);
        bad[pos + 14] = '7';
        InstallJournal loaded;
        assert(!loaded.load(bad.data(), bad.size()));
    }
    {
        // Missing state dict entirely.
        std::string bad = "d7:backend0:10:compressedi0e7:package2:idi"
                          "4:sizei0e1:vi1ee";
        InstallJournal loaded;
        assert(!loaded.load(bad.data(), bad.size()));
    }
    {
        // Section key of wrong length (15 bytes).
        std::string bad = blob;
        size_t pos = bad.find("3:key16:");
        assert(pos != std::string::npos);
        bad.replace(pos, 8, "3:key15:");
        bad.erase(pos + 8, 1);
        InstallJournal loaded;
        assert(!loaded.load(bad.data(), bad.size()));
    }
    {
        // Not bencode at all.
        InstallJournal loaded;
        const char garbage[] = "not a journal";
        assert(!loaded.load(garbage, sizeof garbage - 1));
        assert(!loaded.load(nullptr, 0));
    }
    {
        // Failed load leaves the previous contents untouched.
        InstallJournal loaded = makeSample();
        assert(!loaded.load(blob.data(), blob.size() - 1));
        expectEqual(loaded, makeSample());
    }
}

void testFileHelpers() {
    const std::string path = "/tmp/pipensx_test_install_journal.bin";
    std::remove(path.c_str());
    InstallJournal journal = makeSample();
    assert(pipensx::install::saveInstallJournal(path, journal));
    InstallJournal loaded;
    assert(pipensx::install::loadInstallJournal(path, loaded));
    expectEqual(journal, loaded);
    // Overwrite with different contents.
    journal.state.consumed += 1000;
    journal.packageId = "other";
    assert(pipensx::install::saveInstallJournal(path, journal));
    assert(pipensx::install::loadInstallJournal(path, loaded));
    expectEqual(journal, loaded);
    assert(pipensx::install::removeInstallJournal(path));
    assert(!pipensx::install::loadInstallJournal(path, loaded));
    assert(pipensx::install::removeInstallJournal(path));  // idempotent
}

using pipensx::install::InstallMarker;

void expectMarkerEqual(const InstallMarker& a, const InstallMarker& b) {
    assert(a.taskId == b.taskId);
    assert(a.packageId == b.packageId);
    assert(a.packageSize == b.packageSize);
    assert(a.consumed == b.consumed);
    assert(a.heapAvailableBytes == b.heapAvailableBytes);
    assert(a.kernelHeadroomBytes == b.kernelHeadroomBytes);
    assert(a.storageFreeBytes == b.storageFreeBytes);
}

InstallMarker makeMarkerSample() {
    InstallMarker marker;
    marker.taskId = "00112233445566778899aabbccddeeff00112233";
    marker.packageId = "Game/update.nsp";
    marker.packageSize = 40ull * 1024 * 1024 * 1024;
    marker.consumed = 6ull * 1024 * 1024;
    marker.heapAvailableBytes = 123ull * 1024 * 1024;
    marker.kernelHeadroomBytes = 456ull * 1024 * 1024;
    marker.storageFreeBytes = 7ull * 1024 * 1024 * 1024;
    return marker;
}

void testMarkerRoundtrip() {
    InstallMarker marker = makeMarkerSample();
    const std::string blob = marker.serialize();
    InstallMarker loaded;
    assert(loaded.load(blob.data(), blob.size()));
    expectMarkerEqual(marker, loaded);

    // Unknown headroom (probe unavailable) is preserved as 0.
    marker = makeMarkerSample();
    marker.heapAvailableBytes = 0;
    marker.kernelHeadroomBytes = 0;
    marker.storageFreeBytes = 0;
    const std::string unknown = marker.serialize();
    assert(loaded.load(unknown.data(), unknown.size()));
    expectMarkerEqual(marker, loaded);
}

void testMarkerRejectsMalformed() {
    const std::string blob = makeMarkerSample().serialize();
    for (size_t size = 0; size < blob.size(); ++size) {
        InstallMarker loaded;
        assert(!loaded.load(blob.data(), size));
    }
    {
        std::string bad = blob + "x";  // trailing garbage
        InstallMarker loaded;
        assert(!loaded.load(bad.data(), bad.size()));
    }
    {
        std::string bad = blob;
        const size_t pos = bad.rfind("1:vi1e");
        assert(pos != std::string::npos);
        bad[pos + 4] = '2';  // wrong version
        InstallMarker loaded;
        assert(!loaded.load(bad.data(), bad.size()));
    }
    {
        InstallMarker loaded = makeMarkerSample();
        assert(!loaded.load(blob.data(), blob.size() - 1));
        expectMarkerEqual(loaded, makeMarkerSample());
    }
}

void testMarkerFileHelpers() {
    const std::string real = "/tmp/pipensx_test_install_marker.bin";
    std::remove(real.c_str());
    InstallMarker marker = makeMarkerSample();
    assert(pipensx::install::saveInstallMarker(real, marker));
    InstallMarker loaded;
    assert(pipensx::install::loadInstallMarker(real, loaded));
    expectMarkerEqual(marker, loaded);
    marker.consumed += 4096;
    assert(pipensx::install::saveInstallMarker(real, marker));
    assert(pipensx::install::loadInstallMarker(real, loaded));
    expectMarkerEqual(marker, loaded);
    assert(pipensx::install::removeInstallMarker(real));
    assert(!pipensx::install::loadInstallMarker(real, loaded));
    assert(pipensx::install::removeInstallMarker(real));  // idempotent
}

void testCompactBlockSizes() {
    InstallJournal sample = makeSample();
    const std::string blob = sample.serialize();
    // 4 uint32_t entries -> 16-byte compact binary string, not an ASCII list.
    assert(blob.find("10:blockSizes16:") != std::string::npos);
    assert(blob.find("10:blockSizesl") == std::string::npos);

    // 16,384 blocks (16 GiB block-mode NSZ at 1 MiB blocks): 64 KiB raw vs
    // ~160 KiB ASCII bencode.
    InstallJournal large = makeSample();
    large.state.blockSizes.clear();
    large.state.blockSizes.reserve(16384);
    for (uint32_t i = 0; i < 16384; ++i)
        large.state.blockSizes.push_back(i * 100003u + 65536u);
    large.state.blockSizes[0] = 0;
    large.state.blockSizes[1] = 1;
    large.state.blockSizes[2] = 0x12345678u;
    large.state.blockSizes[3] = UINT32_MAX;
    const std::string largeBlob = large.serialize();
    assert(largeBlob.size() < 68000);
    InstallJournal loadedLarge;
    assert(loadedLarge.load(largeBlob.data(), largeBlob.size()));
    expectEqual(large, loadedLarge);

    // Reject binary string whose length is not a multiple of 4.
    const size_t keyPos = blob.find("10:blockSizes16:");
    assert(keyPos != std::string::npos);
    for (size_t badLen : {size_t{1}, size_t{2}, size_t{3}, size_t{5}}) {
        std::string bad = blob;
        bad.replace(keyPos, 16 + 16,
                    "10:blockSizes" + std::to_string(badLen) + ":" +
                        std::string(badLen, 'A'));
        InstallJournal target = makeSample();
        assert(!target.load(bad.data(), bad.size()));
        expectEqual(target, makeSample());
    }

    // Reject wrong type (integer instead of string/list).
    {
        std::string bad = blob;
        bad.replace(keyPos, 16 + 16, "10:blockSizesi0e");
        InstallJournal target;
        assert(!target.load(bad.data(), bad.size()));
    }

    // Backward compatibility: pre-upgrade journals stored blockSizes as a
    // bencoded list of integers.
    {
        std::string legacy = blob;
        legacy.replace(keyPos, 16 + 16,
                       "10:blockSizesli65536ei65210ei64000ei12345ee");
        InstallJournal loadedLegacy;
        assert(loadedLegacy.load(legacy.data(), legacy.size()));
        expectEqual(sample, loadedLegacy);
    }
}

void testTmpRecoveryAndAtomicReplace() {
    const std::string path = "/tmp/pipensx_test_journal_recovery.bencode";
    const std::string tmp = path + ".tmp";
    pipensx::install::removeInstallJournal(path);

    // Direct rename overwrite leaves no stray .tmp file.
    InstallJournal first = makeSample();
    assert(pipensx::install::saveInstallJournal(path, first));
    assert(access(path.c_str(), F_OK) == 0);
    assert(access(tmp.c_str(), F_OK) != 0);

    InstallJournal second = makeSample();
    second.state.consumed += 4096;
    second.packageId = "updated.nsz";
    assert(pipensx::install::saveInstallJournal(path, second));
    assert(access(tmp.c_str(), F_OK) != 0);
    InstallJournal loaded;
    assert(pipensx::install::loadInstallJournal(path, loaded));
    expectEqual(second, loaded);

    // Simulated power loss between remove() and rename(): only .tmp survives.
    assert(std::rename(path.c_str(), tmp.c_str()) == 0);
    assert(access(path.c_str(), F_OK) != 0);
    assert(access(tmp.c_str(), F_OK) == 0);
    InstallJournal recovered;
    assert(pipensx::install::loadInstallJournal(path, recovered));
    expectEqual(second, recovered);
    // Loader stays read-only (does not steal .tmp from concurrent writers).
    assert(access(tmp.c_str(), F_OK) == 0);
    // A subsequent save restores the primary path and clears .tmp.
    assert(pipensx::install::saveInstallJournal(path, second));
    assert(access(path.c_str(), F_OK) == 0);
    assert(access(tmp.c_str(), F_OK) != 0);

    // Corrupt primary must NOT silently fall back to .tmp.
    assert(std::rename(path.c_str(), tmp.c_str()) == 0);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "corrupt";
    InstallJournal unchanged = first;
    assert(!pipensx::install::loadInstallJournal(path, unchanged));
    expectEqual(first, unchanged);
    // removeInstallJournal removes both primary and .tmp.
    assert(pipensx::install::removeInstallJournal(path));
    assert(access(path.c_str(), F_OK) != 0);
    assert(access(tmp.c_str(), F_OK) != 0);

    // Corrupt .tmp with absent primary fails cleanly and is removed.
    std::ofstream(tmp, std::ios::binary | std::ios::trunc) << "truncated";
    assert(!pipensx::install::loadInstallJournal(path, unchanged));
    assert(pipensx::install::removeInstallJournal(path));
    assert(access(tmp.c_str(), F_OK) != 0);

    // Same .tmp recovery & cleanup for InstallMarker.
    const std::string markerPath = "/tmp/pipensx_test_marker_recovery.bencode";
    const std::string markerTmp = markerPath + ".tmp";
    pipensx::install::removeInstallMarker(markerPath);
    InstallMarker marker = makeMarkerSample();
    assert(pipensx::install::saveInstallMarker(markerPath, marker));
    assert(std::rename(markerPath.c_str(), markerTmp.c_str()) == 0);
    InstallMarker recoveredMarker;
    assert(pipensx::install::loadInstallMarker(markerPath, recoveredMarker));
    expectMarkerEqual(marker, recoveredMarker);
    assert(pipensx::install::removeInstallMarker(markerPath));
    assert(access(markerTmp.c_str(), F_OK) != 0);
}

} // namespace

int main() {
    testRoundtrip();
    testRoundtripDefaults();
    testTruncationNeverLoads();
    testRejectsMalformed();
    testFileHelpers();
    testMarkerRoundtrip();
    testMarkerRejectsMalformed();
    testMarkerFileHelpers();
    testCompactBlockSizes();
    testTmpRecoveryAndAtomicReplace();
    std::cout << "install journal tests passed\n";
    return 0;
}
