#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace pipensx {

// One starred catalog entry. The title rides along with the hash so a favourite
// that disappears from a later catalog refresh can still be named rather than
// showing up as a bare hash.
struct FavoriteEntry {
    std::string infoHash;  // lower-case hex, folded on the way in
    std::string title;
};

// Wishlist store, persisted next to the other app state as favorites.json.
//
// Deliberately not part of AppSettingsData: Settings has a Reset action wired
// to AppSettings::reset(), which assigns a default-constructed AppSettingsData
// — folding the wishlist in there would let a settings reset silently wipe it.
class FavoritesService {
public:
    explicit FavoritesService(std::string rootPath);

    // Missing file is an empty wishlist, not an error.
    bool load(std::string& error);

    bool contains(const std::string& infoHash) const;

    // Flips the starred state of infoHash and persists. Returns the new state;
    // on a write failure it returns false with a non-empty error and leaves
    // the in-memory list untouched.
    bool toggle(const std::string& infoHash, const std::string& title,
                std::string& error);

    const std::vector<FavoriteEntry>& items() const { return items_; }
    const std::string& path() const { return path_; }
    uint64_t generation() const { return generation_; }

private:
    bool write(const std::vector<FavoriteEntry>& items,
               std::string& error) const;

    std::string path_;
    std::vector<FavoriteEntry> items_;
    std::unordered_set<std::string> hashSet_;
    uint64_t generation_ = 0;
};

} // namespace pipensx
