#include "../src/app/download_manager.hpp"
#include "../src/app/task_files.hpp"
#include "../src/install/install_journal.hpp"

extern "C" {
#include "../src/core/dht.h"
#include "../src/core/sha1.h"
#include "../src/core/util.h"
}

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <type_traits>
#include <vector>
#include <unistd.h>

using pipensx::DownloadManager;
using pipensx::DownloadStatus;
using pipensx::DownloadTask;
using pipensx::FileAction;
using pipensx::TransferMode;

static std::string bstr(const std::string& value) {
    return std::to_string(value.size()) + ":" + value;
}

static std::string makeTorrent(const std::string& directory,
                               const std::string& name,
                               const std::string& payload) {
    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
         digest);

    std::string torrent = "d8:announce14:http://tracker4:infod6:lengthi";
    torrent += std::to_string(payload.size());
    torrent += "e4:name";
    torrent += std::to_string(name.size()) + ":" + name;
    torrent += "12:piece lengthi";
    torrent += std::to_string(payload.size());
    torrent += "e6:pieces20:";
    torrent.append(reinterpret_cast<const char*>(digest), 20);
    torrent += "ee";

    std::string path = directory + "/" + name + ".torrent";
    std::ofstream output(path, std::ios::binary);
    output.write(torrent.data(), static_cast<std::streamsize>(torrent.size()));
    output.close();
    return path;
}

static std::string makeSelectiveTorrent(const std::string& directory) {
    const std::string payload = "aaaabbbbcccc";
    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
         digest);

    std::string torrent = "d8:announce18:http://127.0.0.1:14:infod5:filesl";
    for (const char* name : {"unselected-a.bin", "selected.7z",
                             "unselected-b.bin"}) {
        torrent += "d6:lengthi4e4:pathl" + bstr(name) + "ee";
    }
    torrent += "e4:name9:selection12:piece lengthi12e6:pieces20:";
    torrent.append(reinterpret_cast<const char*>(digest), 20);
    torrent += "ee";

    std::string path = directory + "/selective.torrent";
    std::ofstream output(path, std::ios::binary);
    output.write(torrent.data(), static_cast<std::streamsize>(torrent.size()));
    output.close();
    return path;
}

static std::string makePortTorrent(const std::string& directory) {
    const std::string payload = "NSPPNRO0DATA";
    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
         digest);
    std::string torrent = "d8:announce14:http://tracker4:infod5:filesl";
    torrent += "d6:lengthi4e4:pathl13:forwarder.nspee";
    torrent += "d6:lengthi4e4:pathl4:Game8:Game.nroee";
    torrent += "d6:lengthi4e4:pathl4:Game8:data.bineee";
    torrent += "4:name11:port-bundle12:piece lengthi12e6:pieces20:";
    torrent.append(reinterpret_cast<const char*>(digest), 20);
    torrent += "ee";
    const std::string path = directory + "/port-bundle.torrent";
    std::ofstream output(path, std::ios::binary);
    output.write(torrent.data(), static_cast<std::streamsize>(torrent.size()));
    return path;
}

// Two files, one piece each (piece length = file length): the skipped file's
// piece is fully inside a STORAGE_FILE_SKIP range, so the startup scan can
// pre-mark it done without downloading. Used to prove a skipped file is not
// wanted.
static std::string makeSelectiveScanTorrent(const std::string& directory) {
    const std::string a = "AAAABBBB";
    const std::string b = "CCCCDDDD";
    uint8_t digesta[20], digestb[20];
    sha1(reinterpret_cast<const uint8_t*>(a.data()), a.size(), digesta);
    sha1(reinterpret_cast<const uint8_t*>(b.data()), b.size(), digestb);

    std::string torrent = "d8:announce18:http://127.0.0.1:14:infod5:filesl";
    torrent += "d6:lengthi8e4:pathl12:selected.binee";
    torrent += "d6:lengthi8e4:pathl14:unselected.binee";
    torrent += "e4:name14:selective-scan12:piece lengthi8e6:pieces40:";
    torrent.append(reinterpret_cast<const char*>(digesta), 20);
    torrent.append(reinterpret_cast<const char*>(digestb), 20);
    torrent += "ee";

    std::string path = directory + "/selective-scan.torrent";
    std::ofstream output(path, std::ios::binary);
    output.write(torrent.data(), static_cast<std::streamsize>(torrent.size()));
    output.close();
    return path;
}

// Two files, one piece each (piece length = file length). Drives the F3
// merge tests: a re-import over an existing task where a package and a
// plain data file must merge independently. Name the files to control
// package ranks (update.nsp ranks after base.nsp).
static std::string makeMergeTorrent(const std::string& directory,
                                    const std::string& firstName,
                                    const std::string& secondName) {
    const std::string a = "NSPBASE!";
    const std::string b = "EXTRADATA";
    uint8_t digesta[20], digestb[20];
    sha1(reinterpret_cast<const uint8_t*>(a.data()), a.size(), digesta);
    sha1(reinterpret_cast<const uint8_t*>(b.data()), b.size(), digestb);

    std::string torrent = "d8:announce14:http://tracker4:infod5:filesl";
    torrent += "d6:lengthi8e4:pathl" + bstr(firstName) + "ee";
    torrent += "d6:lengthi8e4:pathl" + bstr(secondName) + "ee";
    torrent += "e4:name12:merge-bundle12:piece lengthi8e6:pieces40:";
    torrent.append(reinterpret_cast<const char*>(digesta), 20);
    torrent.append(reinterpret_cast<const char*>(digestb), 20);
    torrent += "ee";

    const std::string path = directory + "/merge-bundle-" + firstName +
                             "-" + secondName + ".torrent";
    std::ofstream output(path, std::ios::binary);
    output.write(torrent.data(), static_cast<std::streamsize>(torrent.size()));
    output.close();
    return path;
}

static void copyFile(const std::string& source, const std::string& destination) {
    std::ifstream input(source, std::ios::binary);
    std::ofstream output(destination, std::ios::binary);
    output << input.rdbuf();
}

// Encode a C++ string as a bencode string ("len:value")
static std::string bencodeStr(const std::string& s) {
    return std::to_string(s.size()) + ":" + s;
}

// Recursively remove a directory tree (test cleanup only)
static void removeAll(const std::string& path) {
    system(("rm -rf " + path).c_str());
}

// Create a single directory (ignores EEXIST)
static void makeDir(const std::string& path) {
    mkdir(path.c_str(), 0755);
}

// Write binary content to a file
static void writeFile(const std::string& path, const std::string& content) {
    std::ofstream f(path, std::ios::binary);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

static void testTorboxTaskPersistenceRoundTrip() {
    const std::string root = "/tmp/pipensx-manager-torbox-test";
    removeAll(root);
    makeDir(root);
    makeDir(root + "/downloads");
    makeDir(root + "/downloads/example-aabbccdd");

    std::string dataPath = root + "/downloads/example-aabbccdd";
    std::string state =
        "d5:tasksl"
        "d"
        "4:data" + bencodeStr(dataPath) +
        "5:error0:"
        "2:id40:aabbccddaabbccddaabbccddaabbccddaabbccdd"
        "8:metainfo0:"
        "4:mode7:install"
        "4:name7:Example"
        "13:package-counti1e"
        "13:packages-donei0e"
        "9:selection0:"
        "6:source6:torbox"
        "6:status6:queued"
        "9:torbox-idi297464e"
        "5:totali1000000e"
        "e"
        "e"
        "7:versioni4e"
        "e";
    writeFile(root + "/queue.bencode", state);

    pipensx::DownloadManager manager(root, false);
    auto tasks = manager.snapshot();
    assert(tasks.size() == 1);
    assert(tasks[0].source == pipensx::TaskSource::Debrid);
    assert(tasks[0].debridProvider == pipensx::DebridProviderKind::TorBox);
    assert(tasks[0].debridId == "297464");
    assert(tasks[0].status == pipensx::DownloadStatus::Queued);
    assert(tasks[0].metainfoPath.empty());

    // Round trip: save and reload
    std::string error;
    assert(manager.save(error));
    pipensx::DownloadManager reloaded(root, false);
    auto again = reloaded.snapshot();
    assert(again.size() == 1);
    assert(again[0].source == pipensx::TaskSource::Debrid);
    assert(again[0].debridProvider == pipensx::DebridProviderKind::TorBox);
    assert(again[0].debridId == "297464");

    removeAll(root);
}

static void testLegacyQueueLoadsAsTorrentSource() {
    const std::string root = "/tmp/pipensx-manager-legacy-test";
    removeAll(root);
    makeDir(root);
    makeDir(root + "/torrents");
    makeDir(root + "/downloads");
    makeDir(root + "/downloads/example-aabbccdd");

    // Create a real .torrent file using the existing fixture helper
    std::string torrentPath = makeTorrent(
        root + "/torrents", "example.bin", "payload");

    std::string dataPath = root + "/downloads/example-aabbccdd";

    // Write a v3 state (no source/torbox-id keys — legacy torrent task)
    std::string state =
        "d5:tasksl"
        "d"
        "4:data" + bencodeStr(dataPath) +
        "5:error0:"
        "2:id40:aabbccddaabbccddaabbccddaabbccddaabbccdd"
        "8:metainfo" + bencodeStr(torrentPath) +
        "4:mode8:download"
        "4:name7:Example"
        "13:package-counti0e"
        "13:packages-donei0e"
        "9:selection0:"
        "6:status6:queued"
        "5:totali1000000e"
        "e"
        "e"
        "7:versioni3e"
        "e";
    writeFile(root + "/queue.bencode", state);

    pipensx::DownloadManager manager(root, false);
    auto tasks = manager.snapshot();
    assert(tasks.size() == 1);
    assert(tasks[0].source == pipensx::TaskSource::Torrent);
    assert(tasks[0].debridId.empty());
    assert(tasks[0].status == pipensx::DownloadStatus::Queued);

    removeAll(root);
}

static void testV4TorrentActionsRemainTriState() {
    const std::string root = "/tmp/pipensx-manager-v4-actions-test";
    removeAll(root);
    makeDir(root);
    makeDir(root + "/torrents");
    makeDir(root + "/downloads");
    makeDir(root + "/downloads/example-aabbccdd");
    const std::string torrentPath = makeTorrent(
        root + "/torrents", "package.nsp", "payload");
    const std::string selection(
        1, static_cast<char>(pipensx::FileAction::Install));
    const std::string state =
        "d5:tasksl"
        "d"
        "4:data" + bencodeStr(root + "/downloads/example-aabbccdd") +
        "5:error0:"
        "2:id40:aabbccddaabbccddaabbccddaabbccddaabbccdd"
        "8:metainfo" + bencodeStr(torrentPath) +
        "4:mode7:install"
        "4:name7:Example"
        "13:package-counti1e"
        "13:packages-donei0e"
        "9:selection" + bencodeStr(selection) +
        "6:status6:queued"
        "5:totali1000000e"
        "e"
        "e"
        "7:versioni4e"
        "e";
    writeFile(root + "/queue.bencode", state);

    {
        pipensx::DownloadManager manager(root, false);
        const auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].source == pipensx::TaskSource::Torrent);
        assert(tasks[0].fileSelection.size() == 1);
        assert(tasks[0].fileSelection[0] ==
               static_cast<uint8_t>(pipensx::FileAction::Install));
    }
    removeAll(root);
}

static void testTorrentTaskWithEmptyMetainfoStillErrors() {
    const std::string root = "/tmp/pipensx-manager-empty-metainfo-test";
    removeAll(root);
    makeDir(root);
    makeDir(root + "/downloads");
    makeDir(root + "/downloads/example-aabbccdd");

    std::string dataPath = root + "/downloads/example-aabbccdd";

    // Write a v3 state (no source field — inferred as torrent) with empty
    // metainfo path. This should load as Error: torrent tasks require a
    // real metainfo file.
    std::string state =
        "d5:tasksl"
        "d"
        "4:data" + bencodeStr(dataPath) +
        "5:error0:"
        "2:id40:aabbccddaabbccddaabbccddaabbccddaabbccdd"
        "8:metainfo0:"
        "4:mode8:download"
        "4:name7:Example"
        "13:package-counti0e"
        "13:packages-donei0e"
        "9:selection0:"
        "6:status6:queued"
        "5:totali1000000e"
        "e"
        "e"
        "7:versioni3e"
        "e";
    writeFile(root + "/queue.bencode", state);

    pipensx::DownloadManager manager(root, false);
    auto tasks = manager.snapshot();
    assert(tasks.size() == 1);
    assert(tasks[0].source == pipensx::TaskSource::Torrent);
    assert(tasks[0].status == pipensx::DownloadStatus::Error);

    removeAll(root);
}

static void testImportDebridCatalogTask() {
    const std::string root = "/tmp/pipensx-manager-debrid-import";
    removeAll(root);

    pipensx::DownloadManager manager(root, false);
    pipensx::DebridImport import;
    import.infoHash = "aabbccddaabbccddaabbccddaabbccddaabbccdd";
    import.name = "Example Game";
    import.totalBytes = 1000000;
    import.debridId = "297464";
    import.provider = pipensx::DebridProviderKind::TorBox;
    import.mode = pipensx::TransferMode::StreamInstall;
    import.fileSelection = {1, 0};
    import.packageCount = 1;

    std::string taskId, error;
    assert(manager.importDebrid(import, taskId, error));
    assert(taskId == import.infoHash);
    auto tasks = manager.snapshot();
    assert(tasks.size() == 1);
    assert(tasks[0].source == pipensx::TaskSource::Debrid);
    assert(tasks[0].debridId == "297464");
    assert(tasks[0].metainfoPath.empty());
    assert(tasks[0].status == pipensx::DownloadStatus::Queued);
    assert(tasks[0].packageCount == 1);

    // Duplicate rejected by info hash.
    assert(!manager.importDebrid(import, taskId, error));
    assert(!error.empty());

    removeAll(root);
}

static void testImportDebridRejectsEmptySelection() {
    const std::string root = "/tmp/pipensx-manager-debrid-empty-selection";
    removeAll(root);

    pipensx::DownloadManager manager(root, false);
    pipensx::DebridImport import;
    import.infoHash = "aabbccddaabbccddaabbccddaabbccddaabbccdd";
    import.name = "Example Game";
    import.fileSelection = {
        static_cast<uint8_t>(pipensx::FileAction::Skip),
        static_cast<uint8_t>(pipensx::FileAction::Skip),
    };

    std::string taskId, error;
    assert(!manager.importDebrid(import, taskId, error));
    assert(error == "Select at least one file.");
    assert(manager.snapshot().empty());

    removeAll(root);
}

static void testImportDebridPickerCopiesTorrent() {
    const std::string root = "/tmp/pipensx-manager-debrid-picker";
    removeAll(root);
    makeDir(root);
    makeDir(root + "/src");

    std::string torrentPath = makeTorrent(
        root + "/src", "example.bin", "payload");

    std::string error;
    pipensx::TorrentPreview preview;
    assert(DownloadManager::previewTorrent(torrentPath, preview, error));
    assert(preview.infoHash.size() == 40);

    // DebridImport with torrentPath set, debridId empty.
    pipensx::DownloadManager manager(root + "/app", false);
    pipensx::DebridImport import;
    import.infoHash = preview.infoHash;
    import.name = preview.name;
    import.totalBytes = preview.totalBytes;
    import.debridId = "";
    import.provider = pipensx::DebridProviderKind::TorBox;
    import.torrentPath = torrentPath;
    import.mode = pipensx::TransferMode::DownloadOnly;

    std::string taskId;
    assert(manager.importDebrid(import, taskId, error));
    assert(taskId == preview.infoHash);

    auto tasks = manager.snapshot();
    assert(tasks.size() == 1);

    std::string expectedMetainfoPath =
        root + "/app/torrents/" + preview.infoHash + ".torrent";
    assert(tasks[0].metainfoPath == expectedMetainfoPath);

    struct stat st;
    assert(stat(expectedMetainfoPath.c_str(), &st) == 0);

    removeAll(root);
}

static void testTaskEtaUsesFreshProgressDomain() {
    DownloadTask task;
    task.status = DownloadStatus::Downloading;
    task.completedBytes = 1000;
    task.totalBytes = 3500;
    task.speedBytesPerSecond = 1000;
    task.downloadProgressUpdatedAtMs = 1000;
    auto eta = pipensx::taskEtaSeconds(task, 1000);
    assert(eta && *eta == 3);

    assert(!pipensx::taskEtaSeconds(
        task, 1001 + pipensx::kProgressRateStaleMs));
    pipensx::updateTaskDownloadProgress(task, 1500, 5000);
    eta = pipensx::taskEtaSeconds(task, 5000);
    assert(eta && *eta == 2);
    // Payload activity keeps ETA fresh before the next piece completes.
    pipensx::updateTaskDownloadProgress(task, 1500, 8000);
    eta = pipensx::taskEtaSeconds(task, 8000);
    assert(eta && *eta == 2);

    task.speedBytesPerSecond = 0;
    assert(!pipensx::taskEtaSeconds(task, 1000));

    task.status = DownloadStatus::Queued;
    pipensx::updateTaskInstallProgress(
        task, 100, 2100, DownloadStatus::Installing, 1000);
    assert(!pipensx::taskEtaSeconds(task, 1000));

    // A partial window is not enough to publish a noisy rate.
    pipensx::updateTaskInstallProgress(
        task, 600, 2100, DownloadStatus::Installing, 1500);
    assert(!pipensx::taskEtaSeconds(task, 1500));

    pipensx::updateTaskInstallProgress(
        task, 1100, 2100, DownloadStatus::Installing, 2000);
    assert(pipensx::currentInstallSpeed(task, 2000) == 1000);
    eta = pipensx::taskEtaSeconds(task, 2000);
    assert(eta && *eta == 1);

    assert(pipensx::currentInstallSpeed(
               task, 2000 + pipensx::kProgressRateStaleMs) == 1000);
    assert(!pipensx::taskEtaSeconds(
        task, 2001 + pipensx::kProgressRateStaleMs));

    pipensx::updateTaskInstallProgress(
        task, 2100, 2100, DownloadStatus::Committing, 6000);
    assert(!pipensx::taskEtaSeconds(task, 6000));
    assert(task.installSpeedBytesPerSecond == 0);

    pipensx::updateTaskInstallProgress(
        task, 0, 0, DownloadStatus::Installing, 7000);
    assert(!pipensx::taskEtaSeconds(task, 7000));
}

static std::string readTextFile(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input),
                       std::istreambuf_iterator<char>());
}

// F5: a console reboot during an install runs no teardown. The liveness
// marker, written before the first package byte, is what survives; the
// startup pass must turn it into the [diagnostic] QR triage looks for —
// naming the interrupted install and the last memory / target headroom —
// and drop it so the next boot does not repeat the report. Without a marker
// the same restart must stay silent.
static void testUncleanInstallShutdownIsReported() {
    const std::string root = "/tmp/pipensx-manager-reboot-test";
    const std::string logPath = root + ".log";
    removeAll(root);
    makeDir(root);
    makeDir(root + "/torrents");
    makeDir(root + "/downloads");
    makeDir(root + "/downloads/example-aabbccdd");
    unlink(logPath.c_str());

    const std::string torrentPath =
        makeTorrent(root + "/torrents", "package.nsp", "payload");
    const std::string taskId = "aabbccddaabbccddaabbccddaabbccddaabbccdd";
    const std::string state =
        "d5:tasksl"
        "d"
        "4:data" + bstr(root + "/downloads/example-aabbccdd") +
        "5:error0:"
        "2:id40:" + taskId +
        "8:metainfo" + bstr(torrentPath) +
        "4:mode7:install"
        "4:name7:Example"
        "13:package-counti1e"
        "13:packages-donei0e"
        "9:selection" +
        bstr(std::string(1, static_cast<char>(pipensx::FileAction::Install))) +
        "6:status6:queued"
        "5:totali1000000e"
        "e"
        "e"
        "7:versioni4e"
        "e";
    writeFile(root + "/queue.bencode", state);

    pipensx::install::InstallMarker marker;
    marker.taskId = taskId;
    marker.packageId = "package.nsp";
    marker.packageSize = 40ull * 1024 * 1024;
    marker.consumed = 6ull * 1024 * 1024;
    marker.heapAvailableBytes = 123ull * 1024 * 1024;
    marker.kernelHeadroomBytes = 456ull * 1024 * 1024;
    marker.storageFreeBytes = 7ull * 1024 * 1024 * 1024;
    const std::string markerPath =
        pipensx::install::installMarkerPath(root, taskId);
    assert(pipensx::install::saveInstallMarker(markerPath, marker));

    log_init(logPath.c_str());
    {
        DownloadManager manager(root, false);
        assert(manager.snapshot().size() == 1);
    }
    log_flush();
    log_close();
    const std::string log = readTextFile(logPath);
    assert(log.find("[diagnostic] schema=1 level=error stage=install "
                    "tag=reboot event=unclean_shutdown") !=
           std::string::npos);
    assert(log.find("task=" + taskId) != std::string::npos);
    assert(log.find("package=package.nsp") != std::string::npos);
    assert(log.find("consumed_bytes=6291456") != std::string::npos);
    assert(log.find("heap_bytes=128974848") != std::string::npos);
    assert(log.find("kernel_headroom_bytes=478150656") != std::string::npos);
    assert(log.find("target_free_bytes=7516192768") != std::string::npos);
    // Reported and dropped: a second boot must not repeat the same report.
    assert(!pipensx::install::loadInstallMarker(markerPath, marker));

    log_init(logPath.c_str());
    assert(log_clear());
    {
        DownloadManager manager(root, false);
        assert(manager.snapshot().size() == 1);
    }
    log_flush();
    log_close();
    assert(readTextFile(logPath).find("event=unclean_shutdown") ==
           std::string::npos);

    removeAll(root);
    unlink(logPath.c_str());
}

int main() {
    testTaskEtaUsesFreshProgressDomain();
    testUncleanInstallShutdownIsReported();
    char rootTemplate[] = "/tmp/pipensx-manager-XXXXXX";
    char* root = mkdtemp(rootTemplate);
    assert(root);
    std::string source = makeTorrent(root, "package.nsp", "test payload");
    std::string downloadOnlySource =
        makeTorrent(root, "download-only.nsp", "download payload");
    std::string readmeSource =
        makeTorrent(root, "readme.txt", "readme payload");
    std::string appRoot = std::string(root) + "/app";
    std::string actionsRoot = std::string(root) + "/actions-app";
    std::string invalidRoot = std::string(root) + "/invalid-app";
    std::string legacyRoot = std::string(root) + "/legacy-app";
    std::string activeRoot = std::string(root) + "/active-app";
    std::string queueRoot = std::string(root) + "/queue-app";
    std::string v5Root = std::string(root) + "/v5-app";
    std::string fastResumeRoot = std::string(root) + "/fast-resume-app";
    std::string selectiveSource = makeSelectiveTorrent(root);
    std::string selectiveScanSource = makeSelectiveScanTorrent(root);
    std::string portSource = makePortTorrent(root);

    std::string taskId;
    std::string error;
    {
        DownloadManager manager(appRoot, false);
        assert(!manager.hasActiveTransfer());
        assert(manager.powerSnapshot().empty());
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(source, preview, error));
        assert(preview.name == "package.nsp");
        assert(preview.totalBytes == 12);
        assert(preview.packageCount == 1);
        assert(manager.importTorrent(
            source, TransferMode::StreamInstall, taskId, error));
        assert(taskId.size() == 40);
        assert(!manager.importTorrent(source, taskId, error));

        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].status == DownloadStatus::Queued);
        const auto power = manager.powerSnapshot();
        assert(power.size() == 1 && power[0].id == tasks[0].id);
        assert(power[0].status == DownloadStatus::Queued);
        assert(tasks[0].mode == TransferMode::StreamInstall);
        assert(tasks[0].packageCount == 1);
        pipensx::TaskFileManifest manifest;
        assert(pipensx::loadTaskFileManifest(appRoot, taskId, manifest, error));
        assert(manifest.files.size() == 1);
        assert(manifest.files[0].action ==
               pipensx::TaskFileAction::Install);
        // Fresh import into an empty data directory arms an all-zero trusted
        // bitfield (12-byte payload = 1 piece = 1 byte).
        assert(tasks[0].resumeBitfield == std::vector<uint8_t>(1, 0));
        assert(manager.hasActiveTransfer());
        assert(manager.pause(tasks[0].id));
        assert(manager.snapshot()[0].status == DownloadStatus::Paused);
        assert(manager.powerSnapshot()[0].status == DownloadStatus::Paused);
        assert(!manager.hasActiveTransfer());
        assert(manager.resume(tasks[0].id));
        assert(manager.snapshot()[0].status == DownloadStatus::Queued);
        assert(manager.hasActiveTransfer());
    }

    {
        DownloadManager manager(actionsRoot, false);
        std::vector<uint8_t> actions{
            static_cast<uint8_t>(FileAction::Download),
        };
        std::string downloadTaskId;
        assert(manager.importTorrentActions(
            downloadOnlySource, actions, downloadTaskId, error));
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].mode == TransferMode::DownloadOnly);
        assert(tasks[0].packageCount == 0);
        assert((tasks[0].fileSelection == actions));
        assert(manager.remove(downloadTaskId, true, error));
    }

    {
        DownloadManager manager(invalidRoot, false);
        std::vector<uint8_t> actions{
            static_cast<uint8_t>(FileAction::Install),
        };
        std::string ignoredTaskId;
        assert(!manager.importTorrentActions(
            readmeSource, actions, ignoredTaskId, error));
        assert(error == "This file has no supported installation destination.");
        assert(manager.snapshot().empty());
    }

    {
        const std::string portRoot = std::string(root) + "/port-import-app";
        DownloadManager manager(portRoot, false);
        std::string portTaskId;
        assert(manager.importTorrent(portSource, TransferMode::StreamInstall,
                                     portTaskId, error));
        const auto task = manager.snapshot()[0];
        assert(task.mode == TransferMode::PortInstall);
        assert(task.packageCount == 1);
        assert((task.fileSelection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Install),
        }));
        assert(manager.remove(portTaskId, true, error));
        removeAll(portRoot);
    }

    {
        const std::string downloadPortRoot = std::string(root) + "/port-download-only";
        DownloadManager manager(downloadPortRoot, false);
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(portSource, preview, error));
        const std::vector<uint8_t> downloads(preview.files.size(),
                                           static_cast<uint8_t>(FileAction::Download));
        std::string id;
        assert(manager.importTorrentActions(portSource, downloads, id, error));
        assert(manager.snapshot(id)->mode == TransferMode::DownloadOnly);
        assert(manager.snapshot(id)->packageCount == 0);
        assert(manager.snapshot(id)->fileSelection == downloads);
        assert(manager.remove(id, true, error));
        pipensx::DebridImport import;
        import.infoHash = preview.infoHash;
        import.name = preview.name;
        import.totalBytes = preview.totalBytes;
        import.debridId = "download-port";
        import.torrentPath = portSource;
        import.mode = TransferMode::DownloadOnly;
        import.fileSelection = downloads;
        assert(manager.importDebrid(import, id, error));
        assert(manager.snapshot(id)->mode == TransferMode::DownloadOnly);
        assert(manager.snapshot(id)->packageCount == 0);
        assert(manager.snapshot(id)->fileSelection == downloads);
        assert(manager.remove(id, true, error));
        manager.shutdown();
        removeAll(downloadPortRoot);
    }

    {
        // A debrid picker selection remains authoritative: explicitly
        // selecting only the forwarder must not silently add the port payload.
        const std::string debridRoot =
            std::string(root) + "/port-debrid-selection-app";
        DownloadManager manager(debridRoot, false);
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(portSource, preview, error));
        pipensx::DebridImport import;
        import.infoHash = preview.infoHash;
        import.name = preview.name;
        import.totalBytes = preview.totalBytes;
        import.debridId = "port-selection";
        import.torrentPath = portSource;
        import.mode = TransferMode::StreamInstall;
        import.fileSelection = {
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
            static_cast<uint8_t>(FileAction::Skip),
        };
        std::string debridTaskId;
        assert(manager.importDebrid(import, debridTaskId, error));
        const auto task = manager.snapshot()[0];
        assert(task.mode == TransferMode::StreamInstall);
        assert(task.packageCount == 1);
        assert(task.fileSelection == import.fileSelection);
        assert(manager.remove(debridTaskId, true, error));
        removeAll(debridRoot);
    }

    // F3: a re-import of a torrent that is already queued merges the new
    // selection into the existing task (download the missing files) instead
    // of dying on "This torrent is already in the download manager".
    {
        const std::string mergeRoot = std::string(root) + "/merge-app";
        std::string mergeSource =
            makeMergeTorrent(root, "base.nsp", "extra.bin");
        DownloadManager manager(mergeRoot, false);
        std::string mergeTaskId;
        std::vector<uint8_t> first{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
        };
        assert(manager.importTorrentActions(mergeSource, first, mergeTaskId,
                                           error));
        assert(manager.snapshot()[0].mode == TransferMode::StreamInstall);

        // Re-import with a different selection: the extra file is added to
        // the SAME task, nothing is demoted, and the id does not change.
        std::string mergedTaskId;
        std::vector<uint8_t> second{
            static_cast<uint8_t>(FileAction::Skip),
            static_cast<uint8_t>(FileAction::Download),
        };
        assert(manager.importTorrentActions(mergeSource, second,
                                           mergedTaskId, error));
        assert(mergedTaskId == mergeTaskId);
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].status == DownloadStatus::Queued);
        assert(tasks[0].mode == TransferMode::StreamInstall);
        assert((tasks[0].fileSelection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Download),
        }));
        // The merged mask is the manifest the details screen shows.
        pipensx::TaskFileManifest manifest;
        assert(pipensx::loadTaskFileManifest(mergeRoot, mergeTaskId,
                                             manifest, error));
        assert(manifest.files.size() == 2);
        assert(manifest.files[1].action ==
               pipensx::TaskFileAction::Download);

        // A re-import that adds nothing new still says "already in the
        // download manager" — the UI's already-in-downloads surface.
        assert(!manager.importTorrentActions(mergeSource, second,
                                            mergedTaskId, error));
        assert(error == "This torrent is already in the download manager.");

        // A DownloadOnly task that gains an Install package upgrades its
        // mode so the package actually installs instead of erroring in the
        // coordinator ("Only NSP/NSZ package files can be installed" would
        // blame the file when the mode is the problem).
        std::string upgradeSource =
            makeMergeTorrent(root, "base2.nsp", "extra2.bin");
        std::string downloadTaskId;
        std::vector<uint8_t> downloadOnly{
            static_cast<uint8_t>(FileAction::Skip),
            static_cast<uint8_t>(FileAction::Download),
        };
        assert(manager.importTorrentActions(upgradeSource, downloadOnly,
                                           downloadTaskId, error));
        assert(downloadTaskId != mergeTaskId);
        assert(manager.snapshot()[1].mode == TransferMode::DownloadOnly);
        std::vector<uint8_t> withInstall{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
        };
        assert(manager.importTorrentActions(upgradeSource, withInstall,
                                           mergedTaskId, error));
        assert(mergedTaskId == downloadTaskId);
        tasks = manager.snapshot();
        assert(tasks[1].mode == TransferMode::StreamInstall);
        assert((tasks[1].fileSelection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Download),
        }));
        assert(manager.remove(mergeTaskId, true, error));
        assert(manager.remove(downloadTaskId, true, error));
        removeAll(mergeRoot);
    }

    // F3: an added package may not slide in front of an already-installed
    // one — the coordinator SKIPs the first packagesDone entries of the
    // rank-sorted install order, so the newcomer is demoted to Download and
    // the installed prefix stays exact.
    {
        const std::string prefixRoot = std::string(root) + "/merge-prefix-app";
        {
            DownloadManager createDirs(prefixRoot, false);
        }
        std::string prefixSource =
            makeMergeTorrent(root, "update.nsp", "base.nsp");
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(prefixSource, preview, error));
        std::string metainfoPath =
            prefixRoot + "/torrents/" + preview.infoHash + ".torrent";
        std::string dataPath = prefixRoot + "/downloads/merge-bundle-" +
                               preview.infoHash.substr(0, 8);
        copyFile(prefixSource, metainfoPath);

        // update.nsp installed (packages-done 1), base.nsp not selected.
        std::string selection("\x02\x00", 2);
        std::string queue = "d5:tasksl";
        queue += "d";
        queue += "4:data" + bstr(dataPath);
        queue += "5:error" + bstr("");
        queue += "2:id" + bstr(preview.infoHash);
        queue += "8:metainfo" + bstr(metainfoPath);
        queue += "4:mode" + bstr("install");
        queue += "4:name" + bstr(preview.name);
        queue += "13:package-counti1e";
        queue += "13:packages-donei1e";
        queue += "9:selection" + bstr(selection);
        queue += "6:status" + bstr("paused");
        queue += "5:totali16e";
        queue += "e";
        queue += "e7:versioni8ee";
        std::ofstream output(prefixRoot + "/queue.bencode",
                             std::ios::binary | std::ios::trunc);
        output << queue;
        output.close();

        DownloadManager manager(prefixRoot, false);
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].packagesInstalled == 1);
        assert(tasks[0].mode == TransferMode::StreamInstall);

        std::vector<uint8_t> both{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Install),
        };
        std::string prefixTaskId;
        assert(manager.importTorrentActions(prefixSource, both,
                                           prefixTaskId, error));
        assert(prefixTaskId == preview.infoHash);
        tasks = manager.snapshot();
        assert(tasks[0].packagesInstalled == 1);
        assert(tasks[0].mode == TransferMode::StreamInstall);
        assert((tasks[0].fileSelection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Download),
        }));
        assert(manager.remove(prefixTaskId, true, error));
        removeAll(prefixRoot);
    }

    // F3: a repeated debrid import merges into the existing debrid task,
    // and a task with no stored metainfo gains it from the incoming import
    // (the claim needs it to convey the selection to the provider).
    {
        const std::string debridMergeRoot =
            std::string(root) + "/merge-debrid-app";
        std::string debridSource =
            makeMergeTorrent(root, "base.nsp", "extra.bin");
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(debridSource, preview, error));
        DownloadManager manager(debridMergeRoot, false);

        pipensx::DebridImport bare;
        bare.infoHash = preview.infoHash;
        bare.name = preview.name;
        bare.totalBytes = preview.totalBytes;
        bare.debridId = "merge-debrid";
        bare.mode = TransferMode::DownloadOnly;
        std::string bareTaskId;
        assert(manager.importDebrid(bare, bareTaskId, error));
        assert(manager.snapshot()[0].metainfoPath.empty());

        pipensx::DebridImport expanded;
        expanded.infoHash = preview.infoHash;
        expanded.name = preview.name;
        expanded.totalBytes = preview.totalBytes;
        expanded.debridId = "merge-debrid";
        expanded.torrentPath = debridSource;
        expanded.mode = TransferMode::DownloadOnly;
        expanded.fileSelection = {
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Download),
        };
        std::string expandedTaskId;
        assert(manager.importDebrid(expanded, expandedTaskId, error));
        assert(expandedTaskId == bareTaskId);
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].mode == TransferMode::StreamInstall);
        assert(tasks[0].metainfoPath ==
               debridMergeRoot + "/torrents/" + preview.infoHash + ".torrent");
        assert((tasks[0].fileSelection == expanded.fileSelection));
        assert(manager.remove(bareTaskId, true, error));
        removeAll(debridMergeRoot);
    }

    // Issue #102: an already-installed / completed game allows selecting
    // optional extras (rusifikator, mod, etc.) without deleting the task.
    // The completed task transitions back to Queued with the merged selection.
    {
        const std::string completedRoot =
            std::string(root) + "/merge-completed-app";
        {
            DownloadManager createDirs(completedRoot, false);
        }
        std::string source =
            makeMergeTorrent(root, "game.nsp", "russian_mod.bin");
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(source, preview, error));
        std::string metainfoPath =
            completedRoot + "/torrents/" + preview.infoHash + ".torrent";
        std::string dataPath = completedRoot + "/downloads/game-mod-" +
                               preview.infoHash.substr(0, 8);
        copyFile(source, metainfoPath);

        std::string selection("\x02\x00", 2);
        std::string queue = "d5:tasksl";
        queue += "d";
        queue += "4:data" + bstr(dataPath);
        queue += "5:error" + bstr("");
        queue += "2:id" + bstr(preview.infoHash);
        queue += "8:metainfo" + bstr(metainfoPath);
        queue += "4:mode" + bstr("install");
        queue += "4:name" + bstr(preview.name);
        queue += "13:package-counti1e";
        queue += "13:packages-donei1e";
        queue += "9:selection" + bstr(selection);
        queue += "6:status" + bstr("completed");
        queue += "5:totali16e";
        queue += "e";
        queue += "e7:versioni8ee";
        std::ofstream output(completedRoot + "/queue.bencode",
                             std::ios::binary | std::ios::trunc);
        output << queue;
        output.close();

        DownloadManager manager(completedRoot, false);
        auto snap = manager.snapshot(preview.infoHash);
        assert(snap.has_value());
        assert(snap->status == DownloadStatus::Completed);
        assert(snap->fileSelection.size() == 2);
        assert(snap->fileSelection[0] == static_cast<uint8_t>(FileAction::Install));
        assert(snap->fileSelection[1] == static_cast<uint8_t>(FileAction::Skip));
        assert(!snap->metainfoPath.empty());
        assert(access(snap->metainfoPath.c_str(), R_OK) == 0);

        // User opens "Select files" on completed game: previous selection is seeded.
        // User changes russian_mod from Skip to Download:
        std::vector<uint8_t> addedMod{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Download),
        };
        std::string mergedId;
        assert(manager.importTorrentActions(source, addedMod, mergedId, error));
        assert(mergedId == preview.infoHash);

        auto updated = manager.snapshot(preview.infoHash);
        assert(updated.has_value());
        assert(updated->status == DownloadStatus::Queued);
        assert(updated->fileSelection.size() == 2);
        assert(updated->fileSelection[0] == static_cast<uint8_t>(FileAction::Install));
        assert(updated->fileSelection[1] == static_cast<uint8_t>(FileAction::Download));

        assert(manager.remove(preview.infoHash, true, error));
        removeAll(completedRoot);
    }

    {
        DownloadManager manager(activeRoot, true);
        manager.setTorrentingEnabled(true);  // torrenting is off by default
        std::vector<uint8_t> actions{
            static_cast<uint8_t>(FileAction::Skip),
            static_cast<uint8_t>(FileAction::Download),
            static_cast<uint8_t>(FileAction::Skip),
        };
        std::string selectiveTaskId;
        assert(manager.importTorrentActions(
            selectiveSource, actions, selectiveTaskId, error));
        assert(manager.snapshot()[0].mode == TransferMode::DownloadOnly);
        const std::string dataPath = manager.snapshot()[0].dataPath + "/selection";
        // Disk files are created on first write (lazy open). This torrent
        // has no seeds; skipped files must still never be touched.
        assert(access((dataPath + "/unselected-a.bin").c_str(), F_OK) != 0);
        assert(access((dataPath + "/unselected-b.bin").c_str(), F_OK) != 0);
        manager.shutdown();
        assert(manager.remove(selectiveTaskId, true, error));
    }

    // A skipped file must not be wanted. The trusted all-zero fast-resume
    // bitfield would skip the startup scan that pre-marks skipped ranges'
    // pieces done (storage_range_skipped), so the engine would download the
    // whole torrent and discard everything but the selection. With the scan
    // running, the skipped piece is done and only the selected piece stays
    // wanted.
    {
        std::string scanRoot = std::string(root) + "/selective-scan-app";
        DownloadManager manager(scanRoot, true);
        manager.setTorrentingEnabled(true);
        std::vector<uint8_t> actions{
            static_cast<uint8_t>(FileAction::Download),
            static_cast<uint8_t>(FileAction::Skip),
        };
        std::string scanTaskId;
        assert(manager.importTorrentActions(
            selectiveScanSource, actions, scanTaskId, error));
        assert(manager.snapshot()[0].resumeBitfield.empty());
        DownloadTask task;
        bool downloading = false;
        for (int i = 0; i < 500 && !downloading; ++i) {
            task = manager.snapshot()[0];
            downloading = task.status == DownloadStatus::Downloading;
            if (!downloading)
                usleep(10000);
        }
        assert(downloading);
        assert(task.piecesTotal == 2);
        // The skipped piece was pre-marked done by the startup scan; the
        // selected piece is still wanted (no peers in this test).
        assert(task.piecesDone == 1);
        // The wanted progress range excludes the skipped file: 8 of 16
        // torrent bytes are wanted and none of them are downloaded yet.
        assert(task.wantedTotalBytes == 8);
        assert(task.wantedCompletedBytes == 0);
        const std::string dataPath = task.dataPath + "/selective-scan";
        assert(access((dataPath + "/unselected.bin").c_str(), F_OK) != 0);
        manager.shutdown();
        assert(manager.remove(scanTaskId, true, error));
    }

    {
        {
            DownloadManager createDirs(legacyRoot, false);
        }
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(source, preview, error));
        std::string metainfoPath =
            legacyRoot + "/torrents/" + preview.infoHash + ".torrent";
        std::string dataPath = legacyRoot + "/downloads/package.nsp-" +
                               preview.infoHash.substr(0, 8);
        copyFile(source, metainfoPath);

        std::string legacySelection(1, '\1');
        std::string queue = "d5:tasksl";
        queue += "d";
        queue += "4:data" + bstr(dataPath);
        queue += "5:error" + bstr("");
        queue += "2:id" + bstr(preview.infoHash);
        queue += "8:metainfo" + bstr(metainfoPath);
        queue += "4:mode" + bstr("install");
        queue += "4:name" + bstr(preview.name);
        queue += "13:package-counti1e";
        queue += "13:packages-donei0e";
        queue += "9:selection" + bstr(legacySelection);
        queue += "6:status" + bstr("queued");
        queue += "5:totali12e";
        queue += "e";
        queue += "e7:versioni3ee";
        std::ofstream output(legacyRoot + "/queue.bencode",
                             std::ios::binary | std::ios::trunc);
        output << queue;
        output.close();

        DownloadManager manager(legacyRoot, false);
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].mode == TransferMode::StreamInstall);
        assert((tasks[0].fileSelection == std::vector<uint8_t>{
            static_cast<uint8_t>(FileAction::Install),
        }));
        assert(manager.remove(tasks[0].id, true, error));
    }

    {
        DownloadManager manager(appRoot, false);
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].id == taskId);
        assert(tasks[0].status == DownloadStatus::Queued);
        assert(tasks[0].mode == TransferMode::StreamInstall);
        assert(tasks[0].packageCount == 1);
        assert(tasks[0].resumeBitfield == std::vector<uint8_t>(1, 0));
        assert(manager.remove(taskId, true, error));
        assert(manager.snapshot().empty());
    }

    // Fast resume: a version-5 queue with a resume-bf blob loads, and a user
    // recheck (verify) drops the trusted bitfield persistently.
    {
        {
            DownloadManager createDirs(v5Root, false);
        }
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(source, preview, error));
        std::string metainfoPath =
            v5Root + "/torrents/" + preview.infoHash + ".torrent";
        std::string dataPath = v5Root + "/downloads/package.nsp-" +
                               preview.infoHash.substr(0, 8);
        copyFile(source, metainfoPath);

        std::string bitfield(1, '\x80');
        std::string queue = "d5:tasksl";
        queue += "d";
        queue += "4:data" + bstr(dataPath);
        queue += "5:error" + bstr("");
        queue += "2:id" + bstr(preview.infoHash);
        queue += "8:metainfo" + bstr(metainfoPath);
        queue += "4:mode" + bstr("download");
        queue += "4:name" + bstr(preview.name);
        queue += "13:package-counti0e";
        queue += "13:packages-donei0e";
        queue += "9:resume-bf" + bstr(bitfield);
        queue += "9:selection" + bstr(std::string(1, '\1'));
        queue += "6:status" + bstr("completed");
        queue += "5:totali12e";
        queue += "e";
        queue += "e7:versioni5ee";
        std::ofstream output(v5Root + "/queue.bencode",
                             std::ios::binary | std::ios::trunc);
        output << queue;
        output.close();

        DownloadManager manager(v5Root, false);
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].status == DownloadStatus::Completed);
        assert((tasks[0].resumeBitfield == std::vector<uint8_t>{0x80}));
        auto one = manager.snapshot(tasks[0].id);
        assert(one && one->id == tasks[0].id);
        auto lease = manager.beginExternalDeploy(tasks[0].id, error);
        assert(lease);
        assert(manager.externalDeployActive());
        assert(manager.externalDeployTaskId() == tasks[0].id);
        assert(!manager.verify(tasks[0].id));
        assert(!manager.remove(tasks[0].id, true, error));
        assert(error == "Task files are being copied to /switch.");
        lease.reset();
        assert(!manager.externalDeployActive());
        assert(manager.verify(tasks[0].id));
        assert(manager.snapshot()[0].resumeBitfield.empty());
        // verify() is a UI command and persistence is intentionally queued;
        // save() is the durability barrier before opening the same state from
        // a second manager in this process.
        assert(manager.save(error));
        {
            DownloadManager reloaded(v5Root, false);
            assert(reloaded.snapshot()[0].resumeBitfield.empty());
        }
        assert(manager.remove(tasks[0].id, true, error));
    }

    // A rejected start has not touched downloaded data. It must retain the
    // trusted resume map, including after saving/reloading the error task.
    {
        const std::string rejectedRoot = std::string(root) + "/rejected-start";
        DownloadManager manager(rejectedRoot, true);
        std::string rejectedId;
        assert(manager.importTorrent(downloadOnlySource,
                                     TransferMode::DownloadOnly,
                                     rejectedId, error));
        for (int i = 0; i < 500; ++i) {
            if (manager.snapshot()[0].status == DownloadStatus::Error)
                break;
            usleep(10000);
        }
        manager.shutdown();
        auto task = manager.snapshot()[0];
        assert(task.status == DownloadStatus::Error);
        assert(task.error.find("Torrenting is off") != std::string::npos);
        assert(task.resumeBitfield == std::vector<uint8_t>(1, 0));
        assert(manager.save(error));
        DownloadManager reloaded(rejectedRoot, false);
        assert(reloaded.snapshot()[0].resumeBitfield ==
               std::vector<uint8_t>(1, 0));
        assert(reloaded.resume(rejectedId, error));
        assert(reloaded.snapshot()[0].status == DownloadStatus::Queued);
        assert(reloaded.snapshot()[0].resumeBitfield ==
               std::vector<uint8_t>(1, 0));
    }

    // Fast resume with a live worker: claiming the task persists the disarmed
    // state, an orderly teardown (pause) arms it again.
    {
        DownloadManager manager(fastResumeRoot, true);
        manager.setTorrentingEnabled(true);  // torrenting is off by default
        std::string frId;
        assert(manager.importTorrent(downloadOnlySource,
                                     TransferMode::DownloadOnly, frId, error));
        // Wait for Downloading, not merely "not Queued": the claim sets
        // Checking before the worker has polled the torrent even once, and
        // torrent_copy_have_bitfield() refuses to arm while startup_verifying
        // is still set. Pausing on Checking therefore races the first poll —
        // win it and the teardown arms, lose it and resumeBitfield stays
        // empty. Downloading is set only once stat.verifying has cleared,
        // which is exactly the precondition arming needs.
        bool disarmed = false;
        for (int i = 0; i < 500; ++i) {
            auto task = manager.snapshot()[0];
            if (task.status == DownloadStatus::Downloading &&
                task.resumeBitfield.empty()) {
                disarmed = true;
                break;
            }
            usleep(10000);
        }
        assert(disarmed);
        assert(manager.pause(frId));
        bool armed = false;
        for (int i = 0; i < 500; ++i) {
            auto task = manager.snapshot()[0];
            if (task.status == DownloadStatus::Paused &&
                !task.resumeBitfield.empty()) {
                armed = true;
                break;
            }
            usleep(10000);
        }
        assert(armed);
        assert(manager.save(error));
        manager.shutdown();
        {
            DownloadManager reloaded(fastResumeRoot, false);
            assert(reloaded.snapshot()[0].resumeBitfield ==
                   std::vector<uint8_t>(1, 0));
        }
        assert(manager.remove(frId, true, error));
    }

    // Crash checkpoint (B1): while a transfer is running, the manager
    // re-arms the resume bitfield on a throttle, so a kill mid-transfer
    // (no pause/shutdown teardown) still resumes without a full rescan.
    // Armed-while-Downloading is the assertion — the orderly shutdown below
    // would arm the bitfield on its own, so observing it beforehand proves
    // the periodic checkpoint fired.
    {
        std::string crashRoot = std::string(root) + "/crash-checkpoint-app";
        DownloadManager manager(crashRoot, true);
        // Default periodic checkpoint cadence is 20-30s (25s) without fsync.
        assert(manager.periodicCheckpointIntervalMs() >= 20000 &&
               manager.periodicCheckpointIntervalMs() <= 30000);
        manager.setPeriodicCheckpointIntervalMs(250);
        manager.setTorrentingEnabled(true);  // torrenting is off by default
        std::string crashId;
        assert(manager.importTorrent(downloadOnlySource,
                                     TransferMode::DownloadOnly, crashId,
                                     error));
        for (int i = 0; i < 500; ++i) {
            auto task = manager.snapshot()[0];
            if (task.status == DownloadStatus::Downloading)
                break;
            usleep(10000);
        }
        assert(manager.snapshot()[0].status == DownloadStatus::Downloading);
        // Wait briefly for the initial Downloading transition save to settle,
        // then observe a periodic checkpoint firing without an fsync().
        usleep(50000);
        const uint64_t fsyncBeforeCheckpoint = manager.persistenceFsyncCount();
        bool checkpointed = false;
        for (int i = 0; i < 500; ++i) {
            auto task = manager.snapshot()[0];
            if (task.status == DownloadStatus::Downloading &&
                !task.resumeBitfield.empty()) {
                checkpointed = true;
                break;
            }
            usleep(10000);
        }
        assert(checkpointed);
        usleep(50000);
        assert(manager.persistenceFsyncCount() == fsyncBeforeCheckpoint);
        manager.shutdown();
        // Clean shutdown must fsync the latest non-fsync checkpoint durably.
        assert(manager.persistenceFsyncCount() > fsyncBeforeCheckpoint);
        {
            DownloadManager reloaded(crashRoot, false);
            assert(reloaded.snapshot()[0].resumeBitfield ==
                   std::vector<uint8_t>(1, 0));
        }
        assert(manager.remove(crashId, true, error));
    }

    // F3: merging into a RUNNING task parks it, the runner requeues on the
    // way out (it can see its claim no longer matches), and the merged mask
    // is claimed again without a manual resume. The fast-resume bitfield
    // must stay cleared across the teardown: its old bits pre-mark the
    // added file's piece as done (skipped-range preset), which would
    // silently skip downloading it.
    {
        std::string mergeLiveRoot = std::string(root) + "/merge-live-app";
        std::string mergeLiveSource =
            makeMergeTorrent(root, "base3.nsp", "extra3.bin");
        DownloadManager manager(mergeLiveRoot, true);
        manager.setTorrentingEnabled(true);  // torrenting is off by default
        std::string liveId;
        std::vector<uint8_t> first{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Skip),
        };
        assert(manager.importTorrentActions(mergeLiveSource, first, liveId,
                                           error));
        bool running = false;
        for (int i = 0; i < 500 && !running; ++i) {
            auto task = manager.snapshot()[0];
            running = task.status == DownloadStatus::Downloading;
            if (!running)
                usleep(10000);
        }
        assert(running);

        std::vector<uint8_t> second{
            static_cast<uint8_t>(FileAction::Install),
            static_cast<uint8_t>(FileAction::Download),
        };
        std::string liveId2;
        assert(manager.importTorrentActions(mergeLiveSource, second,
                                           liveId2, error));
        assert(liveId2 == liveId);
        // The merge parked the running task; the runner requeues it on the
        // way out and the scheduler immediately re-claims (the Queued
        // window is far too short to observe) — so the passing state is
        // Checking/Downloading again, not Paused, with no manual resume.
        bool reclaimed = false;
        DownloadTask task;
        for (int i = 0; i < 1000 && !reclaimed; ++i) {
            task = manager.snapshot()[0];
            reclaimed = task.status == DownloadStatus::Checking ||
                        task.status == DownloadStatus::Downloading;
            if (!reclaimed)
                usleep(10000);
        }
        assert(reclaimed);
        assert(task.status != DownloadStatus::Paused);
        assert((task.fileSelection == second));
        // The stale fast-resume bits are gone: the checkpoint only re-arms
        // 5 s into the new Downloading stretch, so a fresh reclaim still
        // reports the disarmed (full rescan) state.
        assert(task.resumeBitfield.empty());
        manager.shutdown();
        assert(manager.remove(liveId, true, error));
        removeAll(mergeLiveRoot);
    }

    // Pause must keep the progress bar across an app restart. v5 only
    // persisted resume-bf; the UI reads completed/wanted bytes, so a paused
    // task used to reopen at 0% even when the bitfield was intact.
    {
        std::string progressRoot = std::string(root) + "/progress-app";
        {
            DownloadManager createDirs(progressRoot, false);
        }
        pipensx::TorrentPreview preview;
        assert(DownloadManager::previewTorrent(source, preview, error));
        makeDir(progressRoot + "/torrents");
        makeDir(progressRoot + "/downloads");
        std::string metainfoPath =
            progressRoot + "/torrents/" + preview.infoHash + ".torrent";
        std::string dataPath = progressRoot + "/downloads/package.nsp-" +
                               preview.infoHash.substr(0, 8);
        copyFile(source, metainfoPath);
        makeDir(dataPath);

        auto bint = [](uint64_t value) {
            return "i" + std::to_string(value) + "e";
        };
        std::string bitfield(1, '\x80');
        std::string queue = "d5:tasksl";
        queue += "d";
        queue += "9:completed" + bint(7);
        queue += "4:data" + bstr(dataPath);
        queue += "9:debrid-id" + bstr("");
        queue += "5:error" + bstr("");
        queue += "2:id" + bstr(preview.infoHash);
        queue += "8:metainfo" + bstr(metainfoPath);
        queue += "4:mode" + bstr("download");
        queue += "4:name" + bstr(preview.name);
        queue += "13:package-count" + bint(0);
        queue += "13:packages-done" + bint(0);
        queue += "11:pieces-done" + bint(1);
        queue += "12:pieces-total" + bint(1);
        queue += "8:provider" + bstr("torbox");
        queue += "9:resume-bf" + bstr(bitfield);
        queue += "9:selection" + bstr(std::string(1, '\1'));
        queue += "6:source" + bstr("torrent");
        queue += "6:status" + bstr("paused");
        queue += "5:total" + bint(12);
        queue += "16:wanted-completed" + bint(7);
        queue += "12:wanted-total" + bint(12);
        queue += "e";
        queue += "e7:versioni6ee";
        std::ofstream output(progressRoot + "/queue.bencode",
                             std::ios::binary | std::ios::trunc);
        output << queue;
        output.close();

        DownloadManager manager(progressRoot, false);
        auto tasks = manager.snapshot();
        assert(tasks.size() == 1);
        assert(tasks[0].status == DownloadStatus::Paused);
        assert(tasks[0].completedBytes == 7);
        assert(tasks[0].wantedCompletedBytes == 7);
        assert(tasks[0].wantedTotalBytes == 12);
        assert(tasks[0].piecesDone == 1);
        assert(tasks[0].piecesTotal == 1);
        assert((tasks[0].resumeBitfield == std::vector<uint8_t>{0x80}));
        const auto progress = pipensx::downloadProgressBytes(tasks[0]);
        assert(progress.first == 7 && progress.second == 12);

        // Round-trip through save so a later manager keeps the same bar.
        assert(manager.save(error));
        {
            DownloadManager reloaded(progressRoot, false);
            auto again = reloaded.snapshot()[0];
            assert(again.completedBytes == 7);
            assert(again.wantedCompletedBytes == 7);
            assert(again.wantedTotalBytes == 12);
        }
        assert(manager.remove(tasks[0].id, true, error));
    }

    // moveToFront: the worker claims the first Queued entry in list order, so
    // promoting a task is a reorder of tasks_, not a priority flag.
    {
        DownloadManager manager(queueRoot, false);
        std::string first, second, third;
        assert(manager.importTorrent(source, TransferMode::DownloadOnly, first,
                                     error));
        assert(manager.importTorrent(downloadOnlySource,
                                     TransferMode::DownloadOnly, second,
                                     error));
        assert(manager.importTorrent(readmeSource, TransferMode::DownloadOnly,
                                     third, error));
        auto tasks = manager.snapshot();
        assert(tasks.size() == 3);
        assert(tasks[0].id == first && tasks[2].id == third);

        // Last to front, and the two it jumped keep their relative order.
        assert(manager.moveToFront(third, error));
        tasks = manager.snapshot();
        assert(tasks[0].id == third);
        assert(tasks[1].id == first);
        assert(tasks[2].id == second);

        // Already next up: a no-op that still reports success.
        assert(manager.moveToFront(third, error));
        assert(manager.snapshot()[0].id == third);

        // A paused task is not in the queue, so it cannot be promoted, and the
        // order is left untouched.
        assert(manager.pause(third));
        error.clear();
        assert(!manager.moveToFront(third, error));
        assert(!error.empty());
        tasks = manager.snapshot();
        assert(tasks[0].id == third && tasks[1].id == first);

        // Promotion lands ahead of the first *queued* task, not at index 0:
        // the paused entry at the head keeps its place.
        assert(manager.moveToFront(second, error));
        tasks = manager.snapshot();
        assert(tasks[0].id == third); // paused, untouched
        assert(tasks[1].id == second);
        assert(tasks[2].id == first);

        error.clear();
        assert(!manager.moveToFront("nope", error));
        assert(!error.empty());

        assert(manager.remove(first, true, error));
        assert(manager.remove(second, true, error));
        assert(manager.remove(third, true, error));
    }

    {
        // The scheduler's claim rule: a download-only task passes a
        // stream-install task blocked on the install token.
        pipensx::DownloadTask stream;
        stream.status = DownloadStatus::Queued;
        stream.mode = TransferMode::StreamInstall;
        assert(pipensx::taskClaimableUnderInstallToken(stream, false));
        assert(!pipensx::taskClaimableUnderInstallToken(stream, true));
        pipensx::DownloadTask plain = stream;
        plain.mode = TransferMode::DownloadOnly;
        assert(pipensx::taskClaimableUnderInstallToken(plain, true));
        pipensx::DownloadTask finished = plain;
        finished.status = DownloadStatus::Completed;
        assert(!pipensx::taskClaimableUnderInstallToken(finished, false));
    }

    {
        // Two download-only tasks leave Queued concurrently with two slots.
        std::string parallelRoot = std::string(root) + "/parallel-app";
        std::string firstSource =
            makeTorrent(root, "parallel-a.bin", "parallel payload a");
        std::string secondSource =
            makeTorrent(root, "parallel-b.bin", "parallel payload bb");
        DownloadManager manager(parallelRoot, true);
        manager.setTorrentingEnabled(true);  // torrenting is off by default
        manager.setMaxActiveDownloads(2);
        std::string firstId, secondId;
        assert(manager.importTorrent(
            firstSource, TransferMode::DownloadOnly, firstId, error));
        assert(manager.importTorrent(
            secondSource, TransferMode::DownloadOnly, secondId, error));
        auto activeCount = [&manager] {
            int active = 0;
            for (const auto& task : manager.snapshot())
                if (task.status == DownloadStatus::Checking ||
                    task.status == DownloadStatus::Downloading ||
                    task.status == DownloadStatus::Verifying)
                    ++active;
            return active;
        };
        bool both = false;
        for (int i = 0; i < 500 && !(both = activeCount() == 2); ++i)
            usleep(10000);
        assert(both);
        manager.shutdown();
        assert(manager.remove(firstId, true, error));
        assert(manager.remove(secondId, true, error));
        unlink(firstSource.c_str());
        unlink(secondSource.c_str());
        rmdir((parallelRoot + "/torrents").c_str());
        rmdir((parallelRoot + "/downloads").c_str());
        unlink((parallelRoot + "/queue.bencode").c_str());
        rmdir(parallelRoot.c_str());
    }

    {
        // Install token: with a stream install running, a second stream
        // install stays Queued while a download-only task passes it.
        std::string tokenRoot = std::string(root) + "/token-app";
        std::string streamB =
            makeTorrent(root, "package-b.nsp", "second package payload");
        DownloadManager manager(tokenRoot, true);
        manager.setTorrentingEnabled(true);  // torrenting is off by default
        manager.setMaxActiveDownloads(2);
        std::string streamAId, streamBId, plainId;
        assert(manager.importTorrent(
            source, TransferMode::StreamInstall, streamAId, error));
        assert(manager.importTorrent(
            streamB, TransferMode::StreamInstall, streamBId, error));
        assert(manager.importTorrent(
            downloadOnlySource, TransferMode::DownloadOnly, plainId, error));
        auto statusOf = [&manager](const std::string& id) {
            for (const auto& task : manager.snapshot())
                if (task.id == id)
                    return task.status;
            return DownloadStatus::Error;
        };
        auto started = [](DownloadStatus status) {
            return status == DownloadStatus::Checking ||
                   status == DownloadStatus::Downloading ||
                   status == DownloadStatus::Verifying;
        };
        bool ok = false;
        for (int i = 0; i < 500; ++i) {
            if ((ok = started(statusOf(streamAId)) &&
                      started(statusOf(plainId))))
                break;
            usleep(10000);
        }
        assert(ok);
        // The second stream install is behind the download-only task in
        // list order yet still waiting: only the token can block it.
        assert(statusOf(streamBId) == DownloadStatus::Queued);
        manager.shutdown();
        assert(manager.remove(streamAId, true, error));
        assert(manager.remove(streamBId, true, error));
        assert(manager.remove(plainId, true, error));
        unlink(streamB.c_str());
        rmdir((tokenRoot + "/torrents").c_str());
        rmdir((tokenRoot + "/downloads").c_str());
        unlink((tokenRoot + "/queue.bencode").c_str());
        rmdir(tokenRoot.c_str());
    }

    unlink(source.c_str());
    unlink(downloadOnlySource.c_str());
    unlink(readmeSource.c_str());
    unlink(selectiveSource.c_str());
    unlink(selectiveScanSource.c_str());
    rmdir((queueRoot + "/torrents").c_str());
    rmdir((queueRoot + "/downloads").c_str());
    unlink((queueRoot + "/queue.bencode").c_str());
    rmdir(queueRoot.c_str());
    rmdir((activeRoot + "/torrents").c_str());
    rmdir((activeRoot + "/downloads").c_str());
    unlink((activeRoot + "/queue.bencode").c_str());
    rmdir(activeRoot.c_str());
    rmdir((v5Root + "/torrents").c_str());
    rmdir((v5Root + "/downloads").c_str());
    unlink((v5Root + "/queue.bencode").c_str());
    rmdir(v5Root.c_str());
    rmdir((fastResumeRoot + "/torrents").c_str());
    rmdir((fastResumeRoot + "/downloads").c_str());
    unlink((fastResumeRoot + "/queue.bencode").c_str());
    rmdir(fastResumeRoot.c_str());
    rmdir((actionsRoot + "/torrents").c_str());
    rmdir((actionsRoot + "/downloads").c_str());
    unlink((actionsRoot + "/queue.bencode").c_str());
    rmdir(actionsRoot.c_str());
    rmdir((invalidRoot + "/torrents").c_str());
    rmdir((invalidRoot + "/downloads").c_str());
    rmdir(invalidRoot.c_str());
    rmdir((legacyRoot + "/torrents").c_str());
    rmdir((legacyRoot + "/downloads").c_str());
    unlink((legacyRoot + "/queue.bencode").c_str());
    rmdir(legacyRoot.c_str());
    rmdir((appRoot + "/torrents").c_str());
    rmdir((appRoot + "/downloads").c_str());
    unlink((appRoot + "/queue.bencode").c_str());
    rmdir(appRoot.c_str());
    rmdir(root);

    testTorboxTaskPersistenceRoundTrip();
    testLegacyQueueLoadsAsTorrentSource();
    testV4TorrentActionsRemainTriState();
    testTorrentTaskWithEmptyMetainfoStillErrors();
    testImportDebridCatalogTask();
    testImportDebridRejectsEmptySelection();
    testImportDebridPickerCopiesTorrent();

    // --- Torrenting gate: a torrent task is refused while torrenting is off ---
    {
        char gateTemplate[] = "/tmp/pipensx-gate-XXXXXX";
        char* gateRoot = mkdtemp(gateTemplate);
        assert(gateRoot);

        // Minimal single-file .torrent (package) so importTorrent succeeds.
        const std::string payload = "test payload";
        uint8_t digest[20];
        sha1(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
             digest);
        std::string torrent = "d8:announce14:http://tracker4:infod6:lengthi";
        torrent += std::to_string(payload.size());
        torrent += "e4:name11:package.nsp12:piece lengthi";
        torrent += std::to_string(payload.size());
        torrent += "e6:pieces20:";
        torrent.append(reinterpret_cast<const char*>(digest), 20);
        torrent += "ee";
        std::string tpath = std::string(gateRoot) + "/g.torrent";
        std::ofstream(tpath, std::ios::binary)
            .write(torrent.data(),
                   static_cast<std::streamsize>(torrent.size()));

        DownloadManager manager(std::string(gateRoot) + "/app", true);
        manager.setTorrentingEnabled(false);
        std::string id, err;
        assert(manager.importTorrent(tpath, id, err));

        // Worker should mark it Error (gate fires before any network use).
        bool sawError = false;
        for (int i = 0; i < 100 && !sawError; ++i) {
            for (const DownloadTask& t : manager.snapshot())
                if (t.id == id && t.status == DownloadStatus::Error &&
                    t.error.find("Direct BitTorrent") != std::string::npos)
                    sawError = true;
            if (!sawError)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        assert(sawError);
        manager.shutdown();
    }

    {
        // Regression (BUG-057): canonicalize task IDs on importDebrid and
        // deduplicate duplicate / case-differing entries on DownloadManager::load().
        char dedupeRoot[] = "/tmp/pipensx-dedupe-XXXXXX";
        assert(mkdtemp(dedupeRoot) != nullptr);
        const std::string appDir = std::string(dedupeRoot) + "/app";
        {
            DownloadManager manager(appDir, false);
            pipensx::DebridImport upper;
            upper.infoHash = "AABBCCDDEEFF00112233445566778899AABBCCDD";
            upper.name = "DupGame";
            upper.totalBytes = 1024;
            upper.mode = TransferMode::DownloadOnly;
            upper.provider = pipensx::DebridProviderKind::TorBox;
            std::string id1, err;
            assert(manager.importDebrid(upper, id1, err));
            assert(id1 == "aabbccddeeff00112233445566778899aabbccdd");

            pipensx::DebridImport lower = upper;
            lower.infoHash = id1;
            std::string id2;
            assert(!manager.importDebrid(lower, id2, err, /*requireNewTask=*/true));
            assert(manager.snapshot().size() == 1);
            assert(manager.snapshotUi(upper.infoHash).has_value());
        }

        // Write a state file containing duplicate entries (mixed case, one
        // with higher progress and resume-bf) and verify load() collapses them.
        {
            const std::string statePath = appDir + "/queue.bencode";
            const std::string dataPath =
                appDir + "/downloads/DupGame-aabbccdd";
            auto bstr = [](const std::string& s) {
                return std::to_string(s.size()) + ":" + s;
            };
            std::string state = "d5:tasksl";
            // Entry 1: uppercase id, 0 completed, queued
            state += "d4:data" + bstr(dataPath) +
                     "2:id" + bstr("AABBCCDDEEFF00112233445566778899AABBCCDD") +
                     "8:metainfo0:" +
                     "4:mode8:download" +
                     "4:name" + bstr("DupGame") +
                     "6:source6:debrid" +
                     "6:status6:queued" +
                     "5:totali1024ee";
            // Entry 2: lowercase id, 512 completed, paused, with resume-bf
            state += "d9:completedi512e"
                     "4:data" + bstr(dataPath) +
                     "2:id" + bstr("aabbccddeeff00112233445566778899aabbccdd") +
                     "8:metainfo0:" +
                     "4:mode8:download" +
                     "4:name" + bstr("DupGame") +
                     "9:resume-bf1:\x80" +
                     "6:source6:debrid" +
                     "6:status6:paused" +
                     "5:totali1024ee";
            state += "e7:versioni9ee";
            std::ofstream out(statePath, std::ios::binary | std::ios::trunc);
            out.write(state.data(), static_cast<std::streamsize>(state.size()));
            assert(out.good());
        }
        {
            DownloadManager reloaded(appDir, false);
            const auto tasks = reloaded.snapshot();
            assert(tasks.size() == 1);
            assert(tasks[0].id == "aabbccddeeff00112233445566778899aabbccdd");
            assert(tasks[0].status == DownloadStatus::Paused);
            assert(tasks[0].completedBytes == 512);
            assert(tasks[0].resumeBitfield.size() == 1 &&
                   tasks[0].resumeBitfield[0] == 0x80);
        }
    }

    // BUG-076: autorun*Root() return by value, queueGeneration() tracks
    // mutations, import rollback removes by taskId on persist failure without
    // corrupting other tasks, and shutdown() exits debrid cleanup immediately.
    {
        const std::string bugRoot = std::string(root) + "/bug076";
        removeAll(bugRoot);
        DownloadManager manager(bugRoot, false);
        static_assert(std::is_same_v<decltype(manager.autorunWineRoot()), std::string>,
                      "autorunWineRoot() must return std::string by value");
        static_assert(std::is_same_v<decltype(manager.autorunGamesRoot()), std::string>,
                      "autorunGamesRoot() must return std::string by value");
        manager.setAutorunWineRoot("/tmp/wine-test");
        manager.setAutorunGamesRoot("/tmp/games-test");
        assert(manager.autorunWineRoot() == "/tmp/wine-test");
        assert(manager.autorunGamesRoot() == "/tmp/games-test");

        const uint64_t gen0 = manager.queueGeneration();
        pipensx::DebridImport first;
        first.infoHash = "1111111111111111111111111111111111111111";
        first.name = "FirstTask";
        first.totalBytes = 1024;
        first.mode = TransferMode::DownloadOnly;
        first.provider = pipensx::DebridProviderKind::TorBox;
        std::string firstId, err;
        assert(manager.importDebrid(first, firstId, err));
        const uint64_t gen1 = manager.queueGeneration();
        assert(gen1 > gen0);
        assert(manager.queueGeneration() == gen1); // Stable while idle.

        // Force persistState() to fail by replacing queue.bencode.tmp with a
        // non-empty directory so the writer cannot open/overwrite it.
        const std::string blocker = bugRoot + "/queue.bencode.tmp";
        assert(mkdir(blocker.c_str(), 0755) == 0);
        {
            std::ofstream child(blocker + "/lock", std::ios::binary);
            child << "block";
        }
        pipensx::DebridImport second;
        second.infoHash = "2222222222222222222222222222222222222222";
        second.name = "FailingTask";
        second.totalBytes = 2048;
        second.mode = TransferMode::DownloadOnly;
        second.provider = pipensx::DebridProviderKind::TorBox;
        std::string secondId;
        err.clear();
        assert(!manager.importDebrid(second, secondId, err));
        assert(!err.empty());
        // First task remains intact; second task was rolled back by taskId.
        const auto remaining = manager.snapshot();
        assert(remaining.size() == 1);
        assert(remaining[0].id == firstId);
        assert(!manager.hasTask(second.infoHash));
        removeAll(blocker);

        // Queue several unreachable TorrServer cleanups (non-routable port on
        // loopback) and verify shutdown() does not hang draining the queue.
        manager.setTorrserverUrl("http://127.0.0.1:1");
        for (int i = 0; i < 5; ++i) {
            manager.cleanupDebridAsync(pipensx::DebridProviderKind::TorrServer,
                                       "deadbeef" + std::to_string(i));
        }
        const auto stopStart = std::chrono::steady_clock::now();
        manager.shutdown();
        const auto stopElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - stopStart).count();
        assert(stopElapsed < 5000);
        removeAll(bugRoot);
    }

    dht_engine_shutdown();
    std::puts("manager tests passed");
    std::fflush(stdout);
    return 0;
}
