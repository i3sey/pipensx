#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pipensx {

struct UltraNxDlcFile {
    std::string name;
    uint64_t size = 0;
    std::string resourceId;
    std::string extension;
};

struct UltraNxModFile {
    std::string name;
    uint64_t size = 0;
    std::string resourceId;
    std::string extension;
};

struct UltraNxGameFiles {
    std::string titleId;      // uppercase 16-hex
    std::string name;         // best localized title when available
    bool hasBase = false;
    uint64_t baseSize = 0;
    std::string baseExtension;
    bool hasUpdate = false;
    uint64_t updateSize = 0;
    std::string updateVersion; // raw API string e.g. "v262144"
    std::string updateExtension;
    bool hasDlcs = false;
    uint64_t dlcsSize = 0;
    std::vector<UltraNxDlcFile> dlcs;
    bool hasMods = false;
    uint64_t modsSize = 0;
    std::vector<UltraNxModFile> mods;
    uint64_t fullSize = 0;
    uint32_t releaseDate = 0; // YYYYMMDD when provided by API
    std::string updatedAt;

    bool hasAnyDownloadable() const {
        return hasBase || hasUpdate || !dlcs.empty() || !mods.empty();
    }

    // Decimal string for GameUpdateService ("v262144" -> "262144"), or empty.
    std::string updateVersionDecimal() const;
};

struct UltraNxCredentials {
    std::string deviceToken;
    std::string deviceSn;

    bool hasAuth() const { return !deviceToken.empty(); }

    // Ready-to-send HTTP Authorization header value ("DeviceID <token>").
    std::string authorizationHeader() const {
        if (deviceToken.empty())
            return {};
        if (deviceToken.compare(0, 9, "DeviceID ") == 0)
            return deviceToken;
        return "DeviceID " + deviceToken;
    }
};

struct UltraNxPairResult {
    std::string sn;
    std::string deviceId;
    std::string deviceToken;
    std::string authorization;
    std::string appName;
};

// Serialize/deserialize credentials for DownloadManager's single-string
// provider key slot. Never log the encoded string or device token.
std::string encodeUltraNxCredential(const UltraNxCredentials& creds);
bool decodeUltraNxCredential(const std::string& encoded,
                             UltraNxCredentials& out);

struct UltraNxHttpRequest {
    std::string method;        // "GET" or "POST"
    std::string url;
    std::string authorization; // optional full Authorization header value
    std::string contentType;   // optional Content-Type for POST
    std::string body;          // optional POST body
    bool followRedirects = true;
};

struct UltraNxHttpResponse {
    long status = 0;
    std::string body;
    std::string location;     // Location header when followRedirects == false
};

using UltraNxTransport = std::function<bool(const UltraNxHttpRequest&,
                                            UltraNxHttpResponse&,
                                            std::string&)>;

using UltraNxAuthInvalidCallback = std::function<void()>;

class UltraNxClient {
public:
    static constexpr const char* kBaseUrl = "https://api.ultranx.ru";
    static constexpr const char* kClientId = "app_3faacafd7735edd79e06886c1f911ea2";

    explicit UltraNxClient(UltraNxCredentials creds = {},
                           UltraNxTransport transport = {},
                           UltraNxAuthInvalidCallback onAuthInvalid = {});

    bool pair(const std::string& code, UltraNxPairResult& out,
              std::string& error);
    bool ensureAuthenticated(std::string& error);

    bool fetchAmount(uint64_t& amountOut, std::string& error);
    bool fetchIndexPage(uint32_t limit, uint32_t offset,
                        std::unordered_map<std::string, UltraNxGameFiles>& out,
                        size_t& pageCount, std::string& error);
    bool fetchFullIndex(std::unordered_map<std::string, UltraNxGameFiles>& out,
                        std::string& error,
                        const std::atomic<bool>* cancelled = nullptr,
                        const std::function<void(float)>& progress = {});

    bool fetchGame(const std::string& titleId, UltraNxGameFiles& out,
                   std::string& error);
    bool resolveDownloadUrl(const std::string& titleId,
                            const std::string& fileId,
                            std::string& urlOut, std::string& error);

    const UltraNxCredentials& credentials() const { return creds_; }

    // Pure helpers / parsers (unit-tested directly):
    static std::string normalizeTitleId(const std::string& titleId);
    static bool isValidTitleId(const std::string& titleId);
    static std::string parseUpdateVersionDecimal(const std::string& raw);
    static std::string urlEncodeForm(const std::string& value);
    static bool parsePairResponse(const std::string& json,
                                  UltraNxPairResult& out, std::string& error);
    static std::string parsePairError(const std::string& json, long status);
    static bool parseAmountResponse(const std::string& json,
                                    uint64_t& amountOut, std::string& error);
    static bool parseGameObject(const std::string& json,
                                const std::string& fallbackTitleId,
                                UltraNxGameFiles& out, std::string& error);
    static bool parseIndexPage(const std::string& json,
                               std::unordered_map<std::string, UltraNxGameFiles>& out,
                               size_t& pageCount, std::string& error);
    static std::string parseApiError(const std::string& json, long status);

private:
    bool send(const UltraNxHttpRequest& request, UltraNxHttpResponse& response,
              std::string& error);

    UltraNxCredentials creds_;
    UltraNxTransport transport_;
    UltraNxAuthInvalidCallback onAuthInvalid_;
};

// Persistent on-SD cache of notUltraNX direct-HTTP title_id -> files index.
// Thread-safe for concurrent reads from UI/GameUpdateService and background
// refresh workers.
class UltraNxIndexService {
public:
    static constexpr int kCacheVersion = 2;

    explicit UltraNxIndexService(std::string rootPath);

    bool load(std::string& error);
    bool refresh(UltraNxClient& client, std::string& error,
                 const std::atomic<bool>* cancelled = nullptr,
                 const std::function<void(float)>& progress = {});
    void clear();

    bool hasTitle(const std::string& titleId) const;
    std::optional<UltraNxGameFiles> find(const std::string& titleId) const;
    std::string updateVersionDecimal(const std::string& titleId) const;
    std::unordered_set<std::string> titleIds() const;
    std::vector<UltraNxGameFiles> snapshot() const;

    size_t count() const;
    uint64_t generation() const { return generation_.load(); }
    bool needsRefresh() const { return needsRefresh_.load(); }
    int64_t lastUpdatedEpochSec() const;
    std::string cachePath() const;

    static std::string serializeCache(
        const std::unordered_map<std::string, UltraNxGameFiles>& items);
    static bool parseCache(
        const std::string& json,
        std::unordered_map<std::string, UltraNxGameFiles>& out,
        std::string& error,
        int* cacheVersionOut = nullptr);

private:
    bool saveCache(const std::string& json, std::string& error) const;

    std::string rootPath_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, UltraNxGameFiles> index_;
    int64_t lastUpdatedEpochSec_ = 0;
    std::atomic<uint64_t> generation_{0};
    std::atomic<bool> needsRefresh_{false};
};

} // namespace pipensx
