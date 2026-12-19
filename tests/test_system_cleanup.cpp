#include "install/content_meta.hpp"
#include "install/install_backend.hpp"
#include "install/install_journal.hpp"
#include "install/system_cleanup.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::string rootPath() {
    return "/tmp/pipensx-system-cleanup-" +
           std::to_string(static_cast<long long>(getpid()));
}

void testDiscardSavedInstallRollsBackBeforeJournalRemoval() {
    const std::string root = rootPath();
    mkdir(root.c_str(), 0755);
    const std::string taskId = "cleanup-task";
    const std::string package = "partial.nsp";
    auto backend = pipensx::install::createInstallBackend(
        root, pipensx::install::InstallStorageTarget::SdCard);
    assert(backend->beginPackage(taskId, package));
    assert(backend->beginFile("partial.nca", 8));
    const uint8_t bytes[4] = {1, 2, 3, 4};
    assert(backend->writeFile(bytes, sizeof(bytes)));
    const std::string checkpoint = backend->checkpointPackage();
    assert(!checkpoint.empty());
    backend->suspendPackage();

    pipensx::install::InstallJournal journal;
    journal.packageId = package;
    journal.packageSize = 8;
    journal.backendState = checkpoint;
    const std::string journalPath =
        pipensx::install::installJournalPath(root, taskId);
    assert(pipensx::install::saveInstallJournal(journalPath, journal));
    const std::string partial =
        root + "/install-sim/cleanup-task-partial.nsp/partial.nca";
    assert(access(partial.c_str(), F_OK) == 0);

    std::string error;
    assert(pipensx::install::discardSavedInstall(root, taskId, error));
    assert(error.empty());
    assert(access(partial.c_str(), F_OK) != 0);
    assert(access(journalPath.c_str(), F_OK) != 0);

    rmdir((root + "/install-sim/cleanup-task-partial.nsp").c_str());
    rmdir((root + "/install-sim").c_str());
    rmdir(root.c_str());
}

void testDamagedJournalDoesNotBlockTaskRemoval() {
    const std::string root = rootPath() + "-damaged";
    mkdir(root.c_str(), 0755);
    const std::string path =
        pipensx::install::installJournalPath(root, "damaged-task");
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "damaged";
    std::string error;
    assert(pipensx::install::discardSavedInstall(
        root, "damaged-task", error));
    assert(error.empty());
    assert(access(path.c_str(), F_OK) != 0);
    rmdir(root.c_str());
}

void testDiscardSavedInstallStaleExternallyPurgedCheckpoint() {
    const std::string root = rootPath() + "-stale";
    mkdir(root.c_str(), 0755);
    const std::string taskId = "stale-task";
    const std::string package = "partial.nsp";
    auto backend = pipensx::install::createInstallBackend(
        root, pipensx::install::InstallStorageTarget::SdCard);
    assert(backend->beginPackage(taskId, package));
    assert(backend->beginFile("partial.nca", 8));
    const uint8_t bytes[4] = {1, 2, 3, 4};
    assert(backend->writeFile(bytes, sizeof(bytes)));
    const std::string checkpoint = backend->checkpointPackage();
    assert(!checkpoint.empty());
    backend->suspendPackage();

    pipensx::install::InstallJournal journal;
    journal.packageId = package;
    journal.packageSize = 8;
    journal.backendState = checkpoint;
    const std::string journalPath =
        pipensx::install::installJournalPath(root, taskId);
    assert(pipensx::install::saveInstallJournal(journalPath, journal));

    // Simulate external cleanup removing the partial artifact and directory.
    const std::string dir = root + "/install-sim/stale-task-partial.nsp";
    const std::string partial = dir + "/partial.nca";
    assert(unlink(partial.c_str()) == 0);
    assert(rmdir(dir.c_str()) == 0);

    // resumePackage() rejects the stale checkpoint, yet discardSavedInstall()
    // must still succeed and remove the journal so the task is deletable.
    auto checkBackend = pipensx::install::createInstallBackend(
        root, pipensx::install::InstallStorageTarget::SdCard);
    assert(!checkBackend->resumePackage(taskId, package, checkpoint));

    std::string error;
    assert(pipensx::install::discardSavedInstall(root, taskId, error));
    assert(error.empty());
    assert(access(journalPath.c_str(), F_OK) != 0);

    rmdir((root + "/install-sim").c_str());
    rmdir(root.c_str());
}

void testDiscardSavedInstallTruncatedArtifact() {
    const std::string root = rootPath() + "-truncated";
    mkdir(root.c_str(), 0755);
    const std::string taskId = "truncated-task";
    const std::string package = "partial.nsp";
    auto backend = pipensx::install::createInstallBackend(
        root, pipensx::install::InstallStorageTarget::SdCard);
    assert(backend->beginPackage(taskId, package));
    assert(backend->beginFile("partial.nca", 8));
    const uint8_t bytes[4] = {1, 2, 3, 4};
    assert(backend->writeFile(bytes, sizeof(bytes)));
    const std::string checkpoint = backend->checkpointPackage();
    assert(!checkpoint.empty());
    backend->suspendPackage();

    pipensx::install::InstallJournal journal;
    journal.packageId = package;
    journal.packageSize = 8;
    journal.backendState = checkpoint;
    const std::string journalPath =
        pipensx::install::installJournalPath(root, taskId);
    assert(pipensx::install::saveInstallJournal(journalPath, journal));

    const std::string dir = root + "/install-sim/truncated-task-partial.nsp";
    const std::string partial = dir + "/partial.nca";
    assert(truncate(partial.c_str(), 1) == 0);

    auto checkBackend = pipensx::install::createInstallBackend(
        root, pipensx::install::InstallStorageTarget::SdCard);
    assert(!checkBackend->resumePackage(taskId, package, checkpoint));

    std::string error;
    assert(pipensx::install::discardSavedInstall(root, taskId, error));
    assert(error.empty());
    assert(access(partial.c_str(), F_OK) != 0);
    assert(access(journalPath.c_str(), F_OK) != 0);

    rmdir(dir.c_str());
    rmdir((root + "/install-sim").c_str());
    rmdir(root.c_str());
}

void testDiscardSavedInstallTransientErrorPreservesJournal() {
    const std::string root = rootPath() + "-transient";
    mkdir(root.c_str(), 0755);
    const std::string taskId = "transient-task";
    const std::string package = "partial.nsp";
    auto backend = pipensx::install::createInstallBackend(
        root, pipensx::install::InstallStorageTarget::SdCard);
    assert(backend->beginPackage(taskId, package));
    assert(backend->beginFile("partial.nca", 8));
    const uint8_t bytes[4] = {1, 2, 3, 4};
    assert(backend->writeFile(bytes, sizeof(bytes)));
    const std::string checkpoint = backend->checkpointPackage();
    assert(!checkpoint.empty());
    backend->suspendPackage();

    pipensx::install::InstallJournal journal;
    journal.packageId = package;
    journal.packageSize = 8;
    journal.backendState = checkpoint;
    const std::string journalPath =
        pipensx::install::installJournalPath(root, taskId);
    assert(pipensx::install::saveInstallJournal(journalPath, journal));

    // Replace the file path with a directory so unlink() fails with EISDIR
    // (works regardless of UID), simulating a transient storage error.
    const std::string dir = root + "/install-sim/transient-task-partial.nsp";
    const std::string partial = dir + "/partial.nca";
    assert(unlink(partial.c_str()) == 0);
    assert(mkdir(partial.c_str(), 0755) == 0);

    std::string error;
    assert(!pipensx::install::discardSavedInstall(root, taskId, error));
    assert(!error.empty());
    // Journal MUST stay on disk so owned artifacts are not leaked.
    assert(access(journalPath.c_str(), F_OK) == 0);

    // Once the error clears, retrying discardSavedInstall succeeds cleanly.
    assert(rmdir(partial.c_str()) == 0);
    assert(pipensx::install::discardSavedInstall(root, taskId, error));
    assert(error.empty());
    assert(access(journalPath.c_str(), F_OK) != 0);

    rmdir(dir.c_str());
    rmdir((root + "/install-sim").c_str());
    rmdir(root.c_str());
}

void testDiscardSavedInstallMalformedBackendAndTmpJournal() {
    const std::string root = rootPath() + "-malformed-tmp";
    mkdir(root.c_str(), 0755);

    // Valid journal bencode with corrupt backendState is discarded cleanly.
    {
        pipensx::install::InstallJournal journal;
        journal.packageId = "game.nsp";
        journal.packageSize = 100;
        journal.backendState = "corrupt-backend-blob";
        const std::string path =
            pipensx::install::installJournalPath(root, "bad-backend");
        assert(pipensx::install::saveInstallJournal(path, journal));
        std::string error;
        assert(pipensx::install::discardSavedInstall(root, "bad-backend", error));
        assert(error.empty());
        assert(access(path.c_str(), F_OK) != 0);
    }

    // Surviving .tmp journal (power loss between remove and rename) still
    // cleans its partial artifact and removes both primary and .tmp.
    {
        const std::string taskId = "tmp-recover";
        const std::string package = "partial.nsp";
        auto backend = pipensx::install::createInstallBackend(
            root, pipensx::install::InstallStorageTarget::SdCard);
        assert(backend->beginPackage(taskId, package));
        assert(backend->beginFile("partial.nca", 8));
        const uint8_t bytes[4] = {1, 2, 3, 4};
        assert(backend->writeFile(bytes, sizeof(bytes)));
        const std::string checkpoint = backend->checkpointPackage();
        backend->suspendPackage();

        pipensx::install::InstallJournal journal;
        journal.packageId = package;
        journal.packageSize = 8;
        journal.backendState = checkpoint;
        const std::string path =
            pipensx::install::installJournalPath(root, taskId);
        const std::string tmp = path + ".tmp";
        assert(pipensx::install::saveInstallJournal(path, journal));
        assert(std::rename(path.c_str(), tmp.c_str()) == 0);

        const std::string dir = root + "/install-sim/tmp-recover-partial.nsp";
        const std::string partial = dir + "/partial.nca";
        assert(access(partial.c_str(), F_OK) == 0);

        std::string error;
        assert(pipensx::install::discardSavedInstall(root, taskId, error));
        assert(error.empty());
        assert(access(partial.c_str(), F_OK) != 0);
        assert(access(path.c_str(), F_OK) != 0);
        assert(access(tmp.c_str(), F_OK) != 0);
        rmdir(dir.c_str());
    }

    // Damaged .tmp with absent primary is removed cleanly.
    {
        const std::string path =
            pipensx::install::installJournalPath(root, "damaged-tmp");
        const std::string tmp = path + ".tmp";
        std::ofstream(tmp, std::ios::binary | std::ios::trunc) << "damaged";
        std::string error;
        assert(pipensx::install::discardSavedInstall(root, "damaged-tmp", error));
        assert(error.empty());
        assert(access(tmp.c_str(), F_OK) != 0);
    }

    rmdir((root + "/install-sim").c_str());
    rmdir(root.c_str());
}

void testPruneApplicationRecordMeta() {
    struct MetaKey {
        uint64_t id;
        uint32_t version;
        uint8_t type;
    };
    struct Record {
        MetaKey meta_key;
        uint64_t storage_id;
    };
    const uint64_t base = 0x0100AAAA00000000ULL;
    const uint64_t patch = base | 0x800ULL;
    std::vector<Record> source;
    source.push_back({{base, 0, pipensx::install::kMetaTypeApplication}, 5});
    source.push_back({{patch, 65536, pipensx::install::kMetaTypePatch}, 4});
    source.push_back({{patch, 131072, pipensx::install::kMetaTypePatch}, 5});
    for (uint64_t i = 1; i <= 127; ++i)
        source.push_back({{base + i, 0, pipensx::install::kMetaTypeAddOnContent}, 5});
    assert(source.size() == 130);  // spans 3 pages of 64

    const auto makeReader = [&](bool failSecondPage) {
        return [&, failSecondPage](size_t offset, std::vector<Record>& page,
                                   size_t& written) {
            if (failSecondPage && offset > 0)
                return false;
            written = std::min(page.size(), source.size() - offset);
            std::copy_n(source.begin() + offset, written, page.begin());
            return true;
        };
    };

    // 1. Multi-page removal preserves base, newest patch, and all 127 DLCs.
    {
        int deleteCalls = 0;
        std::vector<std::vector<Record>> pushes;
        bool changed = false;
        bool restored = false;
        assert(pipensx::install::pruneApplicationRecordMeta<Record>(
            makeReader(false),
            [&](const Record& r) {
                return r.storage_id == 4 && r.meta_key.id == patch &&
                       r.meta_key.version == 65536;
            },
            [&]() { ++deleteCalls; return true; },
            [&](const std::vector<Record>& recs) {
                pushes.push_back(recs);
                return true;
            },
            &changed, &restored));
        assert(changed);
        assert(!restored);
        assert(deleteCalls == 1);
        assert(pushes.size() == 1);
        assert(pushes[0].size() == 129);
        assert(pushes[0][0].meta_key.id == base);
        assert(pushes[0][1].meta_key.id == patch &&
               pushes[0][1].meta_key.version == 131072);
        assert(pushes[0].back().meta_key.id == base + 127);
    }

    // 2. No matching old update -> skip delete and push completely.
    {
        int deleteCalls = 0;
        int pushCalls = 0;
        bool changed = true;
        assert(pipensx::install::pruneApplicationRecordMeta<Record>(
            makeReader(false),
            [](const Record&) { return false; },
            [&]() { ++deleteCalls; return true; },
            [&](const std::vector<Record>&) { ++pushCalls; return true; },
            &changed));
        assert(!changed);
        assert(deleteCalls == 0);
        assert(pushCalls == 0);
    }

    // 3. Page read failure -> abort before touching live NS record.
    {
        int deleteCalls = 0;
        int pushCalls = 0;
        assert(!pipensx::install::pruneApplicationRecordMeta<Record>(
            makeReader(true),
            [](const Record&) { return true; },
            [&]() { ++deleteCalls; return true; },
            [&](const std::vector<Record>&) { ++pushCalls; return true; }));
        assert(deleteCalls == 0);
        assert(pushCalls == 0);
    }

    // 4. Push failure after delete -> restore full original 130-entry record.
    {
        int deleteCalls = 0;
        std::vector<std::vector<Record>> pushes;
        bool changed = true;
        bool restored = false;
        assert(!pipensx::install::pruneApplicationRecordMeta<Record>(
            makeReader(false),
            [&](const Record& r) {
                return r.storage_id == 4 && r.meta_key.id == patch &&
                       r.meta_key.version == 65536;
            },
            [&]() { ++deleteCalls; return true; },
            [&](const std::vector<Record>& recs) {
                pushes.push_back(recs);
                return pushes.size() > 1;  // fail filtered push, succeed restore
            },
            &changed, &restored));
        assert(!changed);
        assert(restored);
        assert(deleteCalls == 1);
        assert(pushes.size() == 2);
        assert(pushes[0].size() == 129);
        assert(pushes[1].size() == 130);
        assert(pushes[1][1].meta_key.version == 65536);
        assert(pushes[1].back().meta_key.id == base + 127);
    }
}

} // namespace

int main() {
    testDiscardSavedInstallRollsBackBeforeJournalRemoval();
    testDamagedJournalDoesNotBlockTaskRemoval();
    testDiscardSavedInstallStaleExternallyPurgedCheckpoint();
    testDiscardSavedInstallTruncatedArtifact();
    testDiscardSavedInstallTransientErrorPreservesJournal();
    testDiscardSavedInstallMalformedBackendAndTmpJournal();
    testPruneApplicationRecordMeta();
    std::puts("system cleanup tests passed");
    return 0;
}
