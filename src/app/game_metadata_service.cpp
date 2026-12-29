#include "../core/client_identity.h"
#include "binary_codec.hpp"
#include "game_metadata_service.hpp"
#include "curl_https.hpp"
#include "snapshot_zstd.hpp"
#include "../platform/thread_affinity.hpp"

extern "C" {
#include "../core/sha1.h"
#include "../core/sha256.h"
#include "../core/util.h"
}

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <dirent.h>
#include <fstream>
#include <borealis/extern/nlohmann/json.hpp>
#include <sys/stat.h>
#include <unistd.h>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <borealis/extern/nanovg/stb_image.h>
#pragma GCC diagnostic pop

namespace pipensx {
namespace {

constexpr size_t kMaxIndexBytes = 24 * 1024 * 1024;
constexpr size_t kMaxManifestBytes = 64 * 1024;
constexpr size_t kMaxDetailsBytes = 256 * 1024;
constexpr size_t kMaxImageBytes = 3 * 1024 * 1024;
// UI_PLAN F6: upper ceiling for decoded RGBA in application mode. Runtime
// policy lowers it for constrained launches and while package installation
// needs the heap (recommendedImageCacheBudget()).
constexpr size_t kMaxImageCacheBytes = 96 * 1024 * 1024;
constexpr size_t kAppletImageCacheBytes = 24 * 1024 * 1024;
constexpr size_t kInstallImageCacheBytes = 24 * 1024 * 1024;
constexpr size_t kAppletInstallImageCacheBytes = 8 * 1024 * 1024;
constexpr uint64_t kImageRetryDelayMs = 30 * 1000;
constexpr size_t kImageNetworkWorkerCount = 2;
constexpr size_t kMaxQueuedImageRequests = 64;
// Per-connection receive cap while a torrent is transferring: covers keep
// arriving, they just stop competing with the swarm for the link. Ceiling is
// per fetch, so the real worst case is this times kImageNetworkWorkerCount.
constexpr long kThrottledImageBytesPerSecond = 128 * 1024;
constexpr const char* kDefaultMetadataIndexUrl =
    "https://github.com/i3sey/pipensx-metadata/releases/latest/download/"
    "game_metadata_index.json";

#ifdef __SWITCH__
std::atomic<bool> imageRelayLogged{false};
#endif
std::atomic<uint32_t> imageFailureLogs{0};

struct HttpBuffer {
    std::vector<uint8_t> data;
    size_t limit = 0;
    bool overflow = false;
};

struct HttpCancellation {
    const std::atomic<bool>* service = nullptr;
    const std::atomic<bool>* request = nullptr;

    bool requested() const {
        return (service && service->load(std::memory_order_relaxed)) ||
               (request && request->load(std::memory_order_relaxed));
    }
};

bool failIfRefreshCancelled(const std::atomic<bool>* cancelled,
                            std::string& error) {
    if (!cancelled || !cancelled->load(std::memory_order_relaxed))
        return false;
    error = "Metadata refresh cancelled.";
    return true;
}

size_t writeBytes(void* bytes, size_t size, size_t count, void* user) {
    HttpBuffer* buffer = static_cast<HttpBuffer*>(user);
    size_t total = size * count;
    if (buffer->data.size() + total > buffer->limit) {
        buffer->overflow = true;
        return 0;
    }
    const uint8_t* begin = static_cast<const uint8_t*>(bytes);
    buffer->data.insert(buffer->data.end(), begin, begin + total);
    return total;
}

bool makeDirectories(const std::string& path) {
    char buffer[1024];
    if (path.empty() || path.size() >= sizeof(buffer))
        return false;
    std::snprintf(buffer, sizeof(buffer), "%s", path.c_str());
    // Skip a "device:" mount prefix (e.g. "sdmc:/") — mkdir on the bare mount
    // root fails with a non-EEXIST errno on libnx and would abort the walk
    // before the real subdirectories get created.
    char* start = buffer + 1;
    char* colon = std::strchr(buffer, ':');
    if (colon && colon[1] == '/')
        start = colon + 2;
    for (char* cursor = start; *cursor; ++cursor) {
        if (*cursor != '/')
            continue;
        *cursor = '\0';
        if (mkdir(buffer, 0755) != 0 && errno != EEXIST)
            return false;
        *cursor = '/';
    }
    return mkdir(buffer, 0755) == 0 || errno == EEXIST;
}

bool readFile(const std::string& path, std::vector<uint8_t>& bytes,
              size_t maxBytes, std::string& error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "Unable to open metadata file.";
        return false;
    }
    input.seekg(0, std::ios::end);
    std::streamoff size = input.tellg();
    input.seekg(0, std::ios::beg);
    if (size <= 0 || size > static_cast<std::streamoff>(maxBytes)) {
        error = "Metadata file is empty or too large.";
        return false;
    }
    bytes.resize(static_cast<size_t>(size));
    input.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!input) {
        error = "Unable to read metadata file.";
        return false;
    }
    if (isZstdPath(path))
        return decompressZstd(bytes, maxBytes, error);
    return true;
}

bool writeAtomic(const std::string& path, const std::vector<uint8_t>& data,
                 std::string& error,
                 const std::atomic<bool>* cancelled = nullptr) {
    std::string temporary = path + ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            error = "Unable to create metadata cache.";
            return false;
        }
        output.write(reinterpret_cast<const char*>(data.data()),
                     static_cast<std::streamsize>(data.size()));
        output.flush();
        if (!output.good()) {
            unlink(temporary.c_str());
            error = "Unable to write metadata cache.";
            return false;
        }
    }
    if (failIfRefreshCancelled(cancelled, error)) {
        unlink(temporary.c_str());
        return false;
    }
    if (rename(temporary.c_str(), path.c_str()) == 0)
        return true;
    // Switch fsdev/FatFs rename() fails when the target already exists (no
    // POSIX overwrite), so drop the old file first and retry.
    if ((unlink(path.c_str()) == 0 || errno == ENOENT) &&
        rename(temporary.c_str(), path.c_str()) == 0)
        return true;
    unlink(temporary.c_str());
    error = "Unable to replace metadata cache.";
    return false;
}

thread_local CURL** tlsWorkerCurlSlot = nullptr;

struct ScopedWorkerCurlSlot {
    CURL* handle = nullptr;
    CURL** previous = nullptr;
    ScopedWorkerCurlSlot() : previous(tlsWorkerCurlSlot) {
        tlsWorkerCurlSlot = &handle;
    }
    ~ScopedWorkerCurlSlot() {
        tlsWorkerCurlSlot = previous;
        if (handle)
            curl_easy_cleanup(handle);
    }
};

struct EtagCapture {
    std::string etag;
};

std::string parseEtagHeaderLine(const std::string& line) {
    constexpr const char kName[] = "etag:";
    constexpr size_t kNameLen = 5;
    if (line.size() <= kNameLen)
        return {};
    for (size_t i = 0; i < kNameLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(line[i])) != kName[i])
            return {};
    }
    size_t start = kNameLen;
    size_t end = line.size();
    while (start < end && (line[start] == ' ' || line[start] == '\t'))
        ++start;
    while (end > start &&
           (line[end - 1] == '\r' || line[end - 1] == '\n' ||
            line[end - 1] == ' ' || line[end - 1] == '\t')) {
        --end;
    }
    const size_t len = end - start;
    if (len == 0 || len > 256)
        return {};
    std::string value = line.substr(start, len);
    for (unsigned char c : value) {
        if (c < 0x20 || c == 0x7f)
            return {};
    }
    return value;
}

size_t captureEtagHeader(char* ptr, size_t size, size_t nmemb, void* user) {
    const size_t total = size * nmemb;
    if (total == 0 || !user)
        return total;
    auto* capture = static_cast<EtagCapture*>(user);
    std::string parsed = parseEtagHeaderLine(std::string(ptr, total));
    if (!parsed.empty())
        capture->etag = std::move(parsed);
    return total;
}

std::string readEtagSidecar(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return {};
    std::string value;
    std::getline(input, value);
    while (!value.empty() &&
           (value.back() == '\r' || value.back() == '\n' ||
            value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    if (value.size() > 256)
        return {};
    for (unsigned char c : value) {
        if (c < 0x20 || c == 0x7f)
            return {};
    }
    return value;
}

bool httpGetOnce(const std::string& url, size_t limit,
                 std::vector<uint8_t>& data, std::string& error,
                 bool followRedirects = true,
                 std::string* effectiveUrl = nullptr,
                 bool verifyTls = false,
                 const std::atomic<bool>* stopping = nullptr,
                 long maxRecvBytesPerSecond = 0,
                 const std::atomic<bool>* cancelled = nullptr,
                 const std::string& ifNoneMatch = {},
                 std::string* outEtag = nullptr,
                 bool* outNotModified = nullptr) {
    data.clear();
    if (outEtag) outEtag->clear();
    if (outNotModified) *outNotModified = false;
    const bool pooled = tlsWorkerCurlSlot != nullptr;
    CURL* curl = nullptr;
    if (pooled) {
        if (!*tlsWorkerCurlSlot)
            *tlsWorkerCurlSlot = curl_easy_init();
        curl = *tlsWorkerCurlSlot;
    } else {
        curl = curl_easy_init();
    }
    if (!curl) {
        error = "Unable to initialize HTTP.";
        return false;
    }
    struct HandleGuard {
        CURL* handle;
        bool pooled;
        ~HandleGuard() {
            if (!handle)
                return;
            if (pooled)
                curl_easy_reset(handle);
            else
                curl_easy_cleanup(handle);
        }
    } guard{curl, pooled};
    if (pooled)
        curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 2L);
    HttpBuffer buffer;
    buffer.limit = limit;
    EtagCapture etagCapture;
    curl_slist* headers = nullptr;
    if (!ifNoneMatch.empty()) {
        const std::string line = "If-None-Match: " + ifNoneMatch;
        headers = curl_slist_append(headers, line.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, captureEtagHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &etagCapture);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, followRedirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    const bool relayRequest =
        url.find("weserv.nl/") != std::string::npos ||
        url.find("wsrv.nl/") != std::string::npos ||
        url.find("i0.wp.com/") != std::string::npos ||
        url.find("duckduckgo.com/") != std::string::npos;
    /* Every handle here runs on a background thread; without this
       libcurl installs signal handlers to time out DNS, which is not
       thread-safe (libcurl-thread(3)). */
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    // A throttled fetch is slow by design, so the wall-clock timeout has to
    // cover kMaxImageBytes at the cap instead of tripping on it.
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,
                     maxRecvBytesPerSecond ? 60L : (relayRequest ? 20L : 25L));
    curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE,
                     (curl_off_t)maxRecvBytesPerSecond);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBytes);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    HttpCancellation cancellation{stopping, cancelled};
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
            const auto* state = static_cast<const HttpCancellation*>(opaque);
            return state && state->requested() ? 1 : 0;
        });
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancellation);
    if (verifyTls)
        curlApplyTrustedSsl(curl);
    else {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    char* effective = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    if (headers)
        curl_slist_free_all(headers);
    if (effectiveUrl)
        *effectiveUrl = effective ? std::string(effective) : std::string();
    if (result == CURLE_OK && status == 304 && !ifNoneMatch.empty()) {
        if (outNotModified) *outNotModified = true;
        if (outEtag) *outEtag = std::move(etagCapture.etag);
        return true;
    }
    if (result != CURLE_OK || status < 200 || status >= 300 ||
        buffer.overflow) {
        if (buffer.overflow)
            error = "HTTP response exceeded size limit.";
        else if (result != CURLE_OK)
            error = std::string("HTTP error: ") + curl_easy_strerror(result);
        else
            error = "HTTP status " + std::to_string(status) + ".";
        return false;
    }
    data = std::move(buffer.data);
    if (outEtag) *outEtag = std::move(etagCapture.etag);
    return true;
}

#ifdef __SWITCH__
bool isNintendoImageUrl(const std::string& url) {
    static const char* const prefixes[] = {
        "https://img-eshop.cdn.nintendo.net/",
        "https://assets.nintendo.com/",
    };
    for (const char* prefix : prefixes) {
        const size_t n = std::strlen(prefix);
        if (url.compare(0, n, prefix) == 0)
            return true;
    }
    return false;
}

std::string percentEncode(const std::string& value) {
    static const char digits[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size() * 3);
    for (unsigned char byte : value) {
        if ((byte >= 'a' && byte <= 'z') ||
            (byte >= 'A' && byte <= 'Z') ||
            (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' ||
            byte == '.' || byte == '~') {
            encoded.push_back(static_cast<char>(byte));
        } else {
            encoded.push_back('%');
            encoded.push_back(digits[byte >> 4]);
            encoded.push_back(digits[byte & 15]);
        }
    }
    return encoded;
}

std::string weservRelayUrl(const std::string& sourceUrl, bool secure) {
    return std::string(secure ? "https://images.weserv.nl/?url="
                              : "http://images.weserv.nl/?url=") +
           percentEncode(sourceUrl) + "&output=jpg";
}

// Jetpack Photon (Automattic infra, not Cloudflare). Wants the source host
// and path with the scheme stripped, ?ssl=1 to fetch the origin over HTTPS.
std::string photonRelayUrl(const std::string& sourceUrl) {
    static const std::string https = "https://";
    std::string rest = sourceUrl.compare(0, https.size(), https) == 0
                           ? sourceUrl.substr(https.size())
                           : sourceUrl;
    return "https://i0.wp.com/" + rest + "?ssl=1";
}

// DuckDuckGo image proxy (DDG/Bing infra, not Cloudflare).
std::string ddgRelayUrl(const std::string& sourceUrl) {
    return "https://external-content.duckduckgo.com/iu/?u=" +
           percentEncode(sourceUrl);
}

#endif

bool httpGet(const std::string& url, size_t limit, std::vector<uint8_t>& data,
             std::string& error,
             const std::atomic<bool>* stopping = nullptr,
             long maxRecvBytesPerSecond = 0,
             const std::atomic<bool>* cancelled = nullptr) {
    auto attempt = [&](const std::string& requestUrl) {
        std::string attemptError;
        if (!httpGetOnce(requestUrl, limit, data, attemptError, true, nullptr,
                         false, stopping, maxRecvBytesPerSecond, cancelled)) {
            error = std::move(attemptError);
            return false;
        }
        return true;
    };

#ifdef __SWITCH__
    if (isNintendoImageUrl(url)) {
        // img-eshop (and store CDN) is geo-blocked for RU, so a direct fetch
        // dead-ends there.
        // Fan out across image relays on diverse infra (so one ASN slips past
        // the censor); whichever answers first wins.
        const std::string relays[] = {
            photonRelayUrl(url),          // Automattic
            ddgRelayUrl(url),             // DuckDuckGo / Bing
            weservRelayUrl(url, false),   // Cloudflare, http
            weservRelayUrl(url, true),    // Cloudflare, https
        };
        for (const std::string& relayUrl : relays) {
            if (attempt(relayUrl)) {
                bool expected = false;
                if (imageRelayLogged.compare_exchange_strong(expected, true))
                    log_msg("[metadata] image relay active: %s\n",
                            relayUrl.c_str());
                return true;
            }
        }
        return false;
    }
#endif

    return attempt(url);
}

std::string hex20String(const uint8_t digest[20]) {
    static const char digits[] = "0123456789abcdef";
    std::string out(40, '0');
    for (size_t i = 0; i < 20; ++i) {
        out[i * 2] = digits[digest[i] >> 4];
        out[i * 2 + 1] = digits[digest[i] & 15];
    }
    return out;
}

std::string hex32String(const uint8_t digest[32]) {
    static const char digits[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        out[i * 2] = digits[digest[i] >> 4];
        out[i * 2 + 1] = digits[digest[i] & 15];
    }
    return out;
}

// Memory-cache key: one entry per (source, size class). The disk cache below
// stays keyed by URL alone — both classes decode from the same bytes.
std::string imageCacheKey(const std::string& url, int maxDim) {
    return url + '#' + std::to_string(maxDim);
}

std::string cacheNameForUrl(const std::string& url) {
    uint8_t digest[20];
    sha1(url.data(), url.size(), digest);
    return hex20String(digest) + ".img";
}

uint64_t monotonicMilliseconds() {
    return static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                      .time_since_epoch()).count());
}

constexpr int kMaxDecodedImageDimension = 4096;
constexpr uint64_t kMaxDecodedImageBytes = 64 * 1024 * 1024;

bool validDecodedImageSize(int width, int height) {
    return width > 0 && height > 0 &&
           width <= kMaxDecodedImageDimension &&
           height <= kMaxDecodedImageDimension &&
           static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4 <=
               kMaxDecodedImageBytes;
}

bool inspectImage(const std::vector<uint8_t>& bytes, int& width, int& height) {
    int channels = 0;
    return !bytes.empty() &&
           stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()),
                                 &width, &height, &channels) &&
           validDecodedImageSize(width, height);
}

bool isSwitchBoxartTemplate(int width, int height, const uint8_t* pixels) {
    if (!pixels || width < 180 || height < 300 ||
        width * 1000 < height * 600 || width * 1000 > height * 630)
        return false;
    // The source resizes its plastic-case template (currently 368x600).
    // Sample both rims proportionally; white artwork alone is not a case.
    const int rimY = std::max(1, (height * 5 + 320) / 640);
    const int rimX = width - std::max(1, (width * 6 + 195) / 390);
    auto grey = [](const uint8_t* p, int maximum) {
        const int low = std::min({p[0], p[1], p[2]});
        const int high = std::max({p[0], p[1], p[2]});
        return low >= 180 && high <= maximum && high - low <= 12;
    };
    int topMatches = 0, rightMatches = 0;
    for (int part = 1; part <= 3; ++part) {
        const auto* top = pixels + (static_cast<size_t>(rimY) * width +
                                    width * part / 4) * 4;
        const auto* right = pixels + (static_cast<size_t>(height * part / 4) *
                                      width + rimX) * 4;
        topMatches += grey(top, 255);
        rightMatches += grey(right, 235);
    }
    return topMatches >= 2 && rightMatches >= 2;
}

std::vector<uint8_t> cropSwitchBoxartTemplate(const uint8_t* pixels,
                                             int& width, int& height) {
    const int cropTop = (height * 16 + 639) / 640;
    const int cropRight = (width * 18 + 389) / 390;
    const int newWidth = width - cropRight;
    const int newHeight = height - 2 * cropTop;
    std::vector<uint8_t> cropped(static_cast<size_t>(newWidth) * newHeight * 4);
    for (int y = 0; y < newHeight; ++y) {
        const uint8_t* srcRow = pixels +
            static_cast<size_t>(cropTop + y) * width * 4;
        uint8_t* dstRow = cropped.data() + static_cast<size_t>(y) * newWidth * 4;
        std::memcpy(dstRow, srcRow, static_cast<size_t>(newWidth) * 4);
    }
    width = newWidth;
    height = newHeight;
    return cropped;
}

std::vector<uint8_t> trimWhitePosterBorder(const uint8_t* pixels,
                                           int& width, int& height) {
    if (width * 2 < height || width * 5 > height * 4)
        return {};
    auto white = [&](int x, int y) {
        const auto* p = pixels + (static_cast<size_t>(y) * width + x) * 4;
        return p[0] >= 235 && p[1] >= 235 && p[2] >= 235;
    };
    auto whiteRow = [&](int y) {
        int count = 0;
        for (int x = 0; x < width; ++x) count += white(x, y);
        return count * 100 >= width * 98;
    };
    auto whiteColumn = [&](int x) {
        int count = 0;
        for (int y = 0; y < height; ++y) count += white(x, y);
        return count * 100 >= height * 98;
    };
    int top = 0, bottom = 0, left = 0, right = 0;
    while (top < height / 10 && whiteRow(top)) ++top;
    while (bottom < height / 10 && whiteRow(height - 1 - bottom)) ++bottom;
    while (left < width / 10 && whiteColumn(left)) ++left;
    while (right < width / 10 && whiteColumn(width - 1 - right)) ++right;
    // Require a bounded frame on all four sides; blank/light artwork stays intact.
    if (top < std::max(1, height / 100) || bottom < std::max(1, height / 100) ||
        left < std::max(1, width / 100) || right < std::max(1, width / 100) ||
        top == height / 10 || bottom == height / 10 ||
        left == width / 10 || right == width / 10)
        return {};
    // Step past the JPEG halo at the paper/art boundary.
    const int inset = std::max(1, std::min(width, height) / 400);
    left += inset; right += inset; top += inset; bottom += inset;
    const int newWidth = width - left - right;
    const int newHeight = height - top - bottom;
    std::vector<uint8_t> cropped(static_cast<size_t>(newWidth) * newHeight * 4);
    for (int y = 0; y < newHeight; ++y)
        std::memcpy(cropped.data() + static_cast<size_t>(y) * newWidth * 4,
                    pixels + (static_cast<size_t>(top + y) * width + left) * 4,
                    static_cast<size_t>(newWidth) * 4);
    width = newWidth;
    height = newHeight;
    return cropped;
}

// Produce the requested size class directly from stb's decode buffer. For an
// oversized source this avoids first copying the full RGBA image into a vector
// and then allocating another vector for the thumbnail.
std::vector<uint8_t> sizedRgba(const uint8_t* pixels, int& width, int& height,
                               int maxDim) {
    const int longEdge = std::max(width, height);
    if (maxDim <= 0 || longEdge <= maxDim)
        return std::vector<uint8_t>(
            pixels, pixels + static_cast<size_t>(width) * height * 4);
    // Fullscreen screenshots (e.g. 1920x1080 -> 1280x720) use exact area-box
    // downscaling instead of coarse integer decimation (which drops 1080p to
    // 960x540 and forces NanoVG to upscale it back up).
    if (maxDim >= GameMetadataService::kImageDimFull) {
        const int dw = std::max(1, static_cast<int>(std::lround(
            static_cast<double>(width) * maxDim / longEdge)));
        const int dh = std::max(1, static_cast<int>(std::lround(
            static_cast<double>(height) * maxDim / longEdge)));
        if (dw < width || dh < height) {
            std::vector<uint8_t> out(static_cast<size_t>(dw) * dh * 4);
            const double scaleX = static_cast<double>(width) / dw;
            const double scaleY = static_cast<double>(height) / dh;
            for (int y = 0; y < dh; ++y) {
                const double sy0 = y * scaleY;
                const double sy1 = std::min(static_cast<double>(height),
                                            (y + 1) * scaleY);
                const int iy0 = static_cast<int>(std::floor(sy0));
                const int iy1 = std::min(
                    height - 1, std::max(iy0, static_cast<int>(std::ceil(sy1)) - 1));
                for (int x = 0; x < dw; ++x) {
                    const double sx0 = x * scaleX;
                    const double sx1 = std::min(static_cast<double>(width),
                                                (x + 1) * scaleX);
                    const int ix0 = static_cast<int>(std::floor(sx0));
                    const int ix1 = std::min(
                        width - 1, std::max(ix0, static_cast<int>(std::ceil(sx1)) - 1));
                    double r = 0.0, g = 0.0, b = 0.0, a = 0.0, totalW = 0.0;
                    for (int iy = iy0; iy <= iy1; ++iy) {
                        const double wy =
                            std::min(static_cast<double>(iy + 1), sy1) -
                            std::max(static_cast<double>(iy), sy0);
                        if (wy <= 0.0)
                            continue;
                        const uint8_t* row =
                            pixels + static_cast<size_t>(iy) * width * 4;
                        for (int ix = ix0; ix <= ix1; ++ix) {
                            const double wx =
                                std::min(static_cast<double>(ix + 1), sx1) -
                                std::max(static_cast<double>(ix), sx0);
                            if (wx <= 0.0)
                                continue;
                            const double w = wx * wy;
                            const uint8_t* p = row + static_cast<size_t>(ix) * 4;
                            r += p[0] * w;
                            g += p[1] * w;
                            b += p[2] * w;
                            a += p[3] * w;
                            totalW += w;
                        }
                    }
                    uint8_t* dst =
                        out.data() + (static_cast<size_t>(y) * dw + x) * 4;
                    if (totalW > 0.0) {
                        const double inv = 1.0 / totalW;
                        dst[0] = static_cast<uint8_t>(std::clamp(
                            static_cast<int>(std::lround(r * inv)), 0, 255));
                        dst[1] = static_cast<uint8_t>(std::clamp(
                            static_cast<int>(std::lround(g * inv)), 0, 255));
                        dst[2] = static_cast<uint8_t>(std::clamp(
                            static_cast<int>(std::lround(b * inv)), 0, 255));
                        dst[3] = static_cast<uint8_t>(std::clamp(
                            static_cast<int>(std::lround(a * inv)), 0, 255));
                    }
                }
            }
            width = dw;
            height = dh;
            return out;
        }
    }
    const int factor = (longEdge + maxDim - 1) / maxDim;
    const int dw = width / factor;
    const int dh = height / factor;
    if (dw <= 0 || dh <= 0)
        return std::vector<uint8_t>(
            pixels, pixels + static_cast<size_t>(width) * height * 4);
    std::vector<uint8_t> out(static_cast<size_t>(dw) * dh * 4);
    const uint32_t area = static_cast<uint32_t>(factor) * factor;
    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            uint32_t r = 0, g = 0, b = 0, a = 0;
            for (int fy = 0; fy < factor; ++fy) {
                const uint8_t* row =
                    pixels +
                    (static_cast<size_t>(y * factor + fy) * width +
                     static_cast<size_t>(x) * factor) * 4;
                for (int fx = 0; fx < factor; ++fx) {
                    r += row[0];
                    g += row[1];
                    b += row[2];
                    a += row[3];
                    row += 4;
                }
            }
            uint8_t* dst = out.data() + (static_cast<size_t>(y) * dw + x) * 4;
            dst[0] = static_cast<uint8_t>(r / area);
            dst[1] = static_cast<uint8_t>(g / area);
            dst[2] = static_cast<uint8_t>(b / area);
            dst[3] = static_cast<uint8_t>(a / area);
        }
    }
    width = dw;
    height = dh;
    return out;
}

std::string stringValue(const nlohmann::json& item, const char* key) {
    if (!item.contains(key) || !item[key].is_string())
        return "";
    return item[key].get<std::string>();
}

void parseMetadataObject(const nlohmann::json& item, GameMetadata& metadata) {
    metadata.titleId = stringValue(item, "titleId");
    if (metadata.titleId.empty())
        metadata.titleId = stringValue(item, "id");
    metadata.latestVersion = stringValue(item, "latestVersion");
    if (metadata.latestVersion.empty())
        metadata.latestVersion = stringValue(item, "latest_version");
    metadata.match = stringValue(item, "match");
    metadata.name = stringValue(item, "name");
    metadata.intro = stringValue(item, "intro");
    metadata.description = stringValue(item, "description");
    metadata.publisher = stringValue(item, "publisher");
    metadata.releaseDate = stringValue(item, "releaseDate");
    metadata.iconUrl = stringValue(item, "iconUrl");
    if (metadata.iconUrl.empty())
        metadata.iconUrl = stringValue(item, "icon");
    metadata.bannerUrl = stringValue(item, "bannerUrl");
    if (metadata.bannerUrl.empty())
        metadata.bannerUrl = stringValue(item, "banner");
    metadata.screenshots.clear();
    if (item.contains("screenshots") && item["screenshots"].is_array()) {
        for (const auto& value : item["screenshots"]) {
            if (value.is_string() && metadata.screenshots.size() < 4)
                metadata.screenshots.push_back(value.get<std::string>());
        }
    } else if (item.contains("screens") && item["screens"].is_array()) {
        for (const auto& value : item["screens"]) {
            if (value.is_string() && metadata.screenshots.size() < 4)
                metadata.screenshots.push_back(value.get<std::string>());
        }
    }
    metadata.categories.clear();
    if (item.contains("categories") && item["categories"].is_array()) {
        for (const auto& value : item["categories"]) {
            if (value.is_string() && metadata.categories.size() < 6)
                metadata.categories.push_back(value.get<std::string>());
        }
    } else if (item.contains("category") && item["category"].is_array()) {
        for (const auto& value : item["category"]) {
            if (value.is_string() && metadata.categories.size() < 6)
                metadata.categories.push_back(value.get<std::string>());
        }
    }
    metadata.players = 0;
    if (item.contains("players") && item["players"].is_number_unsigned()) {
        uint64_t players = item["players"].get<uint64_t>();
        if (players > 0 && players <= 64)
            metadata.players = static_cast<uint8_t>(players);
    }
    metadata.modes = 0;
    metadata.hasModes = false;
    if (item.contains("modes") && item["modes"].is_array()) {
        metadata.hasModes = true;
        for (const auto& value : item["modes"]) {
            if (!value.is_string())
                continue;
            const std::string mode = value.get<std::string>();
            if (mode == "split")
                metadata.modes |= kPlayerModeSplit;
            else if (mode == "coop")
                metadata.modes |= kPlayerModeCoop;
            else if (mode == "lan")
                metadata.modes |= kPlayerModeLan;
            else if (mode == "online")
                metadata.modes |= kPlayerModeOnline;
            // Unknown modes are ignored: a newer index must stay readable.
        }
    }
}

std::string manifestIndexSha(const std::string& json) {
    nlohmann::json root = nlohmann::json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        !root.contains("index") || !root["index"].is_object() ||
        !root["index"].contains("sha256") ||
        !root["index"]["sha256"].is_string())
        return {};
    std::string sha = root["index"]["sha256"].get<std::string>();
    std::transform(sha.begin(), sha.end(), sha.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (sha.size() != 64 ||
        !std::all_of(sha.begin(), sha.end(), [](unsigned char c) {
            return std::isxdigit(c) != 0;
        }))
        return {};
    return sha;
}

bool fetchTrustedMetadata(const std::string& url, size_t limit,
                          std::vector<uint8_t>& data, std::string& error,
                          const std::atomic<bool>* stopping = nullptr,
                          const std::atomic<bool>* cancelled = nullptr,
                          const std::string& ifNoneMatch = {},
                          std::string* outEtag = nullptr,
                          bool* outNotModified = nullptr) {
    std::string effectiveUrl;
    if (!httpGetOnce(url, limit, data, error, true, &effectiveUrl, true,
                     stopping, 0, cancelled, ifNoneMatch, outEtag,
                     outNotModified))
        return false;
    if (!GameMetadataService::isTrustedRedirect(effectiveUrl)) {
        data.clear();
        if (outNotModified) *outNotModified = false;
        error = "Metadata download redirected to an untrusted host.";
        return false;
    }
    return true;
}

void pruneIndexCache(const std::string& root, const std::string& keepSha) {
    DIR* directory = opendir(root.c_str());
    if (!directory)
        return;
    while (dirent* entry = readdir(directory)) {
        std::string name = entry->d_name;
        if (name.size() != 69 || name.substr(64) != ".json" ||
            name.compare(0, 64, keepSha) == 0)
            continue;
        const bool isHash = std::all_of(
            name.begin(), name.begin() + 64, [](unsigned char c) {
                return std::isxdigit(c) != 0;
            });
        if (isHash)
            unlink((root + "/" + name).c_str());
    }
    closedir(directory);
}

} // namespace

GameMetadataService::GameMetadataService(std::string rootPath,
                                         std::string bundledPath,
                                         std::string manifestUrl,
                                         MetadataFetcher metadataFetcher,
                                         ImageFetcher imageFetcher)
    : rootPath_(std::move(rootPath)),
      cacheRoot_(rootPath_ + "/catalog/metadata"),
      imageRoot_(rootPath_ + "/catalog/images"),
      bundledPath_(std::move(bundledPath)),
      manifestUrl_(std::move(manifestUrl)),
      metadataFetcher_(std::move(metadataFetcher)),
      customMetadataFetcher_(static_cast<bool>(metadataFetcher_)),
      imageFetcher_(std::move(imageFetcher)) {
    if (!metadataFetcher_) {
        metadataFetcher_ = [this](const std::string& url, size_t limit,
                                  std::vector<uint8_t>& data,
                                  std::string& error,
                                  const std::atomic<bool>* cancelled) {
            return fetchTrustedMetadata(url, limit, data, error,
                                        &stoppingRequested_, cancelled);
        };
    }
    if (!imageFetcher_) {
        imageFetcher_ = [this](const std::string& url, size_t limit,
                               std::vector<uint8_t>& data,
                               std::string& error,
                               const std::atomic<bool>* cancelled) {
            const ImageNetwork mode =
                imageNetwork_.load(std::memory_order_relaxed);
            const long recvCap = mode == ImageNetwork::Throttled
                                     ? kThrottledImageBytesPerSecond : 0;
            return httpGet(url, limit, data, error, &stoppingRequested_,
                           recvCap, cancelled);
        };
    }
    makeDirectories(cacheRoot_);
    makeDirectories(imageRoot_);
    imageLocalWorker_ =
        std::thread(&GameMetadataService::imageLocalWorkerMain, this);
    imageNetworkWorkers_.reserve(kImageNetworkWorkerCount);
    for (size_t i = 0; i < kImageNetworkWorkerCount; ++i)
        imageNetworkWorkers_.emplace_back(
            &GameMetadataService::imageNetworkWorkerMain, this);
}

GameMetadataService::~GameMetadataService() {
    stoppingRequested_.store(true, std::memory_order_relaxed);
    std::vector<ImageCallback> cancelled;
    {
        std::lock_guard<std::mutex> lock(imageMutex_);
        stoppingImages_ = true;
        imageLocalQueue_.clear();
        imageNetworkQueue_.clear();
        for (auto& request : imageRequests_) {
            if (request.second.cancelled)
                request.second.cancelled->store(
                    true, std::memory_order_relaxed);
            for (auto& registration : request.second.callbacks)
                cancelled.push_back(std::move(registration.callback));
        }
        imageRequests_.clear();
    }
    imageReady_.notify_all();
    for (auto& callback : cancelled)
        callback(nullptr);
    if (imageLocalWorker_.joinable())
        imageLocalWorker_.join();
    for (std::thread& worker : imageNetworkWorkers_)
        if (worker.joinable())
            worker.join();
}

bool GameMetadataService::parseIndex(const std::string& json,
                                     std::vector<GameMetadata>& items,
                                     std::string& error,
                                     const std::atomic<bool>* cancelled) {
    items.clear();
    if (failIfRefreshCancelled(cancelled, error))
        return false;
    nlohmann::json root = nlohmann::json::parse(json, nullptr, false);
    if (failIfRefreshCancelled(cancelled, error))
        return false;
    if (root.is_discarded() || !root.is_array()) {
        error = "Metadata index is not a JSON array.";
        return false;
    }
    for (const auto& item : root) {
        if (failIfRefreshCancelled(cancelled, error)) {
            items.clear();
            return false;
        }
        if (!item.is_object())
            continue;
        GameMetadata metadata;
        metadata.infoHash = stringValue(item, "infoHash");
        if (metadata.infoHash.size() != 40)
            continue;
        std::transform(metadata.infoHash.begin(), metadata.infoHash.end(),
                       metadata.infoHash.begin(), [](unsigned char c) {
                           return static_cast<char>(std::toupper(c));
                       });
        parseMetadataObject(item, metadata);
        if (metadata.titleId.empty() || metadata.name.empty())
            continue;
        items.push_back(std::move(metadata));
    }
    if (items.empty()) {
        error = "Metadata index contains no usable entries.";
        return false;
    }
    return true;
}

bool GameMetadataService::isTrustedSource(const std::string& url) {
    static const char* const prefixes[] = {
        "https://raw.githubusercontent.com/i3sey/pipensx-metadata/",
        "https://github.com/i3sey/pipensx-metadata/releases/",
    };
    for (const char* prefix : prefixes)
        if (url.rfind(prefix, 0) == 0)
            return true;
    return false;
}

bool GameMetadataService::isTrustedRedirect(const std::string& url) {
    static const char* const prefixes[] = {
        "https://raw.githubusercontent.com/i3sey/pipensx-metadata/",
        "https://github.com/i3sey/pipensx-metadata/releases/",
        "https://release-assets.githubusercontent.com/",
        "https://objects.githubusercontent.com/",
    };
    for (const char* prefix : prefixes)
        if (url.rfind(prefix, 0) == 0)
            return true;
    return false;
}

bool GameMetadataService::prepareSnapshot(const std::string& manifestJson,
                                          const std::string& indexJson,
                                          MetadataSnapshot& snapshot,
                                          std::string& error,
                                          const std::atomic<bool>* cancelled) {
    snapshot = {};
    if (failIfRefreshCancelled(cancelled, error))
        return false;
    if (manifestJson.empty() || manifestJson.size() > kMaxManifestBytes) {
        error = "Metadata manifest is empty or too large.";
        return false;
    }
    nlohmann::json root =
        nlohmann::json::parse(manifestJson, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        !root.contains("schemaVersion") ||
        !root["schemaVersion"].is_number_unsigned() ||
        root["schemaVersion"].get<uint32_t>() != 1 ||
        !root.contains("index") || !root["index"].is_object()) {
        error = "Metadata manifest has an unsupported schema.";
        return false;
    }
    const nlohmann::json& index = root["index"];
    if (!index.contains("sha256") || !index["sha256"].is_string() ||
        !index.contains("bytes") || !index["bytes"].is_number_unsigned() ||
        !index.contains("entries") ||
        !index["entries"].is_number_unsigned()) {
        error = "Metadata manifest index fields are invalid.";
        return false;
    }

    MetadataManifest manifest;
    manifest.schemaVersion = 1;
    manifest.generatedAt = stringValue(root, "generatedAt");
    // The metadata generator renamed its catalog input to the own catalog;
    // accept the new key with fallback to the legacy one so manifests
    // published before the rename keep verifying.
    manifest.catalogCommit = stringValue(root, "catalogCommit");
    if (manifest.catalogCommit.empty())
        manifest.catalogCommit = stringValue(root, "langegenCommit");
    manifest.titledbCommit = stringValue(root, "titledbCommit");
    manifest.indexUrl = index.contains("url") && index["url"].is_string()
        ? index["url"].get<std::string>()
        : kDefaultMetadataIndexUrl;
    manifest.indexSha256 = index["sha256"].get<std::string>();
    manifest.indexBytes = index["bytes"].get<size_t>();
    manifest.entryCount = index["entries"].get<size_t>();
    std::transform(manifest.indexSha256.begin(), manifest.indexSha256.end(),
                   manifest.indexSha256.begin(), [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    if (manifest.generatedAt.empty() || manifest.catalogCommit.empty() ||
        manifest.titledbCommit.empty() ||
        !isTrustedSource(manifest.indexUrl) ||
        manifest.indexBytes == 0 || manifest.indexBytes > kMaxIndexBytes ||
        manifest.indexBytes != indexJson.size() ||
        manifest.indexSha256.size() != 64 || manifest.entryCount == 0) {
        error = "Metadata manifest does not match the index.";
        return false;
    }
    if (!std::all_of(manifest.indexSha256.begin(),
                     manifest.indexSha256.end(), [](unsigned char c) {
                         return std::isxdigit(c) != 0;
                     })) {
        error = "Metadata index SHA-256 is invalid.";
        return false;
    }
    uint8_t digest[32];
    sha256(indexJson.data(), indexJson.size(), digest);
    if (hex32String(digest) != manifest.indexSha256) {
        error = "Metadata index SHA-256 does not match.";
        return false;
    }
    std::vector<GameMetadata> items;
    if (failIfRefreshCancelled(cancelled, error) ||
        !parseIndex(indexJson, items, error, cancelled))
        return false;
    if (items.size() != manifest.entryCount) {
        error = "Metadata manifest entry count does not match.";
        return false;
    }
    snapshot.manifest = std::move(manifest);
    snapshot.items = std::move(items);
    snapshot.manifestJson = manifestJson;
    snapshot.indexData.assign(indexJson.begin(), indexJson.end());
    snapshot.preparedIndex = buildIndex(std::move(snapshot.items));
    error.clear();
    return true;
}

namespace {

constexpr char kMetaBinMagic[8] = {'P','N','X','M','E','T','A','1'};
constexpr uint32_t kMetaBinVersion = 1;

bool saveMetadataBinaryCache(const std::string& binPath,
                             const std::string& manifestJson,
                             const MetadataManifest& manifest,
                             const std::vector<GameMetadata>& items) {
    BinaryWriter w(binPath);
    if (!w.ok())
        return false;
    w.writeRaw(kMetaBinMagic, sizeof(kMetaBinMagic));
    w.writePod(kMetaBinVersion);
    w.writeStr(manifestJson);
    w.writePod(manifest.schemaVersion);
    w.writeStr(manifest.generatedAt);
    w.writeStr(manifest.catalogCommit);
    w.writeStr(manifest.titledbCommit);
    w.writeStr(manifest.indexUrl);
    w.writeStr(manifest.indexSha256);
    w.writePod<uint64_t>(static_cast<uint64_t>(manifest.indexBytes));
    w.writePod<uint64_t>(static_cast<uint64_t>(manifest.entryCount));
    w.writePod<uint32_t>(static_cast<uint32_t>(items.size()));
    for (const auto& m : items) {
        w.writeStr(m.infoHash);
        w.writeStr(m.titleId);
        w.writeStr(m.match);
        w.writeStr(m.name);
        w.writeStr(m.intro);
        w.writeStr(m.description);
        w.writeStr(m.publisher);
        w.writeStr(m.releaseDate);
        w.writeStr(m.iconUrl);
        w.writeStr(m.bannerUrl);
        w.writeStrVec(m.screenshots);
        w.writeStrVec(m.categories);
        w.writeStr(m.latestVersion);
        w.writePod(m.players);
        w.writePod(m.modes);
        w.writeBool(m.hasModes);
    }
    return w.commit();
}

bool loadMetadataBinaryCache(const std::string& binPath,
                             const std::string& expectedManifestJson,
                             const std::string& expectedSha,
                             uint64_t expectedJsonSize,
                             MetadataManifest& manifest,
                             std::vector<GameMetadata>& items) {
    BinaryReader r(binPath);
    if (!r.ok())
        return false;
    char magic[8] {};
    uint32_t version = 0;
    std::string cachedManifestJson;
    uint64_t indexBytes = 0;
    uint64_t entryCount = 0;
    uint32_t count = 0;
    if (!r.readRaw(magic, sizeof(magic)) ||
        std::memcmp(magic, kMetaBinMagic, sizeof(magic)) != 0 ||
        !r.readPod(version) || version != kMetaBinVersion ||
        !r.readStr(cachedManifestJson) ||
        cachedManifestJson != expectedManifestJson ||
        !r.readPod(manifest.schemaVersion) ||
        !r.readStr(manifest.generatedAt) ||
        !r.readStr(manifest.catalogCommit) ||
        !r.readStr(manifest.titledbCommit) ||
        !r.readStr(manifest.indexUrl) ||
        !r.readStr(manifest.indexSha256) ||
        manifest.indexSha256 != expectedSha ||
        !r.readPod(indexBytes) || indexBytes != expectedJsonSize ||
        !r.readPod(entryCount) ||
        !r.readPod(count) || count != entryCount || count > 100000u)
        return false;

    manifest.indexBytes = static_cast<size_t>(indexBytes);
    manifest.entryCount = static_cast<size_t>(entryCount);
    items.clear();
    items.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        GameMetadata m;
        if (!r.readStr(m.infoHash) || !r.readStr(m.titleId) ||
            !r.readStr(m.match) || !r.readStr(m.name) ||
            !r.readStr(m.intro) || !r.readStr(m.description) ||
            !r.readStr(m.publisher) || !r.readStr(m.releaseDate) ||
            !r.readStr(m.iconUrl) || !r.readStr(m.bannerUrl) ||
            !r.readStrVec(m.screenshots) || !r.readStrVec(m.categories) ||
            !r.readStr(m.latestVersion) || !r.readPod(m.players) ||
            !r.readPod(m.modes) || !r.readBool(m.hasModes))
            return false;
        items.push_back(std::move(m));
    }
    return r.verifyEof();
}

} // namespace

bool GameMetadataService::loadCachedSnapshot(MetadataSnapshot& snapshot,
                                             std::string& error,
                                             const std::atomic<bool>* cancelled) const {
    const std::string manifestPath = cacheRoot_ + "/manifest.json";
    std::vector<uint8_t> manifestBytes;
    if (!readFile(manifestPath, manifestBytes, kMaxManifestBytes, error))
        return false;
    const std::string manifestJson(
        reinterpret_cast<const char*>(manifestBytes.data()),
        manifestBytes.size());
    const std::string sha = manifestIndexSha(manifestJson);
    if (sha.empty()) {
        error = "Cached metadata manifest is invalid.";
        return false;
    }
    const std::string jsonPath = cacheRoot_ + "/" + sha + ".json";
    const std::string binPath = cacheRoot_ + "/" + sha + ".bin";
    struct stat jsonSt {};
    if (stat(jsonPath.c_str(), &jsonSt) == 0 && jsonSt.st_size > 0) {
        MetadataManifest cachedManifest;
        std::vector<GameMetadata> cachedItems;
        if (loadMetadataBinaryCache(binPath, manifestJson, sha,
                                    static_cast<uint64_t>(jsonSt.st_size),
                                    cachedManifest, cachedItems)) {
            snapshot = {};
            snapshot.manifest = std::move(cachedManifest);
            snapshot.manifestJson = manifestJson;
            snapshot.preparedIndex = buildIndex(std::move(cachedItems));
            error.clear();
            log_msg("[metadata] loaded %zu entries from binary cache %s\n",
                    snapshot.preparedIndex->items.size(), binPath.c_str());
            return true;
        }
    }

    std::vector<uint8_t> indexBytes;
    if (!readFile(jsonPath, indexBytes, kMaxIndexBytes, error))
        return false;
    const std::string indexJson(
        reinterpret_cast<const char*>(indexBytes.data()), indexBytes.size());
    if (!prepareSnapshot(manifestJson, indexJson, snapshot, error, cancelled))
        return false;
    if (snapshot.preparedIndex) {
        saveMetadataBinaryCache(binPath, manifestJson, snapshot.manifest,
                                snapshot.preparedIndex->items);
    }
    return true;
}

std::shared_ptr<GameMetadataIndexSnapshot> GameMetadataService::buildIndex(
    std::vector<GameMetadata> items) {
    auto next = std::make_shared<GameMetadataIndexSnapshot>();
    next->items = std::move(items);
    next->byInfoHash.reserve(next->items.size());
    for (size_t i = 0; i < next->items.size(); ++i) {
        const GameMetadata& entry = next->items[i];
        if (next->byInfoHash.find(entry.infoHash) == next->byInfoHash.end())
            next->byInfoHash[entry.infoHash] = i;
        next->availablePlayerModes |= entry.modes;
        if (!entry.hasModes && entry.players >= 2)
            next->hasLocalPlayerCounts = true;
    }
    next->byTitleId.reserve(next->items.size());
    next->byTitleIdItems.reserve(next->items.size());
    next->byTitleIdArtwork.reserve(next->items.size());
    next->byNormalizedNameArtwork.reserve(next->items.size());
    for (size_t i = 0; i < next->items.size(); ++i) {
        const GameMetadata& metadata = next->items[i];
        std::string titleId = metadata.titleId;
        std::transform(titleId.begin(), titleId.end(), titleId.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::toupper(c));
                       });
        if (!metadata.iconUrl.empty()) {
            if (!titleId.empty()) {
                next->byTitleIdArtwork.emplace(titleId, i);
                if (titleId.size() == 16) {
                    std::string baseTid = titleId;
                    baseTid[13] = '0';
                    baseTid[14] = '0';
                    baseTid[15] = '0';
                    next->byTitleIdArtwork.emplace(baseTid, i);
                }
            }
            const std::string normName = normalizeArtworkTitle(metadata.name);
            if (!normName.empty())
                next->byNormalizedNameArtwork.emplace(normName, i);
        }
        if (metadata.latestVersion.empty())
            continue;
        next->byTitleId[titleId].push_back(metadata.latestVersion);
        next->byTitleIdItems[titleId].push_back(i);
    }
    for (auto& entry : next->byTitleId)
        std::sort(entry.second.begin(), entry.second.end(),
                  [](const std::string& a, const std::string& b) {
                      const uint64_t av = strtoull(a.c_str(), nullptr, 10);
                      const uint64_t bv = strtoull(b.c_str(), nullptr, 10);
                      if (av != bv)
                          return av > bv;
                      return a > b;
                  });
    return next;
}

bool GameMetadataService::findByTitleId(
    const std::string& titleId, std::vector<const GameMetadata*>& out) const {
    std::string key = titleId;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    auto it = index_->byTitleIdItems.find(key);
    if (it == index_->byTitleIdItems.end())
        return false;
    out.reserve(out.size() + it->second.size());
    for (size_t index : it->second)
        out.push_back(&index_->items[index]);
    // Pin a deterministic order: newest bundled update first, info-hash as
    // the tie-break.
    std::sort(out.begin(), out.end(), [](const GameMetadata* a,
                                         const GameMetadata* b) {
        const uint64_t av = strtoull(a->latestVersion.c_str(), nullptr, 10);
        const uint64_t bv = strtoull(b->latestVersion.c_str(), nullptr, 10);
        if (av != bv)
            return av > bv;
        return a->infoHash < b->infoHash;
    });
    return !out.empty();
}

const GameMetadata* GameMetadataService::preferVersionMatch(
    const std::vector<const GameMetadata*>& entries,
    const std::string& foundVersion) {
    if (entries.empty())
        return nullptr;
    // Strict decimal: strtoull accepts "12abc" as 12 and "" as 0 —
    // neither may select a bundle. An empty/unparseable found version keeps
    // the legacy newest-first pick below.
    uint64_t wanted = 0;
    bool wantedValid = !foundVersion.empty();
    for (unsigned char c : foundVersion) {
        if (c < '0' || c > '9') {
            wantedValid = false;
            break;
        }
        wanted = wanted * 10 + static_cast<uint64_t>(c - '0');
    }
    if (wantedValid && wanted != 0) {
        for (const GameMetadata* entry : entries) {
            if (!entry || entry->latestVersion.empty())
                continue;
            char* end = nullptr;
            const unsigned long long v = strtoull(
                entry->latestVersion.c_str(), &end, 10);
            if (end && *end == '\0' && v == wanted)
                return entry;
        }
    }
    return nullptr;
}

bool GameMetadataService::collectLatestVersions(
    const std::string& titleId, std::vector<std::string>& out) const {
    std::string key = titleId;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    auto it = index_->byTitleId.find(key);
    if (it == index_->byTitleId.end())
        return false;
    out.insert(out.end(), it->second.begin(), it->second.end());
    return true;
}

bool GameMetadataService::prepareInitialSnapshot(
    MetadataSnapshot& snapshot, std::string& error) const {
    std::string cacheError;
    if (loadCachedSnapshot(snapshot, cacheError)) {
        error.clear();
        log_msg("[metadata] prepared %zu cached game matches\n",
                snapshot.preparedIndex->byInfoHash.size());
        return true;
    }
    if (!cacheError.empty())
        log_msg("[metadata] cached index ignored: %s\n", cacheError.c_str());

    if (bundledPath_.empty() || access(bundledPath_.c_str(), R_OK) != 0) {
        // Public builds intentionally omit the generated metadata index. Live
        // catalog entries carry the fields needed by the detail view.
        error.clear();
        snapshot = {};
        log_msg("[metadata] optional index is not embedded\n");
        return true;
    }

    std::vector<uint8_t> bytes;
    if (!readFile(bundledPath_, bytes, kMaxIndexBytes, error))
        return false;
    std::string json(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::vector<GameMetadata> items;
    if (!parseIndex(json, items, error))
        return false;
    snapshot = {};
    snapshot.preparedIndex = buildIndex(std::move(items));
    log_msg("[metadata] prepared %zu game matches from %s\n",
            snapshot.preparedIndex->byInfoHash.size(), bundledPath_.c_str());
    return true;
}

bool GameMetadataService::load(std::string& error) {
    {
        std::lock_guard<std::mutex> lock(indexMutex_);
        index_ = std::make_shared<const GameMetadataIndexSnapshot>();
    }
    manifest_ = {};
    MetadataSnapshot snapshot;
    if (!prepareInitialSnapshot(snapshot, error))
        return false;
    adopt(std::move(snapshot));
    return true;
}

RetiredMetadataSnapshot GameMetadataService::adopt(MetadataSnapshot snapshot) {
    ++generation_;
    if (!snapshot.preparedIndex)
        snapshot.preparedIndex = buildIndex(std::move(snapshot.items));
    snapshot.preparedIndex->generation = generation_;
    RetiredMetadataSnapshot retired;
    {
        std::lock_guard<std::mutex> lock(indexMutex_);
        retired.index = std::move(index_);
        index_ = std::move(snapshot.preparedIndex);
    }
    retired.items = std::move(snapshot.items);
    retired.manifestJson = std::move(snapshot.manifestJson);
    retired.indexData = std::move(snapshot.indexData);
    manifest_ = std::move(snapshot.manifest);
    return retired;
}

bool GameMetadataService::fetchLatest(MetadataSnapshot& snapshot,
                                      std::string& error,
                                      const std::atomic<bool>* cancelled) const try {
    snapshot = {};
    auto useCachedAfterFailure = [&](const std::string& refreshError) {
        if (failIfRefreshCancelled(cancelled, error))
            return false;
        std::string cacheError;
        MetadataSnapshot cached;
        if (loadCachedSnapshot(cached, cacheError, cancelled)) {
            snapshot = std::move(cached);
            error.clear();
            log_msg("[metadata] refresh failed (%s); using cached index\n",
                    refreshError.c_str());
            return true;
        }
        error = refreshError;
        if (!cacheError.empty())
            error += " Cached metadata: " + cacheError;
        return false;
    };
    if (failIfRefreshCancelled(cancelled, error))
        return false;
    if (manifestUrl_.empty() || !isTrustedSource(manifestUrl_)) {
        std::string cacheError;
        MetadataSnapshot cached;
        if (loadCachedSnapshot(cached, cacheError, cancelled)) {
            snapshot = std::move(cached);
            error.clear();
            return true;
        }
        error = "No remote metadata source configured.";
        return false;
    }
    const std::string manifestEtagPath = cacheRoot_ + "/manifest.etag";
    std::string responseEtag;
    std::vector<uint8_t> manifestBytes;
    if (!customMetadataFetcher_) {
        struct stat st {};
        const bool haveLocalManifest =
            stat((cacheRoot_ + "/manifest.json").c_str(), &st) == 0 &&
            st.st_size > 0;
        const std::string ifNoneMatch =
            haveLocalManifest ? readEtagSidecar(manifestEtagPath) : std::string();
        bool notModified = false;
        if (!fetchTrustedMetadata(manifestUrl_, kMaxManifestBytes, manifestBytes,
                                  error, &stoppingRequested_, cancelled,
                                  ifNoneMatch, &responseEtag, &notModified))
            return useCachedAfterFailure(error);
        if (notModified) {
            std::string cacheError;
            MetadataSnapshot cached;
            if (loadCachedSnapshot(cached, cacheError, cancelled)) {
                snapshot = std::move(cached);
                error.clear();
                log_msg("[metadata] manifest unchanged (HTTP 304), "
                        "index kept from cache\n");
                return true;
            }
            log_msg("[metadata] HTTP 304 cache unusable (%s), retrying without ETag\n",
                    cacheError.c_str());
            unlink(manifestEtagPath.c_str());
            manifestBytes.clear();
            responseEtag.clear();
            notModified = false;
            if (!fetchTrustedMetadata(manifestUrl_, kMaxManifestBytes, manifestBytes,
                                      error, &stoppingRequested_, cancelled,
                                      {}, &responseEtag, &notModified))
                return useCachedAfterFailure(error);
        }
    } else if (!metadataFetcher_(manifestUrl_, kMaxManifestBytes, manifestBytes,
                                 error, cancelled)) {
        return useCachedAfterFailure(error);
    }
    if (failIfRefreshCancelled(cancelled, error))
        return false;
    const std::string manifestJson(
        reinterpret_cast<const char*>(manifestBytes.data()),
        manifestBytes.size());
    nlohmann::json root =
        nlohmann::json::parse(manifestJson, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        !root.contains("index") || !root["index"].is_object() ||
        !root["index"].contains("bytes") ||
        !root["index"]["bytes"].is_number_unsigned()) {
        return useCachedAfterFailure(
            "Metadata manifest index fields are invalid.");
    }
    const nlohmann::json& index = root["index"];
    const std::string indexUrl =
        index.contains("url") && index["url"].is_string()
            ? index["url"].get<std::string>()
            : kDefaultMetadataIndexUrl;
    const size_t expectedBytes = index["bytes"].get<size_t>();
    if (!isTrustedSource(indexUrl) || expectedBytes == 0 ||
        expectedBytes > kMaxIndexBytes) {
        return useCachedAfterFailure(
            "Metadata index URL or size is not trusted.");
    }
    std::vector<uint8_t> indexBytes;
    if (!metadataFetcher_(indexUrl, kMaxIndexBytes, indexBytes, error,
                          cancelled))
        return useCachedAfterFailure(error);
    if (failIfRefreshCancelled(cancelled, error))
        return false;
    const std::string indexJson(
        reinterpret_cast<const char*>(indexBytes.data()), indexBytes.size());
    if (!prepareSnapshot(manifestJson, indexJson, snapshot, error, cancelled))
        return useCachedAfterFailure(error);

    if (failIfRefreshCancelled(cancelled, error)) {
        snapshot = {};
        return false;
    }

    const std::string indexPath =
        cacheRoot_ + "/" + snapshot.manifest.indexSha256 + ".json";
    if (!writeAtomic(indexPath, snapshot.indexData, error, cancelled))
        return useCachedAfterFailure(error);
    if (!writeAtomic(cacheRoot_ + "/manifest.json", manifestBytes, error,
                     cancelled))
        return useCachedAfterFailure(error);
    if (!customMetadataFetcher_) {
        if (!responseEtag.empty()) {
            const std::string line = responseEtag + "\n";
            const std::vector<uint8_t> etagBytes(line.begin(), line.end());
            std::string etagError;
            writeAtomic(manifestEtagPath, etagBytes, etagError, cancelled);
        } else {
            unlink(manifestEtagPath.c_str());
        }
    }
    if (failIfRefreshCancelled(cancelled, error)) {
        snapshot = {};
        return false;
    }
    pruneIndexCache(cacheRoot_, snapshot.manifest.indexSha256);
    log_msg("[metadata] cached %zu game matches from %s\n",
            snapshot.items.size(), snapshot.manifest.generatedAt.c_str());
    error.clear();
    return true;
} catch (const std::bad_alloc&) {
    snapshot = {};
    error = "Not enough memory to refresh metadata.";
    log_msg("[metadata] fetchLatest aborted: std::bad_alloc\n");
    return false;
} catch (const std::exception& e) {
    snapshot = {};
    error = e.what();
    log_msg("[metadata] fetchLatest exception: %s\n", e.what());
    return false;
}

const GameMetadata*
GameMetadataService::findByInfoHash(const std::string& infoHash,
                                    const std::string& titleId) const {
    return index_->findByInfoHash(infoHash, titleId);
}

const GameMetadata*
GameMetadataService::findArtworkByTitleId(const std::string& titleId) const {
    return index_->findArtworkByTitleId(titleId);
}

const GameMetadata*
GameMetadataService::findArtworkByName(const std::string& name) const {
    return index_->findArtworkByName(name);
}

std::string GameMetadataService::extractTitleId(const std::string& text) {
    auto isHex = [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
               (c >= 'A' && c <= 'F');
    };
    const size_t n = text.size();
    for (size_t i = 0; i + 16 <= n; ++i) {
        if (i > 0 && isHex(static_cast<unsigned char>(text[i - 1])))
            continue;
        if (text[i] != '0' || text[i + 1] != '1' || text[i + 2] != '0' ||
            text[i + 3] != '0')
            continue;
        bool allHex = true;
        for (size_t j = 4; j < 16; ++j) {
            if (!isHex(static_cast<unsigned char>(text[i + j]))) {
                allHex = false;
                break;
            }
        }
        if (!allHex)
            continue;
        if (i + 16 < n && isHex(static_cast<unsigned char>(text[i + 16])))
            continue;
        std::string out = text.substr(i, 16);
        std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
        return out;
    }
    return {};
}

std::string GameMetadataService::normalizeArtworkTitle(const std::string& raw) {
    // Strip bracketed [...] and parenthesized (...) release tags, plus ™ / ®.
    std::string cleaned;
    cleaned.reserve(raw.size());
    int squareDepth = 0;
    int parenDepth = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '[') {
            ++squareDepth;
            cleaned.push_back(' ');
            continue;
        }
        if (c == ']' && squareDepth > 0) {
            --squareDepth;
            cleaned.push_back(' ');
            continue;
        }
        if (c == '(') {
            ++parenDepth;
            cleaned.push_back(' ');
            continue;
        }
        if (c == ')' && parenDepth > 0) {
            --parenDepth;
            cleaned.push_back(' ');
            continue;
        }
        if (squareDepth > 0 || parenDepth > 0)
            continue;
        // Skip UTF-8 ™ (E2 84 A2) and ® (C2 AE)
        if (c == 0xE2 && i + 2 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0x84 &&
            static_cast<unsigned char>(raw[i + 2]) == 0xA2) {
            i += 2;
            continue;
        }
        if (c == 0xC2 && i + 1 < raw.size() &&
            static_cast<unsigned char>(raw[i + 1]) == 0xAE) {
            i += 1;
            continue;
        }
        if (c < 0x80) {
            if (std::isalnum(c)) {
                cleaned.push_back(static_cast<char>(std::tolower(c)));
            } else {
                cleaned.push_back(' ');
            }
        } else {
            cleaned.push_back(static_cast<char>(c));
        }
    }
    std::string out;
    out.reserve(cleaned.size());
    bool prevSpace = true;
    for (char ch : cleaned) {
        if (ch == ' ') {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(ch);
            prevSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

const GameMetadata* GameMetadataIndexSnapshot::findArtworkByTitleId(
    const std::string& titleId) const {
    if (titleId.empty())
        return nullptr;
    std::string key = titleId;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    auto it = byTitleIdArtwork.find(key);
    if (it != byTitleIdArtwork.end())
        return &items[it->second];
    if (key.size() == 16) {
        key[13] = '0';
        key[14] = '0';
        key[15] = '0';
        it = byTitleIdArtwork.find(key);
        if (it != byTitleIdArtwork.end())
            return &items[it->second];
    }
    return nullptr;
}

const GameMetadata* GameMetadataIndexSnapshot::findArtworkByName(
    const std::string& name) const {
    const std::string key = GameMetadataService::normalizeArtworkTitle(name);
    if (key.empty())
        return nullptr;
    auto it = byNormalizedNameArtwork.find(key);
    if (it == byNormalizedNameArtwork.end())
        return nullptr;
    return &items[it->second];
}

const GameMetadata* GameMetadataIndexSnapshot::findByInfoHash(
    const std::string& infoHash, const std::string& titleId) const {
    auto upper = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::toupper(c));
                       });
        return value;
    };
    const std::string hash = upper(infoHash);
    const std::string wanted = upper(titleId);
    if (!wanted.empty()) {
        for (const GameMetadata& item : items) {
            if (item.infoHash == hash && upper(item.titleId) == wanted)
                return &item;
        }
    }
    auto it = byInfoHash.find(hash);
    if (it == byInfoHash.end())
        return nullptr;
    return &items[it->second];
}

bool GameMetadataService::refreshDetails(const std::string& titleId,
                                         GameMetadata& metadata,
                                         std::string& error) const {
    if (titleId.empty()) {
        error = "Game metadata has no Title ID.";
        return false;
    }
    std::string cachePath = cacheRoot_ + "/" + titleId + ".json";
    std::vector<uint8_t> bytes;
    if (!readFile(cachePath, bytes, kMaxDetailsBytes, error)) {
        error.clear();
        std::string url = "https://api.nlib.cc/nx/" + titleId +
                          "?lang=ru&fields=name,description,intro,publisher,"
                          "releaseDate,icon,banner,screens";
        if (!httpGet(url, kMaxDetailsBytes, bytes, error))
            return false;
        std::string writeError;
        writeAtomic(cachePath, bytes, writeError);
    }

    nlohmann::json root = nlohmann::json::parse(bytes, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Nlib metadata is not a valid object.";
        return false;
    }
    GameMetadata refreshed = metadata;
    parseMetadataObject(root, refreshed);
    if (refreshed.titleId.empty())
        refreshed.titleId = titleId;
    if (refreshed.name.empty())
        refreshed.name = metadata.name;
    metadata = std::move(refreshed);
    return true;
}

namespace {

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string percentDecodeUrlParam(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int hi = hexValue(value[i + 1]);
            const int lo = hexValue(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(value[i]);
    }
    return out;
}

std::string unwrapWeservProxyUrl(const std::string& url,
                                 const std::string& hostLower,
                                 size_t hostEnd) {
    if (hostLower != "wsrv.nl" && hostLower != "images.weserv.nl" &&
        hostLower != "weserv.nl")
        return {};
    const size_t queryStart = url.find('?', hostEnd);
    if (queryStart == std::string::npos)
        return {};
    size_t queryEnd = url.find('#', queryStart);
    if (queryEnd == std::string::npos)
        queryEnd = url.size();
    size_t pos = queryStart + 1;
    while (pos < queryEnd) {
        size_t amp = url.find('&', pos);
        if (amp == std::string::npos || amp > queryEnd)
            amp = queryEnd;
        if (amp - pos > 4 && url.compare(pos, 4, "url=") == 0) {
            std::string inner =
                percentDecodeUrlParam(url.substr(pos + 4, amp - (pos + 4)));
            if (inner.empty())
                return {};
            if (inner.compare(0, 2, "//") == 0)
                inner = "https:" + inner;
            else if (inner.find("://") == std::string::npos)
                inner = "https://" + inner;
            if (inner.compare(0, 7, "http://") == 0 ||
                inner.compare(0, 8, "https://") == 0)
                return inner;
            return {};
        }
        pos = amp + 1;
    }
    return {};
}

} // namespace

std::string GameMetadataService::normalizeImageUrl(const std::string& rawUrl) {
    std::string url = rawUrl;
    for (int depth = 0; depth < 2; ++depth) {
        const size_t schemeEnd = url.find("://");
        if (schemeEnd == std::string::npos)
            return url;
        const size_t hostStart = schemeEnd + 3;
        size_t hostEnd = url.find_first_of("/?:#", hostStart);
        if (hostEnd == std::string::npos)
            hostEnd = url.size();
        if (hostEnd <= hostStart)
            return url;
        std::string hostLower = url.substr(hostStart, hostEnd - hostStart);
        for (char& ch : hostLower) {
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<char>(ch + ('a' - 'A'));
        }
        std::string unwrapped = unwrapWeservProxyUrl(url, hostLower, hostEnd);
        if (!unwrapped.empty() && unwrapped != url) {
            url = std::move(unwrapped);
            continue;
        }
        const bool isFastpicRu =
            hostLower == "fastpic.ru" ||
            (hostLower.size() > 11 &&
             hostLower.compare(hostLower.size() - 11, 11, ".fastpic.ru") == 0);
        if (!isFastpicRu)
            return url;
        std::string out;
        out.reserve(url.size() + 2);
        const std::string scheme = url.substr(0, schemeEnd);
        if (scheme == "http" || scheme == "HTTP")
            out.append("https://");
        else
            out.append(url, 0, hostStart);
        out.append(url, hostStart, (hostEnd - hostStart) - 2);
        out.append("org");
        out.append(url, hostEnd, std::string::npos);
        return out;
    }
    return url;
}

std::vector<std::string> GameMetadataService::fullResImageCandidates(
    const std::string& rawUrl) {
    const std::string normalized = normalizeImageUrl(rawUrl);
    if (normalized.empty())
        return {};

    std::vector<std::string> out;
    auto pushUnique = [&](std::string candidate) {
        if (candidate.empty())
            return;
        if (std::find(out.begin(), out.end(), candidate) == out.end())
            out.push_back(std::move(candidate));
    };

    const size_t schemeEnd = normalized.find("://");
    if (schemeEnd != std::string::npos) {
        const size_t hostStart = schemeEnd + 3;
        const size_t pathStart = normalized.find('/', hostStart);
        if (pathStart != std::string::npos && pathStart > hostStart) {
            const size_t hostEnd = normalized.find_first_of(":/?#", hostStart);
            std::string hostLower = normalized.substr(
                hostStart,
                (hostEnd == std::string::npos ? pathStart : std::min(hostEnd, pathStart)) -
                    hostStart);
            for (char& ch : hostLower) {
                if (ch >= 'A' && ch <= 'Z')
                    ch = static_cast<char>(ch + ('a' - 'A'));
            }
            const size_t pathEnd = normalized.find_first_of("?#", pathStart);
            const std::string path = normalized.substr(
                pathStart,
                pathEnd == std::string::npos ? std::string::npos
                                             : pathEnd - pathStart);
            const std::string origin = normalized.substr(0, pathStart);

            const bool isFastpic =
                hostLower == "fastpic.org" ||
                (hostLower.size() > 12 &&
                 hostLower.compare(hostLower.size() - 12, 12, ".fastpic.org") == 0);
            if (isFastpic && path.compare(0, 7, "/thumb/") == 0) {
                const size_t lastSlash = path.find_last_of('/');
                if (lastSlash != std::string::npos &&
                    lastSlash + 1 < path.size() &&
                    path[lastSlash + 1] != '_') {
                    const size_t dot = path.find_last_of('.');
                    const std::string restWithoutExt =
                        (dot != std::string::npos && dot > lastSlash)
                            ? path.substr(7, dot - 7)
                            : path.substr(7);
                    if (!restWithoutExt.empty()) {
                        pushUnique(origin + "/big/" + restWithoutExt + ".jpg");
                        pushUnique(origin + "/big/" + restWithoutExt + ".png");
                    }
                }
            } else {
                const bool isImageban =
                    hostLower == "imageban.ru" ||
                    (hostLower.size() > 12 &&
                     hostLower.compare(hostLower.size() - 12, 12, ".imageban.ru") == 0);
                if (isImageban && path.compare(0, 8, "/thumbs/") == 0 &&
                    path.size() > 8) {
                    const size_t lastSlash = path.find_last_of('/');
                    const size_t dot = path.find_last_of('.');
                    const std::string rest = path.substr(8);
                    pushUnique(origin + "/out/" + rest);
                    if (dot != std::string::npos && lastSlash != std::string::npos &&
                        dot > lastSlash) {
                        const std::string stem = path.substr(8, dot - 8);
                        pushUnique(origin + "/out/" + stem + ".png");
                        pushUnique(origin + "/out/" + stem + ".jpg");
                    }
                }
            }
        }
    }

    pushUnique(normalized);
    return out;
}

bool GameMetadataService::loadImage(const std::string& rawUrl,
                                    std::vector<uint8_t>& bytes,
                                    std::string& error) const {
    const std::string url = normalizeImageUrl(rawUrl);
    return loadImageInternal(url, bytes, error) == ImageLoadResult::Loaded;
}

GameMetadataService::ImageLoadResult GameMetadataService::loadImageInternal(
    const std::string& url, std::vector<uint8_t>& bytes,
    std::string& error) const {
    const ImageLoadResult probe = probeImageSource(url, bytes, error);
    if (probe != ImageLoadResult::NeedsNetwork)
        return probe;
    return fetchImageNetwork(url, bytes, error)
               ? ImageLoadResult::Loaded : ImageLoadResult::Failed;
}

GameMetadataService::ImageLoadResult GameMetadataService::probeImageSource(
    const std::string& url, std::vector<uint8_t>& bytes,
    std::string& error) const {
    bytes.clear();
    if (url.empty()) {
        error = "No image URL.";
        return ImageLoadResult::Failed;
    }

    const bool localImage = url.compare(0, 5, "sdmc:") == 0 ||
                            (!url.empty() && url[0] == '/');
    if (localImage) {
        if (!readFile(url, bytes, kMaxImageBytes, error))
            return ImageLoadResult::Failed;
        int width = 0;
        int height = 0;
        if (!inspectImage(bytes, width, height)) {
            error = "Local image is invalid or too large.";
            return ImageLoadResult::Failed;
        }
        return ImageLoadResult::Loaded;
    }

    std::string path = imageRoot_ + "/" + cacheNameForUrl(url);
    if (readFile(path, bytes, kMaxImageBytes, error)) {
        int width = 0;
        int height = 0;
        if (inspectImage(bytes, width, height))
            return ImageLoadResult::Loaded;
        unlink(path.c_str());
        bytes.clear();
        log_msg("[metadata] removed invalid image cache '%s'\n",
                path.c_str());
    }
    error.clear();
    const ImageNetwork mode = imageNetwork_.load(std::memory_order_relaxed);
    if (mode == ImageNetwork::Off) {
        error = "Image network is off.";
        return ImageLoadResult::Failed;
    }
    return ImageLoadResult::NeedsNetwork;
}

bool GameMetadataService::fetchImageNetwork(
    const std::string& rawUrl, std::vector<uint8_t>& bytes,
    std::string& error, const std::atomic<bool>* cancelled) const {
    const std::string url = normalizeImageUrl(rawUrl);
    bytes.clear();
    if (!imageFetcher_(url, kMaxImageBytes, bytes, error,
                       cancelled))
        return false;
    if (bytes.size() < 8) {
        error = "Downloaded image is too small.";
        return false;
    }
    int width = 0;
    int height = 0;
    if (!inspectImage(bytes, width, height)) {
        error = "Downloaded response is not an image or is too large.";
        return false;
    }
    const std::string path = imageRoot_ + "/" + cacheNameForUrl(url);
    std::string writeError;
    if (!writeAtomic(path, bytes, writeError)) {
        static std::atomic<bool> cacheWriteLogged{false};
        bool expected = false;
        if (cacheWriteLogged.compare_exchange_strong(expected, true))
            log_msg("[metadata] image cache write failed '%s': %s\n",
                    path.c_str(), writeError.c_str());
    }
    return true;
}

bool GameMetadataService::clearImageCache(std::string& error) const {
    std::unordered_map<std::string, CachedImage> retired;
    {
        std::lock_guard<std::mutex> lock(imageMutex_);
        retired.swap(imageCache_);
        imageLru_.clear();
        imageCacheBytes_ = 0;
        imageRetryAfter_.clear();
    }
    retired.clear();
    DIR* directory = opendir(imageRoot_.c_str());
    if (!directory) {
        if (errno == ENOENT) {
            error.clear();
            return true;
        }
        error = std::string("Unable to open artwork cache: ") +
                std::strerror(errno);
        return false;
    }
    bool ok = true;
    int failure = 0;
    while (dirent* entry = readdir(directory)) {
        if (entry->d_name[0] == '.')
            continue;
        std::string path = imageRoot_ + "/" + entry->d_name;
        if (unlink(path.c_str()) != 0 && errno != ENOENT) {
            ok = false;
            failure = errno;
        }
    }
    closedir(directory);
    if (!ok) {
        error = std::string("Unable to clear artwork cache: ") +
                std::strerror(failure);
        return false;
    }
    error.clear();
    return true;
}

void GameMetadataService::requestImage(const std::string& rawUrl,
                                       ImageCallback callback,
                                       int maxDim,
                                       ImagePriority priority,
                                       ImageRequestCurrent current) const {
    if (!callback)
        return;
    const std::string url = normalizeImageUrl(rawUrl);
    if (url.empty()) {
        callback(nullptr);
        return;
    }

    const std::string key = imageCacheKey(url, maxDim);
    std::vector<ImageCallback> rejectedCallbacks;
    bool rejected = false;
    {
        std::lock_guard<std::mutex> lock(imageMutex_);
        pruneImageQueueLocked(rejectedCallbacks);
        const uint64_t now = monotonicMilliseconds();
        auto retry = imageRetryAfter_.find(key);
        if (stoppingImages_ ||
            (retry != imageRetryAfter_.end() && retry->second > now)) {
            rejected = true;
        } else {
            if (retry != imageRetryAfter_.end())
                imageRetryAfter_.erase(retry);
            auto request = imageRequests_.find(key);
            if (request != imageRequests_.end()) {
                request->second.callbacks.push_back(
                    {std::move(callback), std::move(current)});
                request->second.prefetch = false;
                if (static_cast<int>(priority) >
                    static_cast<int>(request->second.priority))
                    request->second.priority = priority;
            } else {
                size_t queued = 0;
                for (const auto& entry : imageRequests_)
                    queued += entry.second.inFlight ? 0 : 1;
                if (queued >= kMaxQueuedImageRequests) {
                    auto victim = imageRequests_.end();
                    for (auto it = imageRequests_.begin();
                         it != imageRequests_.end(); ++it) {
                        if (it->second.inFlight ||
                            static_cast<int>(it->second.priority) >
                                static_cast<int>(priority))
                            continue;
                        if (victim == imageRequests_.end() ||
                            static_cast<int>(it->second.priority) <
                                static_cast<int>(victim->second.priority) ||
                            (it->second.priority == victim->second.priority &&
                             it->second.id < victim->second.id))
                            victim = it;
                    }
                    if (victim == imageRequests_.end()) {
                        rejected = true;
                    } else {
                        if (victim->second.cancelled)
                            victim->second.cancelled->store(
                                true, std::memory_order_relaxed);
                        for (auto& registration : victim->second.callbacks)
                            rejectedCallbacks.push_back(
                                std::move(registration.callback));
                        eraseImageJobsLocked(victim->first,
                                             victim->second.id);
                        imageRequests_.erase(victim);
                    }
                }
                if (!rejected) {
                    auto cancelled =
                        std::make_shared<std::atomic<bool>>(false);
                    ImageRequest requestState;
                    requestState.callbacks.push_back(
                        {std::move(callback), std::move(current)});
                    requestState.priority = priority;
                    requestState.id = ++imageRequestId_;
                    requestState.cancelled = cancelled;
                    imageRequests_.emplace(key, std::move(requestState));
                    imageLocalQueue_.push_back(
                        ImageJob{url, maxDim, imageRequestId_,
                                 monotonicMilliseconds(), {}, {}, false,
                                 std::move(cancelled)});
                }
            }
        }
    }
    for (auto& stale : rejectedCallbacks)
        stale(nullptr);
    if (rejected) {
        callback(nullptr);
        return;
    }
    imageReady_.notify_all();
}

GameMetadataService::ImageData
GameMetadataService::cachedImage(const std::string& rawUrl, int maxDim) const {
    const std::string url = normalizeImageUrl(rawUrl);
    if (url.empty())
        return nullptr;
    std::lock_guard<std::mutex> lock(imageMutex_);
    auto cached = imageCache_.find(imageCacheKey(url, maxDim));
    if (cached == imageCache_.end())
        return nullptr;
    touchImageLocked(cached->second);
    return cached->second.image;
}

void GameMetadataService::prefetchImage(const std::string& rawUrl,
                                        int maxDim) const {
    const std::string url = normalizeImageUrl(rawUrl);
    if (url.empty())
        return;
    const std::string key = imageCacheKey(url, maxDim);
    std::vector<ImageCallback> rejectedCallbacks;
    bool queuedJob = false;
    {
        std::lock_guard<std::mutex> lock(imageMutex_);
        pruneImageQueueLocked(rejectedCallbacks);
        const uint64_t now = monotonicMilliseconds();
        auto retry = imageRetryAfter_.find(key);
        const bool retryBlocked = retry != imageRetryAfter_.end() &&
                                  retry->second > now;
        if (!stoppingImages_ && !retryBlocked &&
            imageCache_.count(key) == 0 && imageRequests_.count(key) == 0) {
            size_t queued = 0;
            for (const auto& entry : imageRequests_)
                queued += entry.second.inFlight ? 0 : 1;
            if (queued >= kMaxQueuedImageRequests) {
                auto oldestPrefetch = imageRequests_.end();
                for (auto it = imageRequests_.begin();
                     it != imageRequests_.end(); ++it) {
                    if (it->second.inFlight || !it->second.prefetch)
                        continue;
                    if (oldestPrefetch == imageRequests_.end() ||
                        it->second.id < oldestPrefetch->second.id)
                        oldestPrefetch = it;
                }
                if (oldestPrefetch != imageRequests_.end()) {
                    if (oldestPrefetch->second.cancelled)
                        oldestPrefetch->second.cancelled->store(
                            true, std::memory_order_relaxed);
                    eraseImageJobsLocked(oldestPrefetch->first,
                                         oldestPrefetch->second.id);
                    imageRequests_.erase(oldestPrefetch);
                    --queued;
                }
            }
            if (queued < kMaxQueuedImageRequests) {
                auto cancelled =
                    std::make_shared<std::atomic<bool>>(false);
                ImageRequest request;
                request.priority = ImagePriority::Prefetch;
                request.id = ++imageRequestId_;
                request.prefetch = true;
                request.cancelled = cancelled;
                imageRequests_.emplace(key, std::move(request));
                imageLocalQueue_.push_back(ImageJob{
                    url, maxDim, imageRequestId_, monotonicMilliseconds(),
                    {}, {}, false, std::move(cancelled)});
                queuedJob = true;
            }
        }
    }
    for (auto& stale : rejectedCallbacks)
        stale(nullptr);
    if (queuedJob)
        imageReady_.notify_all();
}

void GameMetadataService::dropMemoryImageCache() const {
    {
        std::lock_guard<std::mutex> lock(imageMutex_);
        if (!imageCache_.empty()) {
            retiredImageCaches_.push_back(std::move(imageCache_));
            imageCache_ = {};
        }
        imageLru_.clear();
        imageCacheBytes_ = 0;
        imageRetryAfter_.clear();
    }
    imageReady_.notify_all();
}

void GameMetadataService::setImageNetwork(ImageNetwork mode) const {
    imageNetwork_.store(mode, std::memory_order_relaxed);
}

size_t GameMetadataService::recommendedImageCacheBudget(
    bool applicationMode, bool installActive, uint64_t availableBytes) {
    size_t ceiling = applicationMode ? kMaxImageCacheBytes
                                     : kAppletImageCacheBytes;
    if (installActive) {
        ceiling = std::min(
            ceiling, applicationMode ? kInstallImageCacheBytes
                                     : kAppletInstallImageCacheBytes);
    }
    if (availableBytes != 0) {
        const uint64_t divisor = installActive ? 16 : 8;
        ceiling = static_cast<size_t>(std::min<uint64_t>(
            ceiling, availableBytes / divisor));
    }
    return ceiling;
}

void GameMetadataService::setImageCacheBudget(size_t bytes) const {
    std::vector<ImageData> evicted;
    {
        std::lock_guard<std::mutex> lock(imageMutex_);
        imageCacheBudgetBytes_ = std::min(bytes, kMaxImageCacheBytes);
        pruneImageCacheLocked(0, evicted);
    }
    // Dropping the last cache-owned shared_ptr may release multi-megabyte
    // pixel vectors. Keep that allocator work away from the UI cache mutex.
}

void GameMetadataService::touchImageLocked(CachedImage& cached) const {
    imageLru_.splice(imageLru_.begin(), imageLru_, cached.lru);
}

void GameMetadataService::pruneImageCacheLocked(
    size_t incomingBytes, std::vector<ImageData>& evicted) const {
    while (!imageLru_.empty() &&
           (incomingBytes > imageCacheBudgetBytes_ ||
            imageCacheBytes_ > imageCacheBudgetBytes_ - incomingBytes)) {
        auto oldest = imageCache_.find(imageLru_.back());
        if (oldest == imageCache_.end()) {
            imageLru_.pop_back();
            continue;
        }
        imageCacheBytes_ -= oldest->second.image->pixels.size();
        evicted.push_back(std::move(oldest->second.image));
        imageLru_.erase(oldest->second.lru);
        imageCache_.erase(oldest);
    }
}

void GameMetadataService::cacheImageLocked(
    const std::string& key, ImageData image,
    std::vector<ImageData>& evicted) const {
    if (!image)
        return;
    auto existing = imageCache_.find(key);
    if (existing != imageCache_.end()) {
        imageCacheBytes_ -= existing->second.image->pixels.size();
        evicted.push_back(std::move(existing->second.image));
        imageLru_.erase(existing->second.lru);
        imageCache_.erase(existing);
    }
    const size_t bytes = image->pixels.size();
    if (bytes > imageCacheBudgetBytes_)
        return;

    pruneImageCacheLocked(bytes, evicted);
    imageLru_.push_front(key);
    CachedImage cached;
    cached.image = std::move(image);
    cached.lru = imageLru_.begin();
    imageCacheBytes_ += bytes;
    imageCache_.emplace(key, std::move(cached));
}

void GameMetadataService::pruneImageQueueLocked(
    std::vector<ImageCallback>& rejected) const {
    for (auto request = imageRequests_.begin();
         request != imageRequests_.end();) {
        auto& callbacks = request->second.callbacks;
        for (auto callback = callbacks.begin(); callback != callbacks.end();) {
            if (callback->current && !callback->current()) {
                rejected.push_back(std::move(callback->callback));
                callback = callbacks.erase(callback);
            } else {
                ++callback;
            }
        }
        if (!request->second.prefetch && callbacks.empty()) {
            if (request->second.cancelled)
                request->second.cancelled->store(
                    true, std::memory_order_relaxed);
            eraseImageJobsLocked(request->first, request->second.id);
            request = imageRequests_.erase(request);
        } else {
            ++request;
        }
    }
}

void GameMetadataService::eraseImageJobsLocked(
    const std::string& key, uint64_t id) const {
    auto eraseFrom = [&](std::deque<ImageJob>& queue) {
        queue.erase(std::remove_if(queue.begin(), queue.end(),
            [&](const ImageJob& job) {
                return job.id == id &&
                       imageCacheKey(job.url, job.maxDim) == key;
            }), queue.end());
    };
    eraseFrom(imageLocalQueue_);
    eraseFrom(imageNetworkQueue_);
}

bool GameMetadataService::popImageJobLocked(
    std::deque<ImageJob>& queue, ImageJob& job) const {
    for (auto it = queue.begin(); it != queue.end();) {
        const std::string key = imageCacheKey(it->url, it->maxDim);
        auto request = imageRequests_.find(key);
        if (request == imageRequests_.end() || request->second.id != it->id) {
            it = queue.erase(it);
            continue;
        }
        ++it;
    }
    auto best = queue.end();
    for (auto it = queue.begin(); it != queue.end(); ++it) {
        const auto& candidate = imageRequests_.find(
            imageCacheKey(it->url, it->maxDim))->second;
        if (best == queue.end()) {
            best = it;
        } else {
            const auto& selected = imageRequests_.find(
                imageCacheKey(best->url, best->maxDim))->second;
            if (static_cast<int>(candidate.priority) >
                    static_cast<int>(selected.priority) ||
                (candidate.priority == selected.priority &&
                 candidate.id < selected.id))
                best = it;
        }
    }
    if (best == queue.end())
        return false;
    job = std::move(*best);
    queue.erase(best);
    imageRequests_[imageCacheKey(job.url, job.maxDim)].inFlight = true;
    return true;
}

void GameMetadataService::finishImageJob(
    const ImageJob& job, ImageData result, const std::string& error,
    bool memoryCacheHit) const {
    const std::string key = imageCacheKey(job.url, job.maxDim);
    const bool loaded = static_cast<bool>(result);
    if (!loaded) {
        uint32_t logIndex = imageFailureLogs.fetch_add(1);
        if (logIndex < 8)
            diagnostic_error("image", "load", "error=%s",
                             error.empty() ? "unknown" : error.c_str());
    }
    telemetry_log("image", "-",
                  "event=load cache=%s ok=%d dim=%d duration_ms=%llu "
                  "bytes=%zu",
                  memoryCacheHit ? "memory" : "source", loaded ? 1 : 0,
                  job.maxDim,
                  (unsigned long long)(monotonicMilliseconds() -
                                       job.startedMs),
                  result ? result->pixels.size() : 0);

    std::vector<ImageCallbackRegistration> callbacks;
    std::vector<ImageData> evicted;
    {
        std::lock_guard<std::mutex> lock(imageMutex_);
        auto request = imageRequests_.find(key);
        if (request == imageRequests_.end() || request->second.id != job.id)
            return;
        if (loaded && imageCache_.find(key) == imageCache_.end())
            cacheImageLocked(key, result, evicted);
        callbacks = std::move(request->second.callbacks);
        imageRequests_.erase(request);
        if (!loaded)
            imageRetryAfter_[key] = monotonicMilliseconds() +
                                    kImageRetryDelayMs;
    }
    for (auto& registration : callbacks)
        registration.callback(result);
}

void GameMetadataService::imageLocalWorkerMain() const {
    configureBackgroundThread(2, 0x36);
    while (true) {
        ImageJob job;
        std::unordered_map<std::string, CachedImage> retiredCache;
        bool reclaimCache = false;
        {
            std::unique_lock<std::mutex> lock(imageMutex_);
            imageReady_.wait(lock, [this] {
                return stoppingImages_ || !imageLocalQueue_.empty() ||
                       !retiredImageCaches_.empty();
            });
            if (stoppingImages_)
                return;
            if (!retiredImageCaches_.empty()) {
                retiredCache = std::move(retiredImageCaches_.front());
                retiredImageCaches_.pop_front();
                reclaimCache = true;
            } else {
                if (!popImageJobLocked(imageLocalQueue_, job))
                    continue;
            }
        }
        if (reclaimCache)
            continue;
        const std::string key = imageCacheKey(job.url, job.maxDim);

        ImageData result;
        ImageData downscaleSource;
        bool memoryCacheHit = false;
        {
            std::lock_guard<std::mutex> lock(imageMutex_);
            auto cached = imageCache_.find(key);
            if (cached != imageCache_.end()) {
                touchImageLocked(cached->second);
                result = cached->second.image;
                memoryCacheHit = true;
            } else {
                // Reuse the smallest suitable decoded class. Navigating from
                // a detail card back to a small list icon should only prepare
                // and cache a thumbnail, not read and decode the source again.
                auto larger = imageCache_.end();
                const int classes[] = {
                    kImageDimIcon, kImageDimGrid, kImageDimCard, kImageDimFull};
                for (int candidateDim : classes) {
                    if (candidateDim <= job.maxDim)
                        continue;
                    auto candidate = imageCache_.find(
                        imageCacheKey(job.url, candidateDim));
                    if (candidate == imageCache_.end() ||
                        !candidate->second.image)
                        continue;
                    if (larger == imageCache_.end() ||
                        candidate->second.image->pixels.size() <
                            larger->second.image->pixels.size())
                        larger = candidate;
                }
                if (larger != imageCache_.end()) {
                    touchImageLocked(larger->second);
                    downscaleSource = larger->second.image;
                }
            }
        }
        if (!result && downscaleSource) {
            int width = downscaleSource->width;
            int height = downscaleSource->height;
            std::vector<uint8_t> rgba = sizedRgba(
                downscaleSource->pixels.data(), width, height, job.maxDim);
            if (!rgba.empty()) {
                auto thumbnail = std::make_shared<DecodedImage>();
                thumbnail->width = width;
                thumbnail->height = height;
                thumbnail->pixels = std::move(rgba);
                result = std::move(thumbnail);
                memoryCacheHit = true;
            }
        }

        std::string error;
        if (!result) {
            std::vector<uint8_t> bytes = std::move(job.bytes);
            ImageLoadResult loadResult = ImageLoadResult::Failed;
            if (job.downloaded) {
                error = std::move(job.error);
                loadResult = bytes.empty() ? ImageLoadResult::Failed
                                           : ImageLoadResult::Loaded;
            } else {
                loadResult = probeImageSource(job.url, bytes, error);
            }
            if (loadResult == ImageLoadResult::NeedsNetwork) {
                std::lock_guard<std::mutex> lock(imageMutex_);
                auto request = imageRequests_.find(key);
                if (request != imageRequests_.end() &&
                    request->second.id == job.id) {
                    request->second.inFlight = false;
                    imageNetworkQueue_.push_back(std::move(job));
                    imageReady_.notify_all();
                }
                continue;
            }
            if (loadResult == ImageLoadResult::Loaded) {
                int width = 0;
                int height = 0;
                int channels = 0;
                // Keep the dimensions guard adjacent to stb's allocation even
                // though every current source has already been inspected.
                const bool sizeOk = inspectImage(bytes, width, height);
                stbi_uc* pixels = sizeOk
                    ? stbi_load_from_memory(
                          bytes.data(), static_cast<int>(bytes.size()),
                          &width, &height, &channels, 4)
                    : nullptr;
                bytes.clear();
                bytes.shrink_to_fit();
                if (pixels && validDecodedImageSize(width, height)) {
                    std::vector<uint8_t> cropped;
                    const uint8_t* sourcePixels = pixels;
                    cropped = trimWhitePosterBorder(pixels, width, height);
                    if (!cropped.empty()) {
                        sourcePixels = cropped.data();
                        stbi_image_free(pixels);
                        pixels = nullptr;
                    } else if (isSwitchBoxartTemplate(width, height, pixels)) {
                        cropped = cropSwitchBoxartTemplate(pixels, width, height);
                        if (!cropped.empty()) {
                            sourcePixels = cropped.data();
                            stbi_image_free(pixels);
                            pixels = nullptr;
                        }
                    }
                    std::vector<uint8_t> rgba =
                        sizedRgba(sourcePixels, width, height, job.maxDim);
                    auto decoded = std::make_shared<DecodedImage>();
                    decoded->width = width;
                    decoded->height = height;
                    decoded->pixels = std::move(rgba);
                    result = std::move(decoded);
                } else {
                    error = "Unable to decode cached image.";
                }
                if (pixels)
                    stbi_image_free(pixels);
            }
        }
        finishImageJob(job, std::move(result), error, memoryCacheHit);
    }
}

void GameMetadataService::imageNetworkWorkerMain() const {
    configureBackgroundThread(1, 0x38);
    ScopedWorkerCurlSlot workerCurl;
    while (true) {
        ImageJob job;
        {
            std::unique_lock<std::mutex> lock(imageMutex_);
            imageReady_.wait(lock, [this] {
                return stoppingImages_ || !imageNetworkQueue_.empty();
            });
            if (stoppingImages_)
                return;
            if (!popImageJobLocked(imageNetworkQueue_, job))
                continue;
        }
        job.downloaded = true;
        if (!fetchImageNetwork(job.url, job.bytes, job.error,
                               job.cancelled.get()))
            job.bytes.clear();
        {
            std::lock_guard<std::mutex> lock(imageMutex_);
            const std::string key = imageCacheKey(job.url, job.maxDim);
            auto request = imageRequests_.find(key);
            if (request == imageRequests_.end() ||
                request->second.id != job.id)
                continue;
            request->second.inFlight = false;
            imageLocalQueue_.push_back(std::move(job));
        }
        imageReady_.notify_all();
    }
}

} // namespace pipensx
