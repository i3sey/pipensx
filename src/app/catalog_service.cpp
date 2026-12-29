#include "../core/client_identity.h"
#include "binary_codec.hpp"
#include "catalog_service.hpp"
#include "catalog_urls.hpp"
#include "curl_https.hpp"
#include "magnet_resolver.hpp"
#include "snapshot_zstd.hpp"
#include "switch_clock_sync.hpp"

extern "C" {
#include "../core/sha1.h"
#include "../core/sha256.h"
#include "../core/util.h"
}

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <curl/curl.h>
#include <fstream>
#include <borealis/extern/nlohmann/json.hpp>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace pipensx {


namespace {

// Own catalog is ~23 MiB (7045 entries, 2026-10); leave headroom.
constexpr size_t kMaxCatalogBytes = 48 * 1024 * 1024;
constexpr size_t kMaxCatalogEntries = 20000;
constexpr size_t kMaxInfoDictBytes = 8 * 1024 * 1024;
// The manifest is ~500 bytes of JSON; anything larger is not ours.
constexpr size_t kMaxManifestBytes = 64 * 1024;
constexpr const char kCachedCatalogLabel[] = "cached catalog";
constexpr const char kBundledCatalogLabel[] = "bundled catalog";

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return value;
}

std::string inferPackageType(const std::string& text, bool title) {
    const std::string lower = lowerAscii(text);
    std::string format;
    const size_t first = lower.find_first_not_of(" \t\r\n[.");
    bool startsWithFormat = false;
    bool hasTitleMarker = false;
    for (size_t i = 0; i < lower.size();) {
        if (!std::isalnum(static_cast<unsigned char>(lower[i])) &&
            static_cast<unsigned char>(lower[i]) < 128) {
            ++i;
            continue;
        }
        const size_t start = i++;
        while (i < lower.size() &&
               (std::isalnum(static_cast<unsigned char>(lower[i])) ||
                static_cast<unsigned char>(lower[i]) >= 128)) ++i;
        const std::string token = lower.substr(start, i - start);
        if (token != "nsp" && token != "nsz" && token != "xci" &&
            token != "xcz" && token != "nro" && token != "zip" &&
            token != "7z") continue;
        if (!format.empty() && format != token) return {};
        format = token;
        if (start == first && (i == lower.size() || lower[i] != '-'))
            startsWithFormat = true;
        if (start > 0 && (lower[start - 1] == '[' ||
                          lower[start - 1] == '.' ||
                          lower[start - 1] == '/'))
            hasTitleMarker = true;
    }
    if (!title && !startsWithFormat) return {};
    if (title && !hasTitleMarker) return {};
    if (format == "zip" || format == "7z") return {};
    return format;
}

int base64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool decodeBase64(const std::string& text, std::vector<uint8_t>& out) {
    out.clear();
    if (text.empty() || text.size() % 4 != 0)
        return false;
    out.reserve(text.size() / 4 * 3);
    for (size_t i = 0; i < text.size(); i += 4) {
        int values[4];
        int padding = 0;
        for (size_t j = 0; j < 4; ++j) {
            char c = text[i + j];
            if (c == '=' && i + 4 == text.size() && j >= 2) {
                values[j] = 0;
                ++padding;
                continue;
            }
            if (padding || (values[j] = base64Value(c)) < 0)
                return false;
        }
        uint32_t block = (static_cast<uint32_t>(values[0]) << 18) |
                         (static_cast<uint32_t>(values[1]) << 12) |
                         (static_cast<uint32_t>(values[2]) << 6) |
                         static_cast<uint32_t>(values[3]);
        out.push_back(static_cast<uint8_t>(block >> 16));
        if (padding < 2)
            out.push_back(static_cast<uint8_t>(block >> 8));
        if (padding < 1)
            out.push_back(static_cast<uint8_t>(block));
    }
    return true;
}

struct HttpBuffer {
    std::string data;
    bool overflow = false;
};

bool cancellationRequested(const std::atomic<bool>* cancelled) {
    return cancelled && cancelled->load(std::memory_order_relaxed);
}

bool failIfCancelled(const std::atomic<bool>* cancelled, std::string& error) {
    if (!cancellationRequested(cancelled))
        return false;
    error = "Catalog refresh cancelled.";
    return true;
}

size_t writeHttp(void* bytes, size_t size, size_t count, void* user) {
    HttpBuffer* buffer = static_cast<HttpBuffer*>(user);
    size_t total = size * count;
    if (buffer->data.size() + total > kMaxCatalogBytes) {
        buffer->overflow = true;
        return 0;
    }
    buffer->data.append(static_cast<const char*>(bytes), total);
    return total;
}

bool makeDirectories(const std::string& path) {
    char buffer[1024];
    if (path.empty() || path.size() >= sizeof(buffer))
        return false;
    std::snprintf(buffer, sizeof(buffer), "%s", path.c_str());
    char* start = buffer + 1;
    char* colon = std::strchr(buffer, ':');
    if (colon && colon[1] == '/')
        start = colon + 2;
    if (*start == '\0') {
        struct stat st {};
        return stat(buffer, &st) == 0 && S_ISDIR(st.st_mode);
    }
    size_t len = path.size();
    while (len > 1 && buffer[len - 1] == '/' && (len < 2 || buffer[len - 2] != ':')) {
        buffer[--len] = '\0';
    }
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

bool readFile(const std::string& path, std::string& data,
              std::string& error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "Unable to open catalog file.";
        return false;
    }
    input.seekg(0, std::ios::end);
    std::streamoff size = input.tellg();
    input.seekg(0, std::ios::beg);
    if (size <= 0 || size > static_cast<std::streamoff>(kMaxCatalogBytes)) {
        error = "Catalog file is empty or too large.";
        return false;
    }
    data.resize(static_cast<size_t>(size));
    input.read(data.data(), size);
    if (!input) {
        error = "Unable to read catalog file.";
        return false;
    }
    if (isZstdPath(path))
        return decompressZstd(data, kMaxCatalogBytes, error);
    return true;
}

struct EtagCapture {
    std::string etag;
};

size_t captureEtagHeader(char* ptr, size_t size, size_t nmemb, void* user) {
    const size_t total = size * nmemb;
    if (total == 0 || !user)
        return total;
    auto* capture = static_cast<EtagCapture*>(user);
    const std::string line(ptr, total);
    std::string parsed = CatalogService::parseEtagHeader(line);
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

bool httpGetWithEtag(const std::string& url, std::string& body, std::string& error,
                     const std::string& sourceUrl,
                     const std::atomic<bool>* cancelled,
                     const CatalogService::ProgressCallback& progress,
                     const std::string& ifNoneMatch,
                     std::string* outEtag,
                     bool* outNotModified) {
    body.clear();
    if (outEtag) outEtag->clear();
    if (outNotModified) *outNotModified = false;
    if (failIfCancelled(cancelled, error))
        return false;
    CURL* curl = curl_easy_init();
    if (!curl) {
        error = "Unable to initialize HTTP.";
        return false;
    }
    HttpBuffer buffer;
    EtagCapture etagCapture;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers,
        url.rfind(kCatalogApiBaseUrl, 0) == 0
            ? "Accept: application/vnd.github.raw+json"
            : "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
    if (!ifNoneMatch.empty()) {
        const std::string headerLine = "If-None-Match: " + ifNoneMatch;
        headers = curl_slist_append(headers, headerLine.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, captureEtagHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &etagCapture);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    /* Every handle here runs on a background thread; without this
       libcurl installs signal handlers to time out DNS, which is not
       thread-safe (libcurl-thread(3)). */
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 45L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeHttp);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    struct TransferContext {
        const std::atomic<bool>* cancelled = nullptr;
        CatalogService::ProgressCallback progress;
        uint64_t lastUpdateMs = 0;
    };
    TransferContext ctx{cancelled, progress, 0};

    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
        +[](void* opaque, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) -> int {
            auto* ctx = static_cast<TransferContext*>(opaque);
            if (cancellationRequested(ctx->cancelled))
                return 1;
            if (ctx->progress && dltotal > 0) {
                float p = std::clamp(static_cast<float>(dlnow) / static_cast<float>(dltotal), 0.0f, 0.99f);
                uint64_t now = now_ms();
                if (now - ctx->lastUpdateMs >= 80 || dlnow == dltotal) {
                    ctx->lastUpdateMs = now;
                    ctx->progress(p);
                }
            }
            return 0;
        });
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curlApplyTrustedSsl(curl);
    curlPinHttpsOnly(curl);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    char curlErrBuf[CURL_ERROR_SIZE] {};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curlErrBuf);
    if (progress)
        progress(-1.0f);
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    char* effective = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    const std::string effectiveUrl =
        effective ? std::string(effective) : std::string();
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (failIfCancelled(cancelled, error))
        return false;
    if (result == CURLE_OK && status == 304 && !ifNoneMatch.empty()) {
        if (outNotModified) *outNotModified = true;
        if (outEtag) *outEtag = std::move(etagCapture.etag);
        return true;
    }
    if (result != CURLE_OK || status < 200 || status >= 300 ||
        buffer.overflow) {
        if (buffer.overflow)
            error = "Catalog download exceeded the size limit.";
        else if (result != CURLE_OK) {
            error = formatCatalogCurlError(static_cast<int>(result));
            if (result == CURLE_PEER_FAILED_VERIFICATION ||
                result == CURLE_SSL_CACERT ||
                isCatalogTlsCertificateError(error)) {
                const SwitchClockSnapshot snap = logSwitchTlsFailureDiagnostics(
                    url, static_cast<int>(result),
                    curlErrBuf[0] ? std::string(curlErrBuf)
                                  : std::string(curl_easy_strerror(result)));
                if (snap.networkClockDesynced) {
                    error += " [" + formatClockDiagnosticSummary(snap) + "]";
                }
            }
        } else
            error = "Catalog server returned HTTP " + std::to_string(status) +
                    ".";
        return false;
    }
    if (!CatalogService::isTrustedSource(effectiveUrl, sourceUrl)) {
        bool trusted = false;
        if (sourceUrl == kAlternativeCatalogUrl ||
            sourceUrl == kDefaultCatalogManifestUrl) {
            // `releases/latest/download` answers with a redirect to a
            // release-asset host outside the source directory, so the
            // built-in channel checks the redirect allowlist instead.
            trusted = CatalogService::isTrustedRedirect(effectiveUrl);
        } else {
            trusted = CatalogService::isTrustedSource(effectiveUrl, sourceUrl);
        }
        if (!trusted) {
            error = "Catalog download redirected to an untrusted host.";
            return false;
        }
    }
    body = std::move(buffer.data);
    if (outEtag) *outEtag = std::move(etagCapture.etag);
    if (progress)
        progress(1.0f);
    return true;
}

bool httpGet(const std::string& url, std::string& body, std::string& error,
             const std::string& sourceUrl,
             const std::atomic<bool>* cancelled,
             const CatalogService::ProgressCallback& progress = {}) {
    return httpGetWithEtag(url, body, error, sourceUrl, cancelled, progress,
                           {}, nullptr, nullptr);
}

bool writeAtomic(const std::string& path, const std::string& data,
                 std::string& error,
                 const std::atomic<bool>* cancelled = nullptr) {
    std::string temporary = path + ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            error = "Unable to create catalog cache.";
            return false;
        }
        output.write(data.data(), static_cast<std::streamsize>(data.size()));
        output.flush();
        if (!output.good()) {
            unlink(temporary.c_str());
            error = "Unable to write catalog cache.";
            return false;
        }
    }
    if (failIfCancelled(cancelled, error)) {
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
    error = "Unable to replace catalog cache.";
    return false;
}

bool parseCatalogJsonArray(const nlohmann::json& root,
                           std::vector<CatalogEntry>& entries,
                           std::string& error,
                           const std::atomic<bool>* cancelled = nullptr);

std::string hexDigest(const uint8_t digest[32]) {
    static const char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (size_t i = 0; i < 32; ++i) {
        result += hex[digest[i] >> 4];
        result += hex[digest[i] & 15];
    }
    return result;
}

std::string cacheDigest(const std::string& body) {
    uint8_t digest[32];
    sha256(body.data(), body.size(), digest);
    return hexDigest(digest);
}

bool writeJsonArrayAtomic(const std::string& path, const nlohmann::json& array,
                          std::string& sha256Out, std::string& error,
                          const std::atomic<bool>* cancelled = nullptr) {
    sha256Out.clear();
    if (!array.is_array()) {
        error = "Catalog cache is not a JSON array.";
        return false;
    }
    const std::string temporary = path + ".tmp";
    FILE* file = std::fopen(temporary.c_str(), "wb");
    if (!file) {
        error = "Unable to create catalog cache.";
        return false;
    }
    sha256_ctx_t shaCtx;
    sha256_init(&shaCtx);
    std::string chunk;
    chunk.reserve(32 * 1024);
    bool writeOk = true;
    auto flushChunk = [&]() -> bool {
        if (chunk.empty())
            return true;
        sha256_update(&shaCtx, chunk.data(), chunk.size());
        if (std::fwrite(chunk.data(), 1, chunk.size(), file) != chunk.size()) {
            writeOk = false;
            return false;
        }
        chunk.clear();
        return true;
    };
    auto emit = [&](const char* data, size_t len) -> bool {
        if (!writeOk)
            return false;
        if (chunk.size() + len > 32 * 1024) {
            if (!flushChunk())
                return false;
            if (len > 32 * 1024) {
                sha256_update(&shaCtx, data, len);
                if (std::fwrite(data, 1, len, file) != len) {
                    writeOk = false;
                    return false;
                }
                return true;
            }
        }
        chunk.append(data, len);
        return true;
    };

    emit("[", 1);
    for (size_t i = 0; i < array.size() && writeOk; ++i) {
        if (failIfCancelled(cancelled, error)) {
            std::fclose(file);
            unlink(temporary.c_str());
            return false;
        }
        if (i > 0 && !emit(",", 1))
            break;
        const std::string serialized = array[i].dump();
        emit(serialized.data(), serialized.size());
    }
    if (writeOk) {
        emit("]", 1);
        flushChunk();
    }
    const bool closed = std::fclose(file) == 0;
    if (!writeOk || !closed) {
        unlink(temporary.c_str());
        error = "Unable to write catalog cache.";
        return false;
    }
    if (failIfCancelled(cancelled, error)) {
        unlink(temporary.c_str());
        return false;
    }
    uint8_t digest[32];
    sha256_final(&shaCtx, digest);
    sha256Out = hexDigest(digest);

    if (rename(temporary.c_str(), path.c_str()) == 0)
        return true;
    if ((unlink(path.c_str()) == 0 || errno == ENOENT) &&
        rename(temporary.c_str(), path.c_str()) == 0)
        return true;
    unlink(temporary.c_str());
    error = "Unable to replace catalog cache.";
    return false;
}

void patchCatalogJsonArrayInPlace(nlohmann::json& root,
                                  const nlohmann::json& diff,
                                  const std::string& langKey) {
    std::unordered_set<std::string> deletedTopicIds;
    if (diff.contains("deleted_topic_ids") && diff["deleted_topic_ids"].is_array()) {
        for (const auto& item : diff["deleted_topic_ids"]) {
            if (item.is_string())
                deletedTopicIds.insert(item.get<std::string>());
            else if (item.is_number_unsigned())
                deletedTopicIds.insert(std::to_string(item.get<uint64_t>()));
        }
    }

    auto topicIdOf = [](const nlohmann::json& item) -> std::string {
        if (!item.is_object() || !item.contains("topic_id"))
            return {};
        const auto& field = item["topic_id"];
        if (field.is_string())
            return field.get<std::string>();
        if (field.is_number_unsigned())
            return std::to_string(field.get<uint64_t>());
        return {};
    };

    if (!deletedTopicIds.empty()) {
        size_t writeIdx = 0;
        for (size_t readIdx = 0; readIdx < root.size(); ++readIdx) {
            const std::string topicStr = topicIdOf(root[readIdx]);
            if (topicStr.empty() || deletedTopicIds.count(topicStr) == 0) {
                if (writeIdx != readIdx)
                    root[writeIdx] = std::move(root[readIdx]);
                ++writeIdx;
            }
        }
        if (writeIdx < root.size())
            root.erase(root.begin() + static_cast<std::ptrdiff_t>(writeIdx),
                       root.end());
    }

    if (diff.contains("added_or_updated") && diff["added_or_updated"].is_object()) {
        const auto& aou = diff["added_or_updated"];
        std::string effectiveLang = langKey;
        if (!aou.contains(effectiveLang) && aou.contains("ru"))
            effectiveLang = "ru";
        else if (!aou.contains(effectiveLang) && aou.contains("en"))
            effectiveLang = "en";

        if (aou.contains(effectiveLang) && aou[effectiveLang].is_array()) {
            std::unordered_map<std::string, size_t> byTopic;
            byTopic.reserve(root.size());
            for (size_t i = 0; i < root.size(); ++i) {
                const std::string topicStr = topicIdOf(root[i]);
                if (!topicStr.empty())
                    byTopic[topicStr] = i;
            }
            for (const auto& item : aou[effectiveLang]) {
                const std::string topicStr = topicIdOf(item);
                auto it = !topicStr.empty() ? byTopic.find(topicStr) : byTopic.end();
                if (it != byTopic.end()) {
                    root[it->second] = item;
                } else {
                    if (!topicStr.empty())
                        byTopic[topicStr] = root.size();
                    root.push_back(item);
                }
            }
        }
    }
}

bool positiveInteger(const nlohmann::json& object, const char* key, int64_t& value) {
    if (!object.contains(key) || !object[key].is_number_integer())
        return false;
    if (object[key].is_number_unsigned() &&
        object[key].get<uint64_t>() > static_cast<uint64_t>(INT64_MAX))
        return false;
    value = object[key].get<int64_t>();
    return value > 0;
}

bool compatibleDiff(const std::string& body, const std::string& language,
                    int64_t syncedAt, int64_t now, int64_t& generatedAt) {
    const auto diff = nlohmann::json::parse(body, nullptr, false);
    int64_t hours = 0;
    if (!diff.is_object() || !diff.contains("version") || diff["version"] != 1 ||
        !positiveInteger(diff, "generated_at", generatedAt) ||
        !positiveInteger(diff, "window_hours", hours) || hours > INT64_MAX / 3600 ||
        now <= 0 || generatedAt > now || syncedAt > generatedAt ||
        generatedAt - syncedAt > hours * 3600 ||
        !diff.contains("deleted_topic_ids") || !diff["deleted_topic_ids"].is_array() ||
        !diff.contains("added_or_updated") || !diff["added_or_updated"].is_object() ||
        !diff["added_or_updated"].contains(language) ||
        !diff["added_or_updated"][language].is_array())
        return false;
    for (const auto& item : diff["deleted_topic_ids"])
        if (!item.is_string() && !item.is_number_unsigned()) return false;
    const auto& updates = diff["added_or_updated"][language];
    for (const auto& item : updates)
        if (!item.is_object()) return false;
    if (!updates.empty()) {
        std::vector<CatalogEntry> parsed;
        std::string error;
        if (!parseCatalogJsonArray(updates, parsed, error, nullptr) ||
            parsed.size() != updates.size()) return false;
    }
    return true;
}

CatalogHealth parseHealth(const nlohmann::json& item) {
    if (!item.contains("health") || !item["health"].is_string())
        return CatalogHealth::Unknown;
    std::string value = item["health"].get<std::string>();
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    if (value == "ok")
        return CatalogHealth::Ok;
    if (value == "no_peers")
        return CatalogHealth::NoPeers;
    if (value == "metadata_timeout")
        return CatalogHealth::MetadataTimeout;
    if (value == "tracker_not_registered")
        return CatalogHealth::TrackerNotRegistered;
    if (value == "replaced")
        return CatalogHealth::Replaced;
    if (value == "dead")
        return CatalogHealth::Dead;
    return CatalogHealth::Unknown;
}

uint64_t readUnsigned(const nlohmann::json& item, const char* key) {
    if (!item.contains(key))
        return 0;
    if (item[key].is_number_unsigned())
        return item[key].get<uint64_t>();
    if (item[key].is_number_integer()) {
        int64_t value = item[key].get<int64_t>();
        if (value > 0)
            return static_cast<uint64_t>(value);
    }
    return 0;
}

int64_t readSigned(const nlohmann::json& item, const char* key) {
    if (!item.contains(key) || !item[key].is_number_integer())
        return 0;
    return item[key].get<int64_t>();
}

// Unix time that older dumps may encode as a decimal string. Stops at the
// first non-digit, like readFlexibleUnsigned; returns 0 when absent.
int64_t readFlexibleSigned(const nlohmann::json& item, const char* key) {
    if (!item.contains(key))
        return 0;
    if (item[key].is_string()) {
        const std::string& text = item[key].get_ref<const std::string&>();
        size_t i = 0;
        bool negative = false;
        if (i < text.size() && (text[i] == '-' || text[i] == '+')) {
            negative = text[i] == '-';
            ++i;
        }
        int64_t value = 0;
        bool sawDigit = false;
        for (; i < text.size(); ++i) {
            char c = text[i];
            if (c < '0' || c > '9')
                break;
            sawDigit = true;
            value = value * 10 + (c - '0');
        }
        if (!sawDigit)
            return 0;
        return negative ? -value : value;
    }
    return readSigned(item, key);
}

// A plain string value, trimmed to `limit` bytes; empty when absent or not a
// string. Used for the inline catalogue metadata (year/genre/publisher/…).
std::string readString(const nlohmann::json& item, const char* key,
                       size_t limit) {
    if (!item.contains(key) || !item[key].is_string())
        return std::string();
    std::string value = item[key].get<std::string>();
    if (value.size() > limit)
        value.resize(limit);
    return value;
}

// Numeric id that the source may encode as a JSON number or a decimal
// string ("topic_id":"6878751").
uint64_t readFlexibleUnsigned(const nlohmann::json& item, const char* key) {
    if (!item.contains(key))
        return 0;
    if (item[key].is_string()) {
        uint64_t value = 0;
        for (char c : item[key].get_ref<const std::string&>()) {
            if (c < '0' || c > '9')
                return value;  // stop at the first non-digit
            value = value * 10 + static_cast<uint64_t>(c - '0');
        }
        return value;
    }
    return readUnsigned(item, key);
}

// A human size string such as "5.19 GB" / "512 MB" / "700 KiB" → bytes. RuTracker
// labels are binary (1 GB == 1024 MiB), so scale on 1024. Returns 0 when the
// value is unparseable, which the detail card renders as "Unknown".
uint64_t parseSizeToBytes(const std::string& text) {
    size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t'))
        ++i;
    double value = 0.0;
    bool sawDigit = false;
    bool fraction = false;
    double scale = 0.1;
    for (; i < text.size(); ++i) {
        char c = text[i];
        if (c >= '0' && c <= '9') {
            sawDigit = true;
            if (fraction) {
                value += (c - '0') * scale;
                scale *= 0.1;
            } else {
                value = value * 10 + (c - '0');
            }
        } else if ((c == '.' || c == ',') && !fraction) {
            fraction = true;
        } else {
            break;
        }
    }
    if (!sawDigit)
        return 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t'))
        ++i;
    char unit = i < text.size() ? static_cast<char>(std::toupper(
                                      static_cast<unsigned char>(text[i])))
                                : 'B';
    double multiplier = 1.0;
    switch (unit) {
        case 'T': multiplier = 1024.0 * 1024 * 1024 * 1024; break;
        case 'G': multiplier = 1024.0 * 1024 * 1024; break;
        case 'M': multiplier = 1024.0 * 1024; break;
        case 'K': multiplier = 1024.0; break;
        default: multiplier = 1.0; break;  // bytes or unknown
    }
    double bytes = value * multiplier;
    if (bytes < 0.0)
        return 0;
    return static_cast<uint64_t>(bytes + 0.5);
}

// The catalogue size field: a JSON number of bytes, a canonical "size_bytes"
// (preferred, read first by the caller), or a legacy human string
// ("size":"5.19 GB").
uint64_t readFlexibleSize(const nlohmann::json& item, const char* key) {
    if (!item.contains(key))
        return 0;
    if (item[key].is_string())
        return parseSizeToBytes(item[key].get_ref<const std::string&>());
    return readUnsigned(item, key);
}

} // namespace

std::string defaultCatalogSourceUrl() {
    return kDefaultCatalogUrl;
}

std::string defaultCatalogManifestUrl() {
    return kDefaultCatalogManifestUrl;
}

bool isCatalogTlsCertificateError(const std::string& error) {
    if (isSslCertificateErrorMessage(error))
        return true;
    return error.find("Peer certificate cannot be authenticated") !=
               std::string::npos ||
           error.find("server certificate") != std::string::npos ||
           error.find("server certification") != std::string::npos ||
           error.find("certificate verification") != std::string::npos;
}

std::string formatCatalogCurlError(int curlCode) {
    const CURLcode code = static_cast<CURLcode>(curlCode);
    std::string message = std::string("Catalog network error: ") +
                          curl_easy_strerror(code);
    if (code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CACERT) {
        message += ". Sync NetworkSystemClock via NTP (built-in NTP sync or "
                   "QuickNTP/DBI; manual System Settings -> System -> Date and Time "
                   "does not update NetworkSystemClock).";
    }
    return message;
}

namespace {

std::string catalogSourceTrustPrefix(const std::string& url) {
    const size_t slash = url.rfind('/');
    if (slash == std::string::npos || slash < 8)
        return url;
    return url.substr(0, slash + 1);
}

std::string catalogSourceLabel(const std::string& sourceUrl) {
    if (sourceUrl == kAlternativeCatalogUrl ||
        sourceUrl == kDefaultCatalogManifestUrl)
        return "pipensx-catalog";
    if (sourceUrl.rfind(kCatalogCollectionBaseUrl, 0) == 0)
        return "switch-game-collection";
    if (sourceUrl.rfind("https://raw.githubusercontent.com/Langegen/switch-games/", 0) == 0)
        return "switch-games";
    if (sourceUrl.size() > 8 && sourceUrl.compare(0, 8, "https://") == 0)
        return sourceUrl.substr(8);
    return sourceUrl;
}

} // namespace

CatalogService::CatalogService(std::string rootPath, std::string bundledPath,
                               HttpFetcher httpFetcher)
    : httpFetcher_(httpFetcher ? std::move(httpFetcher) : httpGet),
      rootPath_(std::move(rootPath)),
      catalogRoot_(rootPath_ + "/catalog"),
      cachePath_(catalogRoot_ + "/catalog.json"),
      manifestPath_(catalogRoot_ + "/manifest.json"),
      bundledPath_(std::move(bundledPath)) {
    makeDirectories(catalogRoot_);
}

namespace {

bool parseCatalogJsonArray(const nlohmann::json& root,
                           std::vector<CatalogEntry>& entries,
                           std::string& error,
                           const std::atomic<bool>* cancelled) {
    entries.clear();
    if (failIfCancelled(cancelled, error))
        return false;
    if (root.is_discarded() || !root.is_array()) {
        error = "Catalog JSON is not a valid array.";
        return false;
    }
    if (root.empty() || root.size() > kMaxCatalogEntries) {
        error = "Catalog contains an invalid number of entries.";
        return false;
    }

    std::set<std::string> hashes;
    entries.reserve(root.size());
    for (const auto& item : root) {
        if (failIfCancelled(cancelled, error)) {
            entries.clear();
            return false;
        }
        // The pre-v2 source names the magnet "magnet" and the cover "cover";
        // older dumps used "magnetURI" and "poster". Accept either so a
        // cached legacy snapshot still parses.
        const char* magnetKey = item.contains("magnet") ? "magnet" : "magnetURI";
        if (!item.is_object() ||
            !item.contains("title") || !item["title"].is_string() ||
            !item.contains(magnetKey) || !item[magnetKey].is_string())
            continue;
        CatalogEntry entry;
        entry.title = item["title"].get<std::string>();
        entry.magnetUri = item[magnetKey].get<std::string>();
        if (entry.title.empty() || entry.title.size() > 1024 ||
            entry.magnetUri.size() > 2048)
            continue;
        MagnetSpec magnet;
        std::string magnetError;
        if (!MagnetResolver::parse(entry.magnetUri, magnet, magnetError))
            continue;
        entry.infoHash = magnet.infoHashHex;
        entry.trackerUrl = magnet.trackerUrl;
        entry.posterUrl = item.contains("cover")
                              ? readString(item, "cover", 2048)
                              : readString(item, "poster", 2048);
        if (item.contains("screenshots") && item["screenshots"].is_array()) {
            for (const auto& value : item["screenshots"]) {
                if (!value.is_string() || entry.screenshots.size() >= 6)
                    continue;
                std::string url = value.get<std::string>();
                if (!url.empty() && url.size() <= 2048)
                    entry.screenshots.push_back(std::move(url));
            }
        }
        entry.size = readUnsigned(item, "size_bytes");
        if (entry.size == 0)
            entry.size = readFlexibleSize(item, "size");
        entry.topicId = readFlexibleUnsigned(item, "topic_id");
        // Inline catalogue metadata: shown on the detail card, which never
        // matches these entries in the bundled game_metadata_index.
        entry.year = readString(item, "year", 32);
        entry.genre = readString(item, "genre", 256);
        entry.developer = readString(item, "developer", 256);
        entry.publisher = readString(item, "publisher", 256);
        // Old scrapes leave a ": " separator in front of most descriptions.
        // Harmless while the English metadata prose won; it leads every
        // detail card once a Russian UI prefers the catalogue text.
        entry.description = readString(item, "description", 4096);
        if (entry.description.rfind(": ", 0) == 0)
            entry.description.erase(0, 2);
        entry.titleId = readString(item, "title_id", 16);
        std::transform(entry.titleId.begin(), entry.titleId.end(),
                       entry.titleId.begin(), [](unsigned char c) {
                           return static_cast<char>(std::toupper(c));
                       });
        const std::string titles = readString(item, "titles", 65536);
        entry.hasTitlesField = !titles.empty();
        size_t start = 0;
        while (start < titles.size()) {
            size_t end = titles.find(';', start);
            if (end == std::string::npos) end = titles.size();
            const std::string part = titles.substr(start, end - start);
            const size_t a = part.find(':');
            const size_t b = a == std::string::npos ? a : part.find(':', a + 1);
            if (a == 16 && b != std::string::npos &&
                part.find(':', b + 1) == std::string::npos) {
                CatalogTitle title{part.substr(0, a), part.substr(a + 1, b - a - 1), part.substr(b + 1)};
                std::transform(title.titleId.begin(), title.titleId.end(), title.titleId.begin(),
                               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                bool validId = title.titleId.compare(0, 4, "0100") == 0 &&
                    std::all_of(title.titleId.begin(), title.titleId.end(), [](unsigned char c) { return std::isxdigit(c); });
                uint64_t version = 0;
                bool validVersion = true;
                for (unsigned char c : title.updateVersion) {
                    if (c < '0' || c > '9' || version > (UINT32_MAX - (c - '0')) / 10) { validVersion = false; break; }
                    version = version * 10 + c - '0';
                }
                if (validId && validVersion && title.version.size() <= 32 &&
                    std::none_of(entry.titles.begin(), entry.titles.end(), [&](const CatalogTitle& existing) { return existing.titleId == title.titleId; }))
                    entry.titles.push_back(std::move(title));
            }
            start = end + 1;
        }
        entry.performance = readString(item, "performance", 256);
        entry.multiplayer = readString(item, "multiplayer", 128);
        entry.interfaceLang = readString(item, "interface_lang", 256);
        entry.voiceLang = readString(item, "voice_lang", 256);
        entry.imageFormat = readString(item, "image_format", 4096);
        // Structured pipensx-catalog v2 fields. Older snapshots carry only
        // the free-text fields above; missing v2 keys stay empty/zero and
        // the detail card falls back.
        entry.packageType = lowerAscii(readString(item, "package_type", 16));
        if (entry.packageType.empty())
            entry.packageType = inferPackageType(
                entry.imageFormat.empty() ? entry.title : entry.imageFormat,
                entry.imageFormat.empty());
        if (item.contains("update_version") && item["update_version"].is_number_integer()) {
            const auto& value = item["update_version"];
            if (value.is_number_unsigned()) {
                uint64_t number = value.get<uint64_t>();
                if (number <= UINT32_MAX)
                    entry.updateVersion = std::to_string(number);
            } else {
                int64_t number = value.get<int64_t>();
                if (number >= 0 && static_cast<uint64_t>(number) <= UINT32_MAX)
                    entry.updateVersion = std::to_string(number);
            }
        }
        entry.version = readString(item, "version", 32);
        if (entry.version.empty())
            entry.version = readString(item, "version_name", 32);
        if (item.contains("languages") && item["languages"].is_object()) {
            const auto& languages = item["languages"];
            for (const char* key : {"interface", "voice"}) {
                if (!languages.contains(key) || !languages[key].is_array())
                    continue;
                std::vector<std::string>* target =
                    key[0] == 'i' ? &entry.languagesInterface
                                  : &entry.languagesVoice;
                for (const auto& value : languages[key]) {
                    if (!value.is_string() || target->size() >= 16)
                        continue;
                    std::string code = value.get<std::string>();
                    if (!code.empty() && code.size() <= 16)
                        target->push_back(std::move(code));
                }
            }
            if (languages.contains("note") && languages["note"].is_string()) {
                entry.languageNote = languages["note"].get<std::string>();
                if (entry.languageNote.size() > 256)
                    entry.languageNote.resize(256);
            }
        }
        if (item.contains("players") && item["players"].is_object()) {
            const auto& players = item["players"];
            if (players.contains("min") && players["min"].is_number_unsigned())
                entry.playersMin = players["min"].get<uint32_t>();
            if (players.contains("max") && players["max"].is_number_unsigned())
                entry.playersMax = players["max"].get<uint32_t>();
            if (players.contains("online") && players["online"].is_boolean())
                entry.playersOnline = players["online"].get<bool>();
        }
        entry.performanceNote = readString(item, "performance_note", 256);
        entry.type = readString(item, "type", 32);
        if (item.contains("autorun") && item["autorun"].is_object()) {
            const auto& ar = item["autorun"];
            AutorunProfile profile;
            profile.title = entry.title;
            profile.executable = readString(ar, "executable", 256);
            profile.targetFolder = readString(ar, "target_folder", 256);
            profile.status = readString(ar, "status", 64);
            profile.fps = readString(ar, "fps", 64);
            profile.overclock = readString(ar, "overclock", 64);
            profile.translator = readString(ar, "translator", 64);
            profile.renderer = readString(ar, "renderer", 64);
            profile.notes = readString(ar, "notes", 2048);
            profile.dxvkConf = readString(ar, "dxvk_conf", 4096);
            profile.box64Conf = readString(ar, "box64_conf", 4096);
            profile.registry = readString(ar, "registry", 8192);
            if (!profile.executable.empty() && !profile.targetFolder.empty()) {
                entry.autorun = std::move(profile);
            }
        }
        entry.topicUrl = readString(item, "url", 2048);
        if (entry.topicUrl.rfind("https://", 0) != 0)
            entry.topicUrl.clear();
        entry.forumId = static_cast<uint32_t>(readUnsigned(item, "forum_id"));
        entry.trackerId =
            static_cast<uint32_t>(readUnsigned(item, "tracker_id"));
        entry.hasPeerCount = item.contains("peer_count") &&
                             item["peer_count"].is_number_unsigned() &&
                             item["peer_count"].get<uint64_t>() <= UINT32_MAX;
        if (entry.hasPeerCount)
            entry.peerCount = static_cast<uint32_t>(readUnsigned(item, "peer_count"));
        entry.publishedAt = readFlexibleSigned(item, "published_date");
        entry.sourceUpdatedAt = readFlexibleSigned(item, "source_updated_at");
        entry.catalogGeneratedAt =
            readFlexibleSigned(item, "catalog_generated_at");
        entry.lastCheckedAt = readFlexibleSigned(item, "last_checked_at");
        entry.health = parseHealth(item);
        if (item.contains("metadata_ok") && item["metadata_ok"].is_boolean())
            entry.metadataOk = item["metadata_ok"].get<bool>();
        if (item.contains("failure_reason") &&
            item["failure_reason"].is_string()) {
            entry.healthReason = item["failure_reason"].get<std::string>();
            if (entry.healthReason.size() > 512)
                entry.healthReason.resize(512);
        }
        /* Pre-resolved info dictionary (RF_ACCESS_PLAN П2.1). A dictionary
           that fails to decode or does not hash to the magnet's btih is
           dropped here, so entry.infoDict non-empty always means verified;
           the entry itself stays usable through the network resolve. */
        if (item.contains("info_dict") && item["info_dict"].is_string()) {
            const std::string& encoded =
                item["info_dict"].get_ref<const std::string&>();
            if (encoded.size() <= kMaxInfoDictBytes / 3 * 4 + 4 &&
                decodeBase64(encoded, entry.infoDict)) {
                uint8_t digest[20];
                sha1(entry.infoDict.data(), entry.infoDict.size(), digest);
                if (entry.infoDict.size() > kMaxInfoDictBytes ||
                    std::memcmp(digest, magnet.infoHash, 20) != 0) {
                    log_msg("[catalog] info_dict for %s rejected\n",
                            entry.infoHash.c_str());
                    entry.infoDict.clear();
                }
            } else {
                entry.infoDict.clear();
            }
        }
        if (!hashes.insert(entry.infoHash).second)
            continue;
        entries.push_back(std::move(entry));
    }
    if (entries.empty()) {
        error = "Catalog does not contain usable RuTracker magnets.";
        return false;
    }
    if (failIfCancelled(cancelled, error)) {
        entries.clear();
        return false;
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [](const CatalogEntry& left, const CatalogEntry& right) {
                         if (left.publishedAt != right.publishedAt)
                             return left.publishedAt > right.publishedAt;
                         if (left.topicId != right.topicId)
                             return left.topicId > right.topicId;
                         return false;
                     });
    if (failIfCancelled(cancelled, error)) {
        entries.clear();
        return false;
    }
    return true;
}

} // namespace

bool CatalogService::parseJson(const std::string& json,
                               std::vector<CatalogEntry>& entries,
                               std::string& error,
                               const std::atomic<bool>* cancelled) {
    entries.clear();
    if (failIfCancelled(cancelled, error))
        return false;
    nlohmann::json root = nlohmann::json::parse(json, nullptr, false);
    return parseCatalogJsonArray(root, entries, error, cancelled);
}

namespace {

constexpr char kCatalogBinMagic[8] = {'P','N','X','C','A','T','0','1'};
constexpr uint32_t kCatalogBinVersion = 1;

bool saveCatalogBinaryCache(const std::string& binPath,
                            uint64_t sourceSize, int64_t sourceMtime,
                            const std::vector<CatalogEntry>& entries) {
    BinaryWriter w(binPath);
    if (!w.ok())
        return false;
    w.writeRaw(kCatalogBinMagic, sizeof(kCatalogBinMagic));
    w.writePod(kCatalogBinVersion);
    w.writePod(sourceSize);
    w.writePod(sourceMtime);
    w.writePod<uint32_t>(static_cast<uint32_t>(entries.size()));
    for (const auto& e : entries) {
        w.writeStrVec(e.collections);
        w.writeBool(e.metacritic.has_value());
        if (e.metacritic.has_value())
            w.writePod<double>(*e.metacritic);
        w.writeStr(e.infoHash);
        w.writeStr(e.title);
        w.writeStr(e.magnetUri);
        w.writeStr(e.trackerUrl);
        w.writeStr(e.posterUrl);
        w.writeStrVec(e.screenshots);
        w.writeStr(e.healthReason);
        w.writeStr(e.year);
        w.writeStr(e.genre);
        w.writeStr(e.developer);
        w.writeStr(e.publisher);
        w.writeStr(e.description);
        w.writeStr(e.titleId);
        w.writePod<uint32_t>(static_cast<uint32_t>(e.titles.size()));
        for (const auto& t : e.titles) {
            w.writeStr(t.titleId);
            w.writeStr(t.updateVersion);
            w.writeStr(t.version);
        }
        w.writeBool(e.hasTitlesField);
        w.writeStr(e.performance);
        w.writeStr(e.multiplayer);
        w.writeStr(e.interfaceLang);
        w.writeStr(e.voiceLang);
        w.writeStr(e.imageFormat);
        w.writeStr(e.packageType);
        w.writeStr(e.version);
        w.writeStr(e.updateVersion);
        w.writeStrVec(e.languagesInterface);
        w.writeStrVec(e.languagesVoice);
        w.writeStr(e.languageNote);
        w.writePod(e.playersMin);
        w.writePod(e.playersMax);
        w.writeBool(e.playersOnline);
        w.writeStr(e.performanceNote);
        w.writeStr(e.topicUrl);
        w.writeBytes(e.infoDict);
        w.writePod(e.topicId);
        w.writePod(e.size);
        w.writePod(e.publishedAt);
        w.writePod(e.sourceUpdatedAt);
        w.writePod(e.catalogGeneratedAt);
        w.writePod(e.lastCheckedAt);
        w.writePod(e.forumId);
        w.writePod(e.trackerId);
        w.writePod(e.peerCount);
        w.writeBool(e.hasPeerCount);
        w.writePod<uint8_t>(static_cast<uint8_t>(e.health));
        w.writeBool(e.metadataOk);
        w.writeStr(e.type);
        w.writeBool(e.autorun.has_value());
        if (e.autorun.has_value()) {
            const auto& a = *e.autorun;
            w.writeStr(a.title);
            w.writeStr(a.coverUrl);
            w.writeStr(a.executable);
            w.writeStr(a.targetFolder);
            w.writeStr(a.status);
            w.writeStr(a.fps);
            w.writeStr(a.overclock);
            w.writeStr(a.translator);
            w.writeStr(a.renderer);
            w.writeStr(a.notes);
            w.writeStr(a.dxvkConf);
            w.writeStr(a.box64Conf);
            w.writeStr(a.registry);
        }
    }
    return w.commit();
}

bool loadCatalogBinaryCache(const std::string& binPath,
                            uint64_t expectedSize, int64_t expectedMtime,
                            std::vector<CatalogEntry>& entries) {
    BinaryReader r(binPath);
    if (!r.ok())
        return false;
    char magic[8] {};
    uint32_t version = 0;
    uint64_t sourceSize = 0;
    int64_t sourceMtime = 0;
    uint32_t count = 0;
    if (!r.readRaw(magic, sizeof(magic)) ||
        std::memcmp(magic, kCatalogBinMagic, sizeof(magic)) != 0 ||
        !r.readPod(version) || version != kCatalogBinVersion ||
        !r.readPod(sourceSize) || sourceSize != expectedSize ||
        !r.readPod(sourceMtime) || sourceMtime != expectedMtime ||
        !r.readPod(count) || count > kMaxCatalogEntries)
        return false;

    entries.clear();
    entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        CatalogEntry e;
        bool hasMeta = false;
        if (!r.readStrVec(e.collections) || !r.readBool(hasMeta))
            return false;
        if (hasMeta) {
            double mc = 0.0;
            if (!r.readPod(mc))
                return false;
            e.metacritic = mc;
        }
        uint32_t titlesCount = 0;
        if (!r.readStr(e.infoHash) || !r.readStr(e.title) ||
            !r.readStr(e.magnetUri) || !r.readStr(e.trackerUrl) ||
            !r.readStr(e.posterUrl) || !r.readStrVec(e.screenshots) ||
            !r.readStr(e.healthReason) || !r.readStr(e.year) ||
            !r.readStr(e.genre) || !r.readStr(e.developer) ||
            !r.readStr(e.publisher) || !r.readStr(e.description) ||
            !r.readStr(e.titleId) || !r.readPod(titlesCount) ||
            titlesCount > 1024u)
            return false;
        e.titles.reserve(titlesCount);
        for (uint32_t t = 0; t < titlesCount; ++t) {
            CatalogTitle ct;
            if (!r.readStr(ct.titleId) || !r.readStr(ct.updateVersion) ||
                !r.readStr(ct.version))
                return false;
            e.titles.push_back(std::move(ct));
        }
        uint8_t healthByte = 0;
        bool hasAutorun = false;
        if (!r.readBool(e.hasTitlesField) || !r.readStr(e.performance) ||
            !r.readStr(e.multiplayer) || !r.readStr(e.interfaceLang) ||
            !r.readStr(e.voiceLang) || !r.readStr(e.imageFormat) ||
            !r.readStr(e.packageType) || !r.readStr(e.version) ||
            !r.readStr(e.updateVersion) ||
            !r.readStrVec(e.languagesInterface) ||
            !r.readStrVec(e.languagesVoice) || !r.readStr(e.languageNote) ||
            !r.readPod(e.playersMin) || !r.readPod(e.playersMax) ||
            !r.readBool(e.playersOnline) || !r.readStr(e.performanceNote) ||
            !r.readStr(e.topicUrl) || !r.readBytes(e.infoDict) ||
            !r.readPod(e.topicId) || !r.readPod(e.size) ||
            !r.readPod(e.publishedAt) || !r.readPod(e.sourceUpdatedAt) ||
            !r.readPod(e.catalogGeneratedAt) || !r.readPod(e.lastCheckedAt) ||
            !r.readPod(e.forumId) || !r.readPod(e.trackerId) ||
            !r.readPod(e.peerCount) || !r.readBool(e.hasPeerCount) ||
            !r.readPod(healthByte) ||
            healthByte > static_cast<uint8_t>(CatalogHealth::Dead) ||
            !r.readBool(e.metadataOk) || !r.readStr(e.type) ||
            !r.readBool(hasAutorun))
            return false;
        e.health = static_cast<CatalogHealth>(healthByte);
        if (hasAutorun) {
            AutorunProfile a;
            if (!r.readStr(a.title) || !r.readStr(a.coverUrl) ||
                !r.readStr(a.executable) || !r.readStr(a.targetFolder) ||
                !r.readStr(a.status) || !r.readStr(a.fps) ||
                !r.readStr(a.overclock) || !r.readStr(a.translator) ||
                !r.readStr(a.renderer) || !r.readStr(a.notes) ||
                !r.readStr(a.dxvkConf) || !r.readStr(a.box64Conf) ||
                !r.readStr(a.registry))
                return false;
            e.autorun = std::move(a);
        }
        entries.push_back(std::move(e));
    }
    return r.verifyEof();
}

} // namespace

bool CatalogService::loadFileSnapshot(const std::string& path,
                                      const std::string& label,
                                      CatalogSnapshot& snapshot,
                                      std::string& error) const {
    struct stat st {};
    const bool haveStat = (stat(path.c_str(), &st) == 0 && st.st_size > 0);
    const bool useBinCache = (path == cachePath_ && haveStat);
    const std::string binPath = path + ".bin";
    if (useBinCache) {
        snapshot = {};
        if (loadCatalogBinaryCache(
                binPath, static_cast<uint64_t>(st.st_size),
                static_cast<int64_t>(st.st_mtime), snapshot.entries)) {
            buildIndex(snapshot);
            snapshot.sourceLabel = label;
            snapshot.snapshotEpochSec = st.st_mtime > 0
                ? static_cast<int64_t>(st.st_mtime)
                : static_cast<int64_t>(time(nullptr));
            log_msg("[catalog] loaded %zu entries from binary cache %s\n",
                    snapshot.entries.size(), binPath.c_str());
            return true;
        }
    }

    std::string data;
    if (!readFile(path, data, error))
        return false;
    snapshot = {};
    if (!parseJson(data, snapshot.entries, error))
        return false;
    if (useBinCache) {
        saveCatalogBinaryCache(binPath, static_cast<uint64_t>(st.st_size),
                               static_cast<int64_t>(st.st_mtime),
                               snapshot.entries);
    }
    buildIndex(snapshot);
    snapshot.sourceLabel = label;
    // Wall-clock only: now_sec() is monotonic (boot-relative), useless for
    // "was this snapshot taken today?" checks in the UI.
    snapshot.snapshotEpochSec =
        (haveStat && st.st_mtime > 0)
            ? static_cast<int64_t>(st.st_mtime)
            : static_cast<int64_t>(time(nullptr));
    log_msg("[catalog] prepared %zu entries from %s\n",
            snapshot.entries.size(),
            path.c_str());
    return true;
}

const std::vector<std::string>& catalogCollectionNames() {
    static const std::vector<std::string> names = {
        "top_100", "new_release", "action_adventure", "arcade", "horror",
        "metroidvania", "party_multiplayer", "platformers", "puzzles", "racing",
        "roguelike_roguelite", "rpg_jrpg", "shooters", "simulation_cozy",
        "sports", "strategy_tactics", "visual_novels"};
    return names;
}

bool parseCatalogCollection(const std::string& body,
                            std::vector<CatalogCollectionItem>& items) {
    items.clear();
    if (body.size() > 2 * 1024 * 1024) return false;
    auto json = nlohmann::json::parse(body, nullptr, false);
    if (!json.is_array() || json.size() > 20000) return false;
    for (const auto& row : json) {
        if (!row.is_object() || !row.contains("title_id") ||
            !row["title_id"].is_string()) continue;
        std::string id = lowerAscii(row["title_id"].get<std::string>());
        if (id.size() != 16 || id == "0000000000000000" ||
            !std::all_of(id.begin(), id.end(), [](unsigned char c) {
                return std::isxdigit(c);
            })) continue;
        CatalogCollectionItem item{id, std::nullopt};
        if (row.contains("metacritic") && row["metacritic"].is_number()) {
            double score = row["metacritic"].get<double>();
            if (score > 0 && score <= 100) item.metacritic = score;
        }
        items.push_back(std::move(item));
    }
    return true;
}

void joinCatalogCollection(std::vector<CatalogEntry>& entries,
                           const std::string& name,
                           const std::vector<CatalogCollectionItem>& items) {
    std::unordered_map<std::string, std::optional<double>> byId;
    for (const auto& item : items) {
        const auto inserted = byId.emplace(lowerAscii(item.titleId), item.metacritic);
        // Conflicting duplicate scores have no defensible winner.
        if (!inserted.second && inserted.first->second != item.metacritic)
            inserted.first->second.reset();
    }
    for (auto& entry : entries) {
        std::unordered_set<std::string> ids;
        if (!entry.titleId.empty()) ids.insert(lowerAscii(entry.titleId));
        for (const auto& title : entry.titles) ids.insert(lowerAscii(title.titleId));
        bool matched = false;
        for (const auto& id : ids) {
            const auto found = byId.find(id);
            if (found == byId.end()) continue;
            matched = true;
            // A score for one constituent must not rate an entire multi-game release.
            if (ids.size() == 1 && found->second && !entry.metacritic)
                entry.metacritic = found->second;
        }
        if (matched && std::find(entry.collections.begin(), entry.collections.end(),
                                name) == entry.collections.end())
            entry.collections.push_back(name);
    }
}

void CatalogService::attachCollections(std::vector<CatalogEntry>& entries,
                                       bool refresh,
                                       const std::atomic<bool>* cancelled,
                                       const std::string& sourceUrl) const {
    const std::string directory = catalogRoot_ + "/collections";
    if (refresh) makeDirectories(directory);
    for (const auto& name : catalogCollectionNames()) {
        if (cancellationRequested(cancelled)) return;
        const std::string path = directory + "/" + name + ".json";
        std::string body, error;
        std::vector<CatalogCollectionItem> items;
        bool loaded = false;
        if (refresh) {
            for (const auto& url : catalogAuxiliaryUrls(name + ".json", sourceUrl)) {
                if (cancellationRequested(cancelled)) return;
                body.clear();
                error.clear();
                if (httpFetcher_(url, body, error, url, cancelled, {}) &&
                    parseCatalogCollection(body, items)) {
                    if (cancellationRequested(cancelled)) return;
                    loaded = true;
                    writeAtomic(path, body, error, cancelled);
                    break;
                }
            }
            if (!loaded) {
                log_msg("[catalog] collection %s unavailable: %s\n", name.c_str(), error.c_str());
                // Avoid repeating connection timeouts for every file while offline,
                // but do not abort remaining collections on a single HTTP 4xx/5xx.
                if (!error.empty() && error.find("HTTP ") == std::string::npos)
                    refresh = false;
            }
        }
        if (!loaded) {
            if (!readFile(path, body, error) || !parseCatalogCollection(body, items))
                continue;
        }
        joinCatalogCollection(entries, name, items);
    }
}

bool CatalogService::prepareInitialSnapshot(CatalogSnapshot& snapshot,
                                            std::string& error) const {
    std::string cacheError;
    if (loadFileSnapshot(cachePath_, kCachedCatalogLabel, snapshot, cacheError)) {
        attachStats(snapshot.entries, false);
        attachCollections(snapshot.entries, false);
        return true;
    }
    if (!bundledPath_.empty() && access(bundledPath_.c_str(), R_OK) == 0) {
        if (loadFileSnapshot(bundledPath_, kBundledCatalogLabel, snapshot,
                             error)) {
            attachStats(snapshot.entries, false);
            attachCollections(snapshot.entries, false);
            return true;
        }
        if (!cacheError.empty())
            error = cacheError + " " + error;
        return false;
    }

    // A fresh public install intentionally has no bundled catalog. The UI
    // sees an empty list and starts the trusted live refresh in the background.
    snapshot = {};
    error.clear();
    return true;
}

bool CatalogService::load(std::string& error) {
    CatalogSnapshot snapshot;
    if (!prepareInitialSnapshot(snapshot, error))
        return false;
    auto nextEntries = std::make_shared<const std::vector<CatalogEntry>>(
        std::move(snapshot.entries));
    {
        std::lock_guard<std::mutex> lock(entriesMutex_);
        entries_ = std::move(nextEntries);
    }
    infoHashIndex_ = std::move(snapshot.infoHashIndex);
    sourceLabel_ = std::move(snapshot.sourceLabel);
    snapshotEpochSec_ = snapshot.snapshotEpochSec;
    ++generation_;
    return true;
}

bool CatalogService::isTrustedSource(const std::string& url,
                                     const std::string& sourceUrl) {
    const std::string file = catalogMirrorFile(sourceUrl);
    if (!file.empty()) {
        for (const char* base : {kCatalogCollectionBaseUrl, kCatalogGitLabBaseUrl,
                                kCatalogGitVerseBaseUrl})
            if (url == std::string(base) + file) return true;
        if (file == "catalog_diff.json" &&
            url == std::string(kCatalogJsDelivrCollectionBaseUrl) + file)
            return true;
        if (url == sourceUrl || url == langegenCatalogApiUrl(file) ||
            url == kCatalogMirrorManifestUrl)
            return true;
        const std::string prefix = kCatalogMirrorBaseUrl;
        const std::string suffix = "/" + file + ".zst";
        if (url.size() != prefix.size() + 64 + suffix.size() ||
            url.rfind(prefix, 0) != 0 ||
            url.compare(prefix.size() + 64, suffix.size(), suffix) != 0)
            return false;
        return std::all_of(url.begin() + prefix.size(),
                           url.begin() + prefix.size() + 64,
                           [](unsigned char c) {
                               return (c >= '0' && c <= '9') ||
                                      (c >= 'a' && c <= 'f');
                           });
    }
    if (sourceUrl == kAlternativeCatalogUrl ||
        sourceUrl == kDefaultCatalogManifestUrl) {
        // Hosts (with path prefixes) allowed to serve the built-in channel.
        // Only the pipensx-catalog repo; every network fetch is gated on
        // this so a redirect or MITM to another host is refused before
        // any parse. Asset-host redirects are checked separately in
        // isTrustedRedirect() because `releases/latest/download` leaves
        // the source directory.
        static const char* const kPrefixes[] = {
            "https://github.com/i3sey/pipensx-catalog/releases/",
            "https://raw.githubusercontent.com/i3sey/pipensx-catalog/",
        };
        for (const char* prefix : kPrefixes)
            if (url.rfind(prefix, 0) == 0)
                return true;
        return false;
    }
    const std::string prefix = catalogSourceTrustPrefix(sourceUrl);
    return !prefix.empty() && url.rfind(prefix, 0) == 0;
}

bool CatalogService::isTrustedRedirect(const std::string& url) {
    static const char* const kPrefixes[] = {
        "https://github.com/i3sey/pipensx-catalog/releases/",
        "https://raw.githubusercontent.com/i3sey/pipensx-catalog/",
        "https://release-assets.githubusercontent.com/",
        "https://objects.githubusercontent.com/",
    };
    for (const char* prefix : kPrefixes)
        if (url.rfind(prefix, 0) == 0)
            return true;
    return false;
}

std::string CatalogService::parseEtagHeader(const std::string& line) {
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

bool CatalogService::parseManifest(const std::string& body,
                                   CatalogManifest& manifest,
                                   std::string& error) {
    manifest = {};
    nlohmann::json root = nlohmann::json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Catalog manifest is not a JSON object.";
        return false;
    }
    if (!root.contains("schemaVersion") ||
        !root["schemaVersion"].is_number_unsigned() ||
        root["schemaVersion"].get<uint32_t>() != 2) {
        error = "Catalog manifest has an unsupported schema.";
        return false;
    }
    if (!root.contains("catalog") || !root["catalog"].is_object()) {
        error = "Catalog manifest catalog fields are invalid.";
        return false;
    }
    const nlohmann::json& catalog = root["catalog"];
    if (!catalog.contains("sha256") || !catalog["sha256"].is_string() ||
        !catalog.contains("bytes") || !catalog["bytes"].is_number_unsigned() ||
        !catalog.contains("entries") ||
        !catalog["entries"].is_number_unsigned()) {
        error = "Catalog manifest catalog fields are invalid.";
        return false;
    }
    std::string sha = catalog["sha256"].get<std::string>();
    std::transform(sha.begin(), sha.end(), sha.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    const size_t bytes = catalog["bytes"].get<size_t>();
    const size_t entries = catalog["entries"].get<size_t>();
    if (sha.size() != 64 ||
        !std::all_of(sha.begin(), sha.end(),
                      [](unsigned char c) { return std::isxdigit(c) != 0; }) ||
        bytes == 0 || bytes > kMaxCatalogBytes || entries == 0 ||
        entries > kMaxCatalogEntries) {
        error = "Catalog manifest catalog fields are invalid.";
        return false;
    }
    manifest.schemaVersion = 2;
    manifest.catalogSha256 = std::move(sha);
    manifest.catalogBytes = bytes;
    manifest.catalogEntries = entries;
    return true;
}

bool CatalogService::verifyCatalogBody(const std::string& body,
                                       const CatalogManifest& manifest,
                                       std::string& error) {
    if (body.size() != manifest.catalogBytes) {
        error = "Catalog size does not match the manifest.";
        return false;
    }
    uint8_t digest[32];
    sha256(body.data(), body.size(), digest);
    static const char digits[] = "0123456789abcdef";
    std::string hex(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        hex[i * 2] = digits[digest[i] >> 4];
        hex[i * 2 + 1] = digits[digest[i] & 15];
    }
    if (hex != manifest.catalogSha256) {
        error = "Catalog SHA-256 does not match the manifest.";
        return false;
    }
    return true;
}

bool CatalogService::applyDiff(const std::string& diffJson,
                              const std::string& langKey,
                              std::vector<CatalogEntry>& entries,
                              std::string& error,
                              const std::atomic<bool>* cancelled) {
    if (failIfCancelled(cancelled, error))
        return false;
    nlohmann::json root = nlohmann::json::parse(diffJson, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Catalog diff is not a valid JSON object.";
        return false;
    }
    if (root.value("version", 0) != 1) {
        error = "Unsupported catalog diff version.";
        return false;
    }

    std::unordered_set<uint32_t> deletedTopicIds;
    if (root.contains("deleted_topic_ids") && root["deleted_topic_ids"].is_array()) {
        for (const auto& item : root["deleted_topic_ids"]) {
            if (item.is_number_unsigned()) {
                deletedTopicIds.insert(item.get<uint32_t>());
            } else if (item.is_string()) {
                const std::string& s = item.get_ref<const std::string&>();
                if (!s.empty()) {
                    try {
                        deletedTopicIds.insert(static_cast<uint32_t>(std::stoul(s)));
                    } catch (...) {}
                }
            }
        }
    }

    if (!deletedTopicIds.empty()) {
        entries.erase(std::remove_if(entries.begin(), entries.end(),
            [&](const CatalogEntry& e) {
                return e.topicId != 0 && deletedTopicIds.count(e.topicId) != 0;
            }), entries.end());
    }

    if (root.contains("added_or_updated") && root["added_or_updated"].is_object()) {
        const auto& aou = root["added_or_updated"];
        std::string effectiveLang = langKey;
        if (!aou.contains(effectiveLang) && aou.contains("ru"))
            effectiveLang = "ru";
        else if (!aou.contains(effectiveLang) && aou.contains("en"))
            effectiveLang = "en";

        if (aou.contains(effectiveLang) && aou[effectiveLang].is_array()) {
            std::vector<CatalogEntry> newOrUpdated;
            std::string parseError;
            if (parseCatalogJsonArray(aou[effectiveLang], newOrUpdated, parseError, cancelled)) {
                std::unordered_map<std::string, size_t> byHash;
                std::unordered_map<uint32_t, size_t> byTopic;
                byHash.reserve(entries.size());
                for (size_t i = 0; i < entries.size(); ++i) {
                    byHash.emplace(lowerAscii(entries[i].infoHash), i);
                    if (entries[i].topicId != 0)
                        byTopic.emplace(entries[i].topicId, i);
                }
                for (auto& item : newOrUpdated) {
                    const std::string h = lowerAscii(item.infoHash);
                    auto itHash = byHash.find(h);
                    if (itHash != byHash.end()) {
                        entries[itHash->second] = std::move(item);
                        continue;
                    }
                    if (item.topicId != 0) {
                        auto itTopic = byTopic.find(item.topicId);
                        if (itTopic != byTopic.end()) {
                            entries[itTopic->second] = std::move(item);
                            continue;
                        }
                    }
                    byHash.emplace(h, entries.size());
                    if (item.topicId != 0)
                        byTopic.emplace(item.topicId, entries.size());
                    entries.push_back(std::move(item));
                }
            }
        }
    }

    std::stable_sort(entries.begin(), entries.end(),
                     [](const CatalogEntry& left, const CatalogEntry& right) {
                         if (left.publishedAt != right.publishedAt)
                             return left.publishedAt > right.publishedAt;
                         if (left.topicId != right.topicId)
                             return left.topicId > right.topicId;
                         return false;
                     });

    return true;
}

bool CatalogService::patchCatalogJsonDiff(const std::string& cachedJson,
                                          const std::string& diffJson,
                                          const std::string& langKey,
                                          std::string& patchedJson) {
    nlohmann::json root = nlohmann::json::parse(cachedJson, nullptr, false);
    if (root.is_discarded() || !root.is_array())
        return false;
    nlohmann::json diff = nlohmann::json::parse(diffJson, nullptr, false);
    if (diff.is_discarded() || !diff.is_object())
        return false;
    patchCatalogJsonArrayInPlace(root, diff, langKey);
    diff = nlohmann::json();
    patchedJson = root.dump();
    return true;
}

bool CatalogService::fetchResource(
    const std::string& sourceUrl, std::string& body, std::string& error,
    const std::atomic<bool>* cancelled, const ProgressCallback& progress,
    const std::function<bool(const std::string&, std::string&)>& validate,
    bool allowMirror, std::string* fetchedFrom) {
    const std::string file = catalogMirrorFile(sourceUrl);
    std::vector<std::string> urls{sourceUrl};
    if (!file.empty() && allowMirror) {
        for (const char* base : {kCatalogGitLabBaseUrl, kCatalogGitVerseBaseUrl,
                                kCatalogCollectionBaseUrl}) {
            const std::string candidate = std::string(base) + file;
            if (candidate != sourceUrl) urls.push_back(candidate);
        }
    }
    if (!file.empty())
        urls.push_back(langegenCatalogApiUrl(file));
    std::string failures;
    for (const std::string& url : urls) {
        if (failIfCancelled(cancelled, error))
            return false;
        body.clear();
        if (progress)
            progress(-1.0f);
        if (httpFetcher_(url, body, error, sourceUrl, cancelled, progress)) {
            if (failIfCancelled(cancelled, error))
                return false;
            if (progress)
                progress(1.0f);
            if (validate(body, error)) {
                if (failIfCancelled(cancelled, error))
                    return false;
                error.clear();
                if (fetchedFrom) *fetchedFrom = url;
                return true;
            }
        }
        if (failIfCancelled(cancelled, error))
            return false;
        if (!failures.empty())
            failures += " ";
        failures += error;
        log_msg("[catalog] fetch failed: %s: %s\n", url.c_str(), error.c_str());
    }
    if (!file.empty() && allowMirror) {
        if (progress)
            progress(-1.0f);
        std::string manifestBody;
        bool ok = httpFetcher_(kCatalogMirrorManifestUrl, manifestBody, error,
                               sourceUrl, cancelled, {});
        if (failIfCancelled(cancelled, error))
            return false;
        if (ok) {
            const auto manifest = manifestBody.size() <= kMaxManifestBytes
                ? nlohmann::json::parse(manifestBody, nullptr, false)
                : nlohmann::json();
            const bool valid = manifest.is_object() &&
                manifest.contains("schemaVersion") &&
                manifest["schemaVersion"] == 1 &&
                manifest.contains("files") && manifest["files"].is_object() &&
                manifest["files"].contains(file) &&
                manifest["files"][file].is_object();
            CatalogManifest expected;
            if (valid) {
                const auto& entry = manifest["files"][file];
                if (entry.contains("sha256") && entry["sha256"].is_string() &&
                    entry.contains("bytes") && entry["bytes"].is_number_unsigned()) {
                    expected.catalogSha256 = entry["sha256"].get<std::string>();
                    const uint64_t bytes = entry["bytes"].get<uint64_t>();
                    if (bytes > 0 && bytes <= kMaxCatalogBytes)
                        expected.catalogBytes = static_cast<size_t>(bytes);
                }
            }
            const std::string url = std::string(kCatalogMirrorBaseUrl) +
                expected.catalogSha256 + "/" + file + ".zst";
            if (expected.catalogBytes == 0 || !isTrustedSource(url, sourceUrl)) {
                error = "Catalog mirror manifest is invalid.";
            } else {
                body.clear();
                if (progress)
                    progress(-1.0f);
                if (httpFetcher_(url, body, error, sourceUrl, cancelled, progress) &&
                    !failIfCancelled(cancelled, error)) {
                    if (progress)
                        progress(1.0f);
                    if (decompressZstd(body, kMaxCatalogBytes, error) &&
                        verifyCatalogBody(body, expected, error) && validate(body, error)) {
                        if (failIfCancelled(cancelled, error))
                            return false;
                        log_msg("[catalog] using GitLab mirror: %s\n", file.c_str());
                        error.clear();
                        if (fetchedFrom) *fetchedFrom = url;
                        return true;
                    }
                }
            }
        }
        if (failIfCancelled(cancelled, error))
            return false;
        failures += " GitLab mirror: " + error;
    }
    body.clear();
    error = !file.empty() && allowMirror
        ? "All catalog mirrors failed. " + failures : std::move(failures);
    return false;
}

bool CatalogService::importJson(const std::string& body, CatalogSnapshot& snapshot,
                                std::string& error) {
    snapshot = {};
    if (body.size() > kMaxCatalogBytes) {
        error = "Catalog exceeds 48 MiB.";
        return false;
    }
    if (!parseJson(body, snapshot.entries, error) || snapshot.entries.empty()) {
        if (error.empty()) error = "Catalog is empty.";
        return false;
    }
    attachStats(snapshot.entries, false);
    attachCollections(snapshot.entries, false);
    buildIndex(snapshot);
    if (!writeAtomic(cachePath_, body, error, nullptr)) return false;
    unlink(manifestPath_.c_str());
    unlink((cachePath_ + ".sync").c_str());
    return true;
}

bool CatalogService::fetchLatest(std::vector<CatalogEntry>& parsed,
                                 std::string& error,
                                 const std::string& sourceUrl,
                                 const std::atomic<bool>* cancelled,
                                 ProgressCallback progress) {
    if (!fetchCatalog(parsed, error, sourceUrl, cancelled, progress))
        return false;
    attachStats(parsed, true, cancelled, sourceUrl);
    if (failIfCancelled(cancelled, error)) {
        parsed.clear();
        return false;
    }
    return true;
}

void CatalogService::attachStats(std::vector<CatalogEntry>& entries,
                                bool refresh,
                                const std::atomic<bool>* cancelled,
                                const std::string& sourceUrl) const {
    if (entries.empty() || cancellationRequested(cancelled)) return;
    const std::string path = catalogRoot_ + "/switch_games_stats.json";
    constexpr size_t maxStatsBytes = 8 * 1024 * 1024;
    auto parse = [&](const std::string& body) {
        if (body.empty() || body.size() > maxStatsBytes)
            return nlohmann::json();
        auto value = nlohmann::json::parse(body, nullptr, false);
        return value.is_object() && value.size() <= kMaxCatalogEntries
            ? value : nlohmann::json();
    };
    std::string body, error;
    nlohmann::json stats;
    if (refresh) for (const auto& url : catalogAuxiliaryUrls("switch_games_stats.json", sourceUrl)) {
        if (cancellationRequested(cancelled)) return;
        body.clear();
        error.clear();
        if (!httpFetcher_(url, body, error, url, cancelled, {})) continue;
        stats = parse(body);
        if (stats.is_object() && !stats.empty()) {
            writeAtomic(path, body, error, cancelled);
            break;
        }
    }
    if (cancellationRequested(cancelled)) return;
    if (!stats.is_object() || stats.empty()) {
        if (!readFile(path, body, error)) return;
        stats = parse(body);
    }
    if (!stats.is_object()) return;
    for (auto& entry : entries) {
        if (cancellationRequested(cancelled)) return;
        if (!entry.topicId) continue;
        const auto it = stats.find(std::to_string(entry.topicId));
        if (it == stats.end() || !it->is_object()) continue;
        const auto seeds = it->find("seeds");
        const auto leeches = it->find("leeches");
        if (seeds == it->end() || leeches == it->end() ||
            !seeds->is_number_unsigned() || !leeches->is_number_unsigned())
            continue;
        const uint64_t seedCount = seeds->get<uint64_t>();
        const uint64_t leechCount = leeches->get<uint64_t>();
        if (seedCount > UINT32_MAX || leechCount > UINT32_MAX - seedCount)
            continue;
        entry.peerCount = static_cast<uint32_t>(seedCount + leechCount);
        entry.hasPeerCount = true;
    }
}

bool CatalogService::fetchCatalog(std::vector<CatalogEntry>& parsed,
                                 std::string& error,
                                 const std::string& sourceUrl,
                                 const std::atomic<bool>* cancelled,
                                 ProgressCallback progress) {
    // Network fetch + parse + cache write only, so it never touches entries_.
    // The cached catalogue in memory survives a failure — the caller keeps
    // showing it on error.
    parsed.clear();
    if (failIfCancelled(cancelled, error))
        return false;
    if (!isTrustedSource(sourceUrl, sourceUrl)) {
        error = "Catalog URL is not on the trusted host list.";
        return false;
    }
    if (sourceUrl == kAlternativeCatalogUrl ||
        sourceUrl == kDefaultCatalogManifestUrl)
        return fetchDefaultChannel(parsed, error, cancelled, progress);

    const std::string metadataPath = cachePath_ + ".sync";
    const int64_t fetchStartedAt = static_cast<int64_t>(time(nullptr));
    if (!langegenCatalogFile(sourceUrl).empty()) {
        std::string langKey = "ru";
        if (sourceUrl.find("EN_catalog") != std::string::npos) langKey = "en";
        else if (sourceUrl.find("ES_catalog") != std::string::npos) langKey = "es";
        else if (sourceUrl.find("FR_catalog") != std::string::npos) langKey = "fr";
        else if (sourceUrl.find("DE_catalog") != std::string::npos) langKey = "de";
        else if (sourceUrl.find("IT_catalog") != std::string::npos) langKey = "it";
        else if (sourceUrl.find("PT_BR_catalog") != std::string::npos) langKey = "pt_br";
        else if (sourceUrl.find("ZH_Hans_catalog") != std::string::npos) langKey = "zh_hans";

        std::string metadataBody, cacheError, expectedSha256;
        int64_t syncedAt = 0;
        bool metadataValid = false;
        if (readFile(metadataPath, metadataBody, cacheError)) {
            const auto metadata = nlohmann::json::parse(metadataBody, nullptr, false);
            std::string().swap(metadataBody);
            if (metadata.is_object() &&
                metadata.contains("source") && metadata["source"] == sourceUrl &&
                metadata.contains("language") && metadata["language"] == langKey &&
                metadata.contains("sha256") && metadata["sha256"].is_string() &&
                positiveInteger(metadata, "synced_at", syncedAt) &&
                syncedAt <= fetchStartedAt) {
                expectedSha256 = metadata["sha256"].get<std::string>();
                metadataValid = !expectedSha256.empty();
            }
        }
        std::string cachedBody;
        if (metadataValid &&
            readFile(cachePath_, cachedBody, cacheError) &&
            cacheDigest(cachedBody) == expectedSha256) {
            std::string diffBody, diffError;
            int64_t generatedAt = 0;
            if (fetchResource(kCatalogDiffUrl, diffBody, diffError, cancelled, progress,
                    [&](const std::string& body, std::string& validationError) {
                        if (compatibleDiff(body, langKey, syncedAt, fetchStartedAt, generatedAt))
                            return true;
                        validationError = "Catalog diff is invalid or outside the cache window.";
                        return false;
                    }, false)) {
                // Parse cached JSON once and release raw buffers immediately so
                // raw JSON, DOM, and extracted entries never stack together.
                nlohmann::json root = nlohmann::json::parse(cachedBody, nullptr, false);
                std::string().swap(cachedBody);
                nlohmann::json diff = nlohmann::json::parse(diffBody, nullptr, false);
                std::string().swap(diffBody);
                if (!failIfCancelled(cancelled, error) &&
                    !root.is_discarded() && root.is_array() &&
                    !diff.is_discarded() && diff.is_object()) {
                    patchCatalogJsonArrayInPlace(root, diff, langKey);
                    diff = nlohmann::json();
                    std::vector<CatalogEntry> patchedEntries;
                    std::string patchedSha256;
                    if (parseCatalogJsonArray(root, patchedEntries, diffError, cancelled) &&
                        !patchedEntries.empty() &&
                        writeJsonArrayAtomic(cachePath_, root, patchedSha256, error, cancelled)) {
                        root = nlohmann::json();
                        const nlohmann::json metadataOut = {{"source", sourceUrl},
                            {"language", langKey}, {"synced_at", generatedAt},
                            {"sha256", patchedSha256}};
                        std::string metadataError;
                        writeAtomic(metadataPath, metadataOut.dump(), metadataError, cancelled);
                        parsed = std::move(patchedEntries);
                        return true;
                    }
                }
                if (failIfCancelled(cancelled, error)) return false;
            }
        }
        std::string().swap(cachedBody);
    }

    std::string catalogBody, fetchedFrom;
    if (!fetchResource(sourceUrl, catalogBody, error, cancelled, progress,
            [&](const std::string& body, std::string& parseError) {
                if (!parseJson(body, parsed, parseError, cancelled)) return false;
                if (parsed.empty()) {
                    parseError = "Catalog is empty.";
                    return false;
                }
                return true;
            }, true, &fetchedFrom)) {
        parsed.clear();
        return false;
    }
    if (failIfCancelled(cancelled, error)) {
        parsed.clear();
        return false;
    }
    unlink(metadataPath.c_str());
    if (!writeAtomic(cachePath_, catalogBody, error, cancelled))
        return false;
    if (!langegenCatalogFile(sourceUrl).empty() && fetchStartedAt > 0 &&
        fetchedFrom.rfind(kCatalogGitLabBaseUrl, 0) != 0 &&
        fetchedFrom.rfind(kCatalogGitVerseBaseUrl, 0) != 0) {
        std::string language = "ru";
        const std::string file = langegenCatalogFile(sourceUrl);
        if (file == "EN_catalog.json") language = "en";
        else if (file == "ES_catalog.json") language = "es";
        else if (file == "FR_catalog.json") language = "fr";
        else if (file == "DE_catalog.json") language = "de";
        else if (file == "IT_catalog.json") language = "it";
        else if (file == "PT_BR_catalog.json") language = "pt_br";
        else if (file == "ZH_Hans_catalog.json") language = "zh_hans";
        const nlohmann::json metadata = {{"source", sourceUrl}, {"language", language},
            {"synced_at", fetchStartedAt}, {"sha256", cacheDigest(catalogBody)}};
        std::string metadataError;
        writeAtomic(metadataPath, metadata.dump(), metadataError, cancelled);
    }
    if (failIfCancelled(cancelled, error)) {
        parsed.clear();
        return false;
    }
    return true;
}

// Built-in release channel: fetch the tiny manifest first; skip the ~20 MB
// catalog download entirely when the cached SHA-256 already matches.
// Downloaded bytes are verified (size + SHA-256 + entry count) before adopt,
// so a broken or substituted file never reaches the cache.
bool CatalogService::fetchDefaultChannel(
    std::vector<CatalogEntry>& parsed, std::string& error,
    const std::atomic<bool>* cancelled,
    const ProgressCallback& progress) {
    parsed.clear();
    const std::string manifestEtagPath = manifestPath_ + ".etag";
    auto loadVerifiedCache = [&](const CatalogManifest& manifest,
                                 std::string& cacheError) -> bool {
        std::string cachedBody;
        if (!readFile(cachePath_, cachedBody, cacheError) ||
            !verifyCatalogBody(cachedBody, manifest, cacheError) ||
            !parseJson(cachedBody, parsed, cacheError, cancelled)) {
            parsed.clear();
            return false;
        }
        if (parsed.size() != manifest.catalogEntries) {
            cacheError = "Cached catalog entry count does not match the manifest.";
            parsed.clear();
            return false;
        }
        return true;
    };

    std::string cachedManifestBody;
    std::string cachedManifestErr;
    CatalogManifest cachedManifest;
    const bool haveLocalManifest =
        readFile(manifestPath_, cachedManifestBody, cachedManifestErr) &&
        parseManifest(cachedManifestBody, cachedManifest, cachedManifestErr);
    const std::string ifNoneMatch =
        haveLocalManifest ? readEtagSidecar(manifestEtagPath) : std::string();

    std::string manifestBody;
    std::string responseEtag;
    bool notModified = false;
    if (!httpGetWithEtag(kDefaultCatalogManifestUrl, manifestBody, error,
                         kDefaultCatalogManifestUrl, cancelled, {},
                         ifNoneMatch, &responseEtag, &notModified))
        return false;
    if (notModified) {
        std::string cacheError;
        if (haveLocalManifest && loadVerifiedCache(cachedManifest, cacheError)) {
            unlink((cachePath_ + ".sync").c_str());
            log_msg("[catalog] manifest unchanged (HTTP 304), "
                    "catalog kept from cache\n");
            error.clear();
            return true;
        }
        log_msg("[catalog] HTTP 304 cache unusable (%s), retrying without ETag\n",
                cacheError.c_str());
        unlink(manifestEtagPath.c_str());
        manifestBody.clear();
        responseEtag.clear();
        notModified = false;
        if (!httpGetWithEtag(kDefaultCatalogManifestUrl, manifestBody, error,
                             kDefaultCatalogManifestUrl, cancelled, {},
                             {}, &responseEtag, &notModified))
            return false;
    }
    if (manifestBody.empty() || manifestBody.size() > kMaxManifestBytes) {
        error = "Catalog manifest is empty or too large.";
        return false;
    }
    CatalogManifest manifest;
    if (!parseManifest(manifestBody, manifest, error))
        return false;
    if (failIfCancelled(cancelled, error))
        return false;
    {
        // Manifest-delta: the catalog is immutable per SHA-256, so a cache
        // hit means the bytes on disk are exactly the release bytes.
        std::string cachedManifestBody;
        std::string manifestError;
        CatalogManifest cachedManifest;
        if (readFile(manifestPath_, cachedManifestBody, manifestError) &&
            parseManifest(cachedManifestBody, cachedManifest, manifestError) &&
            cachedManifest.catalogSha256 == manifest.catalogSha256) {
            std::string cachedBody;
            std::string cacheError;
            if (readFile(cachePath_, cachedBody, cacheError) &&
                verifyCatalogBody(cachedBody, manifest, cacheError) &&
                parseJson(cachedBody, parsed, cacheError, cancelled)) {
                if (parsed.size() != manifest.catalogEntries) {
                    error = "Cached catalog entry count does not match the "
                            "manifest.";
                    parsed.clear();
                    return false;
                }
                unlink((cachePath_ + ".sync").c_str());
                log_msg("[catalog] manifest unchanged (%s), "
                        "catalog kept from cache\n",
                        manifest.catalogSha256.substr(0, 12).c_str());
                return true;
            }
            log_msg("[catalog] cached catalog unusable (%s), "
                    "downloading release\n",
                    cacheError.c_str());
        }
    }
    std::string catalogBody;
    if (!httpGet(kAlternativeCatalogUrl, catalogBody, error,
                 kAlternativeCatalogUrl, cancelled, progress))
        return false;
    if (!verifyCatalogBody(catalogBody, manifest, error))
        return false;
    if (!parseJson(catalogBody, parsed, error, cancelled))
        return false;
    if (parsed.size() != manifest.catalogEntries) {
        error = "Catalog entry count does not match the manifest.";
        parsed.clear();
        return false;
    }
    if (failIfCancelled(cancelled, error)) {
        parsed.clear();
        return false;
    }
    unlink((cachePath_ + ".sync").c_str());
    if (!writeAtomic(cachePath_, catalogBody, error, cancelled))
        return false;
    if (!writeAtomic(manifestPath_, manifestBody, error, cancelled))
        return false;
    if (!responseEtag.empty()) {
        std::string etagError;
        writeAtomic(manifestEtagPath, responseEtag + "\n", etagError, cancelled);
    } else {
        unlink(manifestEtagPath.c_str());
    }
    if (failIfCancelled(cancelled, error)) {
        parsed.clear();
        return false;
    }
    return true;
}

bool CatalogService::fetchLatest(CatalogSnapshot& snapshot,
                                 std::string& error,
                                 const std::string& sourceUrl,
                                 const std::atomic<bool>* cancelled,
                                 ProgressCallback progress) try {
    snapshot = {};
    if (!fetchLatest(snapshot.entries, error, sourceUrl, cancelled, progress))
        return false;
    if (failIfCancelled(cancelled, error)) {
        snapshot = {};
        return false;
    }
    attachCollections(snapshot.entries, true, cancelled, sourceUrl);
    buildIndex(snapshot);
    if (failIfCancelled(cancelled, error)) {
        snapshot = {};
        return false;
    }
    return true;
} catch (const std::bad_alloc&) {
    snapshot = {};
    error = "Not enough memory to refresh catalog (open full pipensx from HOME).";
    log_msg("[catalog] fetchLatest aborted: std::bad_alloc\n");
    return false;
} catch (const std::exception& e) {
    snapshot = {};
    error = e.what();
    log_msg("[catalog] fetchLatest exception: %s\n", e.what());
    return false;
}

bool CatalogService::snapshotFromCache() const {
    return sourceLabel_ == kCachedCatalogLabel;
}

namespace {

std::string normalizeCatalogTitleKey(const std::string& raw) {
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
            cleaned.push_back(std::isalnum(c)
                                  ? static_cast<char>(std::tolower(c))
                                  : ' ');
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

std::string upperTitleIdKey(std::string tid) {
    for (char& c : tid)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return tid;
}

}  // namespace

const CatalogEntry* CatalogService::findByInfoHash(
    const std::string& infoHash) const {
    const auto found = infoHashIndex_.find(lowerAscii(infoHash));
    return found == infoHashIndex_.end()
        ? nullptr
        : &(*entries_)[found->second];
}

const CatalogEntry* CatalogService::findPosterByTitleId(
    const std::string& titleId) const {
    if (titleId.empty())
        return nullptr;
    std::string key = upperTitleIdKey(titleId);
    auto found = titleIdPosterIndex_.find(key);
    if (found != titleIdPosterIndex_.end())
        return &(*entries_)[found->second];
    if (key.size() == 16) {
        key[13] = '0';
        key[14] = '0';
        key[15] = '0';
        found = titleIdPosterIndex_.find(key);
        if (found != titleIdPosterIndex_.end())
            return &(*entries_)[found->second];
    }
    return nullptr;
}

const CatalogEntry* CatalogService::findPosterByTitle(
    const std::string& title) const {
    const std::string key = normalizeCatalogTitleKey(title);
    if (key.empty())
        return nullptr;
    const auto found = namePosterIndex_.find(key);
    return found == namePosterIndex_.end()
        ? nullptr
        : &(*entries_)[found->second];
}

void CatalogService::buildIndex(CatalogSnapshot& snapshot) {
    const auto& entries = snapshot.entries;
    snapshot.infoHashIndex.clear();
    snapshot.infoHashIndex.reserve(entries.size());
    snapshot.titleIdPosterIndex.clear();
    snapshot.titleIdPosterIndex.reserve(entries.size());
    snapshot.namePosterIndex.clear();
    snapshot.namePosterIndex.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const CatalogEntry& e = entries[i];
        snapshot.infoHashIndex.emplace(lowerAscii(e.infoHash), i);
        if (e.posterUrl.empty())
            continue;
        for (const CatalogTitle& t : e.titles) {
            if (t.titleId.empty())
                continue;
            std::string tid = upperTitleIdKey(t.titleId);
            auto it = snapshot.titleIdPosterIndex.find(tid);
            if (it == snapshot.titleIdPosterIndex.end() ||
                e.peerCount > entries[it->second].peerCount) {
                snapshot.titleIdPosterIndex[tid] = i;
            }
            if (tid.size() == 16) {
                tid[13] = '0';
                tid[14] = '0';
                tid[15] = '0';
                auto bit = snapshot.titleIdPosterIndex.find(tid);
                if (bit == snapshot.titleIdPosterIndex.end() ||
                    e.peerCount > entries[bit->second].peerCount) {
                    snapshot.titleIdPosterIndex[tid] = i;
                }
            }
        }
        const std::string norm = normalizeCatalogTitleKey(e.title);
        if (!norm.empty()) {
            auto nit = snapshot.namePosterIndex.find(norm);
            if (nit == snapshot.namePosterIndex.end() ||
                e.peerCount > entries[nit->second].peerCount) {
                snapshot.namePosterIndex[norm] = i;
            }
        }
    }
}

RetiredCatalogSnapshot CatalogService::adopt(
    std::vector<CatalogEntry> parsed, const std::string& sourceUrl) {
    CatalogSnapshot snapshot;
    snapshot.entries = std::move(parsed);
    buildIndex(snapshot);
    return adopt(std::move(snapshot), sourceUrl);
}

RetiredCatalogSnapshot CatalogService::adopt(
    CatalogSnapshot snapshot, const std::string& sourceUrl) {
    // UI thread only: entries() is read unsynchronised by the render thread, so
    // this swap must never happen on the fetch worker (data race → UAF).
    // Observers holding the previous shared snapshot keep it alive until they
    // pick up the new one.
    RetiredCatalogSnapshot retired;
    auto nextEntries = std::make_shared<const std::vector<CatalogEntry>>(
        std::move(snapshot.entries));
    {
        std::lock_guard<std::mutex> lock(entriesMutex_);
        retired.entries = std::move(entries_);
        entries_ = std::move(nextEntries);
    }
    retired.infoHashIndex = std::move(infoHashIndex_);
    retired.titleIdPosterIndex = std::move(titleIdPosterIndex_);
    retired.namePosterIndex = std::move(namePosterIndex_);
    infoHashIndex_ = std::move(snapshot.infoHashIndex);
    titleIdPosterIndex_ = std::move(snapshot.titleIdPosterIndex);
    namePosterIndex_ = std::move(snapshot.namePosterIndex);
    ++generation_;
    sourceLabel_ = snapshot.sourceLabel.empty()
        ? catalogSourceLabel(sourceUrl.empty() ? kDefaultCatalogUrl
                                               : sourceUrl)
        : std::move(snapshot.sourceLabel);
    snapshotEpochSec_ = snapshot.snapshotEpochSec > 0
        ? snapshot.snapshotEpochSec
        : static_cast<int64_t>(time(nullptr));
    log_msg("[catalog] refreshed %zu entries from %s\n", entries_->size(),
            sourceLabel_.c_str());
    if (onAdopt_)
        onAdopt_(entries_);
    return retired;
}

} // namespace pipensx
