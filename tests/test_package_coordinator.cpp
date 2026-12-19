#include "app/package_coordinator.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

void append32(std::vector<uint8_t>& out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        out.push_back(static_cast<uint8_t>(value >> (i * 8)));
}

void append64(std::vector<uint8_t>& out, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i)
        out.push_back(static_cast<uint8_t>(value >> (i * 8)));
}

std::vector<uint8_t> makePfs0(const std::string& name,
                              const std::vector<uint8_t>& file) {
    std::vector<uint8_t> out{'P', 'F', 'S', '0'};
    append32(out, 1);
    append32(out, static_cast<uint32_t>(name.size() + 1));
    append32(out, 0);
    append64(out, 0);
    append64(out, file.size());
    append32(out, 0);
    append32(out, 0);
    out.insert(out.end(), name.begin(), name.end());
    out.push_back(0);
    out.insert(out.end(), file.begin(), file.end());
    return out;
}

metainfo_t makeSingleFileMetainfo(const std::string& name, uint64_t size) {
    metainfo_t mi{};
    std::snprintf(mi.name, sizeof(mi.name), "%s", name.c_str());
    mi.piece_length = 4 * 1024 * 1024;
    mi.total_length = static_cast<int64_t>(size);
    mi.num_pieces = static_cast<uint32_t>(
        (size + static_cast<uint64_t>(mi.piece_length) - 1) /
        static_cast<uint64_t>(mi.piece_length));
    mi.piece_hashes = static_cast<uint8_t*>(std::calloc(mi.num_pieces, 20));
    assert(mi.piece_hashes);
    mi.num_files = 1;
    mi.files = static_cast<mi_file_t*>(std::calloc(1, sizeof(mi_file_t)));
    assert(mi.files);
    std::snprintf(mi.files[0].path, sizeof(mi.files[0].path), "%s",
                  name.c_str());
    mi.files[0].length = static_cast<int64_t>(size);
    mi.files[0].offset = 0;
    return mi;
}

bool feedRange(pipensx::PackageCoordinator& coordinator,
               const std::vector<uint8_t>& data, uint64_t offset,
               uint64_t end) {
    const auto& config = coordinator.configs()[0];
    const size_t chunkSize = 1024 * 1024;
    while (offset < end) {
        size_t n = static_cast<size_t>(std::min<uint64_t>(chunkSize,
                                                          end - offset));
        if (!config.sink(config.user, 0, static_cast<int64_t>(offset),
                         data.data() + offset, n))
            return false;
        offset += n;
    }
    return true;
}

} // namespace

int main() {
    char rootTemplate[] = "/tmp/pipensx-package-coordinator-test-XXXXXX";
    assert(mkdtemp(rootTemplate) != nullptr);
    const std::string root(rootTemplate);

    std::vector<uint8_t> nca(40 * 1024 * 1024, 0x5a);
    for (size_t i = 0; i < nca.size(); ++i)
        nca[i] = static_cast<uint8_t>(i * 17 + 3);
    std::vector<uint8_t> nsp = makePfs0(
        "00112233445566778899aabbccddeeff.nca", nca);

    metainfo_t mi = makeSingleFileMetainfo("game.nsp", nsp.size());
    const std::string taskId = "00112233445566778899aabbccddeeff00112233";
    const std::string journalPath =
        pipensx::install::installJournalPath(root, taskId);
    const std::string markerPath =
        pipensx::install::installMarkerPath(root, taskId);

    pipensx::install::InstallJournal saved;
    {
        pipensx::StreamBudgetArbiter arbiter;
        pipensx::PackageCoordinator coordinator(
            mi, taskId, root, true, {}, 0,
            pipensx::install::InstallStorageTarget::SdCard,
            arbiter, nullptr);
        assert(coordinator.error().empty());
        assert(coordinator.configs().size() == 1);
        assert(coordinator.configs()[0].mode == STORAGE_FILE_SINK);

        // Feed beyond the first safe point, then simulate a torrent network
        // failure. The recoverable error must preserve the journal and
        // partial backend output instead of rolling back.
        assert(feedRange(coordinator, nsp, 0, 36ull * 1024 * 1024));
        bool journalLoaded = false;
        for (int spins = 0; spins < 3000; ++spins) {
            if (pipensx::install::loadInstallJournal(journalPath, saved)) {
                journalLoaded = true;
                break;
            }
            usleep(10000);
        }
        assert(journalLoaded);
        assert(saved.state.consumed > 0);
        // F5: the liveness marker tracks the same safe point while the
        // stream is live.
        pipensx::install::InstallMarker marker;
        // The journal rename precedes the marker update on the worker.
        // Observing a durable journal does not mean the matching marker has
        // been published yet; wait for its first non-zero checkpoint too.
        bool markerReady = false;
        for (int spins = 0; spins < 3000; ++spins) {
            if (pipensx::install::loadInstallMarker(markerPath, marker) &&
                marker.consumed > 0) {
                markerReady = true;
                break;
            }
            usleep(10000);
        }
        assert(markerReady);
        assert(marker.taskId == taskId);
        assert(marker.packageId == "game.nsp");
        assert(marker.consumed > 0);
        assert(marker.packageSize == nsp.size());
        coordinator.markRecoverableError("peer connection timed out");
    }

    // A clean teardown (pause / recoverable error) keeps the journal but
    // clears the marker: the next session resumes without reporting a
    // reboot.
    assert(pipensx::install::loadInstallJournal(journalPath, saved));
    assert(saved.state.consumed > 0);
    {
        pipensx::install::InstallMarker marker;
        assert(!pipensx::install::loadInstallMarker(markerPath, marker));
    }
    uint64_t resumeOffset = saved.state.consumed;

    {
        pipensx::StreamBudgetArbiter arbiter;
        pipensx::PackageCoordinator coordinator(
            mi, taskId, root, true, {}, 0,
            pipensx::install::InstallStorageTarget::SdCard,
            arbiter, nullptr);
        assert(coordinator.error().empty());
        assert(coordinator.configs()[0].ready_bytes == resumeOffset);
        assert(feedRange(coordinator, nsp, resumeOffset, nsp.size()));
        coordinator.finishBegin();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        auto drain = coordinator.finishPoll();
        while (drain == pipensx::PackageCoordinator::DrainState::Running &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            drain = coordinator.finishPoll();
        }
        assert(drain == pipensx::PackageCoordinator::DrainState::Done);
    }
    // A committed package leaves neither artifact behind.
    assert(!pipensx::install::loadInstallJournal(journalPath, saved));
    {
        pipensx::install::InstallMarker marker;
        assert(!pipensx::install::loadInstallMarker(markerPath, marker));
    }

    // F5: a hard reboot runs no destructor at all. The coordinator is
    // deliberately leaked, so only the on-disk journal and liveness marker
    // survive; the next session must resume from the journaled safe point
    // instead of re-streaming the package from zero.
    {
        const std::string killRoot = root + "-hard-kill";
        std::filesystem::remove_all(killRoot);
        std::filesystem::create_directories(killRoot);
        const std::string killTaskId =
            "cccccccccccccccccccccccccccccccccccccccc";
        const std::string killJournalPath =
            pipensx::install::installJournalPath(killRoot, killTaskId);
        const std::string killMarkerPath =
            pipensx::install::installMarkerPath(killRoot, killTaskId);
        metainfo_t killMi = makeSingleFileMetainfo("game.nsp", nsp.size());
        uint64_t killedOffset = 0;
        {
            pipensx::StreamBudgetArbiter arbiter;
            auto* coordinator = new pipensx::PackageCoordinator(
                killMi, killTaskId, killRoot, true, {}, 0,
                pipensx::install::InstallStorageTarget::SdCard,
                arbiter, nullptr);
            assert(coordinator->error().empty());
            assert(feedRange(*coordinator, nsp, 0, 8ull * 1024 * 1024));
            // Wait until the checkpoint stops moving: the worker may still
            // be digesting the last queued chunks, and the resume below must
            // see exactly the safe point the "reboot" left behind.
            int stableSpins = 0;
            for (int spins = 0; spins < 4000 && stableSpins < 30; ++spins) {
                pipensx::install::InstallJournal sample;
                if (pipensx::install::loadInstallJournal(killJournalPath,
                                                         sample)) {
                    if (sample.state.consumed > 0 &&
                        sample.state.consumed == killedOffset) {
                        ++stableSpins;
                    } else {
                        killedOffset = sample.state.consumed;
                        stableSpins = 0;
                    }
                }
                usleep(10000);
            }
            assert(killedOffset > 0);
            // The first safe point lands well below the 32 MiB steady-state
            // interval, so a crash "a few MB in" still resumes.
            assert(killedOffset <= 8ull * 1024 * 1024);
        }
        pipensx::install::InstallMarker marker;
        bool killMarkerReady = false;
        for (int spins = 0; spins < 3000; ++spins) {
            if (pipensx::install::loadInstallMarker(killMarkerPath, marker) &&
                marker.consumed == killedOffset) {
                killMarkerReady = true;
                break;
            }
            usleep(10000);
        }
        assert(killMarkerReady);
        assert(marker.consumed == killedOffset);
        pipensx::install::InstallJournal journal;
        assert(pipensx::install::loadInstallJournal(killJournalPath, journal));
        assert(journal.state.consumed == killedOffset);
        {
            pipensx::StreamBudgetArbiter arbiter;
            pipensx::PackageCoordinator resumed(
                killMi, killTaskId, killRoot, true, {}, 0,
                pipensx::install::InstallStorageTarget::SdCard,
                arbiter, nullptr);
            assert(resumed.error().empty());
            assert(resumed.configs()[0].ready_bytes == killedOffset);
            // Resuming re-arms the marker for the new session.
            assert(pipensx::install::loadInstallMarker(killMarkerPath, marker));
            assert(marker.consumed == killedOffset);
            assert(feedRange(resumed, nsp, killedOffset, nsp.size()));
            assert(resumed.finish());
        }
        assert(!pipensx::install::loadInstallMarker(killMarkerPath, marker));
        assert(!pipensx::install::loadInstallJournal(killJournalPath, journal));
        metainfo_free(&killMi);
        std::filesystem::remove_all(killRoot);
    }

    // B4: a non-package download must fail naming the offending file and
    // its size, not with a bare "not a PFS0 NSP/NSZ".
    {
        const std::string badRoot = root + "-bad-package";
        std::filesystem::remove_all(badRoot);
        std::filesystem::create_directories(badRoot);
        const std::vector<uint8_t> garbage(64 * 1024, '<');
        metainfo_t badMi =
            makeSingleFileMetainfo("broken-pack.nsp", garbage.size());
        const std::string badTaskId =
            "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
        pipensx::StreamBudgetArbiter badArbiter;
        pipensx::PackageCoordinator badCoordinator(
            badMi, badTaskId, badRoot, true, {}, 0,
            pipensx::install::InstallStorageTarget::SdCard,
            badArbiter, nullptr);
        assert(badCoordinator.error().empty());
        feedRange(badCoordinator, garbage, 0, garbage.size());
        bool errorSeen = false;
        for (int spins = 0; spins < 3000; ++spins) {
            if (!badCoordinator.error().empty()) {
                errorSeen = true;
                break;
            }
            usleep(10000);
        }
        assert(errorSeen);
        const std::string message = badCoordinator.error();
        assert(message.find("broken-pack.nsp") != std::string::npos);
        assert(message.find(std::to_string(garbage.size())) !=
               std::string::npos);
        assert(!badCoordinator.finish());
        metainfo_free(&badMi);
        std::filesystem::remove_all(badRoot);
    }

    {
        // Port install test: streamInstall = false with package + data files
        // marked FileAction::Install must configure all files as STORAGE_FILE_DISK
        // and NOT fail with "Only NSP/NSZ package files can be installed."
        metainfo_t portMi{};
        std::snprintf(portMi.name, sizeof(portMi.name), "port-bundle");
        portMi.piece_length = 4 * 1024 * 1024;
        portMi.total_length = 3000;
        portMi.num_pieces = 1;
        portMi.piece_hashes = static_cast<uint8_t*>(std::calloc(1, 20));
        assert(portMi.piece_hashes);
        portMi.num_files = 3;
        portMi.files = static_cast<mi_file_t*>(std::calloc(3, sizeof(mi_file_t)));
        assert(portMi.files);
        std::snprintf(portMi.files[0].path, sizeof(portMi.files[0].path), "forwarder.nsp");
        portMi.files[0].length = 1000;
        portMi.files[0].offset = 0;
        std::snprintf(portMi.files[1].path, sizeof(portMi.files[1].path), "game.nro");
        portMi.files[1].length = 1000;
        portMi.files[1].offset = 1000;
        std::snprintf(portMi.files[2].path, sizeof(portMi.files[2].path), "assets.7z");
        portMi.files[2].length = 1000;
        portMi.files[2].offset = 2000;

        const std::string portRoot = root + "-port-test";
        std::filesystem::remove_all(portRoot);
        std::filesystem::create_directories(portRoot);
        const std::string portTaskId = "cccccccccccccccccccccccccccccccccccccccc";
        pipensx::StreamBudgetArbiter portArbiter;
        std::vector<uint8_t> portSelection = {
            static_cast<uint8_t>(pipensx::FileAction::Install),
            static_cast<uint8_t>(pipensx::FileAction::Install),
            static_cast<uint8_t>(pipensx::FileAction::Install),
        };

        pipensx::PackageCoordinator portCoord(
            portMi, portTaskId, portRoot,
            false /* streamInstall = false */,
            portSelection, 0,
            pipensx::install::InstallStorageTarget::SdCard,
            portArbiter, nullptr);
        assert(portCoord.error().empty());
        assert(portCoord.configs().size() == 3);
        assert(portCoord.configs()[0].mode == STORAGE_FILE_DISK);
        assert(portCoord.configs()[1].mode == STORAGE_FILE_DISK);
        assert(portCoord.configs()[2].mode == STORAGE_FILE_DISK);
        assert(portCoord.packageCount() == 0);

        metainfo_free(&portMi);
        std::filesystem::remove_all(portRoot);
    }

    {
        // Regression (BUG-061): stopForTeardown() + clampResumeBitfield() must
        // clear fast-resume bits beyond the durable journal point so a resumed
        // StreamInstall torrent never skips un-journaled pieces.
        const std::string clampRoot = root + "-clamp-test";
        std::filesystem::remove_all(clampRoot);
        std::filesystem::create_directories(clampRoot);
        const std::string clampTaskId =
            "dddddddddddddddddddddddddddddddddddddddd";
        metainfo_t clampMi = makeSingleFileMetainfo("game.nsp", nsp.size());
        const size_t bfLen = (clampMi.num_pieces + 7u) / 8u;

        // Case 1: paused before any journal exists -> all SINK pieces cleared.
        {
            pipensx::StreamBudgetArbiter arbiter;
            pipensx::PackageCoordinator coordinator(
                clampMi, clampTaskId, clampRoot, true, {}, 0,
                pipensx::install::InstallStorageTarget::SdCard,
                arbiter, nullptr);
            assert(coordinator.error().empty());
            coordinator.stopForTeardown();
            std::vector<uint8_t> bf(bfLen, 0xFF);
            coordinator.clampResumeBitfield(bf);
            for (uint32_t p = 0; p < clampMi.num_pieces; ++p)
                assert(!bf_has(bf.data(), p));
        }

        // Case 2: paused after checkpoint -> pieces strictly below durable
        // journalConsumed stay 1; boundary and later pieces are cleared to 0.
        {
            pipensx::StreamBudgetArbiter arbiter;
            pipensx::PackageCoordinator coordinator(
                clampMi, clampTaskId, clampRoot, true, {}, 0,
                pipensx::install::InstallStorageTarget::SdCard,
                arbiter, nullptr);
            assert(coordinator.error().empty());
            const uint64_t feedBytes =
                static_cast<uint64_t>(clampMi.piece_length) + 128 * 1024;
            assert(feedBytes < nsp.size());
            assert(feedRange(coordinator, nsp, 0, feedBytes));
            for (int spins = 0; spins < 500 && !coordinator.packageResumeActive();
                 ++spins) {
                if (coordinator.packageResumeBytes() > 0)
                    break;
                usleep(5000);
            }
            coordinator.stopForTeardown();
            assert(coordinator.packageResumeActive());
            const uint64_t durable = coordinator.packageResumeBytes();
            assert(durable > 0 && durable <= feedBytes);
            std::vector<uint8_t> bf(bfLen, 0xFF);
            coordinator.clampResumeBitfield(bf);
            const uint32_t firstCleared =
                static_cast<uint32_t>(durable / clampMi.piece_length);
            for (uint32_t p = 0; p < firstCleared; ++p)
                assert(bf_has(bf.data(), p));
            for (uint32_t p = firstCleared; p < clampMi.num_pieces; ++p)
                assert(!bf_has(bf.data(), p));
        }

        metainfo_free(&clampMi);
        std::filesystem::remove_all(clampRoot);
    }

    {
        // Regression (BUG-074): tight budget where maxBufferedBytes ==
        // pieceLengthBytes (e.g. low remaining heap or tight split across
        // concurrent tasks). Previously, RequestGate paused on
        // processingBytes_ while InstallPacer saw pending+queued == 0 and
        // slept forever in waitForWrite() — a circular deadlock.
        const std::string tightRoot = root + "-tight-budget";
        std::filesystem::remove_all(tightRoot);
        std::filesystem::create_directories(tightRoot);
        const std::string tightTaskId =
            "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";

        // 16 MiB NSP with 4 MiB pieces (4 pieces + small header -> 5 pieces).
        std::vector<uint8_t> tightNca(16 * 1024 * 1024, 0x3c);
        for (size_t i = 0; i < tightNca.size(); ++i)
            tightNca[i] = static_cast<uint8_t>((i * 31) ^ (i >> 7));
        std::vector<uint8_t> tightNsp = makePfs0(
            "11223344556677889900aabbccddeeff.nca", tightNca);
        metainfo_t tightMi =
            makeSingleFileMetainfo("tight.nsp", tightNsp.size());
        const uint64_t pieceLen =
            static_cast<uint64_t>(tightMi.piece_length);
        assert(pieceLen == 4ull * 1024 * 1024);

        // 72 MiB available -> 64 MiB reserve + 8 MiB usable -> 4 MiB
        // maxBufferedBytes == pieceLengthBytes and 4 MiB maxPieceBufferBytes.
        pipensx::StreamBudgetArbiter tightArbiter([] {
            pipensx::StreamRamMemorySnapshot mem;
            mem.heapDetected = true;
            mem.heapAvailableBytes = 72ull * 1024 * 1024;
            return mem;
        });
        pipensx::PackageCoordinator tightCoord(
            tightMi, tightTaskId, tightRoot, true, {}, 0,
            pipensx::install::InstallStorageTarget::SdCard,
            tightArbiter, nullptr);
        assert(tightCoord.error().empty());

        // Deliver one piece at a time ONLY when canRequestPiece(p) allows it,
        // mirroring the real torrent engine loop. If RequestGate and
        // InstallPacer deadlock, this loop times out and asserts.
        const auto& cfg = tightCoord.configs()[0];
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(15);
        for (uint32_t p = 0; p < tightMi.num_pieces; ++p) {
            while (!pipensx::PackageCoordinator::requestAllowedThunk(
                       &tightCoord, p)) {
                tightCoord.adaptiveLookahead(4);
                assert(tightCoord.error().empty());
                assert(std::chrono::steady_clock::now() < deadline &&
                       "InstallPacer/RequestGate deadlocked on tight budget");
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            const uint64_t off = static_cast<uint64_t>(p) * pieceLen;
            const size_t len = static_cast<size_t>(
                std::min<uint64_t>(pieceLen, tightNsp.size() - off));
            assert(cfg.sink(cfg.user, 0, static_cast<int64_t>(off),
                            tightNsp.data() + off, len));
        }
        tightCoord.finishBegin();
        auto drain = tightCoord.finishPoll();
        while (drain == pipensx::PackageCoordinator::DrainState::Running &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            drain = tightCoord.finishPoll();
        }
        assert(drain == pipensx::PackageCoordinator::DrainState::Done);
        assert(tightCoord.error().empty());

        metainfo_free(&tightMi);
        std::filesystem::remove_all(tightRoot);
    }

    struct stat st{};
    std::string committed = root + "/install-sim/" + taskId + "-game.nsp";
    assert(stat(committed.c_str(), &st) == 0);
    assert(!pipensx::install::loadInstallJournal(journalPath, saved));

    metainfo_free(&mi);
    std::filesystem::remove_all(root);
    puts("package coordinator tests passed");
    return 0;
}
