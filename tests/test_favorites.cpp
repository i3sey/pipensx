#include "app/favorites_service.hpp"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>
#include <unistd.h>

using pipensx::FavoritesService;

namespace {

const char* Root = "/tmp";
const char* Path = "/tmp/favorites.json";

void cleanup() {
    unlink(Path);
    unlink("/tmp/favorites.json.tmp");
}

void writeFile(const std::string& text) {
    std::ofstream output(Path, std::ios::binary | std::ios::trunc);
    output << text;
}

void testMissingFileIsEmptyNotAnError() {
    cleanup();
    FavoritesService favorites(Root);
    std::string error;
    assert(favorites.load(error));
    assert(favorites.generation() == 1);
    assert(error.empty());
    assert(favorites.items().empty());
    assert(!favorites.contains("abc"));
}

void testTogglePersistsAndFoldsCase() {
    cleanup();
    FavoritesService favorites(Root);
    std::string error;
    assert(favorites.load(error));

    // Catalog hashes arrive upper-case; task ids elsewhere are lower-case.
    assert(favorites.toggle("AABBCCDD", "Some Game", error));
    assert(favorites.generation() == 2);
    assert(error.empty());
    assert(favorites.contains("aabbccdd"));
    assert(favorites.contains("AABBCCDD"));

    FavoritesService reloaded(Root);
    assert(reloaded.load(error));
    assert(reloaded.items().size() == 1);
    assert(reloaded.items()[0].infoHash == "aabbccdd");
    assert(reloaded.items()[0].title == "Some Game");
    assert(reloaded.contains("AaBbCcDd"));
}

void testToggleOffRemoves() {
    cleanup();
    FavoritesService favorites(Root);
    std::string error;
    assert(favorites.load(error));
    assert(favorites.toggle("AABBCCDD", "Some Game", error));
    // Second toggle returns the new state (false = no longer starred) with no
    // error, which is how callers tell removal from a write failure.
    assert(!favorites.toggle("aabbccdd", "Some Game", error));
    assert(error.empty());
    assert(!favorites.contains("aabbccdd"));

    FavoritesService reloaded(Root);
    assert(reloaded.load(error));
    assert(reloaded.items().empty());
}

void testSupportsMoreThanFiveHundredEntries() {
    cleanup();
    // Seed 1000 favorites on disk to exercise O(1) lookup, deduplication, and
    // adding/removing beyond the former 500-item limit.
    constexpr size_t kSeedCount = 1000;
    std::string json = "{\"version\":1,\"favorites\":[";
    for (size_t i = 0; i < kSeedCount; ++i) {
        if (i > 0)
            json += ",";
        char entry[96];
        std::snprintf(entry, sizeof(entry),
                      "{\"info_hash\":\"%08zx\",\"title\":\"Game %zu\"}", i, i);
        json += entry;
    }
    json += "]}\n";
    writeFile(json);

    FavoritesService favorites(Root);
    std::string error;
    assert(favorites.load(error));
    assert(error.empty());
    assert(favorites.items().size() == kSeedCount);
    assert(favorites.contains("00000000"));
    assert(favorites.contains("000001F4")); // 500 in hex, mixed case
    assert(favorites.contains("000003e7")); // 999 in hex
    assert(!favorites.contains("ffffffff"));

    // Adding past 500 and 1000 succeeds.
    assert(favorites.toggle("FFFFFFFF", "Game 1001", error));
    assert(error.empty());
    assert(favorites.items().size() == kSeedCount + 1);
    assert(favorites.contains("ffffffff"));

    // Reloading preserves all 1001 entries.
    FavoritesService reloaded(Root);
    assert(reloaded.load(error));
    assert(error.empty());
    assert(reloaded.items().size() == kSeedCount + 1);
    assert(reloaded.contains("ffffffff"));
    assert(reloaded.contains("00000000"));

    // Removing an entry keeps hash index and vector in sync.
    assert(!reloaded.toggle("00000000", "Game 0", error));
    assert(error.empty());
    assert(reloaded.items().size() == kSeedCount);
    assert(!reloaded.contains("00000000"));
    assert(reloaded.contains("ffffffff"));
}

void testMalformedFileReportsAnError() {
    cleanup();
    writeFile("{not json");
    FavoritesService favorites(Root);
    std::string error;
    assert(!favorites.load(error));
    assert(!error.empty());
    assert(favorites.items().empty());

    writeFile("{\"favorites\": 7}");
    assert(!favorites.load(error));
    assert(!error.empty());

    writeFile("{\"favorites\": [{\"title\": \"no hash\"}]}");
    assert(!favorites.load(error));
    assert(!error.empty());

    // A missing "favorites" key is an empty wishlist, not corruption.
    writeFile("{\"version\": 1}");
    assert(favorites.load(error));
    assert(error.empty());
    assert(favorites.items().empty());
}

} // namespace

int main() {
    testMissingFileIsEmptyNotAnError();
    testTogglePersistsAndFoldsCase();
    testToggleOffRemoves();
    testSupportsMoreThanFiveHundredEntries();
    testMalformedFileReportsAnError();
    cleanup();
    std::puts("favorites tests passed");
    return 0;
}
