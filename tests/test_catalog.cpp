#include "app/app_settings.hpp"
#include "app/catalog_service.hpp"
#include "app/catalog_urls.hpp"
#include "app/catalog_refresh.hpp"
#include "app/catalog_presentation.hpp"
#include "ui/catalog/storefront_title.hpp"
#include "app/game_metadata_service.hpp"
#include "app/magnet_resolver.hpp"

extern "C" {
#include "core/dht.h"
#include "core/metainfo.h"
#include "core/sha1.h"
#include "core/sha256.h"
#include "core/tracker.h"
}

#include <cassert>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <borealis/extern/nlohmann/json.hpp>
#include <fstream>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/stat.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zstd.h>

using pipensx::AppSettings;
using pipensx::CatalogEntry;
using pipensx::CatalogHealth;
using pipensx::CatalogManifest;
using pipensx::defaultCatalogManifestUrl;
using pipensx::CatalogPresentation;
using pipensx::CatalogRefreshBatch;
using pipensx::CatalogService;
using pipensx::defaultCatalogSourceUrl;
using pipensx::CatalogSection;
using pipensx::catalogEntryIsGame;
using pipensx::catalogEntryIsPort;
using pipensx::catalogEntryInSection;
using pipensx::catalogEntryHasMatchedTitle;
using pipensx::catalogEntryMatchesPlayerFilter;
namespace catalog_genres = pipensx::catalog_genres;
using pipensx::catalogCanonicalizeGenreToken;
using pipensx::catalogEntryGenres;
using pipensx::catalogEntryMatchesGenreFilter;
using pipensx::PlayerFilter;
using pipensx::adoptCatalogRefresh;
using pipensx::catalogRefreshInFlight;
using pipensx::endCatalogRefresh;
using pipensx::recordCatalogRefreshSuccess;
using pipensx::tryBeginCatalogRefresh;
using pipensx::resolveCatalogRow;
using pipensx::GameMetadata;
using pipensx::GameMetadataService;
using pipensx::MetadataSnapshot;
using pipensx::MagnetResolver;
using pipensx::MagnetSpec;
using pipensx::mergeScreenshotUrls;
using pipensx::resolveCatalogPresentation;
using pipensx::catalogFoldForSearch;
using pipensx::catalogFoldedContains;
using pipensx::catalogEntryMatchesSearch;
using pipensx::CatalogFreshness;
using pipensx::resolveCatalogFreshness;
using pipensx::catalogAutoRefreshDue;
using pipensx::CatalogBrowseGenerationQueue;
using pipensx::CatalogBrowseRequest;
using pipensx::CatalogBrowseResult;
using pipensx::CatalogSortMode;
using pipensx::GameMetadataIndexSnapshot;
using pipensx::buildCatalogBrowse;
using pipensx::patchCatalogFavorite;
using pipensx::patchCatalogInstalledBadge;
using pipensx::patchCatalogTaskBadge;

namespace {

std::string hexHash(const uint8_t hash[20]) {
    static const char digits[] = "0123456789ABCDEF";
    std::string result(40, '0');
    for (size_t i = 0; i < 20; ++i) {
        result[i * 2] = digits[hash[i] >> 4];
        result[i * 2 + 1] = digits[hash[i] & 15];
    }
    return result;
}

void writeTextFile(const std::string& path, const std::string& text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    assert(output);
    output << text;
    assert(output.good());
}

void testMagnetParsing() {
    MagnetSpec spec;
    std::string error;
    assert(MagnetResolver::parse(
        "magnet:?xt=urn:btih:E21269D03D34B557F63CE915DEA14F765C9C9798"
        "&tr=http%3A%2F%2Fbt3.t-ru.org%2Fann%3Fmagnet",
        spec, error));
    assert(spec.infoHashHex ==
           "E21269D03D34B557F63CE915DEA14F765C9C9798");
    assert(spec.trackerUrl == "http://bt3.t-ru.org/ann?magnet");

    assert(!MagnetResolver::parse(
        "magnet:?xt=urn:btih:E21269D03D34B557F63CE915DEA14F765C9C9798"
        "&tr=http://tracker.example/announce",
        spec, error));
    assert(!MagnetResolver::parse("https://rutracker.org/", spec, error));
}

void testCatalogParsing() {
    const char* json =
        "["
        "{\"title\":\"Older\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "E21269D03D34B557F63CE915DEA14F765C9C9798&tr="
        "http://bt.t-ru.org/ann?magnet\",\"size\":100,"
        "\"published_date\":10},"
        "{\"title\":\"Newer\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "EF47FD2FAD86A00074507991E1907AA097FC40F5&tr="
        "http://bt4.t-ru.org/ann?magnet\",\"size\":200,"
        "\"published_date\":20},"
        "{\"title\":\"Duplicate\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "EF47FD2FAD86A00074507991E1907AA097FC40F5&tr="
        "http://bt4.t-ru.org/ann?magnet\"},"
        "{\"title\":\"Bad\",\"magnetURI\":\"invalid\"}"
        "]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 2);
    assert(entries[0].title == "Newer");
    assert(entries[1].title == "Older");
    assert(entries[0].size == 200);
    assert(!CatalogService::parseJson("{}", entries, error));
    assert(!CatalogService::parseJson("[]", entries, error));
}

void testCatalogV2HealthParsing() {
    const char* json =
        "["
        "{\"title\":\"Alive\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "1111111111111111111111111111111111111111&tr="
        "http://bt.t-ru.org/ann?magnet\",\"topic_id\":123,"
        "\"forum_id\":1605,\"tracker_id\":2,\"source_updated_at\":1000,"
        "\"catalog_generated_at\":2000,\"last_checked_at\":3000,"
        "\"peer_count\":12,\"metadata_ok\":true,\"health\":\"ok\","
        "\"screenshots\":[\"https://example/s1.jpg\","
        "\"https://example/s2.jpg\"]},"
        "{\"title\":\"Dead\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "2222222222222222222222222222222222222222&tr="
        "http://bt2.t-ru.org/ann?magnet\",\"health\":\"tracker_not_registered\","
        "\"failure_reason\":\"Torrent not registered\"}"
        "]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 2);
    assert(entries[0].health == CatalogHealth::Ok);
    assert(entries[0].topicId == 123);
    assert(entries[0].forumId == 1605);
    assert(entries[0].trackerId == 2);
    assert(entries[0].sourceUpdatedAt == 1000);
    assert(entries[0].catalogGeneratedAt == 2000);
    assert(entries[0].lastCheckedAt == 3000);
    assert(entries[0].peerCount == 12);
    assert(entries[0].hasPeerCount);
    assert(!entries[1].hasPeerCount);
    assert(entries[0].metadataOk);
    assert(entries[0].screenshots.size() == 2);
    assert(entries[0].screenshots[1] == "https://example/s2.jpg");
    assert(!entries[0].isHiddenByDefault());
    assert(entries[1].health == CatalogHealth::TrackerNotRegistered);
    assert(entries[1].healthReason == "Torrent not registered");
    assert(entries[1].isHiddenByDefault());

    for (const std::string value : {"0", "2", "4294967295", "null",
                                    "-1", "1.5", "\"12\"", "4294967296"}) {
        std::string sample =
            "[{\"title\":\"Peer count\",\"magnetURI\":\"magnet:?xt=urn:btih:"
            "1111111111111111111111111111111111111111&tr="
            "http://bt.t-ru.org/ann?magnet\",\"peer_count\":" +
            value + "}]";
        assert(CatalogService::parseJson(sample, entries, error));
        assert(entries.size() == 1);
        bool known = value == "0" || value == "2" || value == "4294967295";
        assert(entries[0].hasPeerCount == known);
        assert(entries[0].peerCount == (known ? std::stoull(value) : 0));
    }
}

/* Base64 of the info dictionary used by testTorrentConstruction; its SHA-1
   is 9E2B6F8ACD7B3DA966E5FF4BA4C0E00750AC2595. */
constexpr const char* kInfoDictB64 =
    "ZDY6bGVuZ3RoaTFlNDpuYW1lODp0ZXN0Lm5zcDEyOnBpZWNlIGxlbmd0aGkxNjM4NGU2On"
    "BpZWNlczIwOjAxMjM0NTY3ODkwMTIzNDU2Nzg5ZQ==";

void testInfoDictParsing() {
    const std::string good =
        "[{\"title\":\"Preset\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "9E2B6F8ACD7B3DA966E5FF4BA4C0E00750AC2595&tr="
        "http://bt.t-ru.org/ann?magnet\",\"info_dict\":\"" +
        std::string(kInfoDictB64) + "\"}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(good, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].infoDict.size() == 82);
    assert(entries[0].infoDict.front() == 'd');
    assert(entries[0].infoDict.back() == 'e');

    /* A dictionary that hashes to a different btih must be dropped while
       the entry itself survives for the network resolve. */
    const std::string mismatched =
        "[{\"title\":\"Mismatch\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "E21269D03D34B557F63CE915DEA14F765C9C9798&tr="
        "http://bt.t-ru.org/ann?magnet\",\"info_dict\":\"" +
        std::string(kInfoDictB64) + "\"}]";
    assert(CatalogService::parseJson(mismatched, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].infoDict.empty());

    const char* invalid =
        "[{\"title\":\"BadB64\",\"magnetURI\":\"magnet:?xt=urn:btih:"
        "E21269D03D34B557F63CE915DEA14F765C9C9798&tr="
        "http://bt.t-ru.org/ann?magnet\",\"info_dict\":\"@@not base64@@\"}]";
    assert(CatalogService::parseJson(invalid, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].infoDict.empty());
}

void testResolveFromPresetInfoDict() {
    const std::string info =
        "d6:lengthi1e4:name8:test.nsp12:piece lengthi16384e6:pieces20:"
        "01234567890123456789e";
    uint8_t digest[20];
    sha1(info.data(), info.size(), digest);
    std::string magnet = "magnet:?xt=urn:btih:" + hexHash(digest) +
                         "&tr=http://bt.t-ru.org/ann?magnet";
    std::vector<uint8_t> preset(info.begin(), info.end());

    char pathTemplate[] = "/tmp/pipensx-preset-XXXXXX";
    int fd = mkstemp(pathTemplate);
    assert(fd >= 0);
    close(fd);
    std::string path = pathTemplate;

    /* Offline: a valid preset dictionary resolves without any network. */
    MagnetResolver resolver;
    std::atomic<bool> cancelled{false};
    std::string error;
    assert(resolver.resolveToFile(magnet, path, cancelled, nullptr, error,
                                  nullptr, &preset));
    std::ifstream input(path, std::ios::binary);
    std::string torrent((std::istreambuf_iterator<char>(input)),
                        std::istreambuf_iterator<char>());
    assert(torrent.rfind("d8:announce", 0) == 0);
    assert(torrent.find(info) != std::string::npos);

    /* A preset that does not match the magnet hash must fall through to
       the network resolve; with cancellation pre-set that path exits
       without producing a file. */
    std::string wrongMagnet =
        "magnet:?xt=urn:btih:E21269D03D34B557F63CE915DEA14F765C9C9798"
        "&tr=http://bt.t-ru.org/ann?magnet";
    std::atomic<bool> stop{true};
    unlink(path.c_str());
    assert(!resolver.resolveToFile(wrongMagnet, path, stop, nullptr, error,
                                   nullptr, &preset));
    assert(access(path.c_str(), F_OK) != 0);
    unlink(path.c_str());
}

void testHttpsCacheWinsMetadataRace(bool withExistingTracker = false) {
    const std::string info =
        "d6:lengthi1e4:name8:test.nsp12:piece lengthi16384e6:pieces20:"
        "01234567890123456789e";
    uint8_t digest[20];
    sha1(info.data(), info.size(), digest);
    const std::string magnet =
        "magnet:?xt=urn:btih:" + hexHash(digest) +
        "&tr=http://bt.t-ru.org/ann?magnet";
    const std::vector<uint8_t> infoDict(info.begin(), info.end());

    bool cacheCalled = false;
    MagnetResolver resolver(
        [&](const std::string& hash, const std::string& candidatePath,
            const MagnetResolver::CancelCheck& cancelled,
            std::string& error) {
            cacheCalled = true;
            assert(!cancelled());
            MagnetSpec spec;
            assert(MagnetResolver::parse(magnet, spec, error));
            assert(hash == spec.infoHashHex);
            const std::string raw = withExistingTracker
                ? "d8:announce25:http://tracker.test/annou7:comment4:keep4:info" + info + "8:url-list22:https://seed.test/filee"
                : "d4:info" + info + "e";
            std::vector<uint8_t> torrent(raw.begin(), raw.end());
            std::ofstream out(candidatePath,
                              std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(torrent.data()),
                      static_cast<std::streamsize>(torrent.size()));
            return out.good();
        });

    char pathTemplate[] = "/tmp/pipensx-cache-race-XXXXXX";
    int fd = mkstemp(pathTemplate);
    assert(fd >= 0);
    close(fd);
    unlink(pathTemplate);
    std::atomic<bool> cancelled{false};
    std::string error;
    auto started = std::chrono::steady_clock::now();
    assert(resolver.resolveToFile(magnet, pathTemplate, cancelled, nullptr,
                                  error));
    auto elapsed = std::chrono::steady_clock::now() - started;
    assert(cacheCalled);
    assert(elapsed < std::chrono::seconds(2));

    std::ifstream input(pathTemplate, std::ios::binary);
    std::vector<uint8_t> body(
        (std::istreambuf_iterator<char>(input)),
        std::istreambuf_iterator<char>());
    MagnetSpec spec;
    assert(MagnetResolver::parse(magnet, spec, error));
    metainfo_t parsed;
    assert(metainfo_parse(body.data(), body.size(), &parsed));
    assert(std::memcmp(parsed.info_hash, spec.infoHash, 20) == 0);
    assert(parsed.num_trackers == (withExistingTracker ? 5u : 4u));
    if (withExistingTracker) {
        assert(parsed.num_web_seeds == 1);
        assert(std::string(parsed.web_seeds[0]) == "https://seed.test/file");
        assert(std::string(body.begin(), body.end()).find("7:comment4:keep") != std::string::npos);
    }
    metainfo_free(&parsed);
    assert(access((std::string(pathTemplate) + ".cache-candidate").c_str(),
                  F_OK) != 0);
    assert(access((std::string(pathTemplate) + ".swarm-candidate").c_str(),
                  F_OK) != 0);
    unlink(pathTemplate);
}

void testHttpsCacheTorrentGetsFallbackTrackers() {
    /* #94: itorrents.net serves hash-verified torrents with no trackers, so
       when the HTTPS cache wins the metadata race the raw cache body used
       to be published verbatim and the download started DHT-only. The
       published .torrent must instead carry the RuTracker mirror pool. */
    const std::string info =
        "d6:lengthi1e4:name8:test.nsp12:piece lengthi16384e6:pieces20:"
        "01234567890123456789e";
    uint8_t digest[20];
    sha1(info.data(), info.size(), digest);
    const std::string magnet =
        "magnet:?xt=urn:btih:" + hexHash(digest) +
        "&tr=http://bt.t-ru.org/ann?magnet";

    MagnetResolver resolver(
        [&](const std::string&, const std::string& candidatePath,
            const MagnetResolver::CancelCheck&, std::string&) {
            // itorrents-style body: a valid torrent with zero trackers.
            const std::string body = "d4:info" + info + "e";
            std::ofstream out(candidatePath,
                              std::ios::binary | std::ios::trunc);
            out.write(body.data(),
                      static_cast<std::streamsize>(body.size()));
            return out.good();
        });

    char pathTemplate[] = "/tmp/pipensx-cache-trackers-XXXXXX";
    int fd = mkstemp(pathTemplate);
    assert(fd >= 0);
    close(fd);
    unlink(pathTemplate);
    std::atomic<bool> cancelled{false};
    std::string error;
    assert(resolver.resolveToFile(magnet, pathTemplate, cancelled, nullptr,
                                  error));

    std::ifstream input(pathTemplate, std::ios::binary);
    std::vector<uint8_t> body(
        (std::istreambuf_iterator<char>(input)),
        std::istreambuf_iterator<char>());
    metainfo_t parsed;
    assert(metainfo_parse(body.data(), body.size(), &parsed));
    assert(std::memcmp(parsed.info_hash, digest, 20) == 0);
    const char* mirrors[] = {
        "http://bt.t-ru.org/ann?magnet", "http://bt2.t-ru.org/ann?magnet",
        "http://bt3.t-ru.org/ann?magnet", "http://bt4.t-ru.org/ann?magnet"};
    for (const char* mirror : mirrors) {
        bool found = false;
        for (uint32_t i = 0; i < parsed.num_trackers && !found; ++i)
            found = std::string(parsed.trackers[i]) == mirror;
        assert(found);
    }
    metainfo_free(&parsed);
    assert(access((std::string(pathTemplate) + ".cache-candidate").c_str(),
                  F_OK) != 0);
    assert(access((std::string(pathTemplate) + ".swarm-candidate").c_str(),
                  F_OK) != 0);
    unlink(pathTemplate);
}

void testRaceUserCancelAbortsBoth() {
    const std::string info =
        "d6:lengthi1e4:name8:test.nsp12:piece lengthi16384e6:pieces20:"
        "01234567890123456789e";
    uint8_t digest[20];
    sha1(info.data(), info.size(), digest);
    const std::string magnet =
        "magnet:?xt=urn:btih:" + hexHash(digest) +
        "&tr=http://bt.t-ru.org/ann?magnet";

    std::atomic<bool> cacheSawCancel{false};
    MagnetResolver resolver(
        [&](const std::string&, const std::string&,
            const MagnetResolver::CancelCheck& cancelled,
            std::string& error) {
            // Simulate a hanging HTTPS fetch that respects cancellation.
            while (!cancelled())
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            cacheSawCancel.store(true);
            error = "Cancelled.";
            return false;
        });

    char pathTemplate[] = "/tmp/pipensx-race-cancel-XXXXXX";
    int fd = mkstemp(pathTemplate);
    assert(fd >= 0);
    close(fd);
    unlink(pathTemplate);
    std::atomic<bool> cancelled{false};
    std::string error;
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancelled.store(true);
    });
    auto started = std::chrono::steady_clock::now();
    bool ok = resolver.resolveToFile(magnet, pathTemplate, cancelled, nullptr,
                                     error);
    auto elapsed = std::chrono::steady_clock::now() - started;
    canceller.join();
    assert(!ok);
    assert(error == "Metadata resolution was cancelled.");
    assert(cacheSawCancel.load());
    // Both workers must unwind promptly once the user cancels, not linger
    // on the old multi-second blocking connect/read timeouts.
    assert(elapsed < std::chrono::seconds(10));
    assert(access(pathTemplate, F_OK) != 0);
    assert(access((std::string(pathTemplate) + ".cache-candidate").c_str(),
                  F_OK) != 0);
    assert(access((std::string(pathTemplate) + ".swarm-candidate").c_str(),
                  F_OK) != 0);
}

void testTorrentConstruction() {
    const std::string info =
        "d6:lengthi1e4:name8:test.nsp12:piece lengthi16384e6:pieces20:"
        "01234567890123456789e";
    uint8_t digest[20];
    sha1(info.data(), info.size(), digest);

    MagnetSpec spec;
    std::memcpy(spec.infoHash, digest, sizeof(digest));
    spec.infoHashHex = hexHash(digest);
    spec.trackerUrl = "http://bt.t-ru.org/ann?magnet";

    std::vector<uint8_t> torrent;
    std::string error;
    assert(MagnetResolver::buildTorrent(
        spec, std::vector<uint8_t>(info.begin(), info.end()), torrent, error));
    assert(!torrent.empty());

    spec.infoHash[0] ^= 1;
    assert(!MagnetResolver::buildTorrent(
        spec, std::vector<uint8_t>(info.begin(), info.end()), torrent, error));
}

void testMetadataIndexParsing() {
    const char* json =
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"match\":\"exact\","
        "\"name\":\"Lovers in a Dangerous Spacetime\","
        "\"description\":\"desc\",\"publisher\":\"Asteroid Base\","
        "\"releaseDate\":\"2017-10-03\",\"iconUrl\":\"https://example/icon.jpg\","
        "\"bannerUrl\":\"https://example/banner.jpg\","
        "\"screenshots\":[\"https://example/s1.jpg\"],"
        "\"categories\":[\"Action\",\"Party\"]},"
        "{\"infoHash\":\"bad\",\"titleId\":\"0100000000000000\","
        "\"name\":\"Bad\"}]";
    std::vector<GameMetadata> items;
    std::string error;
    assert(GameMetadataService::parseIndex(json, items, error));
    assert(items.size() == 1);
    assert(items[0].infoHash == "E21269D03D34B557F63CE915DEA14F765C9C9798");
    assert(items[0].titleId == "0100230005A52000");
    assert(items[0].screenshots.size() == 1);
    assert(items[0].categories.size() == 2);
    assert(!GameMetadataService::parseIndex("{}", items, error));
}

// The player fields are optional: an index published before they existed must
// still parse, and must be distinguishable from one that says "no modes".
void testMetadataIndexPlayerFields() {
    const char* json =
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Couch\","
        "\"players\":4,\"modes\":[\"split\",\"online\",\"unheard-of\"]},"
        "{\"infoHash\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\","
        "\"titleId\":\"0100230005A53000\",\"name\":\"Legacy\",\"players\":2},"
        "{\"infoHash\":\"BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB\","
        "\"titleId\":\"0100230005A54000\",\"name\":\"Old\"},"
        "{\"infoHash\":\"CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC\","
        "\"titleId\":\"0100230005A55000\",\"name\":\"Bogus\","
        "\"players\":900,\"modes\":\"split\"}]";
    std::vector<GameMetadata> items;
    std::string error;
    assert(GameMetadataService::parseIndex(json, items, error));
    assert(items.size() == 4);
    assert(items[0].players == 4);
    assert(items[0].hasModes);
    assert(items[0].modes ==
           (pipensx::kPlayerModeSplit | pipensx::kPlayerModeOnline));
    assert(items[1].players == 2);
    assert(!items[1].hasModes && items[1].modes == 0);
    assert(items[2].players == 0);
    assert(!items[2].hasModes);
    // Out-of-range count and a non-array "modes" are ignored, not fatal.
    assert(items[3].players == 0);
    assert(!items[3].hasModes && items[3].modes == 0);
}

void testFindByTitleIdBundles() {
    const std::string root = "/tmp/pipensx-metadata-titleid-" +
        std::to_string(static_cast<long long>(getpid()));
    const std::string bundled = root + "/bundled.json";
    mkdir(root.c_str(), 0755);
    writeTextFile(
        bundled,
        "[{\"infoHash\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Bundle A\","
        "\"latestVersion\":\"131072\"},"
        "{\"infoHash\":\"BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB\","
        "\"titleId\":\"0100230005a52000\",\"name\":\"Bundle B\","
        "\"latestVersion\":\"196608\"},"
        "{\"infoHash\":\"CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"No version\"},"
        "{\"infoHash\":\"DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD\","
        "\"titleId\":\"0100230005A53000\",\"name\":\"Other\"}]");

    GameMetadataService metadata(root, bundled);
    std::string error;
    assert(metadata.load(error));

    // Both versioned bundles resolve, case-insensitively, newest first.
    std::vector<const GameMetadata*> entries;
    assert(metadata.findByTitleId("0100230005a52000", entries));
    assert(entries.size() == 2);
    assert(entries[0]->infoHash == "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB");
    assert(entries[0]->latestVersion == "196608");
    assert(entries[1]->infoHash == "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
    assert(entries[1]->latestVersion == "131072");

    // Entries without a latestVersion are not update candidates.
    for (const GameMetadata* entry : entries)
        assert(entry->name != "No version");

    // Unknown title: false, nothing appended.
    entries.clear();
    assert(!metadata.findByTitleId("0100000000010000", entries));
    assert(entries.empty());

    // collectLatestVersions keeps its version-only contract, newest first.
    std::vector<std::string> versions;
    assert(metadata.collectLatestVersions("0100230005A52000", versions));
    assert(versions.size() == 2);
    assert(versions[0] == "196608" && versions[1] == "131072");

    unlink(bundled.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testFindByTitleIdComboDump() {
    const std::string root = "/tmp/pipensx-metadata-combo-" +
        std::to_string(static_cast<long long>(getpid()));
    const std::string bundled = root + "/bundled.json";
    mkdir(root.c_str(), 0755);
    writeTextFile(
        bundled,
        "[{\"infoHash\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\","
        "\"titleId\":\"0100AAAA00000000\",\"name\":\"Super Mario Galaxy\","
        "\"latestVersion\":\"131072\"},"
        "{\"infoHash\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\","
        "\"titleId\":\"0100BBBB00000000\",\"name\":\"Super Mario Galaxy 2\","
        "\"latestVersion\":\"327680\"}]");

    GameMetadataService metadata(root, bundled);
    std::string error;
    assert(metadata.load(error));

    std::vector<const GameMetadata*> galaxy;
    assert(metadata.findByTitleId("0100AAAA00000000", galaxy));
    assert(galaxy.size() == 1);
    assert(galaxy[0]->latestVersion == "131072");
    assert(galaxy[0]->name == "Super Mario Galaxy");

    std::vector<const GameMetadata*> galaxy2;
    assert(metadata.findByTitleId("0100bbbb00000000", galaxy2));
    assert(galaxy2.size() == 1);
    assert(galaxy2[0]->latestVersion == "327680");

    std::vector<std::string> versions;
    assert(metadata.collectLatestVersions("0100AAAA00000000", versions));
    assert(versions.size() == 1);
    assert(versions[0] == "131072");

    const GameMetadata* byHash = metadata.findByInfoHash(
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
    assert(byHash && byHash->titleId == "0100AAAA00000000");
    const GameMetadata* byPair = metadata.findByInfoHash(
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "0100BBBB00000000");
    assert(byPair && byPair->latestVersion == "327680");
    assert(byPair != byHash);

    unlink(bundled.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testPreferVersionMatchPicksUpdateBundle() {
    // B3 (FF IV / FF V / Pokémon, photo_136): three titles, each with a
    // base bundle and an update bundle. The Updates hub must open the
    // bundle carrying the check's found version per title — same-title
    // bundles must never collapse onto one target.
    const std::string root = "/tmp/pipensx-metadata-versionpick-" +
        std::to_string(static_cast<long long>(getpid()));
    const std::string bundled = root + "/bundled.json";
    mkdir(root.c_str(), 0755);
    writeTextFile(
        bundled,
        "[{\"infoHash\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\","
        "\"titleId\":\"0100F41000000000\",\"name\":\"Fantasy IV Base\","
        "\"latestVersion\":\"327680\"},"
        "{\"infoHash\":\"BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB\","
        "\"titleId\":\"0100F41000000000\",\"name\":\"Fantasy IV Update\","
        "\"latestVersion\":\"458752\"},"
        "{\"infoHash\":\"CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC\","
        "\"titleId\":\"0100F51000000000\",\"name\":\"Fantasy V Base\","
        "\"latestVersion\":\"393216\"},"
        "{\"infoHash\":\"DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD\","
        "\"titleId\":\"0100F51000000000\",\"name\":\"Fantasy V Update\","
        "\"latestVersion\":\"524288\"},"
        "{\"infoHash\":\"EEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEE\","
        "\"titleId\":\"0100C0DE00000000\",\"name\":\"Pocket Beasts Base\","
        "\"latestVersion\":\"131072\"},"
        "{\"infoHash\":\"FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF\","
        "\"titleId\":\"0100C0DE00000000\",\"name\":\"Pocket Beasts Update\","
        "\"latestVersion\":\"262144\"}]");

    GameMetadataService metadata(root, bundled);
    std::string error;
    assert(metadata.load(error));

    struct TitleCase {
        const char* titleId;
        const char* baseHash;
        const char* updateHash;
        const char* updateVersion;
    };
    const TitleCase cases[] = {
        {"0100F41000000000",
         "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
         "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB", "458752"},
        {"0100F51000000000",
         "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC",
         "DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD", "524288"},
        {"0100C0DE00000000",
         "EEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEEE",
         "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF", "262144"},
    };
    for (const TitleCase& tc : cases) {
        // Each title folds to its own target — never a neighbour's.
        std::vector<std::string> versions;
        assert(metadata.collectLatestVersions(tc.titleId, versions));
        assert(versions.size() == 2);
        assert(versions[0] == tc.updateVersion);
        std::vector<const GameMetadata*> entries;
        assert(metadata.findByTitleId(tc.titleId, entries));
        assert(entries.size() == 2);
        // The update check's found version selects the update bundle.
        const GameMetadata* match =
            GameMetadataService::preferVersionMatch(entries,
                                                   tc.updateVersion);
        assert(match);
        assert(match->infoHash == tc.updateHash);
        assert(match->infoHash != tc.baseHash);
        // Anything else keeps the legacy pick (nullptr = caller falls
        // back to newest-published).
        assert(GameMetadataService::preferVersionMatch(entries, "") ==
               nullptr);
        assert(GameMetadataService::preferVersionMatch(entries, "0") ==
               nullptr);
        assert(GameMetadataService::preferVersionMatch(entries, "12abc") ==
               nullptr);
        assert(GameMetadataService::preferVersionMatch(entries,
                                                      "999999999") ==
               nullptr);
        // A neighbour title's target never matches this title's bundles.
        for (const TitleCase& other : cases) {
            if (other.titleId == std::string(tc.titleId))
                continue;
            assert(GameMetadataService::preferVersionMatch(
                       entries, other.updateVersion) == nullptr);
        }
    }
    std::vector<const GameMetadata*> empty;
    assert(GameMetadataService::preferVersionMatch(empty, "458752") ==
           nullptr);

    unlink(bundled.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testPlayerFilterPredicate() {
    GameMetadata igdb;
    igdb.players = 4;
    igdb.hasModes = true;
    igdb.modes = pipensx::kPlayerModeSplit | pipensx::kPlayerModeLan;
    const CatalogEntry noEntry;

    assert(catalogEntryMatchesPlayerFilter(&igdb, noEntry,
                                           PlayerFilter::Splitscreen));
    assert(catalogEntryMatchesPlayerFilter(&igdb, noEntry, PlayerFilter::Lan));
    // A mode record is authoritative: four local players do not make it co-op.
    assert(!catalogEntryMatchesPlayerFilter(&igdb, noEntry,
                                             PlayerFilter::LocalCoop));
    assert(!catalogEntryMatchesPlayerFilter(&igdb, noEntry,
                                            PlayerFilter::Online));

    // No mode record: the titledb player count answers Local co-op alone.
    GameMetadata counted;
    counted.players = 4;
    assert(catalogEntryMatchesPlayerFilter(&counted, noEntry,
                                           PlayerFilter::LocalCoop));
    assert(!catalogEntryMatchesPlayerFilter(&counted, noEntry,
                                            PlayerFilter::Splitscreen));

    GameMetadata solo;
    solo.players = 1;
    assert(!catalogEntryMatchesPlayerFilter(&solo, noEntry,
                                            PlayerFilter::LocalCoop));

    GameMetadata unknown;
    assert(!catalogEntryMatchesPlayerFilter(&unknown, noEntry,
                                            PlayerFilter::LocalCoop));

    // An unmatched catalogue release is in no mode, but still in "Any".
    assert(!catalogEntryMatchesPlayerFilter(nullptr, noEntry,
                                            PlayerFilter::LocalCoop));
    assert(catalogEntryMatchesPlayerFilter(nullptr, noEntry, PlayerFilter::Any));
    assert(catalogEntryMatchesPlayerFilter(&solo, noEntry, PlayerFilter::Any));
}

// Without a metadata match the catalogue's own structured players answer
// the co-op/online filters; split-screen and LAN have no catalogue signal.
void testPlayerFilterCatalogFallback() {
    CatalogEntry coop;
    coop.playersMin = 1;
    coop.playersMax = 4;
    assert(catalogEntryMatchesPlayerFilter(nullptr, coop,
                                           PlayerFilter::LocalCoop));
    assert(catalogEntryMatchesPlayerFilter(nullptr, coop, PlayerFilter::Any));
    assert(!catalogEntryMatchesPlayerFilter(nullptr, coop,
                                            PlayerFilter::Splitscreen));
    assert(!catalogEntryMatchesPlayerFilter(nullptr, coop, PlayerFilter::Lan));
    assert(!catalogEntryMatchesPlayerFilter(nullptr, coop,
                                            PlayerFilter::Online));

    CatalogEntry online;
    online.playersMin = 1;
    online.playersMax = 2;
    online.playersOnline = true;
    assert(catalogEntryMatchesPlayerFilter(nullptr, online,
                                           PlayerFilter::LocalCoop));
    assert(catalogEntryMatchesPlayerFilter(nullptr, online,
                                           PlayerFilter::Online));

    CatalogEntry solo;
    solo.playersMin = 1;
    solo.playersMax = 1;
    assert(!catalogEntryMatchesPlayerFilter(nullptr, solo,
                                            PlayerFilter::LocalCoop));

    CatalogEntry bare;
    assert(!catalogEntryMatchesPlayerFilter(nullptr, bare,
                                            PlayerFilter::LocalCoop));
    assert(!catalogEntryMatchesPlayerFilter(nullptr, bare,
                                            PlayerFilter::Online));
}

void testMetadataSnapshotAcceptsVerifiedIndex() {
    const std::string index =
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Runtime\"}]";
    const std::string manifest =
        "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
        "\"langegenCommit\":\"langegen-sha\",\"titledbCommit\":\"titledb-sha\","
        "\"index\":{\"url\":\"https://github.com/i3sey/"
        "pipensx-metadata/releases/download/metadata-test/"
        "game_metadata_index.json\","
        "\"bytes\":103,\"sha256\":\"75b92238836d44279c24060d060e49f5"
        "b76e8049ca7fade0b736078433c4de80\",\"entries\":1}}";
    MetadataSnapshot snapshot;
    std::string error;
    assert(GameMetadataService::prepareSnapshot(manifest, index, snapshot,
                                                error));
    assert(snapshot.preparedIndex);
    assert(snapshot.preparedIndex->items.size() == 1);
    assert(snapshot.preparedIndex->items[0].name == "Runtime");
    assert(snapshot.manifest.indexBytes == index.size());
    const std::string manifestWithoutUrl =
        "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
        "\"langegenCommit\":\"langegen-sha\",\"titledbCommit\":\"titledb-sha\","
        "\"index\":{\"bytes\":103,\"sha256\":\"75b92238836d44279c24060d060e49f5"
        "b76e8049ca7fade0b736078433c4de80\",\"entries\":1}}";
    assert(GameMetadataService::prepareSnapshot(manifestWithoutUrl, index,
                                                snapshot, error));
    assert(snapshot.manifest.indexUrl.find(
        "/releases/latest/download/game_metadata_index.json") !=
           std::string::npos);
}

void testMetadataSnapshotRejectsTamperedIndex() {
    const std::string index =
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Runtimf\"}]";
    const std::string manifest =
        "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
        "\"langegenCommit\":\"langegen-sha\",\"titledbCommit\":\"titledb-sha\","
        "\"index\":{\"url\":\"https://raw.githubusercontent.com/"
        "i3sey/pipensx-metadata/data/game_metadata_index.json\","
        "\"bytes\":103,\"sha256\":\"75b92238836d44279c24060d060e49f5"
        "b76e8049ca7fade0b736078433c4de80\",\"entries\":1}}";
    MetadataSnapshot snapshot;
    std::string error;
    assert(!GameMetadataService::prepareSnapshot(manifest, index, snapshot,
                                                 error));
    assert(error.find("SHA-256") != std::string::npos);
}

void testMetadataLoadPrefersVerifiedRuntimeCache() {
    const std::string root = "/tmp/pipensx-metadata-cache-" +
        std::to_string(static_cast<long long>(getpid()));
    const std::string bundled = root + "/bundled.json";
    mkdir(root.c_str(), 0755);
    writeTextFile(
        bundled,
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Bundled\"}]");

    {
        GameMetadataService metadata(root, bundled);
        const std::string index =
            "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
            "\"titleId\":\"0100230005A52000\",\"name\":\"Runtime\"}]";
        const std::string sha =
            "75b92238836d44279c24060d060e49f5b76e8049ca7fade0b736078433c4de80";
        const std::string manifest =
            "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
            "\"langegenCommit\":\"langegen-sha\","
            "\"titledbCommit\":\"titledb-sha\",\"index\":{"
            "\"url\":\"https://raw.githubusercontent.com/i3sey/"
            "pipensx-metadata/data/game_metadata_index.json\","
            "\"bytes\":103,\"sha256\":\"" + sha +
            "\",\"entries\":1}}";
        writeTextFile(root + "/catalog/metadata/" + sha + ".json", index);
        writeTextFile(root + "/catalog/metadata/manifest.json", manifest);

        std::string error;
        assert(metadata.load(error));
        const GameMetadata* found = metadata.findByInfoHash(
            "E21269D03D34B557F63CE915DEA14F765C9C9798");
        assert(found);
        assert(found->name == "Runtime");
    }

    unlink((root + "/catalog/metadata/manifest.json").c_str());
    unlink((root + "/catalog/metadata/"
            "75b92238836d44279c24060d060e49f5b76e8049ca7fade0b736078433c4de80"
            ".json").c_str());
    unlink(bundled.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testMetadataFetchVerifiesBeforeAdoptAndFallsBackToCache() {
    const std::string root = "/tmp/pipensx-metadata-fetch-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    const std::string manifestUrl =
        "https://raw.githubusercontent.com/i3sey/pipensx-metadata/"
        "data/manifest.json";
    const std::string indexUrl =
        "https://raw.githubusercontent.com/i3sey/pipensx-metadata/"
        "data/game_metadata_index.json";
    const std::string index =
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Runtime\"}]";
    const std::string manifest =
        "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
        "\"langegenCommit\":\"langegen-sha\",\"titledbCommit\":\"titledb-sha\","
        "\"index\":{\"url\":\"" + indexUrl +
        "\",\"bytes\":103,\"sha256\":\"75b92238836d44279c24060d060e49f5"
        "b76e8049ca7fade0b736078433c4de80\",\"entries\":1}}";
    bool failIndex = false;
    GameMetadataService::MetadataFetcher fetcher =
        [&](const std::string& url, size_t, std::vector<uint8_t>& bytes,
            std::string& error, const std::atomic<bool>*) {
            if (url == manifestUrl) {
                bytes.assign(manifest.begin(), manifest.end());
                return true;
            }
            if (url == indexUrl && !failIndex) {
                bytes.assign(index.begin(), index.end());
                return true;
            }
            error = "simulated index failure";
            return false;
        };

    {
        GameMetadataService metadata(root, root + "/missing.json",
                                     manifestUrl, fetcher);
        MetadataSnapshot snapshot;
        std::string error;
        assert(metadata.fetchLatest(snapshot, error));
        assert(metadata.size() == 0);

        failIndex = true;
        MetadataSnapshot cached;
        assert(metadata.fetchLatest(cached, error));
        assert(metadata.size() == 0);
        assert(cached.preparedIndex);
        assert(cached.preparedIndex->items.size() == 1);
        assert(cached.preparedIndex->items[0].name == "Runtime");
        metadata.adopt(std::move(cached));
        assert(metadata.size() == 1);
        assert(metadata.findByInfoHash(
            "E21269D03D34B557F63CE915DEA14F765C9C9798"));
    }

    unlink((root + "/catalog/metadata/manifest.json").c_str());
    unlink((root + "/catalog/metadata/"
            "75b92238836d44279c24060d060e49f5b76e8049ca7fade0b736078433c4de80"
            ".json").c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testMetadataLoadFallsBackWhenRuntimeCacheIsCorrupt() {
    const std::string root = "/tmp/pipensx-metadata-corrupt-" +
        std::to_string(static_cast<long long>(getpid()));
    const std::string bundled = root + "/bundled.json";
    mkdir(root.c_str(), 0755);
    writeTextFile(
        bundled,
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Bundled\"}]");
    const std::string sha(64, '0');
    {
        GameMetadataService metadata(root, bundled);
        writeTextFile(root + "/catalog/metadata/" + sha + ".json", "[]");
        writeTextFile(
            root + "/catalog/metadata/manifest.json",
            "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
            "\"langegenCommit\":\"langegen-sha\","
            "\"titledbCommit\":\"titledb-sha\",\"index\":{"
            "\"url\":\"https://raw.githubusercontent.com/i3sey/"
            "pipensx-metadata/data/game_metadata_index.json\","
            "\"bytes\":2,\"sha256\":\"" + sha +
            "\",\"entries\":1}}");
        std::string error;
        assert(metadata.load(error));
        const GameMetadata* found = metadata.findByInfoHash(
            "E21269D03D34B557F63CE915DEA14F765C9C9798");
        assert(found && found->name == "Bundled");
    }
    unlink((root + "/catalog/metadata/manifest.json").c_str());
    unlink((root + "/catalog/metadata/" + sha + ".json").c_str());
    unlink(bundled.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testCatalogAndMetadataRefreshAdoptIndependently() {
    const std::string root = "/tmp/pipensx-refresh-adopt-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    {
        CatalogService catalog(root, "");
        assert(catalog.generation() == 0);
        CatalogEntry oldEntry;
        oldEntry.title = "Old";
        catalog.adopt({oldEntry});
        assert(catalog.generation() == 1);
        GameMetadataService metadata(root, root + "/missing.json");

        CatalogEntry newEntry;
        newEntry.infoHash = "AABB";
        newEntry.title = "New";
        CatalogRefreshBatch catalogOnly;
        catalogOnly.catalogOk = true;
        catalogOnly.catalog.entries = {newEntry};
        catalogOnly.catalog.infoHashIndex.emplace("aabb", 0);
        const auto first = adoptCatalogRefresh(
            catalog, metadata, std::move(catalogOnly));
        assert(first.catalogChanged && !first.metadataChanged);
        assert(catalog.generation() == 2);
        assert(catalog.entries()[0].title == "New");
        assert(catalog.findByInfoHash("AaBb") == &catalog.entries()[0]);
        assert(metadata.size() == 0);

        const std::string index =
            "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
            "\"titleId\":\"0100230005A52000\",\"name\":\"Runtime\"}]";
        const std::string manifest =
            "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
            "\"langegenCommit\":\"langegen-sha\","
            "\"titledbCommit\":\"titledb-sha\",\"index\":{"
            "\"url\":\"https://raw.githubusercontent.com/i3sey/"
            "pipensx-metadata/data/game_metadata_index.json\","
            "\"bytes\":103,\"sha256\":\"75b92238836d44279c24060d060e49f5"
            "b76e8049ca7fade0b736078433c4de80\",\"entries\":1}}";
        CatalogRefreshBatch metadataOnly;
        metadataOnly.metadataOk = true;
        std::string error;
        assert(GameMetadataService::prepareSnapshot(
            manifest, index, metadataOnly.metadata, error));
        const auto second = adoptCatalogRefresh(
            catalog, metadata, std::move(metadataOnly));
        assert(!second.catalogChanged && second.metadataChanged);
        assert(catalog.entries()[0].title == "New");
        assert(metadata.size() == 1);
        assert(metadata.generation() >= 1);
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testCatalogRefreshInFlightGuard() {
    endCatalogRefresh();
    assert(!catalogRefreshInFlight());
    assert(tryBeginCatalogRefresh());
    assert(catalogRefreshInFlight());
    assert(!tryBeginCatalogRefresh());
    endCatalogRefresh();
    assert(!catalogRefreshInFlight());
    assert(tryBeginCatalogRefresh());
    endCatalogRefresh();
}

void testCancelledCatalogRefreshDoesNotPublish() {
    const std::string root = "/tmp/pipensx-cancelled-adopt-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    {
        CatalogService catalog(root, "");
        GameMetadataService metadata(root, root + "/missing-index.json");
        CatalogEntry oldEntry;
        oldEntry.infoHash = "old";
        oldEntry.title = "Old";
        catalog.adopt({oldEntry});

        CatalogEntry lateEntry;
        lateEntry.infoHash = "late";
        lateEntry.title = "Late";
        CatalogRefreshBatch late;
        late.cancelled = true;
        late.catalogOk = true;
        late.catalog.entries.push_back(std::move(lateEntry));
        late.metadataOk = true;
        GameMetadata lateMetadata;
        lateMetadata.infoHash = "late";
        lateMetadata.titleId = "0100000000000000";
        lateMetadata.name = "Late metadata";
        late.metadata.items.push_back(std::move(lateMetadata));
        const auto result = adoptCatalogRefresh(
            catalog, metadata, std::move(late));
        assert(!result.catalogChanged && !result.metadataChanged);
        assert(catalog.entries().size() == 1);
        assert(catalog.entries()[0].title == "Old");
        assert(metadata.size() == 0);
        assert(late.catalog.entries.size() == 1);
        assert(late.metadata.items.size() == 1);
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testCatalogRefreshCancellationStopsBeforeHttpAndParse() {
    const std::string root = "/tmp/pipensx-cancelled-fetch-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    std::atomic<bool> cancelled {true};
    CatalogService catalog(root, "");
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(!catalog.fetchLatest(entries, error,
        "https://example.invalid/catalog.json", &cancelled));
    assert(error == "Catalog refresh cancelled.");
    assert(entries.empty());

    const std::string valid =
        "[{\"title\":\"Late\",\"magnet\":\"magnet:?xt=urn:btih:"
        "AABBCCDDEEFF00112233445566778899AABBCCDD\"}]";
    error.clear();
    assert(!CatalogService::parseJson(valid, entries, error, &cancelled));
    assert(error == "Catalog refresh cancelled.");
    assert(entries.empty());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testMetadataRefreshCancellationStopsBeforeDownload() {
    const std::string root = "/tmp/pipensx-cancelled-metadata-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    int fetches = 0;
    GameMetadataService::MetadataFetcher fetcher =
        [&](const std::string&, size_t, std::vector<uint8_t>&,
            std::string&, const std::atomic<bool>*) {
            ++fetches;
            return false;
        };
    {
        GameMetadataService metadata(
            root, root + "/missing-index.json",
            "https://raw.githubusercontent.com/i3sey/pipensx-metadata/"
            "data/manifest.json",
            fetcher);
        std::atomic<bool> cancelled {true};
        MetadataSnapshot snapshot;
        std::string error;
        assert(!metadata.fetchLatest(snapshot, error, &cancelled));
        assert(error == "Metadata refresh cancelled.");
        assert(fetches == 0);
        assert(snapshot.items.empty());
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testCatalogRefreshStampsSurviveWithoutView() {
    const std::string path = "/tmp/pipensx-refresh-stamp-" +
        std::to_string(static_cast<long long>(getpid())) + ".json";
    unlink(path.c_str());
    AppSettings settings(path);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().lastCatalogRefreshWallSec == 0);
    assert(recordCatalogRefreshSuccess(&settings, true, true, error));
    assert(error.empty());
    assert(settings.get().lastCatalogRefreshMs != 0);
    assert(settings.get().lastCatalogRefreshWallSec != 0);
    assert(settings.get().lastMetadataRefreshMs != 0);
    unlink(path.c_str());
    unlink((path + ".tmp").c_str());
}

void testCatalogRowPresentationSkipsProse() {
    GameMetadata metadata;
    metadata.name = "eShop name";
    metadata.titleId = "0100230005A52000";
    metadata.iconUrl = "https://example/icon.jpg";
    metadata.description = "should not be copied";
    metadata.screenshots = {"https://example/shot.jpg"};
    CatalogEntry entry;
    entry.title = "Langegen title";
    entry.posterUrl = "https://example/cover.jpg";
    entry.description = "also unused";
    entry.screenshots = {"https://example/catalog.jpg"};
    pipensx::CatalogRowPresentation row = resolveCatalogRow(entry, &metadata);
    assert(row.title == "eShop name");
    assert(row.titleId == "0100230005A52000");
    assert(row.iconUrl == "https://example/icon.jpg");
    assert(!row.iconPreserveAspect);
}

void testOptionalCatalogDataMayBeAbsent() {
    const std::string root = "/tmp/pipensx-optional-catalog-" +
                             std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);

    std::string error;
    {
        CatalogService catalog(root, "");
        assert(catalog.load(error));
        assert(catalog.entries().empty());
        assert(error.empty());

        GameMetadataService metadata(root, root + "/missing-index.json");
        assert(metadata.load(error));
        assert(metadata.size() == 0);
        assert(error.empty());
    }

    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testCatalogPresentationUsesGameMetadata() {
    GameMetadata metadata;
    metadata.screenshots = {
        "https://example/meta-1.jpg",
        "https://example/shared.jpg",
    };
    CatalogEntry entry;
    entry.screenshots = {
        "https://example/shared.jpg",
        "https://example/catalog-1.jpg",
        "https://example/catalog-2.jpg",
        "https://example/catalog-3.jpg",
        "https://example/catalog-4.jpg",
        "https://example/catalog-5.jpg",
    };
    std::vector<std::string> screenshots =
        mergeScreenshotUrls(&metadata, entry, 6);
    assert(screenshots.size() == 6);
    assert(screenshots[0] == "https://example/meta-1.jpg");
    assert(screenshots[1] == "https://example/shared.jpg");
    assert(screenshots[2] == "https://example/catalog-1.jpg");
}

void testCatalogPresentationFallsBackFieldByField() {
    GameMetadata metadata;
    metadata.titleId = "0100230005A52000";
    metadata.name = "eShop name";
    metadata.description = "eShop description";
    metadata.iconUrl = "https://example/icon.jpg";
    metadata.categories = {"Action", "Party"};
    metadata.screenshots = {"https://example/meta.jpg"};

    CatalogEntry entry;
    entry.title = "Langegen title";
    entry.posterUrl = "https://example/cover.jpg";
    entry.description = "Langegen description";
    entry.developer = "Langegen developer";
    entry.publisher = "Langegen publisher";
    entry.year = "2026";
    entry.genre = "Langegen genre";
    entry.titleId = "0100CATA00000000";
    entry.performance = "Да";
    entry.multiplayer = "до 2 игроков";
    entry.screenshots = {"https://example/catalog.jpg"};

    CatalogPresentation resolved =
        resolveCatalogPresentation(entry, &metadata);
    assert(resolved.title == "eShop name");
    assert(resolved.titleId == "0100230005A52000");
    assert(resolved.iconUrl == "https://example/icon.jpg");
    assert(!resolved.iconPreserveAspect);
    assert(resolved.coverUrl == "https://example/icon.jpg");
    assert(resolved.description == "eShop description");
    assert(resolved.developer == "Langegen developer");
    assert(resolved.publisher == "Langegen publisher");
    assert(resolved.releaseDate == "2026");
    assert(resolved.genre == "Action, Party");
    assert(resolved.performance == "Да");
    assert(resolved.multiplayer == "до 2 игроков");
    assert(resolved.screenshots.size() == 2);

    CatalogPresentation fallback =
        resolveCatalogPresentation(entry, nullptr);
    assert(fallback.title == "Langegen title");
    assert(fallback.titleId == "0100CATA00000000");
    assert(fallback.iconUrl == "https://example/cover.jpg");
    assert(fallback.iconPreserveAspect);
    assert(fallback.coverUrl == "https://example/cover.jpg");
    assert(fallback.description == "Langegen description");
    assert(fallback.genre == "Langegen genre");
    assert(fallback.performance == "Да");
    assert(fallback.multiplayer == "до 2 игроков");
    assert(fallback.screenshots.size() == 1);
}

// A Russian UI reads the Langegen prose instead of the English eShop text, but
// only the description moves: the title, publisher and artwork stay on the
// metadata index, which is the cleaner source for all three.
void testCatalogPresentationPrefersCatalogNativeText() {
    GameMetadata metadata;
    metadata.titleId = "0100230005A52000";
    metadata.name = "eShop name";
    metadata.description = "eShop description";
    metadata.publisher = "eShop publisher";
    metadata.iconUrl = "https://example/icon.jpg";

    CatalogEntry entry;
    entry.title = "Langegen title";
    entry.description = "Русское описание";
    entry.publisher = "Langegen publisher";
    entry.year = "2024, май";

    CatalogPresentation native = resolveCatalogPresentation(
        entry, &metadata, pipensx::TextPreference::CatalogNative);
    assert(native.description == "Русское описание");
    assert(native.title == "eShop name");
    assert(native.publisher == "eShop publisher");
    assert(native.iconUrl == "https://example/icon.jpg");
    // releaseDate is absent from every metadata snapshot, so entry.year already
    // wins in both modes — the Release row is catalogue-native regardless.
    assert(native.releaseDate == "2024, май");
    assert(resolveCatalogPresentation(entry, &metadata).releaseDate ==
           "2024, май");

    // Default stays on the metadata prose for an English UI.
    assert(resolveCatalogPresentation(entry, &metadata).description ==
           "eShop description");

    // 26 real entries and test fixtures carry no description, so the
    // native mode must still fall back rather than render an empty card.
    CatalogEntry noDescription = entry;
    noDescription.description.clear();
    assert(resolveCatalogPresentation(
               noDescription, &metadata,
               pipensx::TextPreference::CatalogNative).description ==
           "eShop description");

    GameMetadata introOnly;
    introOnly.intro = "eShop intro";
    assert(resolveCatalogPresentation(
               noDescription, &introOnly,
               pipensx::TextPreference::CatalogNative).description ==
           "eShop intro");
}

// The Langegen scrape leaves a ": " separator in front of most descriptions.
void testCatalogDescriptionPrefixIsTrimmed() {
    const char* json =
        "[{"
        "\"title\":\"Trimmed [NSZ]\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"description\":\": Русское описание.\""
        "},{"
        "\"title\":\"Untouched [NSZ]\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "9B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"description\":\"Уже без префикса.\""
        "}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 2);
    assert(entries[0].description == "Русское описание.");
    assert(entries[1].description == "Уже без префикса.");
}

void testCatalogGameFilterKeepsUnmatchedSwitchReleases() {
    CatalogEntry release;
    release.title = "New game [NSZ][ENG]";
    assert(catalogEntryIsGame(release, nullptr));
    assert(!catalogEntryIsPort(release, nullptr));
    assert(catalogEntryInSection(release, nullptr, CatalogSection::Games));

    CatalogEntry nspRelease;
    nspRelease.title = "Base game [NSP][RUS]";
    assert(catalogEntryIsGame(nspRelease, nullptr));

    CatalogEntry cartridgeRelease;
    cartridgeRelease.title = "Cart dump [XCI][ENG]";
    assert(catalogEntryIsGame(cartridgeRelease, nullptr));

    CatalogEntry slashPackage;
    slashPackage.title = "No More Heroes [RUS (Mod.)/NSP][ENG]";
    assert(catalogEntryIsGame(slashPackage, nullptr));

    CatalogEntry homebrew;
    homebrew.title = "Source port [NRO][ENG]";
    assert(!catalogEntryIsGame(homebrew, nullptr));
    assert(catalogEntryIsPort(homebrew, nullptr));
    assert(catalogEntryInSection(homebrew, nullptr, CatalogSection::Ports));

    GameMetadata emptyMetadata;
    assert(!catalogEntryIsGame(homebrew, &emptyMetadata));

    // An NRO that borrowed the original Switch title id is still a port.
    GameMetadata metadata;
    metadata.titleId = "0100230005A52000";
    assert(!catalogEntryIsGame(homebrew, &metadata));
    assert(catalogEntryIsPort(homebrew, &metadata));

    GameMetadata invalidMetadata;
    invalidMetadata.titleId = "not-a-title-id";
    assert(!catalogEntryIsGame(homebrew, &invalidMetadata));

    CatalogEntry titledGame;
    titledGame.title = "Adventure Reborn [RUS/Multi7]";
    titledGame.titleId = "01007F9026144000";
    assert(catalogEntryIsGame(titledGame, nullptr));

    CatalogEntry linuxImage;
    linuxImage.title = "Lakka Linux L4T with Dolphin [ENG,RUS]";
    assert(catalogEntryIsPort(linuxImage, nullptr));

    CatalogEntry nroPort;
    nroPort.title = "[Nintendo Switch] Flatout 2 (хоумбрю) [NRO][ENG]";
    assert(catalogEntryIsPort(nroPort, nullptr));

    CatalogEntry codPort;
    codPort.title = "[Nintendo Switch] Call of Duty 4 Modern Warfare (порт CoD4:MW) [NRO][RUS/ENG]";
    assert(catalogEntryIsPort(codPort, nullptr));

    CatalogEntry forwarderPort;
    forwarderPort.title = "Halo Combat Evolved (порт OpenCE) [NRO][ENG,RUS (Voice.)]";
    forwarderPort.titleId = "03DB18006BE28000";
    forwarderPort.packageType = "nro";
    assert(catalogEntryIsPort(forwarderPort, nullptr));

    CatalogEntry nspCustomPort;
    nspCustomPort.title = "Grand Theft Auto III (GTA 3, неофициальный нативный порт re3-nx) [NSP][RUS/Multi9]";
    nspCustomPort.titleId = "0100C3C012718000";
    assert(catalogEntryIsPort(nspCustomPort, nullptr));

    CatalogEntry gtaVRepack;
    gtaVRepack.title = "[Nintendo Switch] Grand Theft Auto V ( порт GTA 5, репак ) [RePack][NSZ][RUS/Multi12]";
    gtaVRepack.titleId = "0100B00B51230000";
    gtaVRepack.packageType = "nsz";
    assert(catalogEntryIsGame(gtaVRepack, nullptr));
    assert(!catalogEntryIsPort(gtaVRepack, nullptr));

    CatalogEntry gtaVRepackNoId;
    gtaVRepackNoId.title = "[Nintendo Switch] Grand Theft Auto V ( порт GTA 5, репак ) [RePack][NSZ][RUS/Multi12]";
    gtaVRepackNoId.packageType = "nsz";
    assert(catalogEntryIsGame(gtaVRepackNoId, nullptr));
    assert(!catalogEntryIsPort(gtaVRepackNoId, nullptr));

    CatalogEntry videoRelease;
    videoRelease.title = "[Nintendo Switch] Нативный просмотр любых видео на Switch 1 и + сборник мультфильмов [MP4][RUS]";
    videoRelease.titleId = "01000320000CC000";
    assert(catalogEntryIsPort(videoRelease, nullptr));
    assert(!catalogEntryIsGame(videoRelease, nullptr));

    CatalogEntry migSwitch1;
    migSwitch1.title = "[Nintendo Switch] MIG Switch Game Collection Vol 1: сборник №1 из 1125 игр для флеш - картрид жа MIG Switch [XCI+BIN][RUS/Multi]";
    migSwitch1.packageType = "xci";
    assert(catalogEntryIsPort(migSwitch1, nullptr));
    assert(!catalogEntryIsGame(migSwitch1, nullptr));

    CatalogEntry migSwitch2;
    migSwitch2.title = "[Nintendo Switch] MIG Switch Game Collection Vol 2: сборник №2 из 250 игр для флеш - картрид жа MIG Switch [XCI+BIN][RUS/Multi]";
    migSwitch2.packageType = "xci";
    assert(catalogEntryIsPort(migSwitch2, nullptr));
    assert(!catalogEntryIsGame(migSwitch2, nullptr));
}

void testCatalogBrowseMatchFilterRequiresTitleIdMetadata() {
    assert(!catalogEntryHasMatchedTitle(nullptr));

    GameMetadata emptyMetadata;
    assert(!catalogEntryHasMatchedTitle(&emptyMetadata));

    GameMetadata metadata;
    metadata.titleId = "0100230005A52000";
    assert(catalogEntryHasMatchedTitle(&metadata));

    GameMetadata invalidMetadata;
    invalidMetadata.titleId = "not-a-title-id";
    assert(!catalogEntryHasMatchedTitle(&invalidMetadata));
}

// B7: the grid search folded ASCII only, so a Russian query in one case
// never matched a title in the other ("filtering stopped working").
void testCatalogFoldForSearchHandlesRussianCase() {
    assert(catalogFoldForSearch("Action") == "action");
    assert(catalogFoldForSearch("action") == "action");
    // Full Cyrillic alphabet, upper → lower (А-П same lead, Р-Я crosses
    // the D0/D1 UTF-8 boundary, Ё lives in the Ѐ-Џ block).
    assert(catalogFoldForSearch("АБВГДЕЖЗИЙКЛМНОП") ==
           "абвгдежзийклмноп");
    assert(catalogFoldForSearch("РСТУФХЦЧШЩЪЫЬЭЮЯ") ==
           "рстуфхцчшщъыьэюя");
    assert(catalogFoldForSearch("Ё") == "ё");
    assert(catalogFoldForSearch("ВЕДЬМАК") == "ведьмак");
    assert(catalogFoldForSearch("Ведьмак 3 [NSZ][RUS]") ==
           "ведьмак 3 [nsz][rus]");
    // Already folded text is stable.
    assert(catalogFoldForSearch("ведьмак") == "ведьмак");
    assert(catalogFoldForSearch("") == "");
    // Invalid UTF-8 passes through byte by byte, never dropped.
    const std::string broken("\xff\xfe" "abc", 5);
    assert(catalogFoldForSearch(broken) == broken);
    // A truncated lead byte at the end survives too.
    const std::string truncated("abc\xd0", 4);
    assert(catalogFoldForSearch(truncated) == truncated);
}

void testCatalogFoldedContains() {
    assert(catalogFoldedContains("anything", ""));
    assert(catalogFoldedContains("Ведьмак 3", catalogFoldForSearch("ведьмак")));
    assert(catalogFoldedContains("ВЕДЬМАК 3", catalogFoldForSearch("Ведьмак")));
    assert(!catalogFoldedContains("Ведьмак 3", catalogFoldForSearch("шутер")));
}

// B7: search also ignored the catalogue's own genre string, so the half of
// the Langegen dump without a metadata join never matched a genre query
// (and a genre shelf "See all" dropped those releases silently).
void testCatalogEntryMatchesSearch() {
    CatalogEntry entry;
    entry.title = "Ведьмак 3 [NSZ][RUS]";
    entry.genre = "Role-Playing, Adventure";
    // Russian title, either case, without any metadata.
    assert(catalogEntryMatchesSearch(entry, nullptr,
                                     catalogFoldForSearch("ведьмак")));
    assert(catalogEntryMatchesSearch(entry, nullptr,
                                     catalogFoldForSearch("ВЕДЬМАК")));
    // Catalogue genre matches with no metadata join.
    assert(catalogEntryMatchesSearch(entry, nullptr,
                                     catalogFoldForSearch("adventure")));
    assert(catalogEntryMatchesSearch(entry, nullptr,
                                     catalogFoldForSearch("ROLE")));
    assert(!catalogEntryMatchesSearch(entry, nullptr,
                                      catalogFoldForSearch("шутер")));
    assert(!catalogEntryMatchesSearch(entry, nullptr,
                                      catalogFoldForSearch("zelda")));
    // Empty needle matches everything.
    assert(catalogEntryMatchesSearch(entry, nullptr, ""));

    GameMetadata meta;
    meta.name = "eShop Name";
    meta.categories = {"Action"};
    assert(catalogEntryMatchesSearch(entry, &meta,
                                     catalogFoldForSearch("eshop")));
    assert(catalogEntryMatchesSearch(entry, &meta,
                                     catalogFoldForSearch("ACTION")));
    // Title still matches when metadata is present.
    assert(catalogEntryMatchesSearch(entry, &meta,
                                     catalogFoldForSearch("ведьмак")));
    assert(!catalogEntryMatchesSearch(entry, &meta,
                                      catalogFoldForSearch("puzzle")));
}

void testCatalogFuzzySearch() {
    CatalogEntry entry;
    entry.title = "[Nintendo Switch] The Witcher 3 [NSZ][RUS]";
    auto matches = [&](const std::string& query) {
        return catalogEntryMatchesSearch(entry, nullptr, catalogFoldForSearch(query));
    };
    assert(matches("witcehr"));
    assert(matches("witchre"));
    assert(matches("wicher"));
    assert(matches("wittcher"));
    assert(matches("wxtchxr"));
    assert(!matches("wxtxhxr"));
    assert(matches("witcher 3"));
    assert(!matches("witcher 4"));
    assert(!matches("wt"));
    assert(!matches("abcdefg"));
    assert(!matches(std::string(129, 'x')));
    entry.title = "The Legend of Zelda: Breath of the Wild [NSP]";
    assert(matches("zlda"));
    assert(matches("zelad"));
    assert(matches("zelda wild"));
    assert(matches("BOTW"));
    assert(!matches("totk"));
    assert(!matches("nps"));
    entry.title = "Ведьмак 3 [NSZ]";
    assert(matches("ВЕДМАК"));
    assert(matches("ведьмка"));
    assert(!matches("ведмак 4"));
    entry.title = "Another Game";
    entry.titleId = "0100000000010000";
    assert(!matches("0100000000010001"));
    GameMetadata metadata;
    metadata.name = "The Legend of Zelda: Tears of the Kingdom";
    assert(catalogEntryMatchesSearch(entry, &metadata, "totk"));
    assert(catalogEntryMatchesSearch(entry, &metadata, "zlda"));
    const std::pair<const char*, const char*> aliases[] = {
        {"smo", "Super Mario Odyssey"}, {"mk8", "Mario Kart 8 Deluxe"},
        {"mk8d", "Mario Kart 8 Deluxe"}, {"acnh", "Animal Crossing: New Horizons"},
        {"ssbu", "Super Smash Bros. Ultimate"}, {"mhr", "Monster Hunter Rise"},
        {"fe3h", "Fire Emblem: Three Houses"}, {"xc3", "Xenoblade Chronicles 3"},
        {"tfog", "The Forgotten Old Garden"},
    };
    for (const auto& alias : aliases) {
        entry.title = alias.second;
        assert(matches(alias.first));
    }
    entry.title = "Xenoblade Chronicles 2";
    assert(!matches("xc3"));
    entry.title = "Both Worlds [NSP]";
    assert(!matches("botw"));
}

// B7 goal 1: the freshness badge decision. Only a successful network refresh
// stamps wallSec; a cache/bundle snapshot dates the data when this console
// never fetched, instead of the bare "never" badge.
void testResolveCatalogFreshness() {
    using Kind = CatalogFreshness::Kind;
    // In-flight wins over every stored stamp.
    assert(resolveCatalogFreshness(true, 1700000000, 1700000000, true, true)
               .kind == Kind::Updating);
    assert(resolveCatalogFreshness(true, 0, 0, false, false).kind ==
           Kind::Updating);
    // Stamped refresh: green today, red otherwise, both dated by the stamp.
    {
        const CatalogFreshness ok =
            resolveCatalogFreshness(false, 1700000000, 0, true, true);
        assert(ok.kind == Kind::Ok && ok.epochSec == 1700000000);
        const CatalogFreshness stale =
            resolveCatalogFreshness(false, 1700000000, 0, true, false);
        assert(stale.kind == Kind::Stale && stale.epochSec == 1700000000);
    }
    // Never fetched, but a snapshot is on disk: date the data. Today's cache
    // is green; anything else stays red.
    {
        const CatalogFreshness ok =
            resolveCatalogFreshness(false, 0, 1699999999, true, true);
        assert(ok.kind == Kind::Ok && ok.epochSec == 1699999999);
        const CatalogFreshness dated =
            resolveCatalogFreshness(false, 0, 1699999999, true, false);
        assert(dated.kind == Kind::Stale && dated.epochSec == 1699999999);
    }
    // Truly empty: bare "never" (snapshot without entries, or nothing).
    assert(resolveCatalogFreshness(false, 0, 0, false, false).kind ==
           Kind::Never);
    assert(resolveCatalogFreshness(false, 0, 1699999999, false, false).kind ==
           Kind::Never);
    assert(resolveCatalogFreshness(false, 0, 0, true, false).kind ==
           Kind::Never);
}

void testCatalogAutoRefreshDue() {
    // Stamped today: skip, regardless of the cache mtime.
    assert(!catalogAutoRefreshDue(100, 0, false, true, false));
    // Stamped, but not today: fetch.
    assert(catalogAutoRefreshDue(100, 50, true, false, true));
    // Never stamped, cached today: skip (lost wall stamp, cache is fresh).
    assert(!catalogAutoRefreshDue(0, 50, true, false, true));
    // Never stamped, cached not today: fetch.
    assert(catalogAutoRefreshDue(0, 50, true, false, false));
    // Bundled or empty, no stamp: always fetch, even if the file mtime is today.
    assert(catalogAutoRefreshDue(0, 50, false, false, true));
    assert(catalogAutoRefreshDue(0, 0, false, false, false));
}

// B7 goal 3: adopting the same metadata index twice must not evict the
// decoded cover cache (every visible card would re-decode and flicker);
// a genuinely new index still invalidates it.
void testAdoptKeepsImageCacheWhenIndexUnchanged() {
    const std::string root = "/tmp/pipensx-adopt-cache-" +
        std::to_string(static_cast<long long>(getpid()));
    const std::string images = root + "/catalog/images";
    mkdir(root.c_str(), 0755);
    mkdir((root + "/catalog").c_str(), 0755);
    mkdir(images.c_str(), 0755);

    const std::string url = "https://example.invalid/adopt-cover.jpg";
    uint8_t digest[20];
    sha1(url.data(), url.size(), digest);
    static const char digits[] = "0123456789abcdef";
    std::string cacheName(40, '0');
    for (size_t i = 0; i < 20; ++i) {
        cacheName[i * 2] = digits[digest[i] >> 4];
        cacheName[i * 2 + 1] = digits[digest[i] & 15];
    }
    const std::vector<uint8_t> png{
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
        0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41,
        0x54, 0x08, 0xd7, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
        0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99,
        0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    {
        std::ofstream output(images + "/" + cacheName + ".img",
                             std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(png.data()),
                     static_cast<std::streamsize>(png.size()));
        assert(output.good());
    }

    const std::string indexA =
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Runtime\"}]";
    const std::string manifestA =
        "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-09T00:00:00Z\","
        "\"langegenCommit\":\"a\",\"titledbCommit\":\"b\",\"index\":{"
        "\"url\":\"https://raw.githubusercontent.com/i3sey/"
        "pipensx-metadata/data/game_metadata_index.json\",\"bytes\":103,"
        "\"sha256\":\"75b92238836d44279c24060d060e49f5"
        "b76e8049ca7fade0b736078433c4de80\",\"entries\":1}}";
    const std::string indexB =
        "[{\"infoHash\":\"E21269D03D34B557F63CE915DEA14F765C9C9798\","
        "\"titleId\":\"0100230005A52000\",\"name\":\"Runtime v2\"}]";
    const std::string manifestB =
        "{\"schemaVersion\":1,\"generatedAt\":\"2026-07-10T00:00:00Z\","
        "\"langegenCommit\":\"a\",\"titledbCommit\":\"b\",\"index\":{"
        "\"url\":\"https://raw.githubusercontent.com/i3sey/"
        "pipensx-metadata/data/game_metadata_index.json\",\"bytes\":106,"
        "\"sha256\":\"57ba725e403f2875746f08554d382056031f1e943793355bf"
        "1714b3c7533c4f7\",\"entries\":1}}";

    auto waitCached = [](GameMetadataService& service, const std::string& u) {
        GameMetadataService::ImageData cached;
        for (int i = 0; i < 500 && !cached; ++i) {
            cached = service.cachedImage(u);
            if (!cached)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return cached;
    };

    {
        CatalogService catalog(root, "");
        GameMetadataService metadata(root, root + "/missing-index.json");
        metadata.setImageNetwork(GameMetadataService::ImageNetwork::Off);
        std::string error;

        MetadataSnapshot snapA;
        assert(GameMetadataService::prepareSnapshot(manifestA, indexA, snapA,
                                                    error));
        CatalogRefreshBatch first;
        first.metadataOk = true;
        first.metadata = std::move(snapA);
        adoptCatalogRefresh(catalog, metadata, std::move(first));
        assert(metadata.size() == 1);

        // Warm the decoded cache from the disk copy.
        metadata.prefetchImage(url);
        assert(waitCached(metadata, url));

        // Same index again: the decode survives the adopt.
        MetadataSnapshot snapA2;
        assert(GameMetadataService::prepareSnapshot(manifestA, indexA, snapA2,
                                                    error));
        CatalogRefreshBatch same;
        same.metadataOk = true;
        same.metadata = std::move(snapA2);
        adoptCatalogRefresh(catalog, metadata, std::move(same));
        assert(metadata.size() == 1);
        assert(waitCached(metadata, url));

        // A new index invalidates it.
        MetadataSnapshot snapB;
        assert(GameMetadataService::prepareSnapshot(manifestB, indexB, snapB,
                                                    error));
        CatalogRefreshBatch changed;
        changed.metadataOk = true;
        changed.metadata = std::move(snapB);
        adoptCatalogRefresh(catalog, metadata, std::move(changed));
        assert(metadata.size() == 1);
        assert(!metadata.cachedImage(url));
    }
    std::remove((images + "/" + cacheName + ".img").c_str());
    rmdir(images.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testAsyncImageDiskCache() {
    std::string root = "/tmp/pipensx-image-test-" +
                       std::to_string(static_cast<long long>(getpid()));
    std::string catalog = root + "/catalog";
    std::string images = catalog + "/images";
    mkdir(root.c_str(), 0755);
    mkdir(catalog.c_str(), 0755);
    mkdir(images.c_str(), 0755);

    const std::string url = "https://example.invalid/cached-cover.jpg";
    uint8_t digest[20];
    sha1(url.data(), url.size(), digest);
    static const char digits[] = "0123456789abcdef";
    std::string cacheName(40, '0');
    for (size_t i = 0; i < 20; ++i) {
        cacheName[i * 2] = digits[digest[i] >> 4];
        cacheName[i * 2 + 1] = digits[digest[i] & 15];
    }
    const std::vector<uint8_t> expected {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
        0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41,
        0x54, 0x08, 0xd7, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
        0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99,
        0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
    };
    {
        std::ofstream output(images + "/" + cacheName + ".img",
                             std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(expected.data()),
                     static_cast<std::streamsize>(expected.size()));
        assert(output.good());
    }

    std::mutex mutex;
    std::condition_variable ready;
    std::vector<GameMetadataService::ImageData> results;
    {
        GameMetadataService service(root, root + "/missing-index.json");
        service.setImageNetwork(GameMetadataService::ImageNetwork::Off);
        auto callback = [&](GameMetadataService::ImageData data) {
            std::lock_guard<std::mutex> lock(mutex);
            results.push_back(std::move(data));
            ready.notify_all();
        };
        service.requestImage(url, callback);
        service.requestImage(url, callback);
        std::unique_lock<std::mutex> lock(mutex);
        assert(ready.wait_for(lock, std::chrono::seconds(5), [&] {
            return results.size() == 2;
        }));
        assert(results[0] && results[1]);
        assert(results[0]->width == 1 && results[0]->height == 1);
        assert(results[0]->pixels.size() == 4);
        assert(results[1]->pixels == results[0]->pixels);
        assert(results[0].get() == results[1].get());
    }
    std::remove((images + "/" + cacheName + ".img").c_str());
    rmdir(images.c_str());
    rmdir(catalog.c_str());
    rmdir(root.c_str());
}

// Dimensions are inspected before stbi_load_from_memory can allocate an RGBA
// buffer. The PNG payload is tiny but advertises a width above the decode cap.
void testOversizedImageRejectedBeforeDecode() {
    const std::string root = "/tmp/pipensx-image-size-guard-" +
                             std::to_string(static_cast<long long>(getpid()));
    std::vector<uint8_t> png {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x10, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
        0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41,
        0x54, 0x08, 0xd7, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
        0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99,
        0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
    };
    GameMetadataService::ImageFetcher fetcher =
        [png](const std::string&, size_t, std::vector<uint8_t>& bytes,
              std::string&, const std::atomic<bool>*) {
            bytes = png;
            return true;
        };
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    GameMetadataService::ImageData result;
    {
        GameMetadataService service(root, root + "/missing-index.json", {},
                                    {}, std::move(fetcher));
        service.requestImage(
            "https://example.invalid/oversized.png",
            [&](GameMetadataService::ImageData data) {
                std::lock_guard<std::mutex> lock(mutex);
                result = std::move(data);
                done = true;
                ready.notify_all();
            });
        std::unique_lock<std::mutex> lock(mutex);
        assert(ready.wait_for(lock, std::chrono::seconds(5),
                              [&] { return done; }));
        assert(!result);
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

// UI_PLAN F6: memory cache — synchronous hit after a load, prefetch warms
// it without a callback, dropMemoryImageCache() invalidates it.
void testImageMemoryCache() {
    std::string root = "/tmp/pipensx-image-mem-test-" +
                       std::to_string(static_cast<long long>(getpid()));
    std::string catalog = root + "/catalog";
    std::string images = catalog + "/images";
    mkdir(root.c_str(), 0755);
    mkdir(catalog.c_str(), 0755);
    mkdir(images.c_str(), 0755);

    const std::string url = "https://example.invalid/memory-cover.jpg";
    uint8_t digest[20];
    sha1(url.data(), url.size(), digest);
    static const char digits[] = "0123456789abcdef";
    std::string cacheName(40, '0');
    for (size_t i = 0; i < 20; ++i) {
        cacheName[i * 2] = digits[digest[i] >> 4];
        cacheName[i * 2 + 1] = digits[digest[i] & 15];
    }
    const std::vector<uint8_t> png {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
        0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41,
        0x54, 0x08, 0xd7, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
        0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99,
        0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
    };
    {
        std::ofstream output(images + "/" + cacheName + ".img",
                             std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(png.data()),
                     static_cast<std::streamsize>(png.size()));
        assert(output.good());
    }

    {
        GameMetadataService service(root, root + "/missing-index.json");
        service.setImageNetwork(GameMetadataService::ImageNetwork::Off);

        // Cold: nothing decoded yet.
        assert(!service.cachedImage(url));

        // Prefetch decodes without a callback; poll until the cache warms.
        service.prefetchImage(url);
        GameMetadataService::ImageData cached;
        for (int i = 0; i < 500 && !cached; ++i) {
            cached = service.cachedImage(url);
            if (!cached)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(cached);
        assert(cached->width == 1 && cached->height == 1);
        assert(cached->pixels.size() == 4);

        // A regular request coalesces onto the cached copy.
        std::mutex mutex;
        std::condition_variable ready;
        GameMetadataService::ImageData result;
        bool done = false;
        service.requestImage(url, [&](GameMetadataService::ImageData data) {
            std::lock_guard<std::mutex> lock(mutex);
            result = std::move(data);
            done = true;
            ready.notify_all();
        });
        {
            std::unique_lock<std::mutex> lock(mutex);
            assert(ready.wait_for(lock, std::chrono::seconds(5),
                                  [&] { return done; }));
        }
        assert(result.get() == cached.get());

        // Invalidation empties the memory cache; disk copy survives.
        service.dropMemoryImageCache();
        assert(!service.cachedImage(url));
    }
    std::remove((images + "/" + cacheName + ".img").c_str());
    rmdir(images.c_str());
    rmdir(catalog.c_str());
    rmdir(root.c_str());
}

void testImageCacheBudgetAndLru() {
    constexpr uint64_t MiB = 1024 * 1024;
    assert(GameMetadataService::recommendedImageCacheBudget(
               true, false, 1024 * MiB) == 96 * MiB);
    assert(GameMetadataService::recommendedImageCacheBudget(
               false, false, 1024 * MiB) == 24 * MiB);
    assert(GameMetadataService::recommendedImageCacheBudget(
               true, true, 1024 * MiB) == 24 * MiB);
    assert(GameMetadataService::recommendedImageCacheBudget(
               false, true, 1024 * MiB) == 8 * MiB);
    assert(GameMetadataService::recommendedImageCacheBudget(
               true, false, 64 * MiB) == 8 * MiB);

    const std::string root = "/tmp/pipensx-image-lru-test-" +
        std::to_string(static_cast<long long>(getpid()));
    const std::vector<uint8_t> png {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
        0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41,
        0x54, 0x08, 0xd7, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
        0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99,
        0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
    };
    mkdir(root.c_str(), 0755);
    const std::string a = root + "/lru-a.png";
    const std::string b = root + "/lru-b.png";
    const std::string c = root + "/lru-c.png";
    for (const std::string* path : {&a, &b, &c}) {
        std::ofstream output(*path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(png.data()),
                     static_cast<std::streamsize>(png.size()));
        assert(output.good());
    }
    {
        GameMetadataService service(root, root + "/missing-index.json");
        service.setImageCacheBudget(8); // exactly two decoded 1x1 RGBA images
        auto load = [&](const std::string& url) {
            std::mutex mutex;
            std::condition_variable ready;
            bool done = false;
            service.requestImage(url, [&](GameMetadataService::ImageData) {
                std::lock_guard<std::mutex> lock(mutex);
                done = true;
                ready.notify_all();
            });
            std::unique_lock<std::mutex> lock(mutex);
            assert(ready.wait_for(lock, std::chrono::seconds(5),
                                  [&] { return done; }));
        };
        load(a);
        load(b);
        assert(service.cachedImage(a)); // A becomes MRU; B is the next victim.
        load(c);
        assert(service.cachedImage(a));
        assert(!service.cachedImage(b));
        assert(service.cachedImage(c));
        service.setImageCacheBudget(4);
        assert(!service.cachedImage(a));
        assert(service.cachedImage(c));
    }
    std::remove(a.c_str());
    std::remove(b.c_str());
    std::remove(c.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testBoxartCrop() {
    char temporary[] = "/tmp/pipensx-boxart-XXXXXX";
    const char* directory = mkdtemp(temporary);
    assert(directory);
    const std::string root = directory;
    {
        GameMetadataService service(root, root + "/missing.json");
        for (const auto& size : std::vector<std::pair<int, int>>{
                 {368, 600}, {390, 640}, {552, 900}, {397, 600}, {256, 256}, {10, 15}}) {
            for (int kind = 0; kind < 4; ++kind) {
                const int width = size.first, height = size.second;
                const int top = (height * 16 + 639) / 640;
                const int right = (width * 18 + 389) / 390;
                const int whiteMargin = width / 20;
                std::vector<uint8_t> bmp(54 + width * height * 4, 0);
                auto put32 = [&](size_t offset, uint32_t value) {
                    for (int b = 0; b < 4; ++b) bmp[offset + b] = value >> (b * 8);
                };
                bmp[0] = 'B'; bmp[1] = 'M'; put32(2, bmp.size());
                put32(10, 54); put32(14, 40); put32(18, width); put32(22, height);
                bmp[26] = 1; bmp[28] = 32;
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        auto* pixel = bmp.data() + 54 +
                            (static_cast<size_t>(height - 1 - y) * width + x) * 4;
                        // Red poster, or a white poster with no plastic case.
                        pixel[0] = pixel[1] = kind == 1 ? 255 : 20;
                        pixel[2] = 255; pixel[3] = 255;
                        if (kind == 2 && ((x == width / 2 && y == 5) ||
                                          (x == width - 6 && y == height / 2)))
                            pixel[0] = pixel[1] = pixel[2] = 224;
                        if (kind == 3 && (x < whiteMargin || x >= width - whiteMargin ||
                                          y < whiteMargin || y >= height - whiteMargin))
                            pixel[0] = pixel[1] = pixel[2] = 255;
                        if (kind == 0 && (y < top || y >= height - top || x >= width - right))
                            pixel[0] = pixel[1] = pixel[2] = x >= width - right ? 192 : 224;
                    }
                }
                const std::string source = root + "/" + std::to_string(width) +
                    "-" + std::to_string(kind) + ".bmp";
                {
                    std::ofstream output(source, std::ios::binary);
                    output.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
                }
                std::mutex mutex;
                std::condition_variable ready;
                bool done = false;
                GameMetadataService::ImageData image;
                service.requestImage(source, [&](GameMetadataService::ImageData data) {
                    std::lock_guard<std::mutex> lock(mutex);
                    image = std::move(data); done = true; ready.notify_all();
                }, GameMetadataService::kImageDimFull);
                std::unique_lock<std::mutex> lock(mutex);
                assert(ready.wait_for(lock, std::chrono::seconds(10), [&] { return done; }));
                assert(image);
                const bool cropped = kind == 0 && width >= 180 && width != height && width != 397;
                const bool whiteTrimmed = kind == 3 && width >= 20 && width != height;
                assert(image->width == (cropped ? width - right :
                    whiteTrimmed ? width - 2 * (whiteMargin + std::max(1, width / 400)) : width));
                assert(image->height == (cropped ? height - 2 * top :
                    whiteTrimmed ? height - 2 * (whiteMargin + std::max(1, width / 400)) : height));
                if (cropped || whiteTrimmed) {
                    for (size_t i = 0; i < image->pixels.size(); i += 4)
                        assert(image->pixels[i] == 255 && image->pixels[i + 1] == 20);
                }
                unlink(source.c_str());
            }
        }
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

// One source, four decode classes. Small list icons and grid tiles must not
// share the 360px card decode (that upload blows Switch mapping slack), and the
// fullscreen viewer must not inherit any smaller class.
void testImageSizeClassesCacheSeparately() {
    char cwd[4096];
    assert(getcwd(cwd, sizeof(cwd)));
    // Bundled 1280x720 JPEG — big enough that the card class must shrink it.
    const std::string source =
        std::string(cwd) + "/resources/screen_downloads.jpg";
    const std::string root = "/tmp/pipensx-image-class-test-" +
                             std::to_string(static_cast<long long>(getpid()));
    {
        GameMetadataService service(root, root + "/missing-index.json");
        auto decode = [&](int maxDim) {
            std::mutex mutex;
            std::condition_variable ready;
            bool done = false;
            GameMetadataService::ImageData result;
            service.requestImage(source,
                [&](GameMetadataService::ImageData data) {
                    std::lock_guard<std::mutex> lock(mutex);
                    result = std::move(data);
                    done = true;
                    ready.notify_all();
                }, maxDim);
            std::unique_lock<std::mutex> lock(mutex);
            assert(ready.wait_for(lock, std::chrono::seconds(10),
                                  [&] { return done; }));
            return result;
        };

        GameMetadataService::ImageData icon =
            decode(GameMetadataService::kImageDimIcon);
        assert(icon);
        assert(icon->width == 71 && icon->height == 40);

        GameMetadataService::ImageData grid =
            decode(GameMetadataService::kImageDimGrid);
        assert(grid);
        assert(grid->width == 160 && grid->height == 90);

        GameMetadataService::ImageData card =
            decode(GameMetadataService::kImageDimCard);
        assert(card);
        assert(card->width == 320 && card->height == 180);

        GameMetadataService::ImageData full =
            decode(GameMetadataService::kImageDimFull);
        assert(full);
        assert(full->width == 1280 && full->height == 720);

        // All four survive: opening a game must not evict the grid tile, and
        // the default class stays the card one for existing call sites.
        assert(service.cachedImage(source).get() == card.get());
        assert(service.cachedImage(source,
                                   GameMetadataService::kImageDimIcon).get() ==
               icon.get());
        assert(service.cachedImage(source,
                                   GameMetadataService::kImageDimGrid).get() ==
               grid.get());
        assert(service.cachedImage(source,
                                   GameMetadataService::kImageDimFull).get() ==
               full.get());
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

// A smaller size class is prepared from an existing decoded class. Removing
// the local source proves the second request neither reads nor decodes it.
void testImageThumbnailReusesLargerDecode() {
    const std::string root = "/tmp/pipensx-image-thumbnail-" +
                             std::to_string(static_cast<long long>(getpid()));
    const std::string source = root + "/source.jpg";
    mkdir(root.c_str(), 0755);
    {
        std::ifstream input("resources/screen_downloads.jpg", std::ios::binary);
        std::ofstream output(source, std::ios::binary | std::ios::trunc);
        output << input.rdbuf();
        assert(input.good() && output.good());
    }
    {
        GameMetadataService service(root, root + "/missing-index.json");
        auto decode = [&](int maxDim) {
            std::mutex mutex;
            std::condition_variable ready;
            bool done = false;
            GameMetadataService::ImageData result;
            service.requestImage(
                source,
                [&](GameMetadataService::ImageData data) {
                    std::lock_guard<std::mutex> lock(mutex);
                    result = std::move(data);
                    done = true;
                    ready.notify_all();
                },
                maxDim);
            std::unique_lock<std::mutex> lock(mutex);
            assert(ready.wait_for(lock, std::chrono::seconds(10),
                                  [&] { return done; }));
            return result;
        };

        GameMetadataService::ImageData card =
            decode(GameMetadataService::kImageDimCard);
        assert(card);
        std::remove(source.c_str());

        GameMetadataService::ImageData icon =
            decode(GameMetadataService::kImageDimIcon);
        assert(icon);
        assert(icon->width == 64 && icon->height == 36);
        assert(service.cachedImage(source,
                                   GameMetadataService::kImageDimIcon).get() ==
               icon.get());
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

// A transfer throttles cover fetches, it does not stop them: the request has
// to reach the network and come back on its own, with nothing to un-pause.
void testImageNetworkThrottledDuringActiveTransfer() {
    std::string root = "/tmp/pipensx-image-throttle-test-" +
                       std::to_string(static_cast<long long>(getpid()));
    std::mutex mutex;
    std::condition_variable ready;
    int callbacks = 0;
    GameMetadataService::ImageData result;
    {
        GameMetadataService service(root, root + "/missing-index.json");
        service.setImageNetwork(GameMetadataService::ImageNetwork::Throttled);
        service.requestImage("http://127.0.0.1:1/throttled-cover.jpg",
            [&](GameMetadataService::ImageData data) {
                std::lock_guard<std::mutex> lock(mutex);
                result = std::move(data);
                callbacks++;
                ready.notify_all();
            });
        std::unique_lock<std::mutex> lock(mutex);
        assert(ready.wait_for(lock, std::chrono::seconds(5), [&] {
            return callbacks == 1;
        }));
        assert(!result);
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

// Network waits have their own workers. Even when both are occupied, a saved
// installed-title icon must still reach the local reader/decoder immediately.
void testLocalImageBypassesBlockedNetworkWorkers() {
    const std::string root = "/tmp/pipensx-image-priority-test-" +
                             std::to_string(static_cast<long long>(getpid()));
    const std::string iconPath = root + "/saved-icon.png";
    mkdir(root.c_str(), 0755);
    const std::vector<uint8_t> png {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a,
        0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
        0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41,
        0x54, 0x08, 0xd7, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
        0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99,
        0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
    };
    {
        std::ofstream output(iconPath, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(png.data()),
                     static_cast<std::streamsize>(png.size()));
        assert(output.good());
    }

    std::mutex networkMutex;
    std::condition_variable networkReady;
    int networkStarted = 0;
    bool releaseNetwork = false;
    GameMetadataService::ImageFetcher blockedFetcher =
        [&](const std::string&, size_t, std::vector<uint8_t>&,
            std::string& error, const std::atomic<bool>* stopping) {
            std::unique_lock<std::mutex> lock(networkMutex);
            ++networkStarted;
            networkReady.notify_all();
            networkReady.wait(lock, [&] {
                return releaseNetwork ||
                       (stopping && stopping->load(std::memory_order_relaxed));
            });
            error = "test network request released";
            return false;
        };

    std::mutex resultMutex;
    std::condition_variable resultReady;
    bool localDone = false;
    GameMetadataService::ImageData localResult;
    {
        GameMetadataService service(root, root + "/missing-index.json", {},
                                    {}, std::move(blockedFetcher));
        service.requestImage("https://example.invalid/blocked-a.png",
                             [](GameMetadataService::ImageData) {});
        service.requestImage("https://example.invalid/blocked-b.png",
                             [](GameMetadataService::ImageData) {});
        {
            std::unique_lock<std::mutex> lock(networkMutex);
            assert(networkReady.wait_for(lock, std::chrono::seconds(5), [&] {
                return networkStarted == 2;
            }));
        }

        service.requestImage(
            iconPath,
            [&](GameMetadataService::ImageData data) {
                std::lock_guard<std::mutex> lock(resultMutex);
                localResult = std::move(data);
                localDone = true;
                resultReady.notify_all();
            }, GameMetadataService::kImageDimCard,
            GameMetadataService::ImagePriority::Current);
        {
            std::unique_lock<std::mutex> lock(resultMutex);
            assert(resultReady.wait_for(lock, std::chrono::seconds(2), [&] {
                return localDone;
            }));
        }
        assert(localResult);
        assert(localResult->width == 1 && localResult->height == 1);

        {
            std::lock_guard<std::mutex> lock(networkMutex);
            releaseNetwork = true;
        }
        networkReady.notify_all();
    }
    std::remove(iconPath.c_str());
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

int cancelTracker(void* user) {
    return static_cast<std::atomic<bool>*>(user)->load() ? 1 : 0;
}

void testTrackerCancellation() {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    assert(bind(listener, reinterpret_cast<sockaddr*>(&address),
                sizeof(address)) == 0);
    assert(listen(listener, 1) == 0);
    socklen_t addressSize = sizeof(address);
    assert(getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                       &addressSize) == 0);

    std::atomic<bool> requestDone {false};
    std::thread server([&] {
        int client = accept(listener, nullptr, nullptr);
        if (client >= 0) {
            while (!requestDone)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            close(client);
        }
    });

    std::atomic<bool> cancelled {false};
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        cancelled = true;
    });
    char url[128];
    std::snprintf(url, sizeof(url), "http://127.0.0.1:%u/announce",
                  ntohs(address.sin_port));
    uint8_t hash[20] {};
    uint8_t peerId[20] {};
    uint8_t peers[6] {};
    tracker_announce_result_t result {};
    auto started = std::chrono::steady_clock::now();
    tracker_announce_url_ex_cancel(
        url, hash, peerId, 6881, 0, 0, peers, 1, &result,
        cancelTracker, &cancelled);
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    requestDone = true;
    canceller.join();
    server.join();
    close(listener);
    assert(cancelled);
    assert(elapsed < std::chrono::seconds(2));
}

void runLiveResolutionIfRequested() {
    const char* magnet = std::getenv("PIPENSX_LIVE_MAGNET");
    if (!magnet || !*magnet)
        return;
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    std::atomic<bool> cancelled{false};
    std::string error;
    MagnetResolver resolver;
    bool ok = resolver.resolveToFile(
        magnet, "/tmp/pipensx-live.torrent", cancelled,
        [](const pipensx::MagnetProgress& progress) {
            std::printf("live stage=%d pieces=%u/%u peer=%u/%u\n",
                        static_cast<int>(progress.stage),
                        progress.completedPieces, progress.totalPieces,
                        progress.peerIndex, progress.peerCount);
        },
        error);
    if (!ok)
        std::fprintf(stderr, "live resolution failed: %s\n", error.c_str());
    assert(ok);
    std::remove("/tmp/pipensx-live.torrent");
    curl_global_cleanup();
}

} // namespace

// Trusted-source allowlist gating every network catalog fetch: only the
// own pipensx-catalog repo (release channel + raw) is accepted for the
// default source; look-alike hosts, wrong repos, plain HTTP and
// path-prefix tricks are rejected. Redirects of the built-in channel are
// checked against a separate allowlist covering the GitHub release-asset
// hosts.
void testTrustedSourceAllowlist() {
    assert(defaultCatalogSourceUrl() ==
           "https://raw.githubusercontent.com/Langegen/switch-game-collection/main/"
           "RU_catalog.json");
    const std::string kDefault =
        "https://github.com/i3sey/pipensx-catalog/releases/latest/download/catalog.json";
    assert(CatalogService::isTrustedSource(defaultCatalogSourceUrl(),
                                           defaultCatalogSourceUrl()));
    assert(defaultCatalogManifestUrl() ==
           "https://github.com/i3sey/pipensx-catalog/releases/latest/"
           "download/manifest.json");
    assert(CatalogService::isTrustedSource(
        "https://github.com/i3sey/pipensx-catalog/releases/latest/download/"
        "catalog.json",
        kDefault));
    assert(CatalogService::isTrustedSource(
        "https://raw.githubusercontent.com/i3sey/pipensx-catalog/refs/heads/"
        "main/catalog.json",
        kDefault));

    assert(!CatalogService::isTrustedSource(
        "https://raw.githubusercontent.com/Langegen/switch-game-collection/main/RU_catalog.json",
        kDefault));
    assert(!CatalogService::isTrustedSource(
        "http://github.com/i3sey/pipensx-catalog/releases/latest/download/"
        "catalog.json",
        kDefault));
    assert(!CatalogService::isTrustedSource(
        "https://raw.githubusercontent.com/evil/pipensx-catalog/main/x.json",
        kDefault));
    assert(!CatalogService::isTrustedSource(
        "https://github.com/evil/pipensx-catalog/releases/download/v1/x.json",
        kDefault));
    assert(!CatalogService::isTrustedSource(
        "https://raw.githubusercontent.com.evil.example/i3sey/pipensx-catalog/x",
        kDefault));
    assert(!CatalogService::isTrustedSource("", kDefault));

    const std::string kCustom =
        "https://cdn.example.com/repo/catalog.json";
    assert(CatalogService::isTrustedSource(
        "https://cdn.example.com/repo/other.json", kCustom));
    assert(!CatalogService::isTrustedSource(
        "https://evil.example.com/repo/catalog.json", kCustom));

    assert(GameMetadataService::isTrustedSource(
        "https://raw.githubusercontent.com/i3sey/pipensx-metadata/"
        "data/manifest.json"));
    assert(GameMetadataService::isTrustedSource(
        "https://github.com/i3sey/pipensx-metadata/releases/latest/"
        "download/manifest.json"));
    assert(!GameMetadataService::isTrustedSource(
        "https://raw.githubusercontent.com/i3sey/pipensx-metadata.evil/"
        "data/manifest.json"));
    assert(GameMetadataService::isTrustedRedirect(
        "https://release-assets.githubusercontent.com/github-production-"
        "release-asset/file"));
    assert(!GameMetadataService::isTrustedRedirect(
        "https://release-assets.githubusercontent.com.evil.example/file"));
}

// Redirect allowlist of the built-in catalog channel: the repo itself plus
// the GitHub release-asset hosts that `releases/latest/download` points to.
// Look-alike hosts are rejected.
void testCatalogTrustedRedirect() {
    assert(CatalogService::isTrustedRedirect(
        "https://github.com/i3sey/pipensx-catalog/releases/download/v1/"
        "catalog.json"));
    assert(CatalogService::isTrustedRedirect(
        "https://raw.githubusercontent.com/i3sey/pipensx-catalog/main/"
        "catalog.json"));
    assert(CatalogService::isTrustedRedirect(
        "https://release-assets.githubusercontent.com/github-production-"
        "release-asset/file"));
    assert(CatalogService::isTrustedRedirect(
        "https://objects.githubusercontent.com/github-production-"
        "release-asset/file"));
    assert(!CatalogService::isTrustedRedirect(
        "https://release-assets.githubusercontent.com.evil.example/file"));
    assert(!CatalogService::isTrustedRedirect(
        "https://objects.githubusercontent.com.evil.example/file"));
    assert(!CatalogService::isTrustedRedirect(
        "https://github.com/evil/pipensx-catalog/releases/download/v1/x"));
    assert(!CatalogService::isTrustedRedirect(""));
}

// Manifest of the default release channel: schema 2 with matching
// sha256/bytes/entries. Wrong schemas, bad hashes and out-of-limit
// sizes/counts are rejected before any catalog byte is trusted.
void testLangegenCatalogFallbacks() {
    const std::string source = pipensx::catalogSourceUrlForLanguage("fr");
    const std::string api = pipensx::langegenCatalogApiUrl("FR_catalog.json");
    const std::string body =
        "[{\"title\":\"Fallback test\",\"magnet\":\"magnet:?xt=urn:btih:"
        "0123456789abcdef0123456789abcdef01234567"
        "&tr=http://bt.t-ru.org/ann?magnet\"}]";
    uint8_t digest[32];
    sha256(body.data(), body.size(), digest);
    std::string hash;
    for (uint8_t byte : digest) {
        char hex[3];
        std::snprintf(hex, sizeof(hex), "%02x", byte);
        hash += hex;
    }
    const std::string mirrorUrl = std::string(pipensx::kCatalogMirrorBaseUrl) +
        hash + "/FR_catalog.json.zst";
    std::string compressed(ZSTD_compressBound(body.size()), '\0');
    const size_t size = ZSTD_compress(compressed.data(), compressed.size(),
                                      body.data(), body.size(), 1);
    assert(!ZSTD_isError(size));
    compressed.resize(size);

    for (const std::string mode : {"raw", "api", "invalid-raw", "mirror",
                                   "corrupt", "size", "manifest", "cancel",
                                   "custom", "diff", "diff-api", "invalid-diff",
                                   "gitlab", "gitverse", "preferred", "invalid-gitlab",
                                   "preferred-fail", "empty-gitlab"}) {
        char temporary[] = "/tmp/pipensx-fallback-test-XXXXXX";
        const char* directory = mkdtemp(temporary);
        assert(directory);
        const std::string root = directory;
        std::vector<std::string> requests;
        std::atomic<bool> cancelled{false};
        const std::string gitlab = std::string(pipensx::kCatalogGitLabBaseUrl) + "FR_catalog.json";
        const std::string gitverse = std::string(pipensx::kCatalogGitVerseBaseUrl) + "FR_catalog.json";
        const std::string requestedSource = mode == "custom"
            ? "https://example.com/custom/catalog.json" :
              mode == "preferred" ? gitverse :
              mode == "preferred-fail" ? gitlab : source;
        CatalogService service(root, {},
            [&](const std::string& url, std::string& data, std::string& error,
                const std::string& original, const std::atomic<bool>*,
                const CatalogService::ProgressCallback&) {
                if (url.find("switch_games_stats.json") != std::string::npos) { error = "offline"; return false; }
                requests.push_back(url);
                assert(CatalogService::isTrustedSource(url, original));
                if ((url == gitlab && mode == "gitlab") ||
                    (url == gitverse && (mode == "gitverse" || mode == "preferred" ||
                                          mode == "invalid-gitlab" || mode == "preferred-fail" ||
                                          mode == "empty-gitlab"))) {
                    data = body;
                    return true;
                }
                if (url == gitlab && mode == "invalid-gitlab") {
                    data = "<html>not a catalog</html>";
                    return true;
                }
                if (url == gitlab && mode == "empty-gitlab") {
                    data = "[]";
                    return true;
                }
                if (mode == "cancel") {
                    cancelled.store(true);
                    error = "cancelled in transfer";
                    return false;
                }
                if (mode == "diff-api" &&
                    url == pipensx::langegenCatalogApiUrl("catalog_diff.json")) {
                    data = "{\"version\":1,\"generated_at\":" + std::to_string(time(nullptr)) +
                        ",\"window_hours\":72,\"added_or_updated\":{\"fr\":[]},\"deleted_topic_ids\":[]}";
                    return true;
                }
                if (mode == "invalid-diff" && url == pipensx::kCatalogDiffUrl) {
                    data = "{\"version\":1}";
                    return true;
                }
                if (url == source && mode == "raw") {
                    data = body;
                    return true;
                }
                if (url == source && mode == "invalid-raw") {
                    data = "<html>upstream error</html>";
                    return true;
                }
                if (url == api && (mode == "api" || mode == "invalid-raw")) {
                    data = body;
                    return true;
                }
                if (url == pipensx::kCatalogMirrorManifestUrl) {
                    data = "{\"schemaVersion\":1,\"files\":{\"FR_catalog.json\":{"
                        "\"sha256\":\"" + (mode == "manifest" ? "../evil" : hash) +
                        "\",\"bytes\":" + std::to_string(body.size() +
                            (mode == "size" ? 1 : 0)) + "}}}";
                    return true;
                }
                if (url == mirrorUrl) {
                    if (mode == "corrupt") {
                        std::string changed = body;
                        changed[changed.find("Fallback")] = 'X';
                        data.resize(ZSTD_compressBound(changed.size()));
                        const size_t n = ZSTD_compress(data.data(), data.size(),
                            changed.data(), changed.size(), 1);
                        assert(!ZSTD_isError(n));
                        data.resize(n);
                    } else {
                        data = compressed;
                    }
                    return true;
                }
                error = "HTTP 503";
                data = "partial response";
                return false;
            });
        if (mode == "diff" || mode == "corrupt" || mode == "diff-api" ||
            mode == "invalid-diff")
            writeTextFile(root + "/catalog/catalog.json", body);
        if (mode == "diff" || mode == "diff-api" || mode == "invalid-diff")
            writeTextFile(root + "/catalog/catalog.json.sync", "{\"source\":\"" + source +
                "\",\"language\":\"fr\",\"synced_at\":" + std::to_string(time(nullptr) - 1) +
                ",\"sha256\":\"" + hash + "\"}");
        std::vector<CatalogEntry> parsed;
        std::string error;
        const bool ok = service.fetchLatest(parsed, error, requestedSource, &cancelled);
        const bool expected = mode == "raw" || mode == "api" ||
            mode == "invalid-raw" || mode == "mirror" || mode == "diff" ||
            mode == "diff-api" || mode == "invalid-diff" || mode == "gitlab" ||
            mode == "gitverse" || mode == "preferred" || mode == "invalid-gitlab" ||
            mode == "preferred-fail" || mode == "empty-gitlab";
        assert(ok == expected);
        if (ok) {
            assert(error.empty());
            assert(parsed.size() == 1);
            assert(parsed[0].title == "Fallback test");
        } else {
            assert(!error.empty());
            assert(parsed.empty());
            if (mode != "custom" && mode != "cancel")
                assert(error.rfind("All catalog mirrors failed.", 0) == 0);
        }
        if (mode == "raw" || mode == "custom" || mode == "cancel")
            assert(requests.size() == 1);
        if (mode == "api" || mode == "invalid-raw") {
            assert(requests.size() == 4);
            assert(requests[3] == api);
        }
        if (mode == "diff-api") {
            assert(requests.size() == 2);
            assert(requests[1] == pipensx::langegenCatalogApiUrl("catalog_diff.json"));
        }
        if (mode == "mirror") {
            assert(requests == std::vector<std::string>({source, gitlab, gitverse, api,
                pipensx::kCatalogMirrorManifestUrl, mirrorUrl}));
        }
        if (mode == "manifest")
            assert(requests.size() == 5);
        if (mode == "diff") {
            assert(requests.size() == 8);
            assert(requests[0] == pipensx::kCatalogDiffUrl);
            assert(requests[1] == pipensx::langegenCatalogApiUrl("catalog_diff.json"));
            assert(requests.back() == mirrorUrl);
        }
        if (mode == "corrupt") {
            std::ifstream cached(root + "/catalog/catalog.json");
            const std::string retained((std::istreambuf_iterator<char>(cached)), {});
            assert(retained == body);
        }
        if (mode == "gitlab" || mode == "gitverse" || mode == "preferred" ||
            mode == "invalid-gitlab" || mode == "preferred-fail" || mode == "empty-gitlab") {
            assert(requests.back() == (mode == "gitlab" ? gitlab : gitverse));
            assert(requests.size() == (mode == "preferred" ? 1u :
                                      mode == "gitlab" || mode == "preferred-fail" ? 2u : 3u));
            assert(access((root + "/catalog/catalog.json.sync").c_str(), F_OK) != 0);
        }
        unlink((root + "/catalog/catalog.json").c_str());
        unlink((root + "/catalog/catalog.json.sync").c_str());
        rmdir((root + "/catalog").c_str());
        rmdir(root.c_str());
    }

    assert(CatalogService::isTrustedSource(api, source));
    for (const char* base : {pipensx::kCatalogGitLabBaseUrl,
                            pipensx::kCatalogGitVerseBaseUrl}) {
        const std::string mirror = std::string(base) + "FR_catalog.json";
        assert(CatalogService::isTrustedSource(mirror, source));
        assert(CatalogService::isTrustedSource(source, mirror));
        assert(!CatalogService::isTrustedSource(mirror + "?redirect=evil", source));
        assert(!CatalogService::isTrustedSource(std::string(base) + "RU_catalog.json", source));
    }
    assert(CatalogService::isTrustedSource(mirrorUrl, source));
    for (const std::string bad : {
            "http://api.github.com/repos/Langegen/switch-game-collection/contents/FR_catalog.json?ref=main",
            "https://api.github.com.evil/repos/Langegen/switch-game-collection/contents/FR_catalog.json?ref=main",
            "https://api.github.com/repos/evil/switch-game-collection/contents/FR_catalog.json?ref=main",
            "https://gitlab.com/api/v4/projects/1/packages/generic/langegen/latest/manifest.json"})
        assert(!CatalogService::isTrustedSource(bad, source));
    assert(!CatalogService::isTrustedSource(mirrorUrl + "?redirect=evil", source));
    assert(!CatalogService::isTrustedSource(mirrorUrl,
        pipensx::catalogSourceUrlForLanguage("en")));
    for (const std::string lang : {"ru", "en", "es", "fr", "de", "it", "pt-BR", "zh-CN"}) {
        const std::string url = pipensx::catalogSourceUrlForLanguage(lang);
        const std::string file = pipensx::langegenCatalogFile(url);
        assert(!file.empty());
        assert(CatalogService::isTrustedSource(pipensx::langegenCatalogApiUrl(file), url));
    }
    assert(pipensx::langegenCatalogFile(source + "?x=y").empty());
    assert(pipensx::langegenCatalogFile(
        std::string(pipensx::kCatalogCollectionBaseUrl) + "../private.json").empty());
}

void testCatalogManifestParsing() {
    const char* valid =
        "{\"schemaVersion\":2,\"generatedAt\":\"2026-10-02T12:00:00Z\","
        "\"catalogCommit\":\"abc\",\"sourceCommit\":\"def\",\"catalog\":{"
        "\"url\":\"https://github.com/i3sey/pipensx-catalog/releases/latest/"
        "download/catalog.json\","
        "\"sha256\":\"0123456789abcdef0123456789abcdef0123456789abcdef01234567"
        "89abcdef\",\"bytes\":100,\"entries\":7}}";
    CatalogManifest manifest;
    std::string error;
    assert(CatalogService::parseManifest(valid, manifest, error));
    assert(manifest.schemaVersion == 2);
    assert(manifest.catalogBytes == 100);
    assert(manifest.catalogEntries == 7);
    assert(manifest.catalogSha256 ==
           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

    const char* bad[] = {
        "[]",
        "{}",
        "{\"schemaVersion\":1,\"catalog\":{\"sha256\":\"",
        "{\"schemaVersion\":2}",
        "{\"schemaVersion\":2,\"catalog\":{}}",
        // short hash
        "{\"schemaVersion\":2,\"catalog\":{\"sha256\":\"abc\",\"bytes\":100,"
        "\"entries\":7}}",
        // zero bytes / entries
        "{\"schemaVersion\":2,\"catalog\":{\"sha256\":\"0123456789abcdef01234"
        "56789abcdef0123456789abcdef0123456789abcdef\",\"bytes\":0,"
        "\"entries\":7}}",
        "{\"schemaVersion\":2,\"catalog\":{\"sha256\":\"0123456789abcdef01234"
        "56789abcdef0123456789abcdef0123456789abcdef\",\"bytes\":100,"
        "\"entries\":0}}",
    };
    for (const char* body : bad) {
        CatalogManifest rejected;
        std::string rejectError;
        assert(!CatalogService::parseManifest(body, rejected, rejectError));
        assert(!rejectError.empty());
    }
}

// Downloaded bytes must match the manifest exactly: byte count and SHA-256.
void testCatalogBodyVerification() {
    const std::string body = "[{\"title\":\"x\"}]\n";
    uint8_t digest[32];
    sha256(body.data(), body.size(), digest);
    static const char digits[] = "0123456789abcdef";
    std::string hex(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        hex[i * 2] = digits[digest[i] >> 4];
        hex[i * 2 + 1] = digits[digest[i] & 15];
    }
    CatalogManifest manifest;
    manifest.schemaVersion = 2;
    manifest.catalogSha256 = hex;
    manifest.catalogBytes = body.size();
    manifest.catalogEntries = 1;
    std::string error;
    assert(CatalogService::verifyCatalogBody(body, manifest, error));

    CatalogManifest shortManifest = manifest;
    shortManifest.catalogBytes = body.size() + 1;
    assert(
        !CatalogService::verifyCatalogBody(body, shortManifest, error));

    CatalogManifest tampered = manifest;
    tampered.catalogSha256[0] = tampered.catalogSha256[0] == 'a' ? 'b' : 'a';
    assert(!CatalogService::verifyCatalogBody(body, tampered, error));
}

// Canonical numeric size_bytes wins over the legacy size field; the legacy
// string/number size still parses when size_bytes is absent.
void testCatalogSizeBytesPriority() {
    const char* json =
        "[{"
        "\"title\":\"Sized\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"cover\":\"https://example.invalid/cover.png\","
        "\"size\":\"5.19 GB\","
        "\"size_bytes\":58720256"
        "}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].size == 58720256);
}

void testAutorunBox64ProfileParsing() {
    const char* json = R"([{
        "title":"FTL", "type":"autorun",
        "magnet":"magnet:?xt=urn:btih:8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr=http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet",
        "autorun":{"executable":"FTLGame.exe", "target_folder":"FTL",
                   "box64_conf":"BOX64_DYNAREC_BIGBLOCK=0\nBOX64_DYNAREC_CALLRET=0\n"}
    }])";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 1 && entries[0].autorun);
    assert(entries[0].autorun->box64Conf ==
        "BOX64_DYNAREC_BIGBLOCK=0\nBOX64_DYNAREC_CALLRET=0\n");
}

// Structured pipensx-catalog v2 fields land in the entry; entries without
// them keep empty/zero values so the detail card can fall back to the
// free-text fields.
void testCatalogMultiTitles() {
    const char* json = R"([{"title":"Collection","magnet":"magnet:?xt=urn:btih:8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr=http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet","title_id":"0100AAAA00000000","titles":"0100aaaa00000000:65536:1.1;0100BBBB00000000:131072:2.0;0100CCCC00000000::;0100bbbb00000000:9:duplicate;bad:7:x;0100DDDD00000000:bad:x;0100EEEE00000000:4294967296:x;0100FFFF00000000:1:x:broken"}])";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 1 && entries[0].titles.size() == 3);
    assert(entries[0].titles[0].titleId == "0100AAAA00000000");
    assert(entries[0].titles[0].updateVersion == "65536");
    assert(entries[0].titles[1].updateVersion == "131072");
    assert(entries[0].titles[2].updateVersion.empty());
    assert(catalogEntryMatchesSearch(entries[0], nullptr, catalogFoldForSearch("0100bbbb00000000")));
    assert(!catalogEntryMatchesSearch(entries[0], nullptr, catalogFoldForSearch("0100dddd00000000")));
    CatalogEntry legacy;
    legacy.titleId = "0100123400000000";
    assert(catalogEntryMatchesSearch(legacy, nullptr, catalogFoldForSearch("0100123400000000")));
}

void testCatalogUpdateVersionParsing() {
    const std::string prefix = R"({"title":"Game","magnet":"magnet:?xt=urn:btih:8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr=http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet","title_id":"0100AAAA00000000",)";
    for (const auto& test : std::vector<std::pair<std::string, std::string>>{
             {"65536", "65536"}, {"0", "0"}, {"4294967295", "4294967295"},
             {"4294967296", ""}, {"-1", ""}, {"1.5", ""},
             {"\"65536\"", ""}, {"null", ""}}) {
        std::vector<CatalogEntry> entries;
        std::string error;
        assert(CatalogService::parseJson("[" + prefix + "\"update_version\":" + test.first + "}]", entries, error));
        assert(entries.size() == 1 && entries[0].updateVersion == test.second);
    }
}

void testCatalogV2FieldsParsing() {
    const char* json =
        "[{"
        "\"title\":\"V2\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"cover\":\"https://example.invalid/cover.png\","
        "\"size_bytes\":123,\"package_type\":\"nsz\",\"version\":\"1.0.1\","
        "\"languages\":{\"interface\":[\"en\",\"ru\"],\"voice\":[],"
        "\"note\":\"\"},"
        "\"players\":{\"min\":1,\"max\":4,\"online\":true},"
        "\"performance_note\":\"60 fps\","
        "\"published_date\":1759300000,"
        "\"url\":\"https://rutracker.org/forum/viewtopic.php?t=6892780\""
        "}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 1);
    const CatalogEntry& e = entries[0];
    assert(e.packageType == "nsz");
    assert(e.version == "1.0.1");
    assert(e.languagesInterface.size() == 2);
    assert(e.languagesInterface[0] == "en");
    assert(e.languagesVoice.empty());
    assert(e.playersMin == 1);
    assert(e.playersMax == 4);
    assert(e.playersOnline);
    assert(e.performanceNote == "60 fps");
    assert(e.publishedAt == 1759300000);
    assert(e.topicUrl ==
           "https://rutracker.org/forum/viewtopic.php?t=6892780");
}

void testCatalogStructuredPackageTypePriority() {
    const char* json =
        "[{"
        "\"title\":\"[Nintendo Switch] Grand Theft Auto V ( порт GTA 5, репак ) [RePack][NSZ][RUS/Multi12]\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"cover\":\"https://example.invalid/cover.png\","
        "\"size_bytes\":123,\"package_type\":\"nro\""
        "}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].packageType == "nro");
}

void testCatalogImageFormat() {
    struct Case { const char* title; const char* image; const char* type; const char* expected; };
    for (const auto& test : std::vector<Case>{
        {"Game", "NSP", "", "nsp"},
        {"Game", "nSz (RePack, installed size 40 GB)", "", "nsz"},
        {"Game", "XCI", "", "xci"},
        {"Game", "NRO", "", "nro"},
        {"Game", "XCZ", "", "xcz"},
        {"Game [NSP]", "NSZ", "NRO", "nro"},
        {"Game [NSP]", "NSZ", "custom", "custom"},
        {"Game [NSP]", "NSP / NSZ", "", ""},
        {"Game [NSP]", "RePack", "", ""},
        {"Game [NSP]", "Unknown", "", ""},
        {"Game [NSP]", "NSP / ZIP", "", ""},
        {"Game [NSP]", "NSP-like", "", ""},
        {"Game [NSP]", "compressed, installed 40 GB", "", ""},
        {"Game [NSP]", "", "", "nsp"},
        {"Game [NSZ]", "", "", "nsz"},
        {"Game [XCI]", "", "", "xci"},
        {"Game [NRO]", "", "", "nro"},
        {"Game.nsz", "", "", "nsz"},
        {"NSP simulator", "", "", ""},
        {"Game [NSP/NSZ]", "", "", ""},
        {"Game", "", "", ""},
    }) {
        nlohmann::json item = {
            {"title", test.title}, {"image_format", test.image},
            {"package_type", test.type}, {"size_bytes", 123},
            {"magnet", "magnet:?xt=urn:btih:8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr=http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet"}
        };
        std::vector<CatalogEntry> entries;
        std::string error;
        assert(CatalogService::parseJson(nlohmann::json::array({item}).dump(), entries, error));
        assert(entries.size() == 1);
        assert(entries[0].imageFormat == test.image);
        assert(entries[0].packageType == test.expected);
        assert(entries[0].size == 123);
        const auto presentation = resolveCatalogPresentation(entries[0], nullptr);
        assert(presentation.imageFormat == test.image);
        assert(presentation.packageType == test.expected);
    }
}

// Older dumps may encode unix times as decimal strings; they still parse.
void testCatalogDateStringTolerance() {
    const char* json =
        "[{"
        "\"title\":\"Dated\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"cover\":\"https://example.invalid/cover.png\","
        "\"size_bytes\":123,\"published_date\":\"1759300000\""
        "}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].publishedAt == 1759300000);
}

void testRutrackerTopicUrl() {
    CatalogEntry entry;
    const std::string canonical =
        "https://rutracker.org/forum/viewtopic.php?t=6892780";
    entry.topicUrl = canonical;
    assert(catalogRutrackerTopicUrl(entry) == canonical);
    entry.topicId = 6892780;
    assert(catalogRutrackerTopicUrl(entry) == canonical);
    entry.topicUrl = "https://www.rutracker.org/forum/viewtopic.php?t=06892780";
    assert(catalogRutrackerTopicUrl(entry) == canonical);
    entry.topicId = 123;
    assert(catalogRutrackerTopicUrl(entry).empty());
    entry.topicId = 0;
    for (const char* invalid : {
        "", "https://example.org/forum/viewtopic.php?t=1",
        "https://rutracker.org.evil.test/forum/viewtopic.php?t=1",
        "https://rutracker.org@evil.test/forum/viewtopic.php?t=1",
        "https://user:secret@rutracker.org/forum/viewtopic.php?t=1",
        "http://rutracker.org/forum/viewtopic.php?t=1",
        "https://rutracker.org:443/forum/viewtopic.php?t=1",
        "https://rutracker.org/forum/viewforum.php?t=1",
        "https://rutracker.org/forum/viewtopic.php?t=",
        "https://rutracker.org/forum/viewtopic.php?t=0",
        "https://rutracker.org/forum/viewtopic.php?t=-1",
        "https://rutracker.org/forum/viewtopic.php?t=+1",
        "https://rutracker.org/forum/viewtopic.php?t=1&token=secret",
        "https://rutracker.org/forum/viewtopic.php?t=1&pin=1234",
        "https://rutracker.org/forum/viewtopic.php?t=1&t=2",
        "https://rutracker.org/forum/viewtopic.php?t=1#secret",
        "https://rutracker.org/forum/viewtopic.php?t=%31",
        "https://rutracker.org/forum/viewtopic.php?t=1/",
        "https://rutracker.org/forum/viewtopic.php?t=1\n",
        "https://rutracker.org/forum/viewtopic.php?t=18446744073709551616",
        "magnet:?xt=urn:btih:8B8016FD97F08E2CC46E3B104B72EC758173C3C9"
    }) {
        entry.topicUrl = invalid;
        assert(catalogRutrackerTopicUrl(entry).empty());
        assert(resolveCatalogPresentation(entry, nullptr).topicUrl.empty());
    }
    entry.topicUrl.clear();
    entry.topicId = 6892780;
    assert(catalogRutrackerTopicUrl(entry).empty());
    entry.topicId = 0;
    entry.topicUrl = "https://rutracker.org/forum/viewtopic.php?t=18446744073709551615";
    assert(catalogRutrackerTopicUrl(entry) == entry.topicUrl);
}

// The detail card resolves structured v2 facts from the entry: package,
// version, languages, players. A structured performance note wins over the
// legacy free-text performance; without it the legacy text stays.
void testCatalogV2PresentationResolution() {
    CatalogEntry entry;
    entry.title = "V2 game";
    entry.packageType = "nsz";
    entry.version = "1.0.1";
    entry.languagesInterface = {"en", "ru"};
    entry.languagesVoice = {"en"};
    entry.playersMin = 1;
    entry.playersMax = 4;
    entry.playersOnline = true;
    entry.topicUrl = "https://rutracker.org/forum/viewtopic.php?t=1";
    entry.performance = "legacy note";
    entry.performanceNote = "60 fps";
    CatalogPresentation resolved =
        resolveCatalogPresentation(entry, nullptr);
    assert(resolved.packageType == "nsz");
    assert(resolved.version == "1.0.1");
    assert((resolved.languagesInterface ==
            std::vector<std::string>{"en", "ru"}));
    assert((resolved.languagesVoice == std::vector<std::string>{"en"}));
    assert(resolved.playersMin == 1);
    assert(resolved.playersMax == 4);
    assert(resolved.playersOnline);
    assert(resolved.topicUrl ==
           "https://rutracker.org/forum/viewtopic.php?t=1");
    assert(resolved.performance == "60 fps");

    CatalogEntry legacy;
    legacy.title = "Old game";
    legacy.performance = "legacy note";
    CatalogPresentation fallback =
        resolveCatalogPresentation(legacy, nullptr);
    assert(fallback.packageType.empty());
    assert(fallback.version.empty());
    assert(fallback.languagesInterface.empty());
    assert(fallback.playersMax == 0);
    assert(!fallback.playersOnline);
    assert(fallback.performance == "legacy note");
}

// The Langegen switch_games.json shape: magnet under "magnet", cover under
// "cover", a human "size" string, string "topic_id", and inline metadata the
// detail card renders. parseJson must read all of it.
void testLangegenSchemaParsing() {
    const char* json =
        "[{"
        "\"title\":\"Sonic 06\","
        "\"size\":\"5.19 GB\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"topic_id\":\"6878751\","
        "\"year\":\"2006\","
        "\"genre\":\"3D Platformer\","
        "\"developer\":\"Sonic Team\","
        "\"publisher\":\"SEGA\","
        "\"title_id\":\"01005ea01c0fc000\","
        "\"performance\":\"Да (на 18.1.0)\","
        "\"multiplayer\":\"нет\","
        "\"interface_lang\":\"Русский, Английский [RUS / ENG / Multi 6]\","
        "\"voice_lang\":\"английская\","
        "\"cover\":\"https://example.invalid/cover.png\","
        "\"screenshots\":[\"https://example.invalid/s1.jpg\"],"
        "\"description\":\"A port.\""
        "}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    assert(entries.size() == 1);
    const CatalogEntry& e = entries[0];
    assert(e.title == "Sonic 06");
    assert(e.infoHash == "8B8016FD97F08E2CC46E3B104B72EC758173C3C9");
    // 5.19 * 1024^3, rounded.
    assert(e.size == static_cast<uint64_t>(5.19 * 1024.0 * 1024 * 1024 + 0.5));
    assert(e.topicId == 6878751);
    assert(e.year == "2006");
    assert(e.genre == "3D Platformer");
    assert(e.developer == "Sonic Team");
    assert(e.publisher == "SEGA");
    assert(e.titleId == "01005EA01C0FC000");
    assert(e.performance == "Да (на 18.1.0)");
    assert(e.multiplayer == "нет");
    assert(e.interfaceLang ==
           "Русский, Английский [RUS / ENG / Multi 6]");
    assert(e.voiceLang == "английская");
    assert(e.posterUrl == "https://example.invalid/cover.png");
    assert(e.screenshots.size() == 1);
    assert(e.description == "A port.");
}

// interface_lang / voice_lang: absent keys → empty; over-limit → truncated.
void testLangegenLanguageFields() {
    const char* missing =
        "[{"
        "\"title\":\"No langs\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\""
        "}]";
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(missing, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].interfaceLang.empty());
    assert(entries[0].voiceLang.empty());

    const std::string longValue(300, 'x');
    const std::string oversized =
        "[{"
        "\"title\":\"Truncated langs\","
        "\"magnet\":\"magnet:?xt=urn:btih:"
        "AABBCCDDEEFF00112233445566778899AABBCCDD&tr="
        "http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet\","
        "\"interface_lang\":\"" + longValue + "\","
        "\"voice_lang\":\"" + longValue + "\""
        "}]";
    assert(CatalogService::parseJson(oversized, entries, error));
    assert(entries.size() == 1);
    assert(entries[0].interfaceLang.size() == 256);
    assert(entries[0].voiceLang.size() == 256);
    assert(entries[0].interfaceLang == std::string(256, 'x'));
    assert(entries[0].voiceLang == std::string(256, 'x'));
}

void testBundledCatalogSnapshotLoadsWithoutNetwork() {
    const std::string root = "/tmp/pipensx-bundled-catalog-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    {
        CatalogService catalog(root, "resources/catalog/switch_games.json");
        std::string error;
        assert(catalog.load(error));
        assert(catalog.generation() == 1);
        assert(catalog.entries().size() > 1000);
        assert(catalog.snapshotEpochSec() > 0);
        assert(!catalog.snapshotFromCache());

        bool hasInlineArtwork = false;
        bool hasInlineDescription = false;
        for (const CatalogEntry& entry : catalog.entries()) {
            if (!entry.posterUrl.empty() || !entry.screenshots.empty())
                hasInlineArtwork = true;
            if (!entry.description.empty())
                hasInlineDescription = true;
        }
        assert(hasInlineArtwork);
        assert(hasInlineDescription);
    }
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testMissingBundledCatalogSnapshotFallsBackToEmpty() {
    const std::string root = "/tmp/pipensx-missing-bundled-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    {
        CatalogService catalog(root, "non_existent_bundled_path.json");
        std::string error;
        assert(catalog.load(error));
        assert(catalog.generation() == 1);
        assert(catalog.entries().empty());
        assert(error.empty());
    }
    rmdir(root.c_str());
}

void testCachedCatalogSnapshotFromCache() {
    const std::string root = "/tmp/pipensx-cached-snapshot-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    mkdir((root + "/catalog").c_str(), 0755);
    {
        std::ofstream out(root + "/catalog/catalog.json");
        out << "[{\"title\":\"Cached\",\"magnet\":\"magnet:?xt=urn:btih:"
            << "AABBCCDDEEFF00112233445566778899AABBCCDD&tr="
            << "http://bt.t-ru.org/ann?magnet\"}]";
    }
    {
        CatalogService catalog(root, "");
        std::string error;
        assert(catalog.load(error));
        assert(catalog.snapshotFromCache());
        assert(catalog.entries().size() == 1);
        assert(catalog.snapshotEpochSec() > 0);
    }
    unlink((root + "/catalog/catalog.json").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testBundledMetadataSnapshotLoadsWithoutNetwork() {
    const std::string root = "/tmp/pipensx-bundled-metadata-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    {
        GameMetadataService metadata(
            root, "resources/catalog/game_metadata_index.json");
        std::string error;
        assert(metadata.load(error));
        assert(metadata.size() > 1000);
        const GameMetadata* known = metadata.findByInfoHash(
            "000762AF952A9ECE472A5C713E3B5D87EAA9DF45");
        assert(known);
        assert(!known->name.empty());
        assert(!known->iconUrl.empty());
        assert(!known->bannerUrl.empty());
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

std::shared_ptr<const GameMetadataIndexSnapshot> browseMetadata() {
    auto index = std::make_shared<GameMetadataIndexSnapshot>();
    GameMetadata alpha;
    alpha.infoHash = "AAAAAAAA";
    alpha.titleId = "0100000000000001";
    alpha.name = "Metadata Alpha";
    alpha.iconUrl = "https://example.com/alpha.jpg";
    alpha.categories = {"Action"};
    alpha.hasModes = true;
    alpha.modes = pipensx::kPlayerModeOnline;
    index->items.push_back(alpha);
    GameMetadata beta;
    beta.infoHash = "BBBBBBBB";
    beta.name = "Metadata Beta";
    beta.categories = {"Coop"};
    beta.players = 2;
    index->items.push_back(beta);
    index->byInfoHash["AAAAAAAA"] = 0;
    index->byInfoHash["BBBBBBBB"] = 1;
    index->availablePlayerModes = pipensx::kPlayerModeOnline;
    index->hasLocalPlayerCounts = true;
    index->generation = 7;
    return index;
}

std::shared_ptr<const std::vector<CatalogEntry>> browseCatalog() {
    std::vector<CatalogEntry> entries(5);
    entries[0].infoHash = "AAAAAAAA";
    entries[0].title = "[NSP] Альфа";
    entries[0].titleId = "0100000000000001";
    entries[0].genre = "Catalogue Action";
    entries[0].size = 20;
    entries[0].publishedAt = 100;
    entries[0].peerCount = 2;
    entries[1].infoHash = "BBBBBBBB";
    entries[1].title = "[NRO] Beta";
    entries[1].genre = "Ports";
    entries[1].size = 40;
    entries[1].publishedAt = 300;
    entries[1].peerCount = 9;
    entries[2].infoHash = "CCCCCCCC";
    entries[2].title = "[NSP] Hidden";
    entries[2].health = CatalogHealth::Dead;
    entries[3].infoHash = "DDDDDDDD";
    entries[3].title = "[NSP] Gamma";
    entries[3].titleId = "0100000000000004";
    entries[3].genre = "Puzzle";
    entries[3].posterUrl = "https://example.com/fallback.jpg";
    entries[3].size = 10;
    entries[3].publishedAt = 200;
    entries[3].peerCount = 4;
    entries[4].infoHash = "EEEEEEEE";
    entries[4].title = "untagged utility";
    entries[4].size = 30;
    entries[4].publishedAt = 50;
    return std::make_shared<const std::vector<CatalogEntry>>(
        std::move(entries));
}

CatalogBrowseResult browse(CatalogBrowseRequest request) {
    CatalogBrowseResult result;
    assert(buildCatalogBrowse(request, result));
    return result;
}

void testCatalogSearchRankingAndDiffChips() {
    std::vector<CatalogEntry> entries(5);
    const char* names[] = {"The Witcher 3 [NSZ]", "Witcher 3 [NSP]", "Witcher 3",
                           "Witcehr 3 [NSP]", "Witcher 30 [XCI]"};
    for (size_t i = 0; i < entries.size(); ++i) {
        entries[i].title = names[i];
        entries[i].infoHash = std::to_string(i);
        entries[i].titleId = i < 3 ? "0100000000001000" : "010000000000" + std::to_string(1000 + i);
        entries[i].publishedAt = i;
        entries[i].size = i + 1;
    }
    entries[0].version = "1.3.2";
    entries[0].updateVersion = "65536";
    entries[0].title += " [+DLC]";
    entries[0].languagesInterface = {"ru", "en", "ru"};
    entries[0].languagesVoice = {"ru"};
    entries[1].version = "1.0.0";
    entries[1].languagesInterface = {"en"};
    entries[1].languagesVoice = {"en"};
    CatalogBrowseRequest request;
    request.query = "Witcher 3";
    request.catalog = std::make_shared<const std::vector<CatalogEntry>>(entries);
    request.taskBadges["0"] = "Downloading";
    request.installedTitleIds.insert("0100000000001000");
    request.installedBadge = "Installed";
    for (auto sort : {CatalogSortMode::Latest, CatalogSortMode::Popular,
                      CatalogSortMode::Alphabetical, CatalogSortMode::Largest,
                      CatalogSortMode::Metacritic}) {
        request.sort = sort;
        for (bool reversed : {false, true}) {
            request.sortReversed = reversed;
            const auto result = browse(request);
            assert(result.indices.front() == 2);
            assert(result.indices.back() == 3);
            for (size_t row = 0; row < result.count; ++row) {
                const int index = result.indices[row];
                const auto& chips = result.diffChips[row];
                if (index == 0) {
                    assert(chips == (std::vector<std::string>{
                        "NSZ", "v1.3.2", "+Update 65536", "+DLC", "Text EN/RU", "Voice RU"}));
                    assert(result.badges[row] == "Downloading");
                } else if (index == 1) {
                    assert(chips == (std::vector<std::string>{"NSP", "v1.0.0", "Text EN", "Voice EN"}));
                    assert(result.badges[row] == "Installed");
                } else assert(chips.empty());
            }
        }
    }
    request.query.clear();
    for (const auto& chips : browse(request).diffChips) assert(chips.empty());
    entries.resize(2);
    entries[0].title = "[Nintendo Switch] Shared Game [NSP]";
    entries[1].title = "Shared Game [NSZ][No DLC]";
    for (auto& entry : entries) {
        entry.titleId.clear();
        entry.version.clear();
        entry.updateVersion.clear();
        entry.languagesInterface.clear();
        entry.languagesVoice.clear();
    }
    request.query = "shared";
    request.catalog = std::make_shared<const std::vector<CatalogEntry>>(entries);
    auto result = browse(request);
    assert(result.count == 2);
    assert(result.diffChips[0].size() == 1 && result.diffChips[1].size() == 1);
    entries[0].title += " [2 DLC]";
    request.catalog = std::make_shared<const std::vector<CatalogEntry>>(entries);
    result = browse(request);
    for (size_t row = 0; row < result.count; ++row) {
        const auto& chips = result.diffChips[row];
        if (result.indices[row] == 0)
            assert(chips == (std::vector<std::string>{"NSP", "+DLC"}));
        else assert(chips == (std::vector<std::string>{"NSZ"}));
    }
    entries[1].title = "Shared Game 2 [NSZ]";
    request.catalog = std::make_shared<const std::vector<CatalogEntry>>(entries);
    for (const auto& chips : browse(request).diffChips) assert(chips.empty());
    entries[1].title = "Shared Game [NSZ]";
    entries[1].titles = {{"0100000000001000", "", ""}, {"0100000000002000", "", ""}};
    request.catalog = std::make_shared<const std::vector<CatalogEntry>>(entries);
    for (const auto& chips : browse(request).diffChips) assert(chips.empty());
}

void runCatalogSearchBenchmarkIfRequested() {
    const char* path = std::getenv("PIPENSX_SEARCH_BENCHMARK_CATALOG");
    if (!path || !*path) return;
    std::ifstream input(path);
    assert(input);
    const std::string json((std::istreambuf_iterator<char>(input)), {});
    std::vector<CatalogEntry> entries;
    std::string error;
    assert(CatalogService::parseJson(json, entries, error));
    CatalogBrowseRequest request;
    request.catalog = std::make_shared<const std::vector<CatalogEntry>>(std::move(entries));
    std::printf("search benchmark: %zu entries (host CPU)\n", request.catalog->size());
    for (const char* query : {"", "zelda", "zlda", "witcehr", "botw", "xc3", "несуществующая"}) {
        request.query = query;
        const auto start = std::chrono::steady_clock::now();
        size_t count = 0;
        for (int repeat = 0; repeat < 5; ++repeat) count = browse(request).count;
        const auto elapsed = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count() / 5;
        std::printf("search '%s': %.2f ms, %zu rows\n", query, elapsed, count);
    }
}

void testCatalogBrowseBuilder() {
    CatalogBrowseRequest request;
    request.generation = 12;
    request.catalog = browseCatalog();
    request.metadata = browseMetadata();
    request.section = CatalogSection::Games;
    request.sort = CatalogSortMode::Latest;
    request.installedTitleIds.insert("0100000000000004");
    request.installedBadge = "Installed";
    request.taskBadges["aaaaaaaa"] = "Downloading";
    request.favoriteHashes.insert("dddddddd");
    request.selectedHashes = {"aaaaaaaa", "dddddddd"};
    CatalogBrowseResult result = browse(request);
    assert(result.generation == 12);
    assert(result.count == 2); // hidden and both ports are absent
    assert(result.structureHashes[0] == "dddddddd");
    assert(result.structureHashes[1] == "aaaaaaaa");
    assert(result.titles[1] == "Metadata Alpha");
    assert(result.iconUrls[0] == "https://example.com/fallback.jpg");
    assert(result.iconPreserveAspect[0] == 1);
    assert(result.badges[0] == "Installed");
    assert(result.badges[1] == "Downloading");
    assert(result.favorite[0] == 1 && result.favorite[1] == 0);
    assert(result.selectable[0] == 1 && result.selectable[1] == 0);
    assert(result.selected[0] == 1 && result.selected[1] == 0);
    assert(result.selectedHashes.count("aaaaaaaa") == 0);
    assert(result.rowByInfoHash.at("aaaaaaaa") == 1);
    assert(result.rowsByInfoHash.at("aaaaaaaa") ==
           std::vector<size_t>{1});
    assert(result.hasRegularEntries);
    assert((result.genres == std::vector<std::string>{"Action", "Puzzle"}));

    // Presentation-only changes preserve order and touch only the indexed
    // row; no filter/sort pass is involved.
    const std::vector<std::string> structure = result.structureHashes;
    assert(patchCatalogTaskBadge(result, "AAAAAAAA", false, "") ==
           std::vector<size_t>{1});
    assert(result.badges[1].empty());
    assert(result.selectable[1] == 1);
    assert(patchCatalogFavorite(result, "DDDDDDDD", false) ==
           std::vector<size_t>{0});
    assert(result.favorite[0] == 0);
    assert(patchCatalogInstalledBadge(result, "dddddddd", {}, "Installed") ==
           std::vector<size_t>{0});
    assert(result.badges[0].empty());
    assert(result.structureHashes == structure);

    request.taskBadges.clear();
    request.installedTitleIds.clear();
    request.selectedHashes.clear();
    request.query = "АЛЬФА";
    assert(browse(request).structureHashes ==
           std::vector<std::string>{"aaaaaaaa"});
    request.query.clear();
    request.favoritesOnly = true;
    assert(browse(request).structureHashes ==
           std::vector<std::string>{"dddddddd"});
    request.favoritesOnly = false;
    request.fitsOnly = true;
    request.freeSpaceAvailable = true;
    request.freeBytes = 15;
    assert(browse(request).structureHashes ==
           std::vector<std::string>{"dddddddd"});
    request.fitsOnly = false;
    request.playerFilter = PlayerFilter::Online;
    assert(browse(request).structureHashes ==
           std::vector<std::string>{"aaaaaaaa"});
    request.playerFilter = PlayerFilter::Any;
    request.genreFilters = {"Puzzle"};
    assert(browse(request).structureHashes ==
           std::vector<std::string>{"dddddddd"});
    request.genreFilters.clear();
    request.section = CatalogSection::Ports;
    result = browse(request);
    assert(result.count == 2);
    assert(result.structureHashes[0] == "bbbbbbbb");
    assert(result.structureHashes[1] == "eeeeeeee");

    request.section = CatalogSection::Games;
    request.query = "missing";
    result = browse(request);
    assert(result.count == 0 && result.indices.empty());
    assert(result.hasRegularEntries);
}

void testCatalogBrowseSortsAndStructure() {
    CatalogBrowseRequest request;
    request.catalog = browseCatalog();
    request.metadata = browseMetadata();
    request.section = CatalogSection::Games;
    const std::vector<std::pair<CatalogSortMode, std::vector<std::string>>>
        expected = {
            {CatalogSortMode::Latest, {"dddddddd", "aaaaaaaa"}},
            {CatalogSortMode::Popular, {"dddddddd", "aaaaaaaa"}},
            {CatalogSortMode::Alphabetical, {"dddddddd", "aaaaaaaa"}},
            {CatalogSortMode::Largest, {"aaaaaaaa", "dddddddd"}},
        };
    for (const auto& item : expected) {
        request.sort = item.first;
        request.sortReversed = false;
        CatalogBrowseResult normal = browse(request);
        assert(normal.structureHashes == item.second);
        request.sortReversed = true;
        CatalogBrowseResult reversed = browse(request);
        std::vector<std::string> reverseExpected = item.second;
        std::reverse(reverseExpected.begin(), reverseExpected.end());
        assert(reversed.structureHashes == reverseExpected);
    }

    request.sort = CatalogSortMode::Latest;
    request.sortReversed = false;
    auto first = std::make_shared<CatalogBrowseResult>(browse(request));
    request.previous = first;
    auto changedCatalog = std::make_shared<std::vector<CatalogEntry>>(
        *request.catalog);
    (*changedCatalog)[0].title = "Changed title, same identity";
    request.catalog = changedCatalog;
    CatalogBrowseResult same = browse(request);
    assert(!same.structureChanged);
    request.sort = CatalogSortMode::Largest;
    CatalogBrowseResult sorted = browse(request);
    assert(sorted.rowByInfoHash.at("aaaaaaaa") == 0);
    assert(sorted.rowByInfoHash.at("dddddddd") == 1);

    // Latest sort tie-break by topicId when publishedAt is equal
    auto tieCatalog = std::make_shared<std::vector<CatalogEntry>>();
    CatalogEntry olderTopic;
    olderTopic.infoHash = "11111111";
    olderTopic.title = "[NSP] Older Topic";
    olderTopic.titleId = "0100000000000001";
    olderTopic.publishedAt = 500;
    olderTopic.topicId = 1000;
    CatalogEntry newerTopic;
    newerTopic.infoHash = "22222222";
    newerTopic.title = "[NSP] Newer Topic";
    newerTopic.titleId = "0100000000000002";
    newerTopic.publishedAt = 500;
    newerTopic.topicId = 2000;
    // Insert older first in catalogue array
    tieCatalog->push_back(olderTopic);
    tieCatalog->push_back(newerTopic);
    request.catalog = tieCatalog;
    request.previous = nullptr;
    request.sort = CatalogSortMode::Latest;
    request.sortReversed = false;
    CatalogBrowseResult tieResult = browse(request);
    assert(tieResult.structureHashes.size() == 2);
    assert(tieResult.structureHashes[0] == "22222222"); // Newer topicId first
    assert(tieResult.structureHashes[1] == "11111111");
}

void testCatalogBrowseCancellationAndQueue() {
    CatalogBrowseRequest request;
    request.catalog = browseCatalog();
    request.metadata = browseMetadata();
    CatalogBrowseResult result;
    assert(!buildCatalogBrowse(request, result, [] { return true; }));

    auto many = std::make_shared<std::vector<CatalogEntry>>();
    for (int i = 0; i < 2000; ++i) {
        CatalogEntry entry;
        entry.infoHash = std::to_string(i);
        entry.title = "[NSP] item " + std::to_string(i);
        entry.titleId = "0100000000000001";
        many->push_back(std::move(entry));
    }
    request.catalog = many;
    int checks = 0;
    assert(!buildCatalogBrowse(request, result, [&] { return ++checks > 3; }));
    assert(checks > 3);

    CatalogBrowseGenerationQueue queue;
    const auto a = queue.request();
    const auto b = queue.request();
    const auto c = queue.request();
    assert(a.startNow && !b.startNow && !c.startNow);
    assert(queue.activeCount() == 1 && queue.pendingCount() == 1);
    assert(!queue.isCurrent(a.generation));
    assert(queue.isCurrent(c.generation));
    std::vector<uint64_t> published;
    if (queue.isCurrent(a.generation))
        published.push_back(a.generation);
    if (queue.isCurrent(b.generation))
        published.push_back(b.generation);
    assert(queue.complete(a.generation));
    assert(queue.activeCount() == 1 && queue.pendingCount() == 0);
    if (queue.isCurrent(c.generation))
        published.push_back(c.generation);
    assert((published == std::vector<uint64_t>{c.generation}));
    assert(queue.complete(c.generation) == false);
    assert(queue.activeCount() == 0);
}

void testMetadataSharedIndexSurvivesAdopt() {
    const std::string root = "/tmp/pipensx-metadata-index-" +
        std::to_string(static_cast<long long>(getpid()));
    mkdir(root.c_str(), 0755);
    {
        GameMetadataService service(root, root + "/missing.json");
        MetadataSnapshot first;
        GameMetadata oldItem;
        oldItem.infoHash = "OLD";
        first.items.push_back(oldItem);
        service.adopt(std::move(first));
        auto oldIndex = service.sharedIndex();
        assert(oldIndex->generation == 1);
        assert(oldIndex->findByInfoHash("old"));

        MetadataSnapshot second;
        GameMetadata newItem;
        newItem.infoHash = "NEW";
        second.items.push_back(newItem);
        service.adopt(std::move(second));
        auto newIndex = service.sharedIndex();
        assert(newIndex->generation == 2);
        assert(newIndex->findByInfoHash("new"));
        assert(!newIndex->findByInfoHash("old"));
        assert(oldIndex->findByInfoHash("old"));
    }
    rmdir((root + "/catalog/metadata").c_str());
    rmdir((root + "/catalog/images").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

void testCatalogGenreCanonicalization() {
    CatalogEntry entry1;
    entry1.genre = "3D Platformer, Action, Adventure, Homebrew";
    std::vector<std::string> genres1 = catalogEntryGenres(entry1, nullptr);
    assert((std::find(genres1.begin(), genres1.end(), catalog_genres::kAction) != genres1.end()));
    assert((std::find(genres1.begin(), genres1.end(), catalog_genres::kAdventure) != genres1.end()));
    assert((std::find(genres1.begin(), genres1.end(), catalog_genres::kPlatformer) != genres1.end()));
    assert((std::find(genres1.begin(), genres1.end(), catalog_genres::kUtility) != genres1.end()));

    // Synonyms and typos
    CatalogEntry entry2;
    entry2.genre = "Role-Playing, BeatEmUp, Simulator, Sport, Roguelite";
    std::vector<std::string> genres2 = catalogEntryGenres(entry2, nullptr);
    assert((std::find(genres2.begin(), genres2.end(), catalog_genres::kRpg) != genres2.end()));
    assert((std::find(genres2.begin(), genres2.end(), catalog_genres::kFighting) != genres2.end()));
    assert((std::find(genres2.begin(), genres2.end(), catalog_genres::kSimulation) != genres2.end()));
    assert((std::find(genres2.begin(), genres2.end(), catalog_genres::kSports) != genres2.end()));
    assert((std::find(genres2.begin(), genres2.end(), catalog_genres::kRoguelike) != genres2.end()));

    CatalogEntry entryTypos;
    entryTypos.genre = "Actionь, Platforer, Adventur, Rougelite";
    std::vector<std::string> genresTypos = catalogEntryGenres(entryTypos, nullptr);
    assert((std::find(genresTypos.begin(), genresTypos.end(), catalog_genres::kAction) != genresTypos.end()));
    assert((std::find(genresTypos.begin(), genresTypos.end(), catalog_genres::kPlatformer) != genresTypos.end()));
    assert((std::find(genresTypos.begin(), genresTypos.end(), catalog_genres::kAdventure) != genresTypos.end()));
    assert((std::find(genresTypos.begin(), genresTypos.end(), catalog_genres::kRoguelike) != genresTypos.end()));

    // Russian genre strings
    CatalogEntry entryRu;
    entryRu.genre = "экшн, приключения, ролевая игра, шутер, гонки";
    std::vector<std::string> genresRu = catalogEntryGenres(entryRu, nullptr);
    assert((std::find(genresRu.begin(), genresRu.end(), catalog_genres::kAction) != genresRu.end()));
    assert((std::find(genresRu.begin(), genresRu.end(), catalog_genres::kAdventure) != genresRu.end()));
    assert((std::find(genresRu.begin(), genresRu.end(), catalog_genres::kRpg) != genresRu.end()));
    assert((std::find(genresRu.begin(), genresRu.end(), catalog_genres::kShooter) != genresRu.end()));
    assert((std::find(genresRu.begin(), genresRu.end(), catalog_genres::kRacing) != genresRu.end()));

    // Filter matching on composite string
    std::unordered_set<std::string> filter = {catalog_genres::kAction};
    assert(catalogEntryMatchesGenreFilter(entry1, nullptr, filter));
    assert(!catalogEntryMatchesGenreFilter(entry2, nullptr, filter));
    filter = {catalog_genres::kRpg};
    assert(catalogEntryMatchesGenreFilter(entry2, nullptr, filter));
}

void testCatalogDiffIncrementalSync() {
    std::vector<CatalogEntry> entries;
    CatalogEntry e1;
    e1.topicId = 100;
    e1.infoHash = "1111111111111111111111111111111111111111";
    e1.title = "Game 1";
    CatalogEntry e2;
    e2.topicId = 200;
    e2.infoHash = "2222222222222222222222222222222222222222";
    e2.title = "Game 2";
    CatalogEntry e3;
    e3.topicId = 300;
    e3.infoHash = "3333333333333333333333333333333333333333";
    e3.title = "Game 3";
    entries.push_back(e1);
    entries.push_back(e2);
    entries.push_back(e3);

    const std::string diffJson = R"({
      "version": 1,
      "generated_at": 1726992000,
      "window_hours": 72,
      "deleted_topic_ids": ["200"],
      "added_or_updated": {
        "ru": [
          {
            "title": "Game 4 [NSZ][RUS]",
            "topic_id": "400",
            "magnet": "magnet:?xt=urn:btih:8B8016FD97F08E2CC46E3B104B72EC758173C3C9&tr=http%3A%2F%2Fbt.t-ru.org%2Fann%3Fmagnet",
            "size": "1.00 GB",
            "genre": "Action"
          }
        ]
      }
    })";

    std::string error;
    assert(CatalogService::applyDiff(diffJson, "ru", entries, error));
    assert(entries.size() == 3);
    // 200 was deleted, 400 was added, 100 and 300 remain
    bool has100 = false, has200 = false, has300 = false, has400 = false;
    for (const auto& e : entries) {
        if (e.topicId == 100) has100 = true;
        if (e.topicId == 200) has200 = true;
        if (e.topicId == 300) has300 = true;
        if (e.topicId == 400) has400 = true;
    }
    assert(has100);
    assert(!has200);
    assert(has300);
    assert(has400);

    // Test JSON patch string
    const std::string cachedJson = R"([
      {"title":"G1","topic_id":"100","magnet":"magnet:?xt=urn:btih:1111111111111111111111111111111111111111"},
      {"title":"G2","topic_id":"200","magnet":"magnet:?xt=urn:btih:2222222222222222222222222222222222222222"}
    ])";
    std::string patched;
    assert(CatalogService::patchCatalogJsonDiff(cachedJson, diffJson, "ru", patched));
    assert(patched.find("100") != std::string::npos);
    assert(patched.find("200") == std::string::npos);
    assert(patched.find("400") != std::string::npos);
}

void testCatalogDiffCacheProvenance() {
    const std::string source = pipensx::catalogSourceUrlForLanguage("fr");
    const std::string english = pipensx::catalogSourceUrlForLanguage("en");
    const std::string body = R"([{"title":"Original","topic_id":"1","magnet":"magnet:?xt=urn:btih:1111111111111111111111111111111111111111&tr=http://bt.t-ru.org/ann?magnet"}])";
    const std::string updated = R"([{"title":"Full","topic_id":"1","magnet":"magnet:?xt=urn:btih:1111111111111111111111111111111111111111&tr=http://bt.t-ru.org/ann?magnet"}])";
    const int64_t now = time(nullptr);
    for (const std::string mode : {"fresh", "boundary", "expired", "future", "missing",
                                   "language", "source", "bad-time", "bad-version", "failure"}) {
        char temporary[] = "/tmp/pipensx-provenance-XXXXXX";
        const char* directory = mkdtemp(temporary);
        assert(directory);
        const std::string root = directory;
        std::vector<std::string> requests;
        int64_t generated = now;
        std::string diff = "{\"version\":" + std::string(mode == "bad-version" ? "2" : "1") +
            ",\"generated_at\":" + (mode == "bad-time" ? "\"bad\"" : std::to_string(generated)) +
            ",\"window_hours\":72,\"deleted_topic_ids\":[],\"added_or_updated\":{\"fr\":[]}}";
        CatalogService service(root, {}, [&](const std::string& url, std::string& data,
                std::string& error, const std::string&, const std::atomic<bool>*,
                const CatalogService::ProgressCallback&) {
            if (url.find("switch_games_stats.json") != std::string::npos) { error = "offline"; return false; }
            requests.push_back(url);
            if (url == pipensx::kCatalogDiffUrl && mode != "failure") { data = diff; return true; }
            if (url == source || url == english || url == "https://example.com/catalog.json") {
                if (mode == "failure") { error = "offline"; return false; }
                data = updated; return true;
            }
            error = "offline"; return false;
        });
        writeTextFile(root + "/catalog/catalog.json", body);
        uint8_t digest[32];
        sha256(body.data(), body.size(), digest);
        std::string hash;
        for (uint8_t byte : digest) { char hex[3]; std::snprintf(hex, sizeof(hex), "%02x", byte); hash += hex; }
        int64_t synced = now - 1;
        if (mode == "boundary") synced = now - 72 * 3600;
        if (mode == "expired") synced = now - 72 * 3600 - 1;
        if (mode == "future") synced = now + 1;
        if (mode != "missing")
            writeTextFile(root + "/catalog/catalog.json.sync", "{\"source\":\"" + source +
                "\",\"language\":\"fr\",\"synced_at\":" + std::to_string(synced) +
                ",\"sha256\":\"" + hash + "\"}");
        std::vector<CatalogEntry> entries;
        std::string error;
        const std::string requested = mode == "language" ? english :
            mode == "source" ? "https://example.com/catalog.json" : source;
        const bool ok = service.fetchLatest(entries, error, requested);
        assert(ok == (mode != "failure"));
        if (mode == "fresh" || mode == "boundary") {
            assert(requests.size() == 1 && requests[0] == pipensx::kCatalogDiffUrl);
            assert(entries[0].title == "Original");
        } else if (mode != "failure") {
            assert(entries[0].title == "Full");
            if (mode == "missing" || mode == "language" || mode == "source" || mode == "future")
                assert(requests[0] == requested);
        } else {
            std::ifstream input(root + "/catalog/catalog.json");
            assert(std::string((std::istreambuf_iterator<char>(input)), {}) == body);
        }
        unlink((root + "/catalog/catalog.json").c_str());
        unlink((root + "/catalog/catalog.json.sync").c_str());
        rmdir((root + "/catalog").c_str());
        rmdir(root.c_str());
    }
}

static void testCollections() {
    using namespace pipensx;
    std::vector<CatalogCollectionItem> items;
    assert(!parseCatalogCollection("{}", items));
    assert(parseCatalogCollection(R"([
        {"title_id":"0100AAAA00000000","metacritic":90},
        {"title_id":"0100BBBB00000000","metacritic":null},
        {"title_id":"0100CCCC00000000"},
        {"title_id":"invalid","metacritic":99},
        {"title_id":"0100DDDD00000000","metacritic":101},
        {"title_id":"0100EEEE00000000","metacritic":"85"}
    ])", items));
    assert(items.size() == 5);
    assert(items[0].metacritic == 90);
    for (size_t i = 1; i < items.size(); ++i) assert(!items[i].metacritic);
    std::vector<CatalogEntry> entries(4);
    for (size_t i = 0; i < entries.size(); ++i) {
        entries[i].infoHash = std::string(40, 'a' + i);
        entries[i].title = "Localized " + std::to_string(i);
    }
    entries[0].titleId = "0100aaaa00000000";
    entries[1].titleId = "0100BBBB00000000";
    entries[2].titleId = "0100FFFF00000000";
    entries[2].titles.push_back({"0100AAAA00000000", "", ""});
    entries[3].titleId = "0100111100000000";
    joinCatalogCollection(entries, "top_100", items);
    joinCatalogCollection(entries, "top_100", items);
    assert(entries[0].metacritic == 90 && entries[0].collections.size() == 1);
    assert(!entries[1].metacritic && entries[1].collections.size() == 1);
    assert(!entries[2].metacritic && entries[2].collections.size() == 1);
    assert(entries[3].collections.empty());
    entries[1].metacritic = 70;
    entries.push_back(entries[0]);
    CatalogBrowseRequest request;
    request.catalog = std::make_shared<const std::vector<CatalogEntry>>(entries);
    request.collection = "top_100";
    request.sort = CatalogSortMode::Metacritic;
    CatalogBrowseResult result;
    assert(buildCatalogBrowse(request, result));
    assert(result.count == 3 && result.indices[0] == 0);
    assert(result.titles[0].find("Localized") != std::string::npos);
    request.sortReversed = true;
    assert(buildCatalogBrowse(request, result));
    assert(result.indices[0] == 1 && result.indices[1] == 0 && result.indices[2] == 2);

    char temporary[] = "/tmp/pipensx-collections-XXXXXX";
    const char* directory = mkdtemp(temporary);
    assert(directory);
    const std::string root = directory;
    bool offline = false;
    CatalogService service(root, {}, [&](const std::string& url, std::string& body,
            std::string& error, const std::string&, const std::atomic<bool>*,
            const CatalogService::ProgressCallback&) {
        if (url == "https://example.com/catalog.json") {
            body = R"([{"title":"Название","title_id":"0100AAAA00000000","magnet":"magnet:?xt=urn:btih:1111111111111111111111111111111111111111&tr=http://bt.t-ru.org/ann?magnet"}])";
            return true;
        }
        if (offline) { error = "offline"; return false; }
        if (url.find("top_100.json") != std::string::npos) {
            body = R"([{"title":"English source name","title_id":"0100AAAA00000000","metacritic":90}])";
            return true;
        }
        body = "broken"; return true;
    });
    CatalogSnapshot snapshot;
    std::string error;
    assert(service.fetchLatest(snapshot, error, "https://example.com/catalog.json"));
    assert(snapshot.entries.size() == 1 && snapshot.entries[0].metacritic == 90);
    assert(snapshot.entries[0].title == "Название");
    offline = true;
    assert(service.fetchLatest(snapshot, error, "https://example.com/catalog.json"));
    assert(snapshot.entries[0].metacritic == 90);
    CatalogService restarted(root);
    assert(restarted.prepareInitialSnapshot(snapshot, error));
    assert(snapshot.entries[0].metacritic == 90);
    assert(snapshot.entries[0].collections == std::vector<std::string>{"top_100"});
    unlink((root + "/catalog/collections/top_100.json").c_str());
    unlink((root + "/catalog/catalog.json").c_str());
    unlink((root + "/catalog/catalog.json.sync").c_str());
    rmdir((root + "/catalog/collections").c_str());
    rmdir((root + "/catalog").c_str());
    rmdir(root.c_str());
}

static void testAuxiliaryMirrors() {
    for (const char* preferred : {pipensx::kCatalogCollectionBaseUrl,
                                  pipensx::kCatalogGitLabBaseUrl,
                                  pipensx::kCatalogGitVerseBaseUrl}) {
        char temporary[] = "/tmp/pipensx-aux-mirrors-XXXXXX";
        const char* directory = mkdtemp(temporary);
        assert(directory);
        const std::string root = directory;
        const std::string source = std::string(preferred) + "FR_catalog.json";
        std::vector<std::string> requests;
        CatalogService service(root, {}, [&](const std::string& url, std::string& body,
                std::string& error, const std::string& original,
                const std::atomic<bool>*, const CatalogService::ProgressCallback&) {
            assert(CatalogService::isTrustedSource(url, original));
            if (url == source) {
                body = R"([{"title":"Game","topic_id":"42","title_id":"0100AAAA00000000","magnet":"magnet:?xt=urn:btih:1111111111111111111111111111111111111111&tr=http://bt.t-ru.org/ann?magnet"}])";
                return true;
            }
            requests.push_back(url);
            if (url == std::string(pipensx::kCatalogGitVerseBaseUrl) + "switch_games_stats.json") {
                body = R"({"42":{"seeds":4,"leeches":2}})";
                return true;
            }
            if (url == std::string(pipensx::kCatalogGitVerseBaseUrl) + "top_100.json") {
                body = R"([{"title_id":"0100AAAA00000000","metacritic":90}])";
                return true;
            }
            if (url.rfind(pipensx::kCatalogGitLabBaseUrl, 0) == 0) {
                body = "<html>error</html>";
                return true;
            }
            error = "offline";
            return false;
        });
        pipensx::CatalogSnapshot snapshot;
        std::string error;
        assert(service.fetchLatest(snapshot, error, source));
        assert(snapshot.entries.size() == 1);
        assert(snapshot.entries[0].hasPeerCount && snapshot.entries[0].peerCount == 6);
        assert(snapshot.entries[0].metacritic == 90);
        assert(snapshot.entries[0].collections == std::vector<std::string>{"top_100"});
        const std::string expectedFirst = preferred == pipensx::kCatalogCollectionBaseUrl
            ? pipensx::kCatalogStatsUrl : std::string(preferred) + "switch_games_stats.json";
        assert(requests.front() == expectedFirst);
        assert(std::system(("rm -rf " + root).c_str()) == 0);
    }
}

static void testCatalogStatsCache() {
    char temporary[] = "/tmp/pipensx-stats-XXXXXX";
    const char* directory = mkdtemp(temporary);
    assert(directory);
    const std::string root = directory;
    std::string stats = R"({"42":{"seeds":73,"leeches":15},"43":{"seeds":0,"leeches":0},"44":{"seeds":-1,"leeches":3},"45":{"seeds":4294967295,"leeches":1},"46":{"seeds":"5","leeches":2},"47":{"seeds":3}})";
    bool offline = false;
    int requests = 0;
    CatalogService service(root, {}, [&](const std::string& url,
            std::string& body, std::string& error, const std::string&,
            const std::atomic<bool>*, const CatalogService::ProgressCallback&) {
        if (url == pipensx::kCatalogStatsUrl) {
            ++requests;
            if (offline) { error = "offline"; return false; }
            body = stats;
            return true;
        }
        if (url != "https://example.com/catalog.json") return false;
        nlohmann::json catalog = nlohmann::json::array();
        for (unsigned topic = 42; topic <= 48; ++topic) {
            char hash[41];
            std::snprintf(hash, sizeof(hash), "%040u", topic);
            catalog.push_back({{"title", "Game"}, {"topic_id", std::to_string(topic)},
                {"magnet", std::string("magnet:?xt=urn:btih:") + hash +
                    "&tr=http://bt.t-ru.org/ann?magnet"}});
        }
        body = catalog.dump();
        return true;
    });
    std::vector<CatalogEntry> entries;
    std::string error;
    auto check = [&](const std::vector<CatalogEntry>& values) {
        assert(values.size() == 7);
        for (const auto& entry : values) {
            assert(entry.hasPeerCount == (entry.topicId == 42 || entry.topicId == 43));
            assert(entry.peerCount == (entry.topicId == 42 ? 88u : 0u));
        }
    };
    assert(service.fetchLatest(entries, error, "https://example.com/catalog.json"));
    check(entries);
    stats = "broken";
    assert(service.fetchLatest(entries, error, "https://example.com/catalog.json"));
    check(entries);
    offline = true;
    pipensx::CatalogSnapshot snapshot;
    assert(service.fetchLatest(snapshot, error, "https://example.com/catalog.json"));
    check(snapshot.entries);
    const int beforeLoad = requests;
    CatalogService restarted(root);
    assert(restarted.load(error));
    check(restarted.entries());
    assert(requests == beforeLoad);
    const int cleanup = std::system(("rm -rf " + root).c_str());
    assert(cleanup == 0);
}

void testNormalizeImageUrl() {
    assert(GameMetadataService::normalizeImageUrl(
               "https://i90.fastpic.ru/thumb/2019/0721/b6/abc.jpeg") ==
           "https://i90.fastpic.org/thumb/2019/0721/b6/abc.jpeg");
    assert(GameMetadataService::normalizeImageUrl(
               "http://i90.FASTPIC.RU/big/2019/0721/b6/abc.jpeg") ==
           "https://i90.FASTPIC.org/big/2019/0721/b6/abc.jpeg");
    assert(GameMetadataService::normalizeImageUrl(
               "https://fastpic.ru/view/123.jpg") ==
           "https://fastpic.org/view/123.jpg");
    assert(GameMetadataService::normalizeImageUrl(
               "https://i128.fastpic.org/thumb/abc.jpeg") ==
           "https://i128.fastpic.org/thumb/abc.jpeg");
    assert(GameMetadataService::normalizeImageUrl(
               "https://notfastpic.ru/img/fastpic.ru.jpg") ==
           "https://notfastpic.ru/img/fastpic.ru.jpg");
    assert(GameMetadataService::normalizeImageUrl(
               "https://wsrv.nl/?url=https://img-eshop.cdn.nintendo.net/i/"
               "4f74fbbab423aba0acc28f954643f112946a9c9318e9543fd1ddea4f863fea81"
               ".jpg&output=jpg") ==
           "https://img-eshop.cdn.nintendo.net/i/"
           "4f74fbbab423aba0acc28f954643f112946a9c9318e9543fd1ddea4f863fea81"
           ".jpg");
    assert(GameMetadataService::normalizeImageUrl(
               "https://images.weserv.nl/?output=jpg&url=https%3A%2F%2F"
               "img-eshop.cdn.nintendo.net%2Fi%2Fabc.jpg") ==
           "https://img-eshop.cdn.nintendo.net/i/abc.jpg");
    assert(GameMetadataService::normalizeImageUrl(
               "https://wsrv.nl/?url=img-eshop.cdn.nintendo.net/i/abc.jpg") ==
           "https://img-eshop.cdn.nintendo.net/i/abc.jpg");
    assert(GameMetadataService::normalizeImageUrl(
               "https://wsrv.nl/?url=http://i90.fastpic.ru/big/123.jpg&output=jpg") ==
           "https://i90.fastpic.org/big/123.jpg");
    assert(GameMetadataService::normalizeImageUrl("") == "");
}

void testFullResScreenshotCandidatesAndScaling() {
    // Fastpic /thumb/ URLs expand to /big/ (.jpg, .png) with /thumb/ fallback.
    {
        const auto c = GameMetadataService::fullResImageCandidates(
            "https://i120.fastpic.org/thumb/2022/1025/b7/58246874e956795f2c48299474a150b7.jpeg");
        assert(c.size() == 3);
        assert(c[0] == "https://i120.fastpic.org/big/2022/1025/b7/58246874e956795f2c48299474a150b7.jpg");
        assert(c[1] == "https://i120.fastpic.org/big/2022/1025/b7/58246874e956795f2c48299474a150b7.png");
        assert(c[2] == "https://i120.fastpic.org/thumb/2022/1025/b7/58246874e956795f2c48299474a150b7.jpeg");
    }
    // Legacy fastpic.ru + wsrv.nl proxy unwraps and still upgrades /thumb/ -> /big/.
    {
        const auto c = GameMetadataService::fullResImageCandidates(
            "https://wsrv.nl/?url=http://i90.fastpic.ru/thumb/2019/0721/b6/abc.jpeg&output=jpg");
        assert(c.size() == 3);
        assert(c[0] == "https://i90.fastpic.org/big/2019/0721/b6/abc.jpg");
        assert(c[1] == "https://i90.fastpic.org/big/2019/0721/b6/abc.png");
        assert(c[2] == "https://i90.fastpic.org/thumb/2019/0721/b6/abc.jpeg");
    }
    // Anti-hotlink '_' fastpic thumbs stay on /thumb/ (no wasted /big/ HTML probes).
    {
        const auto c = GameMetadataService::fullResImageCandidates(
            "https://i114.fastpic.org/thumb/2020/1106/04/_7a73e3a5.jpeg");
        assert(c.size() == 1);
        assert(c[0] == "https://i114.fastpic.org/thumb/2020/1106/04/_7a73e3a5.jpeg");
    }
    // Nintendo eShop screenshots stay single-URL.
    {
        const auto c = GameMetadataService::fullResImageCandidates(
            "https://img-eshop.cdn.nintendo.net/i/abc123.jpg");
        assert(c.size() == 1);
        assert(c[0] == "https://img-eshop.cdn.nintendo.net/i/abc123.jpg");
    }
    // imageban /thumbs/ upgrades to /out/ with fallback.
    {
        const auto c = GameMetadataService::fullResImageCandidates(
            "https://i2.imageban.ru/thumbs/2023.07.29/e361e5d9.jpg");
        assert(c.size() == 3);
        assert(c[0] == "https://i2.imageban.ru/out/2023.07.29/e361e5d9.jpg");
        assert(c[1] == "https://i2.imageban.ru/out/2023.07.29/e361e5d9.png");
        assert(c[2] == "https://i2.imageban.ru/thumbs/2023.07.29/e361e5d9.jpg");
    }
    assert(GameMetadataService::fullResImageCandidates("").empty());

    // 1920x1080 decoded at kImageDimFull (1280) must land on exact 1280x720
    // (not 960x540 from integer 2x decimation).
    char temporary[] = "/tmp/pipensx-fullscale-XXXXXX";
    const char* directory = mkdtemp(temporary);
    assert(directory);
    const std::string root = directory;
    const std::string source = root + "/shot1080p.bmp";
    {
        constexpr int width = 1920;
        constexpr int height = 1080;
        // 8-bit indexed BMP (~2.07 MB < 3 MB kMaxImageBytes) with solid RGB(40, 140, 220).
        constexpr size_t paletteBytes = 4 * 256;
        constexpr size_t dataOffset = 54 + paletteBytes;
        const size_t totalBytes = dataOffset + static_cast<size_t>(width) * height;
        std::vector<uint8_t> bmp(totalBytes, 0);
        auto put32 = [&](size_t offset, uint32_t value) {
            for (int b = 0; b < 4; ++b)
                bmp[offset + b] = static_cast<uint8_t>(value >> (b * 8));
        };
        bmp[0] = 'B';
        bmp[1] = 'M';
        put32(2, static_cast<uint32_t>(totalBytes));
        put32(10, static_cast<uint32_t>(dataOffset));
        put32(14, 40);
        put32(18, width);
        put32(22, height);
        bmp[26] = 1;
        bmp[28] = 8; // 8 bpp indexed
        put32(46, 256);
        // Palette entry 0: BGRX = (220, 140, 40, 0) -> RGB(40, 140, 220).
        bmp[54 + 0] = 220;
        bmp[54 + 1] = 140;
        bmp[54 + 2] = 40;
        bmp[54 + 3] = 0;
        std::ofstream output(source, std::ios::binary);
        output.write(reinterpret_cast<const char*>(bmp.data()),
                     static_cast<std::streamsize>(bmp.size()));
        assert(output.good());
    }
    {
        GameMetadataService service(root, root + "/missing.json");
        std::mutex mutex;
        std::condition_variable ready;
        bool done = false;
        GameMetadataService::ImageData result;
        service.requestImage(
            source,
            [&](GameMetadataService::ImageData data) {
                std::lock_guard<std::mutex> lock(mutex);
                result = std::move(data);
                done = true;
                ready.notify_all();
            },
            GameMetadataService::kImageDimFull);
        std::unique_lock<std::mutex> lock(mutex);
        assert(ready.wait_for(lock, std::chrono::seconds(10),
                              [&] { return done; }));
        assert(result);
        assert(result->width == 1280 && result->height == 720);
        assert(result->pixels.size() == 1280u * 720u * 4u);
        assert(result->pixels[0] == 40 && result->pixels[1] == 140 &&
               result->pixels[2] == 220 && result->pixels[3] == 255);
    }
    const int cleanup = std::system(("rm -rf " + root).c_str());
    assert(cleanup == 0);
}

void testCatalogTlsCertificateErrorHint() {
    const std::string peerErr =
        pipensx::formatCatalogCurlError(CURLE_PEER_FAILED_VERIFICATION);
    assert(peerErr.find("Catalog network error: ") == 0);
    assert(peerErr.find(curl_easy_strerror(CURLE_PEER_FAILED_VERIFICATION)) !=
           std::string::npos);
    assert(peerErr.find("System Settings -> System -> Date and Time") !=
           std::string::npos);
    assert(peerErr.find("NTP") != std::string::npos);
    assert(pipensx::isCatalogTlsCertificateError(peerErr));

    const std::string cacertErr =
        pipensx::formatCatalogCurlError(CURLE_SSL_CACERT);
    assert(cacertErr.find("System Settings -> System -> Date and Time") !=
           std::string::npos);
    assert(pipensx::isCatalogTlsCertificateError(cacertErr));

    const std::string dnsErr =
        pipensx::formatCatalogCurlError(CURLE_COULDNT_RESOLVE_HOST);
    assert(dnsErr == std::string("Catalog network error: ") +
                         curl_easy_strerror(CURLE_COULDNT_RESOLVE_HOST));
    assert(dnsErr.find("Date and Time") == std::string::npos);
    assert(!pipensx::isCatalogTlsCertificateError(dnsErr));

    assert(pipensx::isCatalogTlsCertificateError(
        "All catalog mirrors failed. Primary: " + peerErr));
    assert(pipensx::isCatalogTlsCertificateError(
        "Catalog network error: Peer certificate cannot be authenticated with "
        "given CA certificates"));
    assert(pipensx::isCatalogTlsCertificateError(
        "couldn't verify server certification"));
    assert(!pipensx::isCatalogTlsCertificateError(
        "All catalog mirrors failed. Primary: Catalog server returned HTTP 503."));
}

void testRussianLanguageFilterAndSort() {
    auto entries = std::make_shared<std::vector<CatalogEntry>>();

    CatalogEntry enOnly;
    enOnly.infoHash = "1111111111111111111111111111111111111111";
    enOnly.title = "English Game [NSP]";
    enOnly.titleId = "0100000000001000";
    enOnly.languagesInterface = {"en", "ja"};
    enOnly.languagesVoice = {"en"};
    enOnly.peerCount = 500;
    entries->push_back(enOnly);

    CatalogEntry ruTextV2;
    ruTextV2.infoHash = "2222222222222222222222222222222222222222";
    ruTextV2.title = "Ru Text Game [NSP]";
    ruTextV2.titleId = "0100000000002000";
    ruTextV2.languagesInterface = {"en", "ru"};
    ruTextV2.languagesVoice = {"en"};
    ruTextV2.peerCount = 100;
    entries->push_back(ruTextV2);

    CatalogEntry ruVoiceLegacy;
    ruVoiceLegacy.infoHash = "3333333333333333333333333333333333333333";
    ruVoiceLegacy.title = "Ru Voice Legacy [NSP]";
    ruVoiceLegacy.titleId = "0100000000003000";
    ruVoiceLegacy.interfaceLang = "English";
    ruVoiceLegacy.voiceLang = "Русский, Английский";
    ruVoiceLegacy.peerCount = 50;
    entries->push_back(ruVoiceLegacy);

    CatalogEntry ruFull;
    ruFull.infoHash = "4444444444444444444444444444444444444444";
    ruFull.title = "Ru Full Game [NSP]";
    ruFull.titleId = "0100000000004000";
    ruFull.languagesInterface = {"RU"};
    ruFull.languagesVoice = {"ru-RU"};
    ruFull.peerCount = 10;
    entries->push_back(ruFull);

    assert(!pipensx::catalogEntryHasRussianText(enOnly));
    assert(!pipensx::catalogEntryHasRussianVoice(enOnly));
    assert(pipensx::catalogEntryHasRussianText(ruTextV2));
    assert(!pipensx::catalogEntryHasRussianVoice(ruTextV2));
    assert(!pipensx::catalogEntryHasRussianText(ruVoiceLegacy));
    assert(pipensx::catalogEntryHasRussianVoice(ruVoiceLegacy));
    assert(pipensx::catalogEntryHasRussianText(ruFull));
    assert(pipensx::catalogEntryHasRussianVoice(ruFull));

    pipensx::CatalogBrowseRequest req;
    req.catalog = entries;
    req.section = pipensx::CatalogSection::Games;
    req.sort = pipensx::CatalogSortMode::Popular;

    pipensx::CatalogBrowseResult res;
    req.languageFilter = {};
    assert(pipensx::buildCatalogBrowse(req, res));
    assert(res.indices.size() == 4);
    assert((res.availableLanguages ==
            std::vector<std::string>{"en", "ru", "ja"}));

    req.languageFilter = {"ru", pipensx::LanguageFilterScope::Any};
    assert(pipensx::buildCatalogBrowse(req, res));
    assert(res.indices.size() == 3);

    req.languageFilter = {"ru", pipensx::LanguageFilterScope::Text};
    assert(pipensx::buildCatalogBrowse(req, res));
    assert(res.indices.size() == 2);
    assert(res.indices[0] == 1 && res.indices[1] == 3);

    req.languageFilter = {"ru", pipensx::LanguageFilterScope::Voice};
    assert(pipensx::buildCatalogBrowse(req, res));
    assert(res.indices.size() == 2);
    assert(res.indices[0] == 2 && res.indices[1] == 3);

    // RussianFirst sort: Voice+Text (3) > Voice (2) > Text (1) > None (0).
    req.languageFilter = {};
    req.sort = pipensx::CatalogSortMode::RussianFirst;
    assert(pipensx::buildCatalogBrowse(req, res));
    assert(res.indices.size() == 4);
    assert(res.indices[0] == 3);
    assert(res.indices[1] == 2);
    assert(res.indices[2] == 1);
    assert(res.indices[3] == 0);

    // Multilingual filter (#140): English must exclude Russian-only,
    // Spanish-only, and Japanese-only entries, and never treat "Multi" as match.
    auto multi = std::make_shared<std::vector<CatalogEntry>>();
    auto addLegacy = [&](const char* hash, const char* tid, const char* iface,
                         const char* voice) {
        CatalogEntry e;
        e.infoHash = hash;
        e.title = "Game [NSP]";
        e.titleId = tid;
        e.interfaceLang = iface;
        e.voiceLang = voice;
        multi->push_back(e);
    };
    addLegacy("1000000000000000000000000000000000000001", "0100000000001000",
              "English [ENG]", "No voiceover");
    addLegacy("1000000000000000000000000000000000000002", "0100000000002000",
              "Russian [RUS]", "Russian");
    addLegacy("1000000000000000000000000000000000000003", "0100000000003000",
              "Español [Multi 5]", "None");
    addLegacy("1000000000000000000000000000000000000004", "0100000000004000",
              "Inglés [ENG]", "Japanese, English");
    addLegacy("1000000000000000000000000000000000000005", "0100000000005000",
              "俄语, 英语 [RUS / ENG]", "Japanese");
    addLegacy("1000000000000000000000000000000000000006", "0100000000006000",
              "Français, Deutsch, Português", "No voiceover");
    CatalogEntry bcp47;
    bcp47.infoHash = "1000000000000000000000000000000000000007";
    bcp47.title = "BCP47 [NSP]";
    bcp47.titleId = "0100000000007000";
    bcp47.languagesInterface = {"pt-BR", "zh-Hans", "ko"};
    multi->push_back(bcp47);

    pipensx::CatalogBrowseRequest mreq;
    mreq.catalog = multi;
    mreq.section = pipensx::CatalogSection::Games;
    mreq.sort = pipensx::CatalogSortMode::Popular;

    mreq.languageFilter = {"en", pipensx::LanguageFilterScope::Text};
    assert(pipensx::buildCatalogBrowse(mreq, res));
    assert(res.indices.size() == 3); // 0, 3, 4
    assert((res.availableLanguages ==
            std::vector<std::string>{"en", "ru", "ja", "es", "fr", "de",
                                     "pt", "zh", "ko"}));

    mreq.languageFilter = {"en", pipensx::LanguageFilterScope::Voice};
    assert(pipensx::buildCatalogBrowse(mreq, res));
    assert(res.indices.size() == 1 && res.indices[0] == 3);

    mreq.languageFilter = {"es", pipensx::LanguageFilterScope::Any};
    assert(pipensx::buildCatalogBrowse(mreq, res));
    assert(res.indices.size() == 1 && res.indices[0] == 2);

    mreq.languageFilter = {"ja", pipensx::LanguageFilterScope::Voice};
    assert(pipensx::buildCatalogBrowse(mreq, res));
    assert(res.indices.size() == 2);

    mreq.languageFilter = {"zh", pipensx::LanguageFilterScope::Text};
    assert(pipensx::buildCatalogBrowse(mreq, res));
    assert(res.indices.size() == 1 && res.indices[0] == 6);

    mreq.languageFilter = {"ko", pipensx::LanguageFilterScope::Any};
    assert(pipensx::buildCatalogBrowse(mreq, res));
    assert(res.indices.size() == 1 && res.indices[0] == 6);

    mreq.languageFilter = {"pt", pipensx::LanguageFilterScope::Text};
    assert(pipensx::buildCatalogBrowse(mreq, res));
    assert(res.indices.size() == 2); // 5 ("Português") and 6 ("pt-BR")
}

static void testStorefrontTitles() {
    using pipensx::ui::storefront::cleanStorefrontGameTitle;
    assert(cleanStorefrontGameTitle("Mario Kart 8 Deluxe (MK8D) + DLC [NSZ][ENG]") ==
           "Mario Kart 8 Deluxe");
    assert(cleanStorefrontGameTitle("Super Mario 3D World + Bowser's Fury [NSP]") ==
           "Super Mario 3D World + Bowser's Fury");
    assert(cleanStorefrontGameTitle("Игра (Deluxe Edition) [RUS/Multi10]") ==
           "Игра (Deluxe Edition)");
    assert(cleanStorefrontGameTitle("Super Smash Bros Ultimate (SSBU) + 99 DLC") ==
           "Super Smash Bros Ultimate");
    assert(cleanStorefrontGameTitle("Game + 2 Adventures") == "Game + 2 Adventures");
    assert(cleanStorefrontGameTitle("[NSZ]") == "[NSZ]");
}

void testEtagHeaderParsing() {
    assert(CatalogService::parseEtagHeader("ETag: \"abc123\"\r\n") == "\"abc123\"");
    assert(CatalogService::parseEtagHeader("etag:   W/\"weak-1\"  \n") == "W/\"weak-1\"");
    assert(CatalogService::parseEtagHeader("Content-Type: application/json\r\n").empty());
    assert(CatalogService::parseEtagHeader("ETag:   \r\n").empty());
    assert(CatalogService::parseEtagHeader("ETag: \"bad\x01val\"\r\n").empty());
    assert(CatalogService::parseEtagHeader("ETag: " + std::string(260, 'a') + "\r\n").empty());
}

void testJsDelivrAuxiliaryFallback() {
    using pipensx::kCatalogDiffUrl;
    using pipensx::kCatalogJsDelivrCollectionBaseUrl;
    using pipensx::kCatalogJsDelivrStatsUrl;
    using pipensx::kCatalogStatsUrl;
    using pipensx::kDefaultCatalogUrl;
    const auto diffUrls =
        pipensx::catalogAuxiliaryUrls("catalog_diff.json", kDefaultCatalogUrl);
    assert(diffUrls.front() == kCatalogDiffUrl);
    assert(std::find(diffUrls.begin(), diffUrls.end(),
                     std::string(kCatalogJsDelivrCollectionBaseUrl) +
                         "catalog_diff.json") != diffUrls.end());

    const auto statsUrls =
        pipensx::catalogAuxiliaryUrls("switch_games_stats.json",
                                      kDefaultCatalogUrl);
    assert(statsUrls.front() == kCatalogStatsUrl);
    assert(std::find(statsUrls.begin(), statsUrls.end(),
                     kCatalogJsDelivrStatsUrl) != statsUrls.end());

    const auto topUrls =
        pipensx::catalogAuxiliaryUrls("top_100.json", kDefaultCatalogUrl);
    assert(std::find(topUrls.begin(), topUrls.end(),
                     std::string(kCatalogJsDelivrCollectionBaseUrl) +
                         "top_100.json") != topUrls.end());

    assert(CatalogService::isTrustedSource(
        std::string(kCatalogJsDelivrCollectionBaseUrl) + "catalog_diff.json",
        kCatalogDiffUrl));
    assert(!CatalogService::isTrustedSource(
        std::string(kCatalogJsDelivrCollectionBaseUrl) + "RU_catalog.json",
        kDefaultCatalogUrl));
    assert(!CatalogService::isTrustedSource(
        "https://cdn.jsdelivr.net/gh/evil/repo@main/catalog_diff.json",
        kCatalogDiffUrl));
}

int main() {
    testStorefrontTitles();
    {
        char directory[] = "/tmp/pipensx-import-XXXXXX";
        assert(mkdtemp(directory));
        CatalogService catalog(directory, {}, [](const auto&, auto&, auto&, const auto&, const auto*, const auto&) {
            assert(false && "catalog import must not access the network");
            return false;
        });
        pipensx::CatalogSnapshot snapshot;
        std::string error;
        assert(!catalog.importJson("[]", snapshot, error));
        error.clear();
        assert(!catalog.importJson("invalid", snapshot, error));
        error.clear();
        const std::string body = R"([{"title":"Imported","magnet":"magnet:?xt=urn:btih:0123456789012345678901234567890123456789&tr=http%3A%2F%2Fbt3.t-ru.org%2Fann%3Fmagnet"}])";
        assert(catalog.importJson(body, snapshot, error));
        assert(snapshot.entries.size() == 1);
        catalog.adopt(std::move(snapshot));
        assert(catalog.findByInfoHash("0123456789012345678901234567890123456789"));
        CatalogService restored(directory);
        assert(restored.load(error));
        assert(restored.entries().size() == 1);
        unlink((std::string(directory) + "/catalog/catalog.json").c_str());
        rmdir((std::string(directory) + "/catalog").c_str());
        rmdir(directory);
    }
    testCatalogStatsCache();
    testAuxiliaryMirrors();
    testCatalogFuzzySearch();
    testCatalogSearchRankingAndDiffChips();
    runCatalogSearchBenchmarkIfRequested();
    testCollections();
    testMagnetParsing();
    testCatalogGenreCanonicalization();
    testCatalogDiffIncrementalSync();
    testCatalogDiffCacheProvenance();
    testTrustedSourceAllowlist();
    testCatalogTrustedRedirect();
    testLangegenCatalogFallbacks();
    testCatalogManifestParsing();
    testCatalogBodyVerification();
    testCatalogSizeBytesPriority();
    testAutorunBox64ProfileParsing();
    testCatalogMultiTitles();
    testCatalogUpdateVersionParsing();
    testCatalogV2FieldsParsing();
    testCatalogStructuredPackageTypePriority();
    testCatalogImageFormat();
    testCatalogDateStringTolerance();
    testCatalogV2PresentationResolution();
    testRutrackerTopicUrl();
    testCatalogParsing();
    testLangegenSchemaParsing();
    testLangegenLanguageFields();
    testBundledCatalogSnapshotLoadsWithoutNetwork();
    testMissingBundledCatalogSnapshotFallsBackToEmpty();
    testCachedCatalogSnapshotFromCache();
    testBundledMetadataSnapshotLoadsWithoutNetwork();
    testCatalogBrowseBuilder();
    testCatalogBrowseSortsAndStructure();
    testCatalogBrowseCancellationAndQueue();
    testMetadataSharedIndexSurvivesAdopt();
    testCatalogV2HealthParsing();
    testInfoDictParsing();
    testResolveFromPresetInfoDict();
    testHttpsCacheWinsMetadataRace();
    testHttpsCacheWinsMetadataRace(true);
    testHttpsCacheTorrentGetsFallbackTrackers();
    testRaceUserCancelAbortsBoth();
    testTorrentConstruction();
    testMetadataIndexParsing();
    testMetadataIndexPlayerFields();
    testFindByTitleIdBundles();
    testFindByTitleIdComboDump();
    testPreferVersionMatchPicksUpdateBundle();
    testPlayerFilterPredicate();
    testPlayerFilterCatalogFallback();
    testRussianLanguageFilterAndSort();
    testMetadataSnapshotAcceptsVerifiedIndex();
    testMetadataSnapshotRejectsTamperedIndex();
    testMetadataLoadPrefersVerifiedRuntimeCache();
    testMetadataFetchVerifiesBeforeAdoptAndFallsBackToCache();
    testMetadataLoadFallsBackWhenRuntimeCacheIsCorrupt();
    testCatalogAndMetadataRefreshAdoptIndependently();
    testCatalogRefreshInFlightGuard();
    testCancelledCatalogRefreshDoesNotPublish();
    testCatalogRefreshCancellationStopsBeforeHttpAndParse();
    testMetadataRefreshCancellationStopsBeforeDownload();
    testCatalogRefreshStampsSurviveWithoutView();
    testCatalogRowPresentationSkipsProse();
    testOptionalCatalogDataMayBeAbsent();
    testCatalogPresentationUsesGameMetadata();
    testCatalogPresentationFallsBackFieldByField();
    testCatalogPresentationPrefersCatalogNativeText();
    testCatalogDescriptionPrefixIsTrimmed();
    testCatalogGameFilterKeepsUnmatchedSwitchReleases();
    testCatalogBrowseMatchFilterRequiresTitleIdMetadata();
    testCatalogFoldForSearchHandlesRussianCase();
    testCatalogFoldedContains();
    testCatalogEntryMatchesSearch();
    testResolveCatalogFreshness();
    testCatalogAutoRefreshDue();
    testAdoptKeepsImageCacheWhenIndexUnchanged();
    testAsyncImageDiskCache();
    testOversizedImageRejectedBeforeDecode();
    testImageMemoryCache();
    testImageCacheBudgetAndLru();
    testBoxartCrop();
    testImageSizeClassesCacheSeparately();
    testImageThumbnailReusesLargerDecode();
    testImageNetworkThrottledDuringActiveTransfer();
    testLocalImageBypassesBlockedNetworkWorkers();
    testNormalizeImageUrl();
    testFullResScreenshotCandidatesAndScaling();
    testCatalogTlsCertificateErrorHint();
    testEtagHeaderParsing();
    testJsDelivrAuxiliaryFallback();
    testTrackerCancellation();
    {
        // Synthetic UltraNX entries & torrent modpack exclusion.
        CatalogEntry skyrimGame;
        skyrimGame.infoHash = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        skyrimGame.title = "The Elder Scrolls V: Skyrim [NSZ]";
        skyrimGame.titleId = "01000A10041EA000";
        skyrimGame.packageType = "nsz";

        CatalogEntry skyrimModpack;
        skyrimModpack.infoHash = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
        skyrimModpack.title = "Моды для The Elder Scrolls V: Skyrim [RUS/ENG]";
        skyrimModpack.titleId = "01000A10041EA000";
        skyrimModpack.packageType = "nsz";

        pipensx::UltraNxGameFiles unxSkyrim;
        unxSkyrim.titleId = "01000A10041EA000";
        unxSkyrim.name = "The Elder Scrolls V: Skyrim";
        unxSkyrim.hasBase = true;
        unxSkyrim.baseSize = 1000;
        unxSkyrim.baseExtension = "nsz";

        pipensx::UltraNxGameFiles unxOnly;
        unxOnly.titleId = "0100F98025BC0000";
        unxOnly.name = "UltraNX Exclusive Title";
        unxOnly.hasBase = true;
        unxOnly.baseSize = 2000;
        unxOnly.baseExtension = "nsz";
        unxOnly.releaseDate = 20261015u;

        CatalogBrowseRequest req;
        req.catalog = std::make_shared<std::vector<CatalogEntry>>(
            std::vector<CatalogEntry>{skyrimGame, skyrimModpack});
        req.section = CatalogSection::Games;
        req.ultraNxTitleIds = {"01000A10041EA000", "0100F98025BC0000"};
        req.ultraNxGames = {unxSkyrim, unxOnly};
        req.ultraNxBadge = "notUltraNX";
        req.ultraNxOnly = false;

        CatalogBrowseResult res;
        assert(buildCatalogBrowse(req, res));
        assert(res.sourceCatalog == req.catalog);
        assert(res.catalog != req.catalog);
        assert(res.count == 3);
        bool sawGame = false, sawModpack = false, sawSynthetic = false;
        for (size_t i = 0; i < res.count; ++i) {
            const CatalogEntry& e = (*res.catalog)[static_cast<size_t>(res.indices[i])];
            if (e.infoHash == skyrimGame.infoHash) {
                sawGame = true;
                assert(res.ultraNx[i] == 1);
                assert(res.badges[i] == "notUltraNX");
            } else if (e.infoHash == skyrimModpack.infoHash) {
                sawModpack = true;
                assert(res.ultraNx[i] == 0);
                assert(res.badges[i].empty());
            } else if (e.isUltraNxSynthetic()) {
                sawSynthetic = true;
                assert(e.titleId == "0100F98025BC0000");
                assert(e.infoHash == pipensx::ultraNxSyntheticInfoHash("0100F98025BC0000"));
                assert(e.year == "2026-10-15");
                assert(res.ultraNx[i] == 1);
                assert(res.badges[i] == "notUltraNX");
            }
        }
        assert(sawGame && sawModpack && sawSynthetic);

        // With ultraNxOnly == true: modpack excluded, game + synthetic kept with badge.
        req.ultraNxOnly = true;
        CatalogBrowseResult filtered;
        assert(buildCatalogBrowse(req, filtered));
        assert(filtered.sourceCatalog == req.catalog);
        assert(filtered.count == 2);
        for (size_t i = 0; i < filtered.count; ++i) {
            assert(filtered.ultraNx[i] == 1);
            assert(filtered.badges[i] == "notUltraNX");
        }
    }
    runLiveResolutionIfRequested();
    dht_engine_shutdown();
    std::puts("catalog tests passed");
    std::fflush(stdout);
    return 0;
}
