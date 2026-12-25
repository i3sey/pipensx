#include "app/catalog_presentation.hpp"
#include "app/catalog_service.hpp"
#include "app/catalog_urls.hpp"
#include "app/favorites_service.hpp"
#include "app/identity_service.hpp"
#include "app/user_collections_service.hpp"

extern "C" {
#include "core/ed25519.h"
#include "core/sha256.h"
}

#include <borealis/extern/nlohmann/json.hpp>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace pipensx;

namespace {

std::string makeTempDir() {
    std::string pattern = "/tmp/pipensx_ucol_XXXXXX";
    char* created = mkdtemp(pattern.data());
    assert(created != nullptr);
    return std::string(created);
}

std::string readAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    assert(f.good());
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string hexLower(const uint8_t* data, size_t n) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(n * 2, '0');
    for (size_t i = 0; i < n; ++i) {
        out[i * 2] = kHex[data[i] >> 4];
        out[i * 2 + 1] = kHex[data[i] & 0x0f];
    }
    return out;
}

bool decodeHex(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.size() % 2 != 0) return false;
    out.resize(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (size_t i = 0; i < out.size(); ++i) {
        int hi = nib(hex[i * 2]);
        int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string headerValue(const std::vector<std::string>& headers,
                        const std::string& name) {
    const std::string prefix = name + ": ";
    for (const auto& h : headers) {
        if (h.rfind(prefix, 0) == 0)
            return h.substr(prefix.size());
    }
    return {};
}

bool verifyRequestSignature(const UserCollectionsService::HttpRequest& req,
                            const std::string& apiPath) {
    const std::string pkHex = headerValue(req.headers, "X-PubKey");
    const std::string ts = headerValue(req.headers, "X-Timestamp");
    const std::string sigHex = headerValue(req.headers, "X-Signature");
    if (pkHex.size() != 64 || ts.empty() || sigHex.size() != 128)
        return false;

    uint8_t bodyHash[32];
    sha256(req.body.data(), req.body.size(), bodyHash);
    const std::string canonical = req.method + "\n" + apiPath + "\n" + ts + "\n" +
                                  hexLower(bodyHash, sizeof(bodyHash));

    std::vector<uint8_t> pk, sig;
    if (!decodeHex(pkHex, pk) || !decodeHex(sigHex, sig))
        return false;
    return ed25519_verify(sig.data(),
                          reinterpret_cast<const uint8_t*>(canonical.data()),
                          canonical.size(),
                          pk.data());
}

void testIdentityService(const std::string& dir) {
    std::string err;
    std::string pk1;
    {
        IdentityService id(dir);
        // Constructor must not create identity.json eagerly.
        assert(!fs::exists(dir + "/identity.json"));
        assert(!id.hasIdentity());

        // Missing file load is OK and stays uninitialized.
        assert(id.load(err));
        assert(!id.hasIdentity());
        assert(!fs::exists(dir + "/identity.json"));

        // Setting author before keygen persists in memory and carries over.
        assert(!id.setAuthor("", err));
        assert(id.setAuthor("Alice", err));
        assert(id.author() == "Alice");
        assert(!fs::exists(dir + "/identity.json"));

        // First signRequest lazily generates & persists keypair.
        SignedHeaders h;
        const std::string body = "{\"hello\":\"world\"}";
        assert(id.signRequest("POST", "/v1/collections", body, h, err, 1766123456));
        assert(id.hasIdentity());
        assert(fs::exists(dir + "/identity.json"));
        assert(h.pubkey.size() == 64);
        assert(h.timestamp == "1766123456");
        assert(h.signature.size() == 128);
        pk1 = h.pubkey;

        // Verify JSON schema verbatim.
        Json saved = Json::parse(readAll(dir + "/identity.json"));
        assert(saved["schema_version"] == 1);
        assert(saved["pubkey"] == pk1);
        assert(saved["seed"].get<std::string>().size() == 64);
        assert(saved["author"] == "Alice");
        assert(!saved["created_at"].get<std::string>().empty());

        // Verify canonical Ed25519 signature.
        uint8_t digest[32];
        sha256(body.data(), body.size(), digest);
        const std::string canonical = "POST\n/v1/collections\n1766123456\n" +
                                      hexLower(digest, sizeof(digest));
        std::vector<uint8_t> pkBytes, sigBytes;
        assert(decodeHex(h.pubkey, pkBytes));
        assert(decodeHex(h.signature, sigBytes));
        assert(ed25519_verify(sigBytes.data(),
                              reinterpret_cast<const uint8_t*>(canonical.data()),
                              canonical.size(), pkBytes.data()));

        // Clock offset applies to X-Timestamp.
        id.setClockOffsetSec(1200);
        assert(id.clockOffsetSec() == 1200);
        SignedHeaders h2;
        assert(id.signRequest("DELETE", "/v1/collections/test-1234", "", h2, err, 1766123456));
        assert(h2.timestamp == "1766124656");
    }

    // Reload from disk preserves keypair and author.
    IdentityService reloaded(dir);
    assert(reloaded.load(err));
    assert(reloaded.hasIdentity());
    assert(reloaded.pubkey() == pk1);
    assert(reloaded.author() == "Alice");
    assert(reloaded.setAuthor("Bob", err));
    assert(reloaded.author() == "Bob");
}

void testValidationHelpers() {
    assert(UserCollectionsService::isValidCollectionId("cozy-coop-1a2b3c4d"));
    assert(UserCollectionsService::isValidCollectionId("abc"));
    assert(!UserCollectionsService::isValidCollectionId("ab"));
    assert(!UserCollectionsService::isValidCollectionId("-bad-id"));
    assert(!UserCollectionsService::isValidCollectionId("UpperCase"));
    assert(!UserCollectionsService::isValidCollectionId("bad space"));

    assert(UserCollectionsService::normalizeTitleId("01006A800016E000") == "01006a800016e000");
    assert(UserCollectionsService::normalizeTitleId(" 0100000000010000 ") == "0100000000010000");
    assert(UserCollectionsService::normalizeTitleId("0000000000000000").empty());
    assert(UserCollectionsService::normalizeTitleId("0100").empty());
    assert(UserCollectionsService::normalizeTitleId("010000000001000g").empty());

    assert(UserCollectionsService::containsForbiddenContent("visit https://example.com"));
    assert(UserCollectionsService::containsForbiddenContent("http://foo"));
    assert(UserCollectionsService::containsForbiddenContent("magnet:?xt=urn:btih:123"));
    assert(UserCollectionsService::containsForbiddenContent("ftp://files"));
    assert(UserCollectionsService::containsForbiddenContent("game.nsp"));
    assert(UserCollectionsService::containsForbiddenContent("game.XCI here"));
    assert(UserCollectionsService::containsForbiddenContent("pack.torrent!"));
    assert(!UserCollectionsService::containsForbiddenContent("Best indie games of 2026"));
    assert(!UserCollectionsService::containsForbiddenContent("cozy.games.inspect"));

    const std::string gen = UserCollectionsService::generateCollectionId("Cozy Couch Co-op!");
    assert(UserCollectionsService::isValidCollectionId(gen));
    assert(gen.rfind("cozy-couch-co-op-", 0) == 0);

    // Note validation & constants.
    assert(UserCollectionsService::kMaxNoteChars == 120);
    assert(UserCollectionsService::kMaxRequestBodyBytes == 32768);
    std::string noteErr;
    assert(UserCollectionsService::isValidNote("", noteErr));
    assert(UserCollectionsService::isValidNote("   ", noteErr));
    assert(UserCollectionsService::isValidNote("Best co-op campaign ever!", noteErr));
    assert(UserCollectionsService::isValidNote(std::string(120, 'a'), noteErr));
    assert(!UserCollectionsService::isValidNote(std::string(121, 'a'), noteErr));
    // 120 two-byte Cyrillic UTF-8 code points (240 bytes) must be accepted.
    std::string cyr120;
    for (int i = 0; i < 120; ++i) cyr120 += "\xD0\xB0";
    assert(cyr120.size() == 240);
    assert(UserCollectionsService::isValidNote(cyr120, noteErr));
    assert(!UserCollectionsService::isValidNote(cyr120 + "\xD0\xB0", noteErr));
    assert(!UserCollectionsService::isValidNote("line1\nline2", noteErr));
    assert(!UserCollectionsService::isValidNote("line1\rline2", noteErr));
    assert(!UserCollectionsService::isValidNote(std::string("bad\x07" "bell", 8), noteErr));
    assert(!UserCollectionsService::isValidNote("see https://example.com", noteErr));
    assert(!UserCollectionsService::isValidNote("grab magnet:?xt=urn:btih:123", noteErr));
    assert(!UserCollectionsService::isValidNote("dump.nsp inside", noteErr));

    std::unordered_map<std::string, std::string> noteMap{{"01006a800016e000", "Play first"}};
    assert(UserCollectionsService::noteForTitle(noteMap, "01006A800016E000") == "Play first");
    assert(UserCollectionsService::noteForTitle(noteMap, "0100000000010000").empty());
    assert(UserCollectionsService::noteForTitle(noteMap, "invalid").empty());
}

void testLocalCrudAndExportImport(const std::string& dir) {
    IdentityService identity(dir);
    UserCollectionsService svc(dir, &identity);
    assert(!fs::exists(dir + "/user_collections.json"));

    std::string err;
    assert(svc.load(err));
    const uint64_t g0 = svc.generation();

    auto created = svc.createLocal(
        "Cozy Co-op", "Best couch games", "Alice",
        {"0100000000010000", "01006A800016E000", "0100000000010000"}, err);
    assert(created.has_value());
    assert(created->titleIds.size() == 2);
    assert(created->titleIds[0] == "0100000000010000");
    assert(created->titleIds[1] == "01006a800016e000");
    assert(svc.generation() > g0);

    // Reject forbidden content.
    assert(!svc.createLocal("Bad", "https://spam.example", "Alice", {}, err).has_value());
    assert(!svc.createLocal("Bad.nsp", "", "Alice", {}, err).has_value());

    // Toggle / add / remove / query.
    bool added = false;
    assert(svc.toggleTitle(created->id, "01007EF00011E000", err, &added));
    assert(added);
    assert(svc.collectionsContainingTitle("01007ef00011e000").size() == 1);
    assert(svc.toggleTitle(created->id, "01007EF00011E000", err, &added));
    assert(!added);
    assert(svc.collectionsContainingTitle("01007ef00011e000").empty());
    assert(svc.addTitle(created->id, "01007ef00011e000", err));
    assert(svc.removeTitle(created->id, "01007ef00011e000", err));

    // Update.
    assert(svc.updateLocal(created->id, "Cozy Co-op v2", "Updated", "Alice",
                           {"0100000000010000"}, err));
    auto found = svc.findLocal(created->id);
    assert(found && found->title == "Cozy Co-op v2" && found->titleIds.size() == 1);

    // Portable JSON export + file export + import.
    const std::string exported = svc.exportCollectionJson(created->id, err);
    assert(!exported.empty());
    Json ej = Json::parse(exported);
    assert(ej["schema_version"] == 1);
    assert(ej["id"] == created->id);
    assert(!ej.contains("seed"));

    std::string exportPath;
    assert(svc.exportCollectionToFile(created->id, exportPath, err));
    assert(fs::exists(exportPath));

    // Delete and re-import from directory.
    assert(svc.deleteLocal(created->id, err));
    assert(!svc.findLocal(created->id).has_value());
    assert(svc.importCollectionsFromDirectory(err) == 1);
    assert(svc.findLocal(created->id).has_value());

    // Reload from disk.
    UserCollectionsService reloaded(dir, &identity);
    assert(reloaded.load(err));
    assert(reloaded.listLocal().size() == 1);
    assert(reloaded.listLocal()[0].id == created->id);
}

void testNotesLifecycleAndImportExport(const std::string& dir) {
    IdentityService identity(dir);
    UserCollectionsService svc(dir, &identity);
    std::string err;
    assert(svc.load(err));

    const std::string tidA = "0100000000010000";
    const std::string tidB = "01006a800016e000";
    const std::string tidC = "01007ef00011e000";

    // Create with notes (uppercase key + whitespace trimmed + orphan pruned).
    std::unordered_map<std::string, std::string> initNotes{
        {"0100000000010000", "  Start with World 1  "},
        {"01006A800016E000", "Great with 4 players"},
        {"0100999999999999", "Orphan should be pruned"},
    };
    auto col = svc.createLocal("Notes List", "Testing notes", "Alice",
                               {tidA, tidB}, initNotes, err);
    assert(col.has_value());
    assert(col->notes.size() == 2);
    assert(col->notes.at(tidA) == "Start with World 1");
    assert(col->notes.at(tidB) == "Great with 4 players");
    assert(svc.getTitleNote(col->id, tidA) == "Start with World 1");
    assert(svc.getTitleNote("user:" + col->id, "01006A800016E000") == "Great with 4 players");

    // setTitleNote: validation failures & generation bump on success.
    assert(!svc.setTitleNote(col->id, tidC, "Not in list", err));
    assert(!svc.setTitleNote(col->id, tidA, "https://spam.test", err));
    assert(!svc.setTitleNote(col->id, tidA, std::string(121, 'x'), err));
    assert(!svc.setTitleNote(col->id, tidA, "a\nb", err));
    assert(!svc.setTitleNote("missing-col-id", tidA, "ok", err));

    const uint64_t genBefore = svc.generation();
    assert(svc.setTitleNote(col->id, "0100000000010000", "  Updated note  ", err));
    assert(svc.generation() > genBefore);
    assert(svc.getTitleNote(col->id, tidA) == "Updated note");

    // Clear note with whitespace.
    assert(svc.setTitleNote(col->id, tidA, "   ", err));
    assert(svc.getTitleNote(col->id, tidA).empty());
    assert(svc.findLocal(col->id)->notes.count(tidA) == 0);

    // Re-add note, then verify 6-arg updateLocal preserves surviving notes & prunes removed.
    assert(svc.setTitleNote(col->id, tidA, "Keep me", err));
    assert(svc.updateLocal(col->id, "Notes List v2", "Edited", "Alice", {tidA, tidC}, err));
    auto afterMetaUpdate = svc.findLocal(col->id);
    assert(afterMetaUpdate && afterMetaUpdate->notes.size() == 1);
    assert(afterMetaUpdate->notes.at(tidA) == "Keep me");
    assert(afterMetaUpdate->notes.count(tidB) == 0);

    // 7-arg updateLocal replaces notes map.
    assert(svc.updateLocal(col->id, "Notes List v3", "Edited", "Alice", {tidA, tidC},
                           {{tidC, "Play co-op"}, {tidA, ""}}, err));
    assert(svc.getTitleNote(col->id, tidA).empty());
    assert(svc.getTitleNote(col->id, tidC) == "Play co-op");

    // toggleTitle / removeTitle clear orphaned notes.
    assert(svc.addTitle(col->id, tidB, err));
    assert(svc.setTitleNote(col->id, tidB, "Remove via toggle", err));
    bool added = true;
    assert(svc.toggleTitle(col->id, tidB, err, &added) && !added);
    assert(svc.getTitleNote(col->id, tidB).empty());
    assert(svc.findLocal(col->id)->notes.count(tidB) == 0);

    assert(svc.removeTitle(col->id, tidC, err));
    assert(svc.findLocal(col->id)->notes.empty());

    // Restore a note and verify persistence in user_collections.json.
    assert(svc.setTitleNote(col->id, tidA, "Saved to disk", err));
    {
        Json saved = Json::parse(readAll(dir + "/user_collections.json"));
        assert(saved["collections"][0]["notes"][tidA] == "Saved to disk");
    }
    UserCollectionsService reloaded(dir, &identity);
    assert(reloaded.load(err));
    assert(reloaded.getTitleNote(col->id, tidA) == "Saved to disk");

    // Export emits "notes" alongside "title_ids".
    const std::string exported = svc.exportCollectionJson(col->id, err);
    Json ej = Json::parse(exported);
    assert(ej.contains("title_ids") && ej.contains("notes"));
    assert(ej["notes"][tidA] == "Saved to disk");

    // Import with notes{} format (prunes orphan key, rejects forbidden note).
    const std::string importNotesJson = Json{
        {"schema_version", 1},
        {"id", "notes-map-import-1111"},
        {"title", "Notes Map Import"},
        {"title_ids", Json::array({tidA, tidB})},
        {"notes", Json{
            {tidA, "From notes map"},
            {"0100999999999999", "Orphan ignored"}
        }}
    }.dump();
    auto impNotes = svc.importCollectionJson(importNotesJson, err);
    assert(impNotes.has_value());
    assert(impNotes->notes.size() == 1);
    assert(impNotes->notes.at(tidA) == "From notes map");

    const std::string badNoteImport = Json{
        {"schema_version", 1},
        {"title", "Bad Note"},
        {"title_ids", Json::array({tidA})},
        {"notes", Json{{tidA, "http://bad.example"}}}
    }.dump();
    assert(!svc.importCollectionJson(badNoteImport, err).has_value());

    // Import with items[] format (without title_ids).
    const std::string importItemsJson = Json{
        {"schema_version", 1},
        {"id", "items-import-2222"},
        {"title", "Items Import"},
        {"items", Json::array({
            Json{{"title_id", "0100000000010000"}, {"note", "First item note"}},
            Json{{"title_id", tidB}, {"note", "  "}},
            Json{{"title_id", tidC}}
        })}
    }.dump();
    auto impItems = svc.importCollectionJson(importItemsJson, err);
    assert(impItems.has_value());
    assert(impItems->titleIds.size() == 3);
    assert(impItems->notes.size() == 1);
    assert(impItems->notes.at(tidA) == "First item note");

    // Backwards compatibility: loading legacy user_collections.json without "notes".
    const std::string legacyDir = dir + "/legacy";
    fs::create_directories(legacyDir);
    {
        std::ofstream f(legacyDir + "/user_collections.json", std::ios::binary);
        f << R"({
            "schema_version": 1,
            "liked_ids": [],
            "collections": [
                {
                    "id": "legacy-list-0001",
                    "title": "Legacy",
                    "description": "No notes field",
                    "author": "Player",
                    "title_ids": ["0100000000010000"]
                }
            ]
        })";
    }
    UserCollectionsService legacySvc(legacyDir);
    assert(legacySvc.load(err));
    auto legacyCol = legacySvc.findLocal("legacy-list-0001");
    assert(legacyCol.has_value() && legacyCol->notes.empty());
}

void testExportFavoritesAndCatalogFilter(const std::string& dir) {
    FavoritesService favs(dir);
    std::string err;
    assert(favs.toggle("AABBCCDD11223344556677889900AABBCCDDEEFF", "Mario", err));
    assert(favs.toggle("1111111111111111111111111111111111111111", "Bundle", err));

    CatalogService catalog(dir);
    std::vector<CatalogEntry> entries;
    CatalogEntry e1;
    e1.infoHash = "aabbccdd11223344556677889900aabbccddeeff";
    e1.title = "Mario";
    e1.titleId = "0100000000010000";
    entries.push_back(e1);

    // Duplicate release with same infoHash should be deduplicated by browse filter.
    CatalogEntry e1dup = e1;
    entries.push_back(e1dup);

    CatalogEntry e2;
    e2.infoHash = "1111111111111111111111111111111111111111";
    e2.title = "Bundle [NSP]";
    e2.packageType = "nsp";
    e2.titles.push_back(CatalogTitle{"01006A800016E000", "", ""});
    entries.push_back(e2);

    CatalogEntry e3;
    e3.infoHash = "2222222222222222222222222222222222222222";
    e3.title = "Unrelated";
    e3.titleId = "0100999999999999";
    entries.push_back(e3);

    catalog.adopt(entries, "test");

    UserCollectionsService svc(dir);
    auto fromFavs = svc.exportFavorites(favs, catalog, "My Wishlist", "From stars", "Player", err);
    assert(fromFavs.has_value());
    assert(fromFavs->titleIds.size() == 2);

    // resolveTitleIds with user: prefix.
    auto resolved = svc.resolveTitleIds("user:" + fromFavs->id);
    assert(resolved.has_value() && resolved->size() == 2);

    // CatalogBrowseRequest filtering with titleIdsFilterActive = true.
    CatalogBrowseRequest req;
    req.catalog = catalog.sharedEntries();
    req.section = CatalogSection::Games;
    req.titleIdsFilterActive = true;
    req.titleIdsFilter = {"0100000000010000", "01006A800016E000"};
    CatalogBrowseResult res;
    assert(buildCatalogBrowse(req, res));
    // e1 (deduped with e1dup) + e2 = 2 results; e3 excluded.
    assert(res.count == 2);

    // Empty active filter yields 0 results.
    req.titleIdsFilter.clear();
    assert(buildCatalogBrowse(req, res));
    assert(res.count == 0);
}

void testRemoteWorkerFlows(const std::string& dir) {
    IdentityService identity(dir);
    UserCollectionsService svc(dir, &identity);
    svc.setEndpoints("https://worker.test", "https://mirror.test/index.json");

    std::string err;
    auto col = svc.createLocal("Couch Classics", "Top picks", "Player",
                               {"0100000000010000", "01006a800016e000"},
                               {{"0100000000010000", "Local note for Mario"}}, err);
    assert(col.has_value());

    int callCount = 0;
    std::string seenEtag;
    Json lastPublishedPayload;
    bool failPrimaryIndex = false;
    bool return304 = false;
    bool forceClockSkewOnce = true;

    svc.setHttpTransport([&](const UserCollectionsService::HttpRequest& req)
                             -> UserCollectionsService::HttpResult {
        ++callCount;
        UserCollectionsService::HttpResult res;

        if (req.method == "GET" && req.url == "https://worker.test/v1/index.json") {
            seenEtag = headerValue(req.headers, "If-None-Match");
            if (failPrimaryIndex) {
                res.status = 502;
                res.body = "{\"error\":\"bad_gateway\"}";
                return res;
            }
            if (return304) {
                res.status = 304;
                return res;
            }
            res.status = 200;
            res.etag = "\"abc123\"";
            res.body = R"({
                "schema_version": 1,
                "generated_at": 1766123400,
                "collections": [
                    {
                        "id": "community-pick-11223344",
                        "title": "Community Pick",
                        "description": "Shared list",
                        "author": "Bob",
                        "pubkey": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                        "title_ids": ["0100000000010000"],
                        "notes": {
                            "0100000000010000": "Must-play platformer",
                            "0100999999999999": "Orphan ignored"
                        },
                        "likes": 5,
                        "created_at": 1766120000,
                        "updated_at": 1766123400
                    }
                ]
            })";
            return res;
        }

        if (req.method == "GET" && req.url == "https://mirror.test/index.json") {
            res.status = 200;
            res.body = R"({
                "schema_version": 1,
                "generated_at": 1766123500,
                "collections": [
                    {
                        "id": "mirror-pick-55667788",
                        "title": "Mirror Pick",
                        "description": "From mirror",
                        "author": "Carol",
                        "pubkey": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                        "title_ids": ["01006a800016e000"],
                        "notes": {
                            "01006a800016e000": "Great party game",
                            "01006a800016e001": "https://bad.example"
                        },
                        "likes": 9,
                        "created_at": 1766120000,
                        "updated_at": 1766123500
                    }
                ]
            })";
            return res;
        }

        // All mutating calls must carry valid Ed25519 signature.
        std::string path = req.url.substr(std::string("https://worker.test").size());
        assert(verifyRequestSignature(req, path));

        if (forceClockSkewOnce) {
            forceClockSkewOnce = false;
            res.status = 401;
            res.body = "{\"error\":\"clock_skew\",\"server_time\":1766200000}";
            return res;
        }

        if (req.method == "POST" && path == "/v1/collections") {
            Json body = Json::parse(req.body);
            lastPublishedPayload = body;
            res.status = 201;
            res.body = Json{
                {"id", body["id"]},
                {"title", body["title"]},
                {"description", body["description"]},
                {"author", body["author"]},
                {"pubkey", headerValue(req.headers, "X-PubKey")},
                {"title_ids", body["title_ids"]},
                {"notes", body["notes"]},
                {"likes", 0},
                {"created_at", 1766200000},
                {"updated_at", 1766200000}
            }.dump();
            return res;
        }
        if (req.method == "PUT" && path == "/v1/collections/" + col->id) {
            Json body = Json::parse(req.body);
            lastPublishedPayload = body;
            res.status = 200;
            res.body = Json{
                {"id", col->id},
                {"title", body["title"]},
                {"description", body["description"]},
                {"author", body["author"]},
                {"pubkey", headerValue(req.headers, "X-PubKey")},
                {"title_ids", body["title_ids"]},
                {"notes", body["notes"]},
                {"likes", 3},
                {"created_at", 1766200000},
                {"updated_at", 1766200500}
            }.dump();
            return res;
        }
        if (req.method == "POST" && path == "/v1/collections/mirror-pick-55667788/like") {
            res.status = 200;
            res.body = "{\"id\":\"mirror-pick-55667788\",\"likes\":10,\"liked\":true}";
            return res;
        }
        if (req.method == "DELETE" && path == "/v1/collections/mirror-pick-55667788/like") {
            res.status = 200;
            res.body = "{\"id\":\"mirror-pick-55667788\",\"likes\":9,\"liked\":false}";
            return res;
        }
        if (req.method == "POST" && path == "/v1/collections/" + col->id + "/like") {
            res.status = 200;
            res.body = Json{{"id", col->id}, {"likes", 4}, {"liked", true}}.dump();
            return res;
        }
        if (req.method == "DELETE" && path == "/v1/collections/" + col->id) {
            res.status = 200;
            res.body = Json{{"ok", true}, {"deleted", true}, {"id", col->id}}.dump();
            return res;
        }

        res.status = 404;
        return res;
    });

    // 1. Refresh primary index + cache saved (notes parsed, orphan ignored).
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.listCommunity().size() == 1);
    assert(svc.listCommunity()[0].id == "community-pick-11223344");
    assert(svc.listCommunity()[0].notes.size() == 1);
    assert(svc.getTitleNote("comm:community-pick-11223344", "0100000000010000") ==
           "Must-play platformer");
    assert(fs::exists(svc.communityCachePath()));

    // 2. Second refresh sends ETag and accepts 304.
    return304 = true;
    assert(svc.refreshCommunityIndex("", err));
    assert(seenEtag == "\"abc123\"");
    return304 = false;

    // 3. Primary failure falls back to mirror.
    failPrimaryIndex = true;
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.listCommunity()[0].id == "mirror-pick-55667788");
    assert(svc.listCommunity()[0].notes.size() == 1);
    assert(svc.listCommunity()[0].notes.at("01006a800016e000") == "Great party game");
    failPrimaryIndex = false;

    // Offline cache reload preserves notes.
    UserCollectionsService offline(dir, &identity);
    assert(offline.loadCachedCommunityIndex(err));
    assert(offline.listCommunity().size() == 1);
    assert(offline.listCommunity()[0].id == "mirror-pick-55667788");
    assert(offline.getTitleNote("mirror-pick-55667788", "01006a800016e000") ==
           "Great party game");

    // copyCommunityToLocal preserves title, description, author, titleIds, and notes.
    auto copied = svc.copyCommunityToLocal("comm:mirror-pick-55667788", err);
    assert(copied.has_value());
    assert(copied->title == "Mirror Pick");
    assert(copied->description == "From mirror");
    assert(copied->author == "Carol");
    assert(copied->titleIds.size() == 1 && copied->titleIds[0] == "01006a800016e000");
    assert(copied->notes.size() == 1 && copied->notes.at("01006a800016e000") == "Great party game");
    assert(!svc.copyCommunityToLocal("does-not-exist-0001", err).has_value());

    // 4. Publish triggers clock_skew 401 -> auto-adjusts offset -> retries POST once.
    const std::string localShareBefore = svc.buildShareUrl(col->id);
    assert(localShareBefore == "pipensx://collection/" + col->id);
    assert(svc.publishCollection(col->id, "", err));
    assert(identity.clockOffsetSec() != 0);
    assert(lastPublishedPayload.contains("notes"));
    assert(lastPublishedPayload["notes"]["0100000000010000"] == "Local note for Mario");
    auto published = svc.findLocal(col->id);
    assert(published && published->published && published->remoteId == col->id);
    assert(svc.buildShareUrl(col->id) == "https://worker.test/v1/collections/" + col->id);

    // 5. Re-publish sends PUT with updated notes and updates remote_likes.
    assert(svc.setTitleNote(col->id, "01006a800016e000", "Updated via PUT", err));
    assert(svc.publishCollection(col->id, "", err));
    assert(lastPublishedPayload["notes"]["01006a800016e000"] == "Updated via PUT");
    assert(svc.findLocal(col->id)->remoteLikes == 3);

    // 6. Like & Unlike community collection (and verify likes persist in community_index.json across restart).
    assert(svc.setCommunityLike("mirror-pick-55667788", true, "", err));
    assert(svc.isLiked("mirror-pick-55667788"));
    assert(svc.findCommunity("mirror-pick-55667788")->likes == 10);
    {
        UserCollectionsService afterLike(dir, &identity);
        assert(afterLike.load(err));
        assert(afterLike.loadCachedCommunityIndex(err));
        assert(afterLike.isLiked("mirror-pick-55667788"));
        assert(afterLike.findCommunity("mirror-pick-55667788")->likes == 10);
    }

    assert(svc.setCommunityLike("mirror-pick-55667788", false, "", err));
    assert(!svc.isLiked("mirror-pick-55667788"));
    assert(svc.findCommunity("mirror-pick-55667788")->likes == 9);

    // 6b. Importing a JSON with an existing published collection's ID allocates a fresh ID
    // instead of clobbering the published collection.
    {
        const std::string pubId = col->id;
        const std::string collisionJson =
            std::string(R"({"schema_version":1,"id":")") + pubId +
            R"(","title":"Imported Copy","description":"Should not overwrite published","author":"Importer","title_ids":["0100000000010000"]})";
        auto imported = svc.importCollectionJson(collisionJson, err);
        assert(imported.has_value());
        assert(imported->id != pubId);
        assert(!imported->published);
        auto stillPub = svc.findLocal(pubId);
        assert(stillPub && stillPub->published && stillPub->title == col->title);
        assert(svc.deleteLocal(imported->id, err));
    }

    // 7. Unpublish clears local publish state and prunes remoteId from liked_ids.
    const std::string publishedId = svc.findLocal(col->id)->remoteId;
    assert(!publishedId.empty());
    assert(svc.setCommunityLike(publishedId, true, "", err));
    assert(svc.isLiked(publishedId));
    assert(svc.unpublishCollection(col->id, "", err));
    auto afterUnpub = svc.findLocal(col->id);
    assert(afterUnpub && !afterUnpub->published && afterUnpub->remoteId.empty());
    assert(!svc.isLiked(publishedId));
    const auto likedAfter = svc.likedIds();
    assert(std::find(likedAfter.begin(), likedAfter.end(), publishedId) == likedAfter.end());
    UserCollectionsService reloaded(dir, &identity);
    assert(reloaded.load(err));
    assert(!reloaded.isLiked(publishedId));
}

void testCdnFirstAndStaleCacheGuard(const std::string& dir) {
    using pipensx::CommunityRefreshSource;
    IdentityService identity(dir);
    std::string err;
    UserCollectionsService svc(dir, &identity);

    // 1. Verify default CDN-first read order: jsDelivr -> raw GitHub -> GitLab -> Worker.
    {
        const auto urls = svc.communityIndexUrls();
        assert(urls.size() == 4);
        assert(urls[0].find("cdn.jsdelivr.net") != std::string::npos);
        assert(urls[1].find("raw.githubusercontent.com") != std::string::npos);
        assert(urls[2].find("gitlab.com") != std::string::npos);
        assert(urls[3].find("workers.dev/v1/index.json") != std::string::npos);

        svc.setPreferRuMirror(true);
        const auto ruUrls = svc.communityIndexUrls();
        assert(ruUrls.size() == 4);
        assert(ruUrls[0].find("cdn.jsdelivr.net") != std::string::npos);
        assert(ruUrls[1].find("gitlab.com") != std::string::npos);
        assert(ruUrls[2].find("raw.githubusercontent.com") != std::string::npos);
        assert(ruUrls[3].find("workers.dev/v1/index.json") != std::string::npos);
        svc.setPreferRuMirror(false);
    }

    auto makeIndexJson = [](int64_t generatedAt, const std::string& colId,
                            const std::string& title) {
        return Json{
            {"schema_version", 1},
            {"generated_at", generatedAt},
            {"collections", Json::array({Json{
                {"id", colId},
                {"title", title},
                {"description", "Desc"},
                {"author", "Tester"},
                {"pubkey", std::string(64, 'a')},
                {"title_ids", Json::array({"0100000000010000"})},
                {"likes", 2},
                {"created_at", generatedAt - 10},
                {"updated_at", generatedAt}
            }})}
        }.dump();
    };

    std::vector<std::string> requestedUrls;
    bool failJsDelivr = false;
    bool failRawGh = false;
    bool failGitLab = false;
    bool failWorker = false;
    int64_t jsDelivrGenAt = 2000;
    int64_t gitlabGenAt = 1500;
    int64_t workerGenAt = 2500;

    svc.setHttpTransport([&](const UserCollectionsService::HttpRequest& req) {
        requestedUrls.push_back(req.url);
        UserCollectionsService::HttpResult res;
        if (req.url.find("cdn.jsdelivr.net") != std::string::npos) {
            if (failJsDelivr) { res.error = "timeout"; res.curlCode = 28; return res; }
            res.status = 200;
            res.etag = "\"cdn-v1\"";
            res.body = makeIndexJson(jsDelivrGenAt, "cdn-col-11111111", "CDN Pick");
            return res;
        }
        if (req.url.find("raw.githubusercontent.com") != std::string::npos) {
            if (failRawGh) { res.error = "reset"; res.curlCode = 56; return res; }
            res.status = 200;
            res.body = makeIndexJson(jsDelivrGenAt, "raw-col-22222222", "Raw Pick");
            return res;
        }
        if (req.url.find("gitlab.com") != std::string::npos) {
            if (failGitLab) { res.status = 502; return res; }
            res.status = 200;
            res.body = makeIndexJson(gitlabGenAt, "gl-col-33333333", "GitLab Pick");
            return res;
        }
        if (req.url.find("workers.dev") != std::string::npos) {
            if (failWorker) { res.error = "blocked"; res.curlCode = 7; return res; }
            res.status = 200;
            res.body = makeIndexJson(workerGenAt, "wrk-col-44444444", "Worker Pick");
            return res;
        }
        res.status = 404;
        return res;
    });

    // 2. Primary CDN succeeds on first try without touching Worker.
    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(requestedUrls.size() == 1);
    assert(requestedUrls[0].find("cdn.jsdelivr.net") != std::string::npos);
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(!svc.lastRefreshUsedFallback());
    assert(svc.lastRefreshError().empty());
    assert(svc.communityGeneratedAt() == 2000);
    assert(svc.listCommunity()[0].id == "cdn-col-11111111");

    // 3. Stale-cache guard: if CDN fails and GitLab returns older snapshot (1500 < 2000),
    //    do NOT overwrite cache; if Worker is also unreachable, keep cache & report CacheOnly.
    failJsDelivr = true;
    failRawGh = true;
    failWorker = true;
    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::CacheOnly);
    assert(svc.lastRefreshUsedFallback());
    assert(svc.communityGeneratedAt() == 2000);
    assert(svc.listCommunity()[0].id == "cdn-col-11111111");

    // 4. When Worker IS reachable and newer (2500 > 2000), fallback recovers fresh snapshot.
    failWorker = false;
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::LiveWorker);
    assert(svc.communityGeneratedAt() == 2500);
    assert(svc.listCommunity()[0].id == "wrk-col-44444444");

    // 5. GitLab Mirror succeeds on fresh snapshot when both CDNs fail.
    gitlabGenAt = 3000;
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::Mirror);
    assert(svc.lastRefreshUsedFallback());
    assert(svc.listCommunity()[0].id == "gl-col-33333333");

    // 6. Total failure reports false, source == None, and non-empty lastRefreshError().
    failGitLab = true;
    failWorker = true;
    assert(!svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::None);
    assert(!svc.lastRefreshError().empty());
}

void testScaleHardeningAndNoWorkerStorm(const std::string& dir) {
    using pipensx::CommunityRefreshSource;
    IdentityService identity(dir);
    std::string err;
    UserCollectionsService svc(dir, &identity);

    auto makeCollectionObj = [](const std::string& colId, const std::string& title,
                                int64_t likes, int64_t updatedAt) {
        return Json{
            {"id", colId},
            {"title", title},
            {"description", "Desc"},
            {"author", "Tester"},
            {"pubkey", std::string(64, 'a')},
            {"title_ids", Json::array({"0100000000010000"})},
            {"notes", Json::object()},
            {"likes", likes},
            {"created_at", updatedAt - 10},
            {"updated_at", updatedAt}
        };
    };

    std::vector<std::string> requestedUrls;
    std::vector<std::string> seenEtags;
    bool failJsDelivr = false;
    bool failRawGh = false;
    bool failGitLab = false;
    bool failWorkerIndex = false;
    int64_t cdnGenAt = 1766000000;
    int64_t gitlabGenAt = 1765990000;
    Json cdnCollections = Json::array({
        makeCollectionObj("cdn-base-0001", "CDN Base", 0, 1766000000)
    });
    Json gitlabCollections = Json::array({
        makeCollectionObj("gitlab-stale-0001", "GitLab Stale", 1, 1765990000)
    });

    auto countWorkerIndexHits = [&]() {
        size_t n = 0;
        for (const auto& u : requestedUrls) {
            if (u.find("workers.dev/v1/index.json") != std::string::npos)
                ++n;
        }
        return n;
    };

    svc.setHttpTransport([&](const UserCollectionsService::HttpRequest& req) {
        requestedUrls.push_back(req.url);
        seenEtags.push_back(headerValue(req.headers, "If-None-Match"));
        UserCollectionsService::HttpResult res;

        if (req.method == "GET" && req.url.find("cdn.jsdelivr.net") != std::string::npos) {
            if (failJsDelivr) { res.error = "timeout"; res.curlCode = 28; return res; }
            res.status = 200;
            res.etag = "\"cdn-" + std::to_string(cdnGenAt) + "\"";
            res.body = Json{
                {"schema_version", 1},
                {"generated_at", cdnGenAt},
                {"collections", cdnCollections}
            }.dump();
            return res;
        }
        if (req.method == "GET" && req.url.find("raw.githubusercontent.com") != std::string::npos) {
            if (failRawGh) { res.error = "reset"; res.curlCode = 56; return res; }
            res.status = 200;
            res.body = Json{
                {"schema_version", 1},
                {"generated_at", cdnGenAt},
                {"collections", cdnCollections}
            }.dump();
            return res;
        }
        if (req.method == "GET" && req.url.find("gitlab.com") != std::string::npos) {
            if (failGitLab) { res.status = 502; return res; }
            res.status = 200;
            res.body = Json{
                {"schema_version", 1},
                {"generated_at", gitlabGenAt},
                {"collections", gitlabCollections}
            }.dump();
            return res;
        }
        if (req.method == "GET" && req.url.find("workers.dev/v1/index.json") != std::string::npos) {
            if (failWorkerIndex) { res.error = "blocked"; res.curlCode = 7; return res; }
            res.status = 200;
            res.body = Json{
                {"schema_version", 1},
                {"generated_at", cdnGenAt + 5000},
                {"collections", Json::array({
                    makeCollectionObj("worker-live-0001", "Worker Live", 5, cdnGenAt + 5000)
                })}
            }.dump();
            return res;
        }
        if (req.method == "POST" && req.url.find("/v1/collections/cdn-base-0001/like") != std::string::npos) {
            res.status = 200;
            res.body = R"({"id":"cdn-base-0001","likes":1,"liked":true})";
            return res;
        }
        if (req.method == "POST" && req.url.find("/v1/collections") != std::string::npos) {
            Json body = Json::parse(req.body);
            res.status = 201;
            res.body = Json{
                {"id", body["id"]},
                {"title", body["title"]},
                {"description", body["description"]},
                {"author", body["author"]},
                {"pubkey", headerValue(req.headers, "X-PubKey")},
                {"title_ids", body["title_ids"]},
                {"notes", body["notes"]},
                {"likes", 0},
                {"created_at", 1766005000},
                {"updated_at", 1766005000}
            }.dump();
            return res;
        }
        if (req.method == "DELETE" && req.url.find("/v1/collections/") != std::string::npos) {
            res.status = 200;
            res.body = R"({"ok":true,"deleted":true})";
            return res;
        }
        res.status = 404;
        return res;
    });

    // 1. Liking a collection + refreshing uses PrimaryCdn and NEVER hits workers.dev!
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(svc.communityGeneratedAt() == 1766000000);
    assert(countWorkerIndexHits() == 0);

    assert(svc.setCommunityLike("cdn-base-0001", true, "", err));
    assert(svc.communityGeneratedAt() == 1766000000); // MUST NOT bump to std::time(nullptr)!
    assert(svc.findCommunity("cdn-base-0001")->likes == 1);

    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(countWorkerIndexHits() == 0);
    assert(requestedUrls.size() == 1);
    assert(requestedUrls[0].find("cdn.jsdelivr.net") != std::string::npos);
    assert(svc.findCommunity("cdn-base-0001")->likes == 1); // BUG-087 #8 preserved

    // 2. Publishing a collection + refreshing uses PrimaryCdn, NEVER hits workers.dev,
    //    and keeps the newly published collection visible until CDN catches up!
    auto localCol = svc.createLocal(
        "My Fresh List", "New picks", "Alice",
        {"0100000000010000", "01006a800016e000"},
        {{"0100000000010000", "Must play"}}, err);
    assert(localCol.has_value());
    assert(svc.publishCollection(localCol->id, "", err));
    assert(svc.communityGeneratedAt() == 1766000000); // MUST NOT bump!
    assert(svc.findCommunity(localCol->id).has_value());

    // CDN serves an updated snapshot (1766001000) that still predates our publish (1766005000).
    cdnGenAt = 1766001000;
    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(countWorkerIndexHits() == 0);
    assert(svc.communityGeneratedAt() == 1766001000);
    auto overlaid = svc.findCommunity(localCol->id);
    assert(overlaid.has_value());
    assert(overlaid->title == "My Fresh List");
    assert(overlaid->notes.at("0100000000010000") == "Must play");

    // Cold reload from disk still sees our overlaid published collection.
    {
        UserCollectionsService cold(dir, &identity);
        assert(cold.load(err));
        assert(cold.loadCachedCommunityIndex(err));
        assert(cold.communityGeneratedAt() == 1766001000);
        assert(cold.findCommunity(localCol->id).has_value());
    }

    // Once CDN catches up (generated_at >= remoteUpdatedAt), CDN version is used with no duplicate.
    cdnGenAt = 1766010000;
    cdnCollections.push_back(makeCollectionObj(localCol->id, "My Fresh List", 7, 1766005000));
    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(countWorkerIndexHits() == 0);
    assert(svc.findCommunity(localCol->id)->likes == 7);
    assert(svc.listCommunity().size() == 2);

    // Unpublishing does NOT bump communityGeneratedAt_, keeps it hidden on same-epoch CDN snapshot,
    // and never hits workers.dev.
    assert(svc.unpublishCollection(localCol->id, "", err));
    assert(svc.communityGeneratedAt() == 1766010000);
    assert(!svc.findCommunity(localCol->id).has_value());
    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(countWorkerIndexHits() == 0);
    assert(!svc.findCommunity(localCol->id).has_value());

    // 3. Stale Mirror still does NOT overwrite a newer PrimaryCdn cache (BUG-104),
    //    while a valid PrimaryCdn snapshot NEVER escalates to workers.dev even if
    //    an earlier LiveWorker fallback left communityGeneratedAt_ higher!
    failJsDelivr = true;
    failRawGh = true;
    failWorkerIndex = true;
    gitlabGenAt = 1766005000; // older than cached 1766010000
    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::CacheOnly);
    assert(svc.lastRefreshUsedFallback());
    assert(svc.communityGeneratedAt() == 1766010000);
    assert(svc.findCommunity("cdn-base-0001").has_value());
    assert(!svc.findCommunity("gitlab-stale-0001").has_value());

    // Let LiveWorker populate a newer cache (1766015000), then restore PrimaryCdn (1766010000):
    // PrimaryCdn must NOT escalate to workers.dev!
    failWorkerIndex = false;
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::LiveWorker);
    assert(svc.communityGeneratedAt() == 1766015000);

    failJsDelivr = false;
    failRawGh = false;
    requestedUrls.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(countWorkerIndexHits() == 0);

    // 4. Future-clock cached communityGeneratedAt_ (+1 year) does NOT block PrimaryCdn
    //    refresh (and even Mirror heals it when PrimaryCdn is down).
    const int64_t nowSec = static_cast<int64_t>(std::time(nullptr));
    const int64_t futureGenAt = nowSec + 365 * 86400;
    {
        fs::create_directories(fs::path(svc.communityCachePath()).parent_path());
        std::ofstream f(svc.communityCachePath(), std::ios::binary);
        f << Json{
            {"schema_version", 1},
            {"generated_at", futureGenAt},
            {"collections", Json::array({
                makeCollectionObj("poisoned-future-01", "Poisoned Future", 1, futureGenAt)
            })}
        }.dump();
        std::ofstream ef(dir + "/catalog/collections/community_index.etag", std::ios::binary);
        ef << "\"stale-future-etag\"\n";
    }
    assert(svc.loadCachedCommunityIndex(err));
    assert(svc.communityGeneratedAt() == futureGenAt);

    cdnGenAt = nowSec - 300;
    cdnCollections = Json::array({
        makeCollectionObj("fresh-after-future-01", "Fresh After Future", 3, cdnGenAt)
    });
    requestedUrls.clear();
    seenEtags.clear();
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::PrimaryCdn);
    assert(countWorkerIndexHits() == 0);
    assert(seenEtags.size() == 1 && seenEtags[0].empty()); // stale ETag skipped to heal cache
    assert(svc.communityGeneratedAt() == cdnGenAt);
    assert(svc.listCommunity().size() == 1);
    assert(svc.listCommunity()[0].id == "fresh-after-future-01");

    // Also verify Mirror heals a future-clock poisoned cache when PrimaryCdn fails.
    {
        std::ofstream f(svc.communityCachePath(), std::ios::binary);
        f << Json{
            {"schema_version", 1},
            {"generated_at", futureGenAt},
            {"collections", Json::array({
                makeCollectionObj("poisoned-future-02", "Poisoned Future 2", 1, futureGenAt)
            })}
        }.dump();
    }
    assert(svc.loadCachedCommunityIndex(err));
    failJsDelivr = true;
    failRawGh = true;
    failWorkerIndex = true;
    gitlabGenAt = nowSec - 600;
    gitlabCollections = Json::array({
        makeCollectionObj("mirror-healed-01", "Mirror Healed", 2, gitlabGenAt)
    });
    assert(svc.refreshCommunityIndex("", err));
    assert(svc.lastRefreshSource() == CommunityRefreshSource::Mirror);
    assert(svc.communityGeneratedAt() == gitlabGenAt);
    assert(svc.listCommunity()[0].id == "mirror-healed-01");

    // 5. Official pubkey collections stay pinned ahead of newer / more-liked user collections.
    failJsDelivr = false;
    cdnGenAt = nowSec - 120;
    cdnCollections = Json::array({
        makeCollectionObj("user-fresh-0001", "User Fresh", 50, cdnGenAt),
        Json{
            {"id", "official-zelda-0001"},
            {"title", "Official Zelda"},
            {"description", "Curated"},
            {"author", "pipensx"},
            {"pubkey", kCommunityCollectionsOfficialPubkey},
            {"title_ids", Json::array({"0100000000010000"})},
            {"notes", Json::object()},
            {"likes", 0},
            {"created_at", cdnGenAt - 10000},
            {"updated_at", cdnGenAt - 10000}
        }
    });
    assert(svc.refreshCommunityIndex("", err));
    const auto ranked = svc.listCommunity();
    assert(ranked.size() == 2);
    assert(ranked[0].id == "official-zelda-0001");
    assert(ranked[1].id == "user-fresh-0001");

    // 6. unpublishCollection() clears local published state when server returns 404
    //    (e.g. collection was removed by moderation).
    auto modCol = svc.createLocal(
        "Mod Deleted Test", "Desc", "Alice", {"0100000000010000"}, err);
    assert(modCol.has_value());
    assert(svc.publishCollection(modCol->id, "", err));
    assert(svc.findLocal(modCol->id)->published);
    svc.setHttpTransport([](const UserCollectionsService::HttpRequest& req) {
        UserCollectionsService::HttpResult res;
        if (req.method == "DELETE") {
            res.status = 404;
            res.body = R"({"error":"not_found","message":"Collection not found."})";
            return res;
        }
        res.status = 500;
        return res;
    });
    assert(svc.unpublishCollection(modCol->id, "", err));
    const auto afterModDel = svc.findLocal(modCol->id);
    assert(afterModDel.has_value());
    assert(!afterModDel->published);
    assert(afterModDel->remoteId.empty());

    // 7. reportCommunityCollection() validates reason, signs POST /v1/collections/:id/report,
    //    and reports already_reported idempotently.
    assert(!svc.reportCommunityCollection("official-zelda-0001", "bogus", "", err));
    int reportCalls = 0;
    svc.setHttpTransport([&](const UserCollectionsService::HttpRequest& req) {
        UserCollectionsService::HttpResult res;
        if (req.method == "POST" && req.url.find("/v1/collections/official-zelda-0001/report") != std::string::npos) {
            assert(verifyRequestSignature(req, "/v1/collections/official-zelda-0001/report"));
            const Json b = Json::parse(req.body);
            assert(b["reason"] == "spam");
            ++reportCalls;
            res.status = 200;
            res.body = reportCalls == 1
                ? R"({"ok":true,"id":"official-zelda-0001","reported":true,"already_reported":false,"reports":1})"
                : R"({"ok":true,"id":"official-zelda-0001","reported":true,"already_reported":true,"reports":1})";
            return res;
        }
        res.status = 404;
        return res;
    });
    bool alreadyReported = false;
    assert(svc.reportCommunityCollection("official-zelda-0001", "spam", "", err, &alreadyReported));
    assert(!alreadyReported);
    assert(svc.reportCommunityCollection("official-zelda-0001", "spam", "", err, &alreadyReported));
    assert(alreadyReported);
}

} // namespace

int main() {
    const std::string root = makeTempDir();
    fs::create_directories(root + "/id");
    fs::create_directories(root + "/crud");
    fs::create_directories(root + "/notes");
    fs::create_directories(root + "/favs");
    fs::create_directories(root + "/remote");
    fs::create_directories(root + "/cdn");
    fs::create_directories(root + "/scale");
    testIdentityService(root + "/id");
    testValidationHelpers();
    testLocalCrudAndExportImport(root + "/crud");
    testNotesLifecycleAndImportExport(root + "/notes");
    testExportFavoritesAndCatalogFilter(root + "/favs");
    testRemoteWorkerFlows(root + "/remote");
    testCdnFirstAndStaleCacheGuard(root + "/cdn");
    testScaleHardeningAndNoWorkerStorm(root + "/scale");
    fs::remove_all(root);
    std::cout << "test_user_collections: all tests passed\n";
    return 0;
}
