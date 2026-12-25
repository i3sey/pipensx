#pragma once

#include "catalog_service.hpp"
#include "favorites_service.hpp"
#include "identity_service.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pipensx {

struct UserCollection {
    std::string id;
    std::string title;
    std::string description;
    std::string author;
    std::vector<std::string> titleIds; // deduplicated lowercase 16-hex
    std::unordered_map<std::string, std::string> notes; // lowercase 16-hex titleId -> trimmed UTF-8 (1..120 cp)
    int64_t createdAt = 0;
    int64_t updatedAt = 0;
    bool published = false;
    std::string remoteId;
    int64_t remoteUpdatedAt = 0;
    int64_t remoteLikes = 0;
};

struct CommunityCollection {
    std::string id;
    std::string title;
    std::string description;
    std::string author;
    std::string pubkey;
    std::vector<std::string> titleIds; // deduplicated lowercase 16-hex
    std::unordered_map<std::string, std::string> notes; // lowercase 16-hex titleId -> trimmed UTF-8 (1..120 cp)
    int64_t likes = 0;
    int64_t createdAt = 0;
    int64_t updatedAt = 0;
};

enum class CommunityRefreshSource : uint8_t {
    None = 0,
    PrimaryCdn,
    Mirror,
    LiveWorker,
    CacheOnly,
};

inline const char* communityRefreshSourceName(CommunityRefreshSource source) {
    switch (source) {
        case CommunityRefreshSource::None: return "none";
        case CommunityRefreshSource::PrimaryCdn: return "primary_cdn";
        case CommunityRefreshSource::Mirror: return "mirror";
        case CommunityRefreshSource::LiveWorker: return "live_worker";
        case CommunityRefreshSource::CacheOnly: return "cache_only";
    }
    return "none";
}

// Manages local user collections (<rootPath>/user_collections.json), portable
// JSON import/export (<rootPath>/collections/<id>.json), cached community
// index (<rootPath>/catalog/collections/community_index.json), and signed
// Cloudflare Worker + GitLab mirror operations (docs/USER_COLLECTIONS_API.md).
//
// Deliberately lives outside AppSettingsData so AppSettings::reset() never
// erases user collections. Constructor performs no filesystem, CSPRNG, or
// network I/O.
class UserCollectionsService {
public:
    static constexpr const char* kUserCollectionPrefix = "user:";
    static constexpr const char* kCommunityCollectionPrefix = "comm:";
    static constexpr size_t kMaxTitleIds = 150;
    static constexpr size_t kMaxNoteChars = 120;
    static constexpr size_t kMaxCollectionsPerPubkey = 5;
    static constexpr size_t kMaxRequestBodyBytes = 32768;

    using ProgressCallback = std::function<void(float progress)>;

    struct HttpRequest {
        std::string method;
        std::string url;
        std::string body;
        std::vector<std::string> headers;
        std::string proxyUrl;
        ProgressCallback onProgress;
    };

    struct HttpResult {
        long status = 0;
        int curlCode = 0;
        std::string body;
        std::string etag;
        std::string error;
    };

    using HttpTransport = std::function<HttpResult(const HttpRequest&)>;

    explicit UserCollectionsService(std::string rootPath,
                                    IdentityService* identity = nullptr);

    // Override endpoints (used by unit tests). Clears default CDN list so
    // legacy 2-endpoint tests exercise apiBaseUrl -> mirrorUrl directly;
    // call setCdnIndexUrls() to test CDN-first order.
    void setEndpoints(std::string apiBaseUrl, std::string mirrorUrl);
    // Override CDN-first index URLs (jsDelivr, raw GitHub, etc.).
    void setCdnIndexUrls(std::vector<std::string> urls);
    // When true (e.g. RU catalog mirror selected), prefer GitLab mirror ahead
    // of raw.githubusercontent.com after jsDelivr.
    void setPreferRuMirror(bool preferRu);
    // Ordered read URLs that refreshCommunityIndex() will try.
    std::vector<std::string> communityIndexUrls() const;
    // Override outbound HTTP transport (used by unit tests).
    void setHttpTransport(HttpTransport transport);

    std::string apiBaseUrl() const;
    std::string mirrorUrl() const;
    CommunityRefreshSource lastRefreshSource() const;
    bool lastRefreshUsedFallback() const;
    std::string lastRefreshError() const;
    const std::string& path() const { return path_; }
    const std::string& communityCachePath() const { return communityCachePath_; }
    const std::string& collectionsDir() const { return collectionsDir_; }

    // Loads user_collections.json lazily. Missing file is empty, not an error.
    bool load(std::string& error);
    // Loads cached community_index.json for instant offline display.
    bool loadCachedCommunityIndex(std::string& error);

    // Incremented on any local or community state mutation.
    uint64_t generation() const;

    // --- Validation helpers (matching Worker contract verbatim) ---
    static bool isOfficialPubkey(const std::string& pubkey);
    static bool isValidCollectionId(const std::string& id);
    static std::string normalizeTitleId(const std::string& raw);
    static bool isValidNote(const std::string& note, std::string& outError);
    static std::string noteForTitle(
        const std::unordered_map<std::string, std::string>& notes,
        const std::string& titleId);
    static bool containsForbiddenContent(const std::string& text);
    static std::string generateCollectionId(const std::string& title);

    // --- Local CRUD ---
    std::vector<UserCollection> listLocal() const;
    std::optional<UserCollection> findLocal(const std::string& id) const;

    std::optional<UserCollection> createLocal(
        const std::string& title,
        const std::string& description,
        const std::string& author,
        const std::vector<std::string>& titleIds,
        std::string& outError);

    std::optional<UserCollection> createLocal(
        const std::string& title,
        const std::string& description,
        const std::string& author,
        const std::vector<std::string>& titleIds,
        const std::unordered_map<std::string, std::string>& notes,
        std::string& outError);

    // Preserves existing notes for titleIds that remain; prunes orphaned notes.
    bool updateLocal(const std::string& id,
                     const std::string& title,
                     const std::string& description,
                     const std::string& author,
                     const std::vector<std::string>& titleIds,
                     std::string& outError);

    // Replaces notes with the validated/pruned map (keys must be in titleIds).
    bool updateLocal(const std::string& id,
                     const std::string& title,
                     const std::string& description,
                     const std::string& author,
                     const std::vector<std::string>& titleIds,
                     const std::unordered_map<std::string, std::string>& notes,
                     std::string& outError);

    // Sets or clears (when empty/whitespace) a per-game note on a title in a
    // local collection. Persists to user_collections.json and bumps generation().
    bool setTitleNote(const std::string& collectionId,
                      const std::string& titleId,
                      const std::string& note,
                      std::string& outError);

    // Returns the note for titleId in collectionId (accepts optional "user:"
    // or "comm:" prefix; checks local then community for bare IDs).
    std::string getTitleNote(const std::string& collectionId,
                             const std::string& titleId) const;

    bool deleteLocal(const std::string& id, std::string& outError);

    // Toggles titleId membership in local collection `id`. Returns true on
    // success; when outAdded is non-null, writes true if added or false if
    // removed.
    bool toggleTitle(const std::string& id,
                     const std::string& titleId,
                     std::string& outError,
                     bool* outAdded = nullptr);

    bool addTitle(const std::string& id,
                  const std::string& titleId,
                  std::string& outError);

    bool removeTitle(const std::string& id,
                     const std::string& titleId,
                     std::string& outError);

    std::vector<std::string> collectionsContainingTitle(
        const std::string& titleId) const;

    // Resolves FavoriteEntry info hashes via CatalogService::findByInfoHash
    // (including multi-title entries) and creates a new local collection.
    std::optional<UserCollection> exportFavorites(
        const FavoritesService& favorites,
        const CatalogService& catalog,
        const std::string& title,
        const std::string& description,
        const std::string& author,
        std::string& outError);

    // --- Portable JSON Export / Import ---
    std::string exportCollectionJson(const std::string& id,
                                     std::string& outError) const;

    bool exportCollectionToFile(const std::string& id,
                                std::string& outPath,
                                std::string& outError) const;

    std::optional<UserCollection> importCollectionJson(
        const std::string& jsonText,
        std::string& outError);

    // Scans <rootPath>/collections/*.json and imports/merges valid files.
    // Returns number of imported/updated collections.
    size_t importCollectionsFromDirectory(std::string& outError);

    // --- Community Index & Remote Worker API ---
    std::vector<CommunityCollection> listCommunity() const;
    std::optional<CommunityCollection> findCommunity(
        const std::string& id) const;
    bool isLiked(const std::string& collectionId) const;
    std::vector<std::string> likedIds() const;
    int64_t communityGeneratedAt() const;

    // Copies a community collection (title, description, author, titleIds,
    // and notes) into a new local collection. Accepts optional "comm:" prefix.
    std::optional<UserCollection> copyCommunityToLocal(
        const std::string& communityId,
        std::string& outError);

    // Resolves "user:<id>", "comm:<id>", or bare "<id>" (local then community)
    // into normalized lowercase 16-hex Title IDs for CatalogBrowseRequest.
    std::optional<std::vector<std::string>> resolveTitleIds(
        const std::string& collectionKey) const;

    // Fetches GET /v1/index.json (with If-None-Match ETag), falling back to
    // mirrorUrl on failure. Saves cache atomically on update.
    // Optional `progress` receives -1 for indeterminate or 0..1 when Content-Length is known.
    bool refreshCommunityIndex(const std::string& proxyUrl,
                               std::string& outError,
                               ProgressCallback progress = {});

    // Signs POST /v1/collections (or PUT /v1/collections/<remote_id> if already
    // published), handles HTTP 401 clock_skew auto-retry once, updates local
    // publish state and persists user_collections.json.
    bool publishCollection(const std::string& id,
                           const std::string& proxyUrl,
                           std::string& outError);

    // Signs DELETE /v1/collections/<remote_id>, handles clock_skew retry once,
    // clears published/remote_id locally.
    bool unpublishCollection(const std::string& id,
                             const std::string& proxyUrl,
                             std::string& outError);

    // Signs POST or DELETE /v1/collections/<id>/like, handles clock_skew retry
    // once, updates liked_ids and cached community like count.
    bool setCommunityLike(const std::string& collectionId,
                          bool like,
                          const std::string& proxyUrl,
                          std::string& outError);

    // Signs POST /v1/collections/<id>/report with a reason enum
    // ("spam", "offensive", "links", "broken"), handles clock_skew retry once.
    bool reportCommunityCollection(const std::string& collectionId,
                                   const std::string& reason,
                                   const std::string& proxyUrl,
                                   std::string& outError,
                                   bool* outAlreadyReported = nullptr);

    // Returns a short share URL for QR/sharing: Worker URL when published or
    // found in community index; local Web Companion link otherwise.
    std::string buildShareUrl(const std::string& collectionId) const;

private:
    bool saveLocalLocked(const std::vector<UserCollection>& collections,
                         const std::vector<std::string>& likedIds,
                         std::string& outError) const;
    bool saveCommunityCacheLocked(const std::string& rawJson,
                                  const std::string& etag,
                                  std::string& outError) const;
    HttpResult performHttp(const HttpRequest& req) const;
    HttpResult performSignedRequest(const std::string& method,
                                    const std::string& apiPath,
                                    const std::string& body,
                                    const std::string& proxyUrl,
                                    std::string& outError);
    void upsertCommunityInMemoryLocked(const CommunityCollection& col);
    void removeCommunityInMemoryLocked(const std::string& id);

    std::string rootPath_;
    std::string path_;
    std::string communityCachePath_;
    std::string communityEtagPath_;
    std::string collectionsDir_;
    IdentityService* identity_ = nullptr;

    mutable std::mutex mutex_;
    std::string apiBaseUrl_;
    std::vector<std::string> cdnUrls_;
    std::string mirrorUrl_;
    bool preferRuMirror_ = false;
    HttpTransport httpTransport_;

    std::vector<UserCollection> localCollections_;
    std::vector<std::string> likedIds_;
    std::unordered_set<std::string> likedSet_;

    std::vector<CommunityCollection> communityCollections_;
    std::unordered_map<std::string, int64_t> recentlyUnpublished_;
    int64_t communityGeneratedAt_ = 0;
    std::string communityEtag_;
    std::string communityEtagUrl_;
    CommunityRefreshSource lastRefreshSource_ = CommunityRefreshSource::None;
    std::string lastRefreshError_;
    uint64_t generation_ = 0;
};

} // namespace pipensx
