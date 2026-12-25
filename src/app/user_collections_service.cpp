#include "user_collections_service.hpp"

#include "catalog_urls.hpp"
#include "curl_https.hpp"

extern "C" {
#include "../core/util.h"
}

#include <borealis/extern/nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <curl/curl.h>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace pipensx {
namespace {

using Json = nlohmann::json;

constexpr int kSchemaVersion = 1;
constexpr size_t kMaxIndexBytes = 4 * 1024 * 1024;
constexpr size_t kMaxSingleCollectionBytes = 64 * 1024;
constexpr long kHttpTimeoutSec = 15L;
constexpr long kHttpConnectTimeoutSec = 8L;

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return value;
}

std::string trimAsciiSpace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() &&
           (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
        ++start;
    size_t end = s.size();
    while (end > start &&
           (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
        --end;
    return s.substr(start, end - start);
}

std::string trimTrailingSlash(std::string url) {
    while (!url.empty() && url.back() == '/')
        url.pop_back();
    return url;
}

std::string bytesToHexLower(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[data[i] >> 4];
        out[i * 2 + 1] = kHex[data[i] & 0x0fu];
    }
    return out;
}

bool validUtf8CodePointCount(const std::string& s, size_t minCp, size_t maxCp,
                             bool allowNewline) {
    size_t cp = 0;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            if (c == 0x7f || (c < 0x20 && !(allowNewline && c == '\n')))
                return false;
            ++i;
        } else if ((c & 0xe0) == 0xc0) {
            if (i + 1 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xc0) != 0x80) return false;
            i += 2;
        } else if ((c & 0xf0) == 0xe0) {
            if (i + 2 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xc0) != 0x80 ||
                (static_cast<unsigned char>(s[i + 2]) & 0xc0) != 0x80)
                return false;
            i += 3;
        } else if ((c & 0xf8) == 0xf0) {
            if (i + 3 >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + 1]) & 0xc0) != 0x80 ||
                (static_cast<unsigned char>(s[i + 2]) & 0xc0) != 0x80 ||
                (static_cast<unsigned char>(s[i + 3]) & 0xc0) != 0x80)
                return false;
            i += 4;
        } else {
            return false;
        }
        ++cp;
    }
    return cp >= minCp && cp <= maxCp;
}

bool isForbiddenExtBoundary(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '/' || c == '\\' || c == '?' || c == '#' ||
           c == '.' || c == ',' || c == ';' || c == ':' ||
           c == '!' || c == ')' || c == '}' || c == ']' ||
           c == '"' || c == '\'';
}

bool makeDirectories(const std::string& path) {
    if (path.empty())
        return false;
    std::string current;
    size_t start = 0;
    if (path.rfind("sdmc:/", 0) == 0) {
        current = "sdmc:";
        start = 5;
    }
    for (size_t i = start; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/')
            continue;
        current = path.substr(0, i);
        if (current.empty() || current == "sdmc:")
            continue;
        if (mkdir(current.c_str(), 0755) != 0 && errno != EEXIST)
            return false;
    }
    return true;
}

bool atomicWriteFile(const std::string& path, const std::string& content,
                     const std::string& label, std::string& error) {
    const size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0)
        makeDirectories(path.substr(0, slash));

    const std::string temporary = path + ".tmp";
    {
        FILE* fp = std::fopen(temporary.c_str(), "wb");
        if (!fp) {
            error = "Unable to create " + label + " file.";
            return false;
        }
        const bool writeOk =
            content.empty() ||
            std::fwrite(content.data(), 1, content.size(), fp) == content.size();
        const bool flushOk = writeOk && (std::fflush(fp) == 0);
        if (flushOk) {
            const int fd = fileno(fp);
            if (fd >= 0) {
                (void)fsync(fd);
            }
        }
        const bool closeOk = (std::fclose(fp) == 0);
        if (!flushOk || !closeOk) {
            unlink(temporary.c_str());
            error = "Unable to write " + label + " file.";
            return false;
        }
    }
    if (rename(temporary.c_str(), path.c_str()) == 0)
        return true;

    const int renameError = errno;
    if ((unlink(path.c_str()) == 0 || errno == ENOENT) &&
        rename(temporary.c_str(), path.c_str()) == 0) {
        return true;
    }
    const int finalError = errno;
    unlink(temporary.c_str());
    error = "Unable to replace " + label + " file: " +
            std::strerror(finalError ? finalError : renameError);
    return false;
}

bool readFileText(const std::string& path, std::string& out, bool& missing,
                  size_t maxBytes, std::string& error) {
    out.clear();
    missing = false;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (errno == ENOENT) {
            missing = true;
            return true;
        }
        error = std::string("Unable to open file: ") + std::strerror(errno);
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        error = "Unable to read file.";
        return false;
    }
    out = buffer.str();
    if (out.size() > maxBytes) {
        out.clear();
        error = "File exceeds maximum allowed size.";
        return false;
    }
    return true;
}

std::string slugifyTitle(const std::string& title) {
    std::string out;
    bool prevDash = false;
    for (unsigned char c : title) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out.push_back(static_cast<char>(c));
            prevDash = false;
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
            prevDash = false;
        } else if (!out.empty() && !prevDash) {
            out.push_back('-');
            prevDash = true;
        }
        if (out.size() >= 50)
            break;
    }
    while (!out.empty() && out.back() == '-')
        out.pop_back();
    if (out.size() < 3)
        return "col";
    return out;
}

bool normalizeTitleIdList(const std::vector<std::string>& rawIds,
                          bool requireNonEmpty,
                          std::vector<std::string>& outIds,
                          std::string& outError) {
    outIds.clear();
    std::unordered_set<std::string> seen;
    for (const std::string& raw : rawIds) {
        const std::string norm = UserCollectionsService::normalizeTitleId(raw);
        if (norm.empty()) {
            outError = "Invalid Title ID (expected 16 hex characters).";
            return false;
        }
        if (seen.insert(norm).second)
            outIds.push_back(norm);
    }
    if (outIds.size() > UserCollectionsService::kMaxTitleIds) {
        outError = "Collection cannot contain more than 150 Title IDs.";
        return false;
    }
    if (requireNonEmpty && outIds.empty()) {
        outError = "Collection must contain at least 1 Title ID.";
        return false;
    }
    return true;
}

Json notesToJson(const std::unordered_map<std::string, std::string>& notes,
                 const std::vector<std::string>& titleIds) {
    Json out = Json::object();
    if (notes.empty() || titleIds.empty())
        return out;
    std::unordered_set<std::string> allowed(titleIds.begin(), titleIds.end());
    for (const auto& kv : notes) {
        if (kv.second.empty() || allowed.count(kv.first) == 0)
            continue;
        out[kv.first] = kv.second;
    }
    return out;
}

void pruneNotesToTitleIds(std::unordered_map<std::string, std::string>& notes,
                          const std::vector<std::string>& titleIds) {
    if (notes.empty())
        return;
    std::unordered_set<std::string> allowed(titleIds.begin(), titleIds.end());
    for (auto it = notes.begin(); it != notes.end(); ) {
        if (it->second.empty() || allowed.count(it->first) == 0)
            it = notes.erase(it);
        else
            ++it;
    }
}

bool normalizeNotesMap(
    const std::unordered_map<std::string, std::string>& rawNotes,
    const std::vector<std::string>& titleIds,
    std::unordered_map<std::string, std::string>& outNotes,
    std::string& outError) {
    outNotes.clear();
    if (rawNotes.empty())
        return true;
    std::unordered_set<std::string> allowed(titleIds.begin(), titleIds.end());
    for (const auto& kv : rawNotes) {
        const std::string normKey = UserCollectionsService::normalizeTitleId(kv.first);
        if (normKey.empty()) {
            outError = "Invalid Title ID in notes (expected 16 hex characters).";
            return false;
        }
        if (allowed.count(normKey) == 0)
            continue;
        const std::string cleanVal = trimAsciiSpace(kv.second);
        if (cleanVal.empty())
            continue;
        if (!UserCollectionsService::isValidNote(cleanVal, outError))
            return false;
        outNotes[normKey] = cleanVal;
    }
    return true;
}

std::unordered_map<std::string, std::string> parseNotesObjectLenient(
    const Json& obj,
    const std::unordered_set<std::string>& allowedTids) {
    std::unordered_map<std::string, std::string> out;
    if (!obj.contains("notes") || !obj["notes"].is_object() || allowedTids.empty())
        return out;
    for (auto it = obj["notes"].begin(); it != obj["notes"].end(); ++it) {
        if (!it.value().is_string())
            continue;
        const std::string normKey = UserCollectionsService::normalizeTitleId(it.key());
        if (normKey.empty() || allowedTids.count(normKey) == 0)
            continue;
        const std::string cleanVal = trimAsciiSpace(it.value().get<std::string>());
        if (cleanVal.empty())
            continue;
        std::string ignoreErr;
        if (!UserCollectionsService::isValidNote(cleanVal, ignoreErr))
            continue;
        out[normKey] = cleanVal;
    }
    return out;
}

bool validateCollectionFields(const std::string& title,
                              const std::string& description,
                              const std::string& author,
                              bool requirePublishRules,
                              std::string& cleanTitle,
                              std::string& cleanDesc,
                              std::string& cleanAuthor,
                              std::string& outError) {
    cleanTitle = trimAsciiSpace(title);
    cleanDesc = trimAsciiSpace(description);
    cleanAuthor = trimAsciiSpace(author);

    const size_t minTitle = requirePublishRules ? 3 : 1;
    if (!validUtf8CodePointCount(cleanTitle, minTitle, 64, false)) {
        outError = requirePublishRules
            ? "Title must be 3 to 64 UTF-8 characters with no control characters."
            : "Title must be 1 to 64 UTF-8 characters with no control characters.";
        return false;
    }
    if (!validUtf8CodePointCount(cleanDesc, 0, 280, true)) {
        outError = "Description must be at most 280 UTF-8 characters.";
        return false;
    }
    if (requirePublishRules) {
        if (!validUtf8CodePointCount(cleanAuthor, 1, 32, false)) {
            outError = "Author must be 1 to 32 UTF-8 characters with no control characters.";
            return false;
        }
    } else if (!cleanAuthor.empty() && !validUtf8CodePointCount(cleanAuthor, 1, 32, false)) {
        outError = "Author must be at most 32 UTF-8 characters with no control characters.";
        return false;
    }

    if (UserCollectionsService::containsForbiddenContent(cleanTitle) ||
        UserCollectionsService::containsForbiddenContent(cleanDesc) ||
        UserCollectionsService::containsForbiddenContent(cleanAuthor)) {
        outError = "Collection metadata cannot contain URLs, magnet links, or ROM/torrent filenames.";
        return false;
    }
    return true;
}

bool isLowerHex64(const std::string& s) {
    if (s.size() != 64)
        return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

bool parseCommunityEntry(const Json& obj, CommunityCollection& out,
                         std::string& outError) {
    if (!obj.is_object()) {
        outError = "Malformed community collection entry.";
        return false;
    }
    if (!obj.contains("id") || !obj["id"].is_string() ||
        !obj.contains("title") || !obj["title"].is_string() ||
        !obj.contains("title_ids") || !obj["title_ids"].is_array()) {
        outError = "Community collection is missing required fields.";
        return false;
    }
    CommunityCollection parsed;
    parsed.id = obj["id"].get<std::string>();
    if (!UserCollectionsService::isValidCollectionId(parsed.id)) {
        outError = "Community collection has invalid id.";
        return false;
    }
    parsed.title = trimAsciiSpace(obj["title"].get<std::string>());
    if (obj.contains("description") && obj["description"].is_string())
        parsed.description = trimAsciiSpace(obj["description"].get<std::string>());
    if (obj.contains("author") && obj["author"].is_string())
        parsed.author = trimAsciiSpace(obj["author"].get<std::string>());
    if (obj.contains("pubkey") && obj["pubkey"].is_string()) {
        parsed.pubkey = obj["pubkey"].get<std::string>();
        if (!parsed.pubkey.empty() && !isLowerHex64(parsed.pubkey)) {
            outError = "Community collection has invalid pubkey.";
            return false;
        }
    }

    std::string cleanTitle, cleanDesc, cleanAuthor;
    if (!validateCollectionFields(parsed.title, parsed.description, parsed.author,
                                  false, cleanTitle, cleanDesc, cleanAuthor, outError)) {
        return false;
    }
    parsed.title = cleanTitle;
    parsed.description = cleanDesc;
    parsed.author = cleanAuthor;

    std::vector<std::string> rawIds;
    rawIds.reserve(obj["title_ids"].size());
    for (const Json& tid : obj["title_ids"]) {
        if (!tid.is_string()) {
            outError = "Community collection contains non-string title_id.";
            return false;
        }
        rawIds.push_back(tid.get<std::string>());
    }
    if (!normalizeTitleIdList(rawIds, false, parsed.titleIds, outError))
        return false;

    const std::unordered_set<std::string> allowedTids(
        parsed.titleIds.begin(), parsed.titleIds.end());
    parsed.notes = parseNotesObjectLenient(obj, allowedTids);

    if (obj.contains("likes") && obj["likes"].is_number_integer())
        parsed.likes = obj["likes"].get<int64_t>();
    if (parsed.likes < 0)
        parsed.likes = 0;
    if (obj.contains("created_at") && obj["created_at"].is_number_integer())
        parsed.createdAt = obj["created_at"].get<int64_t>();
    if (obj.contains("updated_at") && obj["updated_at"].is_number_integer())
        parsed.updatedAt = obj["updated_at"].get<int64_t>();

    out = std::move(parsed);
    return true;
}

bool parseCommunityIndexJson(const std::string& rawJson,
                             std::vector<CommunityCollection>& outList,
                             int64_t& outGeneratedAt,
                             std::string& outError) {
    outList.clear();
    outGeneratedAt = 0;
    if (rawJson.size() > kMaxIndexBytes) {
        outError = "Community index exceeds maximum size.";
        return false;
    }
    const Json root = Json::parse(rawJson, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        outError = "Community index is not valid JSON.";
        return false;
    }
    if (!root.contains("schema_version") || !root["schema_version"].is_number_integer() ||
        root["schema_version"].get<int>() != kSchemaVersion) {
        outError = "Unsupported community index schema version.";
        return false;
    }
    if (!root.contains("collections") || !root["collections"].is_array()) {
        outError = "Community index is missing collections array.";
        return false;
    }
    if (root.contains("generated_at") && root["generated_at"].is_number_integer())
        outGeneratedAt = root["generated_at"].get<int64_t>();

    outList.reserve(root["collections"].size());
    std::unordered_set<std::string> seenIds;
    for (const Json& entry : root["collections"]) {
        CommunityCollection col;
        std::string entryError;
        if (!parseCommunityEntry(entry, col, entryError))
            continue; // skip single bad record rather than breaking entire index
        if (seenIds.insert(col.id).second)
            outList.push_back(std::move(col));
    }
    return true;
}

void sortCommunityCollections(std::vector<CommunityCollection>& list) {
    std::sort(list.begin(), list.end(),
              [](const CommunityCollection& a, const CommunityCollection& b) {
                  const bool aOff = UserCollectionsService::isOfficialPubkey(a.pubkey);
                  const bool bOff = UserCollectionsService::isOfficialPubkey(b.pubkey);
                  if (aOff != bOff)
                      return aOff;
                  if (a.likes != b.likes)
                      return a.likes > b.likes;
                  if (a.updatedAt != b.updatedAt)
                      return a.updatedAt > b.updatedAt;
                  return a.id < b.id;
              });
}

std::string serializeLocalStore(const std::vector<UserCollection>& collections,
                                const std::vector<std::string>& likedIds) {
    Json root = Json::object();
    root["schema_version"] = kSchemaVersion;
    root["liked_ids"] = likedIds;
    Json arr = Json::array();
    for (const UserCollection& col : collections) {
        Json obj = Json::object();
        obj["id"] = col.id;
        obj["title"] = col.title;
        obj["description"] = col.description;
        obj["author"] = col.author;
        obj["title_ids"] = col.titleIds;
        if (!col.notes.empty()) {
            Json notesObj = notesToJson(col.notes, col.titleIds);
            if (!notesObj.empty())
                obj["notes"] = std::move(notesObj);
        }
        obj["created_at"] = col.createdAt;
        obj["updated_at"] = col.updatedAt;
        obj["published"] = col.published;
        obj["remote_id"] = col.remoteId;
        obj["remote_updated_at"] = col.remoteUpdatedAt;
        obj["remote_likes"] = col.remoteLikes;
        arr.push_back(std::move(obj));
    }
    root["collections"] = std::move(arr);
    return root.dump(2) + "\n";
}

std::string serializeCommunityIndex(
    const std::vector<CommunityCollection>& collections,
    int64_t generatedAt) {
    Json root = Json::object();
    root["schema_version"] = kSchemaVersion;
    root["generated_at"] = generatedAt;
    Json arr = Json::array();
    for (const CommunityCollection& c : collections) {
        Json item = Json::object();
        item["id"] = c.id;
        item["title"] = c.title;
        item["description"] = c.description;
        item["author"] = c.author;
        item["pubkey"] = c.pubkey;
        item["title_ids"] = c.titleIds;
        Json notesObj = Json::object();
        for (const auto& [tid, note] : c.notes) {
            if (!note.empty())
                notesObj[tid] = note;
        }
        item["notes"] = std::move(notesObj);
        item["likes"] = c.likes;
        item["created_at"] = c.createdAt;
        item["updated_at"] = c.updatedAt;
        arr.push_back(std::move(item));
    }
    root["collections"] = std::move(arr);
    return root.dump() + "\n";
}

std::string extractErrorMessage(const std::string& body, long status) {
    if (!body.empty()) {
        const Json root = Json::parse(body, nullptr, false);
        if (root.is_object()) {
            if (root.contains("message") && root["message"].is_string()) {
                const std::string msg = root["message"].get<std::string>();
                if (!msg.empty())
                    return msg;
            }
            if (root.contains("error") && root["error"].is_string()) {
                const std::string code = root["error"].get<std::string>();
                if (!code.empty())
                    return code;
            }
        }
    }
    return "HTTP " + std::to_string(status);
}

bool extractClockSkewServerTime(const std::string& body, int64_t& outServerTime) {
    const Json root = Json::parse(body, nullptr, false);
    if (!root.is_object())
        return false;
    if (!root.contains("error") || !root["error"].is_string() ||
        root["error"].get<std::string>() != "clock_skew")
        return false;
    if (!root.contains("server_time") || !root["server_time"].is_number_integer())
        return false;
    const int64_t st = root["server_time"].get<int64_t>();
    if (st <= 0)
        return false;
    outServerTime = st;
    return true;
}

size_t curlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total = size * nmemb;
    auto* out = static_cast<std::string*>(userdata);
    if (out->size() + total > kMaxIndexBytes + 65536)
        return 0;
    out->append(ptr, total);
    return total;
}

size_t curlHeaderCallback(char* buffer, size_t size, size_t nitems, void* userdata) {
    const size_t total = size * nitems;
    auto* etag = static_cast<std::string*>(userdata);
    std::string line(buffer, total);
    const std::string lower = lowerAscii(line);
    if (lower.rfind("etag:", 0) == 0) {
        std::string val = trimAsciiSpace(line.substr(5));
        if (!val.empty())
            *etag = std::move(val);
    }
    return total;
}

UserCollectionsService::HttpResult defaultCurlTransport(
    const UserCollectionsService::HttpRequest& req) {
    UserCollectionsService::HttpResult result;
    CURL* curl = curl_easy_init();
    if (!curl) {
        result.error = "Unable to initialize curl.";
        return result;
    }

    curl_easy_setopt(curl, CURLOPT_URL, req.url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kHttpConnectTimeoutSec);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, kHttpTimeoutSec);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &result.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curlHeaderCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &result.etag);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "pipensx-collections/1");
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    struct ProgressState {
        const UserCollectionsService::ProgressCallback* cb = nullptr;
        uint64_t lastMs = 0;
        bool sentIndeterminate = false;
    } progState{req.onProgress ? &req.onProgress : nullptr, 0, false};
    if (progState.cb) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
            +[](void* opaque, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) -> int {
                auto* st = static_cast<ProgressState*>(opaque);
                if (!st || !st->cb) return 0;
                const uint64_t now = now_ms();
                if (dltotal > 0) {
                    const float p = std::clamp(
                        static_cast<float>(dlnow) / static_cast<float>(dltotal),
                        0.0f, 0.99f);
                    if (now - st->lastMs >= 80 || dlnow == dltotal) {
                        st->lastMs = now;
                        (*st->cb)(p);
                    }
                } else if (!st->sentIndeterminate) {
                    st->sentIndeterminate = true;
                    (*st->cb)(-1.0f);
                }
                return 0;
            });
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progState);
    }

    curlPinScheme(curl, req.url);
    curlApplyTrustedSsl(curl);
    if (!req.proxyUrl.empty()) {
        curl_easy_setopt(curl, CURLOPT_PROXY, req.proxyUrl.c_str());
        curl_easy_setopt(curl, CURLOPT_NOPROXY, kCurlNoProxy);
    }

    if (req.method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(req.body.size()));
    } else if (req.method != "GET") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, req.method.c_str());
        if (!req.body.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(req.body.size()));
        }
    }

    struct curl_slist* headerList = nullptr;
    for (const std::string& h : req.headers)
        headerList = curl_slist_append(headerList, h.c_str());
    if (headerList)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerList);

    char errBuf[CURL_ERROR_SIZE] {};
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errBuf);

    const CURLcode rc = curl_easy_perform(curl);
    result.curlCode = static_cast<int>(rc);
    if (rc != CURLE_OK) {
        result.error = errBuf[0] ? std::string(errBuf) : std::string(curl_easy_strerror(rc));
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
    }

    if (headerList)
        curl_slist_free_all(headerList);
    curl_easy_cleanup(curl);
    return result;
}

} // namespace

UserCollectionsService::UserCollectionsService(std::string rootPath,
                                               IdentityService* identity)
    : rootPath_(std::move(rootPath)),
      path_(rootPath_ + "/user_collections.json"),
      communityCachePath_(rootPath_ + "/catalog/collections/community_index.json"),
      communityEtagPath_(rootPath_ + "/catalog/collections/community_index.etag"),
      collectionsDir_(rootPath_ + "/collections"),
      identity_(identity),
      apiBaseUrl_(trimTrailingSlash(kCommunityCollectionsBaseUrl)),
      cdnUrls_({kCommunityCollectionsJsDelivrUrl,
                kCommunityCollectionsRawGitHubUrl}),
      mirrorUrl_(kCommunityCollectionsMirrorUrl) {}

void UserCollectionsService::setEndpoints(std::string apiBaseUrl,
                                          std::string mirrorUrl) {
    std::lock_guard<std::mutex> lock(mutex_);
    apiBaseUrl_ = trimTrailingSlash(std::move(apiBaseUrl));
    cdnUrls_.clear();
    mirrorUrl_ = std::move(mirrorUrl);
}

void UserCollectionsService::setCdnIndexUrls(std::vector<std::string> urls) {
    std::lock_guard<std::mutex> lock(mutex_);
    cdnUrls_ = std::move(urls);
}

void UserCollectionsService::setPreferRuMirror(bool preferRu) {
    std::lock_guard<std::mutex> lock(mutex_);
    preferRuMirror_ = preferRu;
}

std::vector<std::string> UserCollectionsService::communityIndexUrls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> urls;
    auto pushUnique = [&](const std::string& url) {
        if (!url.empty() &&
            std::find(urls.begin(), urls.end(), url) == urls.end()) {
            urls.push_back(url);
        }
    };
    if (!cdnUrls_.empty()) {
        if (preferRuMirror_ && !mirrorUrl_.empty()) {
            // RU ISPs reach jsDelivr and GitLab reliably; raw.githubusercontent.com
            // and workers.dev are tried afterwards.
            pushUnique(cdnUrls_.front());
            pushUnique(mirrorUrl_);
            for (size_t i = 1; i < cdnUrls_.size(); ++i)
                pushUnique(cdnUrls_[i]);
        } else {
            for (const std::string& u : cdnUrls_)
                pushUnique(u);
            pushUnique(mirrorUrl_);
        }
        if (!apiBaseUrl_.empty())
            pushUnique(apiBaseUrl_ + "/v1/index.json");
    } else {
        if (!apiBaseUrl_.empty())
            pushUnique(apiBaseUrl_ + "/v1/index.json");
        pushUnique(mirrorUrl_);
    }
    return urls;
}

CommunityRefreshSource UserCollectionsService::lastRefreshSource() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastRefreshSource_;
}

bool UserCollectionsService::lastRefreshUsedFallback() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastRefreshSource_ == CommunityRefreshSource::Mirror ||
           lastRefreshSource_ == CommunityRefreshSource::CacheOnly;
}

std::string UserCollectionsService::lastRefreshError() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastRefreshError_;
}

void UserCollectionsService::setHttpTransport(HttpTransport transport) {
    std::lock_guard<std::mutex> lock(mutex_);
    httpTransport_ = std::move(transport);
}

std::string UserCollectionsService::apiBaseUrl() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return apiBaseUrl_;
}

std::string UserCollectionsService::mirrorUrl() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mirrorUrl_;
}

bool UserCollectionsService::isOfficialPubkey(const std::string& pubkey) {
    return !pubkey.empty() &&
           lowerAscii(pubkey) == kCommunityCollectionsOfficialPubkey;
}

bool UserCollectionsService::isValidCollectionId(const std::string& id) {
    if (id.size() < 3 || id.size() > 64)
        return false;
    const unsigned char first = static_cast<unsigned char>(id[0]);
    if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9')))
        return false;
    for (size_t i = 1; i < id.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(id[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-'))
            return false;
    }
    return true;
}

std::string UserCollectionsService::normalizeTitleId(const std::string& raw) {
    std::string trimmed = trimAsciiSpace(raw);
    if (trimmed.size() != 16)
        return {};
    std::string out = lowerAscii(trimmed);
    bool allZero = true;
    for (unsigned char c : out) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return {};
        if (c != '0')
            allZero = false;
    }
    if (allZero)
        return {};
    return out;
}

bool UserCollectionsService::isValidNote(const std::string& note,
                                         std::string& outError) {
    outError.clear();
    const std::string clean = trimAsciiSpace(note);
    if (!validUtf8CodePointCount(clean, 0, kMaxNoteChars, false)) {
        outError = "Note must be at most 120 UTF-8 characters with no control characters.";
        return false;
    }
    if (containsForbiddenContent(clean)) {
        outError = "Note cannot contain URLs, magnet links, or ROM/torrent filenames.";
        return false;
    }
    return true;
}

std::string UserCollectionsService::noteForTitle(
    const std::unordered_map<std::string, std::string>& notes,
    const std::string& titleId) {
    const std::string norm = normalizeTitleId(titleId);
    if (norm.empty())
        return {};
    auto it = notes.find(norm);
    if (it == notes.end())
        return {};
    return it->second;
}

bool UserCollectionsService::containsForbiddenContent(const std::string& text) {
    const std::string lower = lowerAscii(text);
    static constexpr const char* kProtocols[] = {
        "http://", "https://", "ftp://", "magnet:"
    };
    for (const char* proto : kProtocols) {
        if (lower.find(proto) != std::string::npos)
            return true;
    }
    static constexpr const char* kExts[] = {
        ".nsp", ".xci", ".nsz", ".xcz", ".torrent"
    };
    for (const char* ext : kExts) {
        const size_t extLen = std::strlen(ext);
        size_t pos = 0;
        while ((pos = lower.find(ext, pos)) != std::string::npos) {
            const size_t after = pos + extLen;
            if (after >= lower.size() || isForbiddenExtBoundary(lower[after]))
                return true;
            pos += extLen;
        }
    }
    return false;
}

std::string UserCollectionsService::generateCollectionId(const std::string& title) {
    uint8_t rnd[4]{};
    if (!crypto_random_bytes(rnd, sizeof(rnd))) {
        const uint64_t t = now_us();
        rnd[0] = static_cast<uint8_t>(t);
        rnd[1] = static_cast<uint8_t>(t >> 8);
        rnd[2] = static_cast<uint8_t>(t >> 16);
        rnd[3] = static_cast<uint8_t>(t >> 24);
    }
    return slugifyTitle(title) + "-" + bytesToHexLower(rnd, sizeof(rnd));
}

bool UserCollectionsService::load(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    error.clear();
    localCollections_.clear();
    likedIds_.clear();
    likedSet_.clear();

    std::string raw;
    bool missing = false;
    if (!readFileText(path_, raw, missing, kMaxIndexBytes, error))
        return false;
    if (missing) {
        ++generation_;
        return true;
    }

    const Json root = Json::parse(raw, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "User collections file is not valid JSON.";
        return false;
    }
    if (!root.contains("schema_version") || !root["schema_version"].is_number_integer() ||
        root["schema_version"].get<int>() != kSchemaVersion) {
        error = "Unsupported user collections schema version.";
        return false;
    }

    if (root.contains("liked_ids")) {
        if (!root["liked_ids"].is_array()) {
            error = "User collections 'liked_ids' must be an array.";
            return false;
        }
        for (const Json& idVal : root["liked_ids"]) {
            if (!idVal.is_string())
                continue;
            const std::string id = idVal.get<std::string>();
            if (isValidCollectionId(id) && likedSet_.insert(id).second)
                likedIds_.push_back(id);
        }
    }

    if (root.contains("collections")) {
        if (!root["collections"].is_array()) {
            error = "User collections 'collections' must be an array.";
            return false;
        }
        std::unordered_set<std::string> seenIds;
        for (const Json& obj : root["collections"]) {
            if (!obj.is_object() || !obj.contains("id") || !obj["id"].is_string() ||
                !obj.contains("title") || !obj["title"].is_string()) {
                continue;
            }
            UserCollection col;
            col.id = obj["id"].get<std::string>();
            if (!isValidCollectionId(col.id) || !seenIds.insert(col.id).second)
                continue;
            col.title = trimAsciiSpace(obj["title"].get<std::string>());
            if (obj.contains("description") && obj["description"].is_string())
                col.description = trimAsciiSpace(obj["description"].get<std::string>());
            if (obj.contains("author") && obj["author"].is_string())
                col.author = trimAsciiSpace(obj["author"].get<std::string>());
            if (obj.contains("title_ids") && obj["title_ids"].is_array()) {
                std::unordered_set<std::string> seenTids;
                for (const Json& tidVal : obj["title_ids"]) {
                    if (!tidVal.is_string())
                        continue;
                    const std::string norm = normalizeTitleId(tidVal.get<std::string>());
                    if (!norm.empty() && seenTids.insert(norm).second &&
                        col.titleIds.size() < kMaxTitleIds) {
                        col.titleIds.push_back(norm);
                    }
                }
                col.notes = parseNotesObjectLenient(obj, seenTids);
            }
            if (obj.contains("created_at") && obj["created_at"].is_number_integer())
                col.createdAt = obj["created_at"].get<int64_t>();
            if (obj.contains("updated_at") && obj["updated_at"].is_number_integer())
                col.updatedAt = obj["updated_at"].get<int64_t>();
            if (obj.contains("published") && obj["published"].is_boolean())
                col.published = obj["published"].get<bool>();
            if (obj.contains("remote_id") && obj["remote_id"].is_string())
                col.remoteId = obj["remote_id"].get<std::string>();
            if (obj.contains("remote_updated_at") && obj["remote_updated_at"].is_number_integer())
                col.remoteUpdatedAt = obj["remote_updated_at"].get<int64_t>();
            if (obj.contains("remote_likes") && obj["remote_likes"].is_number_integer())
                col.remoteLikes = obj["remote_likes"].get<int64_t>();
            localCollections_.push_back(std::move(col));
        }
    }

    ++generation_;
    return true;
}

bool UserCollectionsService::loadCachedCommunityIndex(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    error.clear();
    std::string raw;
    bool missing = false;
    if (!readFileText(communityCachePath_, raw, missing, kMaxIndexBytes, error))
        return false;
    if (missing)
        return true;

    std::vector<CommunityCollection> parsed;
    int64_t generatedAt = 0;
    if (!parseCommunityIndexJson(raw, parsed, generatedAt, error))
        return false;
    sortCommunityCollections(parsed);
    communityCollections_ = std::move(parsed);
    communityGeneratedAt_ = generatedAt;

    std::string etag;
    bool etagMissing = false;
    std::string etagErr;
    if (readFileText(communityEtagPath_, etag, etagMissing, 512, etagErr) && !etagMissing)
        communityEtag_ = trimAsciiSpace(etag);

    ++generation_;
    return true;
}

uint64_t UserCollectionsService::generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}

std::vector<UserCollection> UserCollectionsService::listLocal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return localCollections_;
}

std::optional<UserCollection> UserCollectionsService::findLocal(
    const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const UserCollection& col : localCollections_) {
        if (col.id == id)
            return col;
    }
    return std::nullopt;
}

std::optional<UserCollection> UserCollectionsService::createLocal(
    const std::string& title,
    const std::string& description,
    const std::string& author,
    const std::vector<std::string>& titleIds,
    std::string& outError) {
    return createLocal(title, description, author, titleIds, {}, outError);
}

std::optional<UserCollection> UserCollectionsService::createLocal(
    const std::string& title,
    const std::string& description,
    const std::string& author,
    const std::vector<std::string>& titleIds,
    const std::unordered_map<std::string, std::string>& notes,
    std::string& outError) {
    outError.clear();
    std::string cleanTitle, cleanDesc, cleanAuthor;
    if (!validateCollectionFields(title, description, author, false,
                                  cleanTitle, cleanDesc, cleanAuthor, outError)) {
        return std::nullopt;
    }
    std::vector<std::string> cleanIds;
    if (!normalizeTitleIdList(titleIds, false, cleanIds, outError))
        return std::nullopt;
    std::unordered_map<std::string, std::string> cleanNotes;
    if (!normalizeNotesMap(notes, cleanIds, cleanNotes, outError))
        return std::nullopt;

    if (cleanAuthor.empty() && identity_)
        cleanAuthor = identity_->author();
    if (cleanAuthor.empty())
        cleanAuthor = "Player";

    std::lock_guard<std::mutex> lock(mutex_);
    std::string id;
    for (int attempt = 0; attempt < 8; ++attempt) {
        std::string candidate = generateCollectionId(cleanTitle);
        const bool exists = std::any_of(
            localCollections_.begin(), localCollections_.end(),
            [&](const UserCollection& c) { return c.id == candidate; });
        if (!exists && isValidCollectionId(candidate)) {
            id = std::move(candidate);
            break;
        }
    }
    if (id.empty()) {
        outError = "Unable to allocate unique collection ID.";
        return std::nullopt;
    }

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    UserCollection col;
    col.id = id;
    col.title = std::move(cleanTitle);
    col.description = std::move(cleanDesc);
    col.author = std::move(cleanAuthor);
    col.titleIds = std::move(cleanIds);
    col.notes = std::move(cleanNotes);
    col.createdAt = now;
    col.updatedAt = now;

    std::vector<UserCollection> next = localCollections_;
    next.push_back(col);
    if (!saveLocalLocked(next, likedIds_, outError))
        return std::nullopt;

    localCollections_ = std::move(next);
    ++generation_;
    return col;
}

bool UserCollectionsService::updateLocal(
    const std::string& id,
    const std::string& title,
    const std::string& description,
    const std::string& author,
    const std::vector<std::string>& titleIds,
    std::string& outError) {
    outError.clear();
    std::string cleanTitle, cleanDesc, cleanAuthor;
    if (!validateCollectionFields(title, description, author, false,
                                  cleanTitle, cleanDesc, cleanAuthor, outError)) {
        return false;
    }
    std::vector<std::string> cleanIds;
    if (!normalizeTitleIdList(titleIds, false, cleanIds, outError))
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it == next.end()) {
        outError = "Collection not found.";
        return false;
    }
    it->title = std::move(cleanTitle);
    it->description = std::move(cleanDesc);
    if (!cleanAuthor.empty())
        it->author = std::move(cleanAuthor);
    it->titleIds = std::move(cleanIds);
    pruneNotesToTitleIds(it->notes, it->titleIds);
    it->updatedAt = static_cast<int64_t>(std::time(nullptr));

    if (!saveLocalLocked(next, likedIds_, outError))
        return false;
    localCollections_ = std::move(next);
    ++generation_;
    return true;
}

bool UserCollectionsService::updateLocal(
    const std::string& id,
    const std::string& title,
    const std::string& description,
    const std::string& author,
    const std::vector<std::string>& titleIds,
    const std::unordered_map<std::string, std::string>& notes,
    std::string& outError) {
    outError.clear();
    std::string cleanTitle, cleanDesc, cleanAuthor;
    if (!validateCollectionFields(title, description, author, false,
                                  cleanTitle, cleanDesc, cleanAuthor, outError)) {
        return false;
    }
    std::vector<std::string> cleanIds;
    if (!normalizeTitleIdList(titleIds, false, cleanIds, outError))
        return false;
    std::unordered_map<std::string, std::string> cleanNotes;
    if (!normalizeNotesMap(notes, cleanIds, cleanNotes, outError))
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it == next.end()) {
        outError = "Collection not found.";
        return false;
    }
    it->title = std::move(cleanTitle);
    it->description = std::move(cleanDesc);
    if (!cleanAuthor.empty())
        it->author = std::move(cleanAuthor);
    it->titleIds = std::move(cleanIds);
    it->notes = std::move(cleanNotes);
    it->updatedAt = static_cast<int64_t>(std::time(nullptr));

    if (!saveLocalLocked(next, likedIds_, outError))
        return false;
    localCollections_ = std::move(next);
    ++generation_;
    return true;
}

bool UserCollectionsService::setTitleNote(const std::string& collectionId,
                                          const std::string& titleId,
                                          const std::string& note,
                                          std::string& outError) {
    outError.clear();
    const std::string norm = normalizeTitleId(titleId);
    if (norm.empty()) {
        outError = "Invalid Title ID (expected 16 hex characters).";
        return false;
    }
    const std::string cleanNote = trimAsciiSpace(note);
    if (!isValidNote(cleanNote, outError))
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == collectionId; });
    if (it == next.end()) {
        outError = "Collection not found.";
        return false;
    }
    if (std::find(it->titleIds.begin(), it->titleIds.end(), norm) == it->titleIds.end()) {
        outError = "Title ID is not in collection.";
        return false;
    }

    auto noteIt = it->notes.find(norm);
    if (cleanNote.empty()) {
        if (noteIt == it->notes.end())
            return true;
        it->notes.erase(noteIt);
    } else {
        if (noteIt != it->notes.end() && noteIt->second == cleanNote)
            return true;
        it->notes[norm] = cleanNote;
    }
    it->updatedAt = static_cast<int64_t>(std::time(nullptr));

    if (!saveLocalLocked(next, likedIds_, outError))
        return false;
    localCollections_ = std::move(next);
    ++generation_;
    return true;
}

std::string UserCollectionsService::getTitleNote(const std::string& collectionId,
                                                 const std::string& titleId) const {
    const std::string norm = normalizeTitleId(titleId);
    if (norm.empty())
        return {};
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string userPref = kUserCollectionPrefix;
    const std::string commPref = kCommunityCollectionPrefix;

    if (collectionId.rfind(userPref, 0) == 0) {
        const std::string id = collectionId.substr(userPref.size());
        for (const UserCollection& col : localCollections_) {
            if (col.id == id)
                return noteForTitle(col.notes, norm);
        }
        return {};
    }
    if (collectionId.rfind(commPref, 0) == 0) {
        const std::string id = collectionId.substr(commPref.size());
        for (const CommunityCollection& col : communityCollections_) {
            if (col.id == id)
                return noteForTitle(col.notes, norm);
        }
        return {};
    }
    for (const UserCollection& col : localCollections_) {
        if (col.id == collectionId)
            return noteForTitle(col.notes, norm);
    }
    for (const CommunityCollection& col : communityCollections_) {
        if (col.id == collectionId)
            return noteForTitle(col.notes, norm);
    }
    return {};
}

bool UserCollectionsService::deleteLocal(const std::string& id,
                                         std::string& outError) {
    outError.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it == next.end()) {
        outError = "Collection not found.";
        return false;
    }
    next.erase(it);
    if (!saveLocalLocked(next, likedIds_, outError))
        return false;
    localCollections_ = std::move(next);
    ++generation_;
    return true;
}

bool UserCollectionsService::toggleTitle(const std::string& id,
                                         const std::string& titleId,
                                         std::string& outError,
                                         bool* outAdded) {
    outError.clear();
    const std::string norm = normalizeTitleId(titleId);
    if (norm.empty()) {
        outError = "Invalid Title ID (expected 16 hex characters).";
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it == next.end()) {
        outError = "Collection not found.";
        return false;
    }

    bool added = false;
    auto found = std::find(it->titleIds.begin(), it->titleIds.end(), norm);
    if (found != it->titleIds.end()) {
        it->titleIds.erase(found);
        it->notes.erase(norm);
        added = false;
    } else {
        if (it->titleIds.size() >= kMaxTitleIds) {
            outError = "Collection cannot contain more than 150 Title IDs.";
            return false;
        }
        it->titleIds.push_back(norm);
        added = true;
    }
    it->updatedAt = static_cast<int64_t>(std::time(nullptr));

    if (!saveLocalLocked(next, likedIds_, outError))
        return false;
    localCollections_ = std::move(next);
    ++generation_;
    if (outAdded)
        *outAdded = added;
    return true;
}

bool UserCollectionsService::addTitle(const std::string& id,
                                      const std::string& titleId,
                                      std::string& outError) {
    outError.clear();
    const std::string norm = normalizeTitleId(titleId);
    if (norm.empty()) {
        outError = "Invalid Title ID (expected 16 hex characters).";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it == next.end()) {
        outError = "Collection not found.";
        return false;
    }
    if (std::find(it->titleIds.begin(), it->titleIds.end(), norm) != it->titleIds.end())
        return true;
    if (it->titleIds.size() >= kMaxTitleIds) {
        outError = "Collection cannot contain more than 150 Title IDs.";
        return false;
    }
    it->titleIds.push_back(norm);
    it->updatedAt = static_cast<int64_t>(std::time(nullptr));
    if (!saveLocalLocked(next, likedIds_, outError))
        return false;
    localCollections_ = std::move(next);
    ++generation_;
    return true;
}

bool UserCollectionsService::removeTitle(const std::string& id,
                                         const std::string& titleId,
                                         std::string& outError) {
    outError.clear();
    const std::string norm = normalizeTitleId(titleId);
    if (norm.empty()) {
        outError = "Invalid Title ID (expected 16 hex characters).";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it == next.end()) {
        outError = "Collection not found.";
        return false;
    }
    auto found = std::find(it->titleIds.begin(), it->titleIds.end(), norm);
    if (found == it->titleIds.end()) {
        if (it->notes.erase(norm) == 0)
            return true;
    } else {
        it->titleIds.erase(found);
        it->notes.erase(norm);
    }
    it->updatedAt = static_cast<int64_t>(std::time(nullptr));
    if (!saveLocalLocked(next, likedIds_, outError))
        return false;
    localCollections_ = std::move(next);
    ++generation_;
    return true;
}

std::vector<std::string> UserCollectionsService::collectionsContainingTitle(
    const std::string& titleId) const {
    const std::string norm = normalizeTitleId(titleId);
    if (norm.empty())
        return {};
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> result;
    for (const UserCollection& col : localCollections_) {
        if (std::find(col.titleIds.begin(), col.titleIds.end(), norm) != col.titleIds.end())
            result.push_back(col.id);
    }
    return result;
}

std::optional<UserCollection> UserCollectionsService::exportFavorites(
    const FavoritesService& favorites,
    const CatalogService& catalog,
    const std::string& title,
    const std::string& description,
    const std::string& author,
    std::string& outError) {
    outError.clear();
    std::vector<std::string> titleIds;
    std::unordered_set<std::string> seen;

    auto pushIfValid = [&](const std::string& raw) {
        if (titleIds.size() >= kMaxTitleIds)
            return;
        const std::string norm = normalizeTitleId(raw);
        if (!norm.empty() && seen.insert(norm).second)
            titleIds.push_back(norm);
    };

    for (const FavoriteEntry& fav : favorites.items()) {
        const CatalogEntry* entry = catalog.findByInfoHash(fav.infoHash);
        if (!entry)
            continue;
        pushIfValid(entry->titleId);
        for (const CatalogTitle& t : entry->titles)
            pushIfValid(t.titleId);
        if (titleIds.size() >= kMaxTitleIds)
            break;
    }

    if (titleIds.empty()) {
        outError = "No catalog Title IDs matched your favorites.";
        return std::nullopt;
    }
    return createLocal(title, description, author, titleIds, outError);
}

std::string UserCollectionsService::exportCollectionJson(
    const std::string& id, std::string& outError) const {
    outError.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const UserCollection& col : localCollections_) {
        if (col.id != id)
            continue;
        Json root = Json::object();
        root["schema_version"] = kSchemaVersion;
        root["id"] = col.id;
        root["title"] = col.title;
        root["description"] = col.description;
        root["author"] = col.author;
        root["title_ids"] = col.titleIds;
        root["notes"] = notesToJson(col.notes, col.titleIds);
        return root.dump(2) + "\n";
    }
    for (const CommunityCollection& col : communityCollections_) {
        if (col.id != id)
            continue;
        Json root = Json::object();
        root["schema_version"] = kSchemaVersion;
        root["id"] = col.id;
        root["title"] = col.title;
        root["description"] = col.description;
        root["author"] = col.author;
        root["title_ids"] = col.titleIds;
        root["notes"] = notesToJson(col.notes, col.titleIds);
        return root.dump(2) + "\n";
    }
    outError = "Collection not found.";
    return {};
}

bool UserCollectionsService::exportCollectionToFile(const std::string& id,
                                                    std::string& outPath,
                                                    std::string& outError) const {
    outPath.clear();
    const std::string json = exportCollectionJson(id, outError);
    if (json.empty())
        return false;
    if (!isValidCollectionId(id)) {
        outError = "Invalid collection ID.";
        return false;
    }
    const std::string target = collectionsDir_ + "/" + id + ".json";
    if (!atomicWriteFile(target, json, "collection export", outError))
        return false;
    outPath = target;
    return true;
}

std::optional<UserCollection> UserCollectionsService::importCollectionJson(
    const std::string& jsonText, std::string& outError) {
    outError.clear();
    if (jsonText.size() > kMaxSingleCollectionBytes) {
        outError = "Collection JSON exceeds maximum allowed size.";
        return std::nullopt;
    }
    const Json root = Json::parse(jsonText, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        outError = "Collection JSON is not valid JSON.";
        return std::nullopt;
    }
    if (!root.contains("schema_version") || !root["schema_version"].is_number_integer() ||
        root["schema_version"].get<int>() != kSchemaVersion) {
        outError = "Unsupported collection schema version.";
        return std::nullopt;
    }
    const bool hasTitleIds = root.contains("title_ids");
    const bool hasItems = root.contains("items");
    if (!root.contains("title") || !root["title"].is_string() ||
        (!hasTitleIds && !hasItems) ||
        (hasTitleIds && !root["title_ids"].is_array()) ||
        (hasItems && !root["items"].is_array())) {
        outError = "Collection JSON is missing required fields (title, title_ids or items).";
        return std::nullopt;
    }

    const std::string rawTitle = root["title"].get<std::string>();
    const std::string rawDesc = (root.contains("description") && root["description"].is_string())
        ? root["description"].get<std::string>() : "";
    const std::string rawAuthor = (root.contains("author") && root["author"].is_string())
        ? root["author"].get<std::string>() : "";

    std::string cleanTitle, cleanDesc, cleanAuthor;
    if (!validateCollectionFields(rawTitle, rawDesc, rawAuthor, false,
                                  cleanTitle, cleanDesc, cleanAuthor, outError)) {
        return std::nullopt;
    }
    if (cleanAuthor.empty() && identity_)
        cleanAuthor = identity_->author();
    if (cleanAuthor.empty())
        cleanAuthor = "Player";

    std::vector<std::string> rawIds;
    if (hasTitleIds) {
        rawIds.reserve(root["title_ids"].size());
        for (const Json& tid : root["title_ids"]) {
            if (!tid.is_string()) {
                outError = "Collection title_ids must contain only strings.";
                return std::nullopt;
            }
            rawIds.push_back(tid.get<std::string>());
        }
    }

    std::unordered_map<std::string, std::string> rawNotes;
    if (root.contains("notes")) {
        if (!root["notes"].is_object()) {
            outError = "Collection notes must be an object.";
            return std::nullopt;
        }
        for (auto nit = root["notes"].begin(); nit != root["notes"].end(); ++nit) {
            if (!nit.value().is_string()) {
                outError = "Collection note values must be strings.";
                return std::nullopt;
            }
            const std::string normKey = normalizeTitleId(nit.key());
            if (normKey.empty()) {
                outError = "Invalid Title ID in notes (expected 16 hex characters).";
                return std::nullopt;
            }
            rawNotes[normKey] = nit.value().get<std::string>();
        }
    }

    if (hasItems) {
        for (const Json& item : root["items"]) {
            if (!item.is_object() || !item.contains("title_id") ||
                !item["title_id"].is_string()) {
                outError = "Collection items must be objects with a string title_id.";
                return std::nullopt;
            }
            const std::string normTid = normalizeTitleId(item["title_id"].get<std::string>());
            if (normTid.empty()) {
                outError = "Invalid Title ID (expected 16 hex characters).";
                return std::nullopt;
            }
            rawIds.push_back(normTid);
            if (item.contains("note")) {
                if (!item["note"].is_string()) {
                    outError = "Collection item note must be a string.";
                    return std::nullopt;
                }
                const std::string cleanItemNote = trimAsciiSpace(item["note"].get<std::string>());
                if (!cleanItemNote.empty())
                    rawNotes[normTid] = cleanItemNote;
            }
        }
    }

    std::vector<std::string> cleanIds;
    if (!normalizeTitleIdList(rawIds, true, cleanIds, outError))
        return std::nullopt;
    std::unordered_map<std::string, std::string> cleanNotes;
    if (!normalizeNotesMap(rawNotes, cleanIds, cleanNotes, outError))
        return std::nullopt;

    std::string id;
    if (root.contains("id") && root["id"].is_string()) {
        const std::string candidate = trimAsciiSpace(root["id"].get<std::string>());
        if (!isValidCollectionId(candidate)) {
            outError = "Invalid collection id.";
            return std::nullopt;
        }
        id = candidate;
    } else {
        id = generateCollectionId(cleanTitle);
    }

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    UserCollection saved;
    if (it != next.end() && !it->published) {
        it->title = cleanTitle;
        it->description = cleanDesc;
        it->author = cleanAuthor;
        it->titleIds = cleanIds;
        it->notes = cleanNotes;
        it->updatedAt = now;
        saved = *it;
    } else {
        // Avoid silently overwriting an existing published collection's remote handle
        if (it != next.end() && it->published) {
            std::string freshId;
            for (int attempt = 0; attempt < 8; ++attempt) {
                std::string candidate = generateCollectionId(cleanTitle);
                const bool exists = std::any_of(
                    next.begin(), next.end(),
                    [&](const UserCollection& c) { return c.id == candidate; });
                if (!exists && isValidCollectionId(candidate)) {
                    freshId = std::move(candidate);
                    break;
                }
            }
            if (freshId.empty()) {
                outError = "Unable to allocate unique collection ID.";
                return std::nullopt;
            }
            id = std::move(freshId);
        }
        saved.id = id;
        saved.title = cleanTitle;
        saved.description = cleanDesc;
        saved.author = cleanAuthor;
        saved.titleIds = cleanIds;
        saved.notes = cleanNotes;
        saved.createdAt = now;
        saved.updatedAt = now;
        next.push_back(saved);
    }

    if (!saveLocalLocked(next, likedIds_, outError))
        return std::nullopt;
    localCollections_ = std::move(next);
    ++generation_;
    return saved;
}

size_t UserCollectionsService::importCollectionsFromDirectory(
    std::string& outError) {
    outError.clear();
    DIR* dir = opendir(collectionsDir_.c_str());
    if (!dir) {
        if (errno == ENOENT)
            return 0;
        outError = std::string("Unable to open collections directory: ") +
                   std::strerror(errno);
        return 0;
    }

    std::vector<std::string> files;
    while (struct dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".json") == 0)
            files.push_back(collectionsDir_ + "/" + name);
    }
    closedir(dir);
    std::sort(files.begin(), files.end());

    size_t imported = 0;
    for (const std::string& file : files) {
        std::string content, readErr;
        bool missing = false;
        if (!readFileText(file, content, missing, kMaxSingleCollectionBytes, readErr) ||
            missing) {
            continue;
        }
        std::string importErr;
        if (importCollectionJson(content, importErr).has_value())
            ++imported;
    }
    return imported;
}

std::vector<CommunityCollection> UserCollectionsService::listCommunity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return communityCollections_;
}

std::optional<CommunityCollection> UserCollectionsService::findCommunity(
    const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const CommunityCollection& col : communityCollections_) {
        if (col.id == id)
            return col;
    }
    return std::nullopt;
}

bool UserCollectionsService::isLiked(const std::string& collectionId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return likedSet_.count(collectionId) != 0;
}

std::vector<std::string> UserCollectionsService::likedIds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return likedIds_;
}

int64_t UserCollectionsService::communityGeneratedAt() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return communityGeneratedAt_;
}

std::optional<UserCollection> UserCollectionsService::copyCommunityToLocal(
    const std::string& communityId,
    std::string& outError) {
    outError.clear();
    const std::string commPref = kCommunityCollectionPrefix;
    const std::string lookupId = (communityId.rfind(commPref, 0) == 0)
        ? communityId.substr(commPref.size())
        : communityId;

    CommunityCollection source;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const CommunityCollection& col : communityCollections_) {
            if (col.id == lookupId) {
                source = col;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        outError = "Community collection not found.";
        return std::nullopt;
    }
    return createLocal(source.title, source.description, source.author,
                       source.titleIds, source.notes, outError);
}

std::optional<std::vector<std::string>> UserCollectionsService::resolveTitleIds(
    const std::string& collectionKey) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string userPref = kUserCollectionPrefix;
    const std::string commPref = kCommunityCollectionPrefix;

    if (collectionKey.rfind(userPref, 0) == 0) {
        const std::string id = collectionKey.substr(userPref.size());
        for (const UserCollection& col : localCollections_) {
            if (col.id == id)
                return col.titleIds;
        }
        return std::nullopt;
    }
    if (collectionKey.rfind(commPref, 0) == 0) {
        const std::string id = collectionKey.substr(commPref.size());
        for (const CommunityCollection& col : communityCollections_) {
            if (col.id == id)
                return col.titleIds;
        }
        return std::nullopt;
    }
    for (const UserCollection& col : localCollections_) {
        if (col.id == collectionKey)
            return col.titleIds;
    }
    for (const CommunityCollection& col : communityCollections_) {
        if (col.id == collectionKey)
            return col.titleIds;
    }
    return std::nullopt;
}

bool UserCollectionsService::refreshCommunityIndex(const std::string& proxyUrl,
                                                   std::string& outError,
                                                   ProgressCallback progress) {
    outError.clear();
    if (progress) progress(-1.0f);

    struct Candidate {
        std::string url;
        CommunityRefreshSource source;
        bool authoritative = false;
    };
    std::vector<Candidate> candidates;
    std::string etag;
    std::string etagUrl;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int64_t refreshNow = static_cast<int64_t>(std::time(nullptr));
        const bool cachedTimestampUntrusted =
            communityGeneratedAt_ > refreshNow + 86400;
        if (!cachedTimestampUntrusted) {
            etag = communityEtag_;
            etagUrl = communityEtagUrl_;
        }

        auto pushUnique = [&](const std::string& url,
                              CommunityRefreshSource src,
                              bool authoritative) {
            if (url.empty())
                return;
            for (const auto& c : candidates) {
                if (c.url == url)
                    return;
            }
            candidates.push_back({url, src, authoritative});
        };

        if (!cdnUrls_.empty()) {
            if (preferRuMirror_ && !mirrorUrl_.empty()) {
                pushUnique(cdnUrls_.front(), CommunityRefreshSource::PrimaryCdn, false);
                pushUnique(mirrorUrl_, CommunityRefreshSource::Mirror, false);
                for (size_t i = 1; i < cdnUrls_.size(); ++i)
                    pushUnique(cdnUrls_[i], CommunityRefreshSource::PrimaryCdn, false);
            } else {
                for (const std::string& u : cdnUrls_)
                    pushUnique(u, CommunityRefreshSource::PrimaryCdn, false);
                pushUnique(mirrorUrl_, CommunityRefreshSource::Mirror, false);
            }
            if (!apiBaseUrl_.empty())
                pushUnique(apiBaseUrl_ + "/v1/index.json",
                           CommunityRefreshSource::LiveWorker, true);
        } else {
            if (!apiBaseUrl_.empty())
                pushUnique(apiBaseUrl_ + "/v1/index.json",
                           CommunityRefreshSource::LiveWorker, true);
            pushUnique(mirrorUrl_, CommunityRefreshSource::Mirror, false);
        }
    }

    enum class FetchOutcome {
        Updated,
        NotModified,
        OlderThanCache,
        Failed,
    };

    auto tryFetch = [&](const Candidate& cand, bool allowEtag,
                        std::string& errOut) -> FetchOutcome {
        HttpRequest req;
        req.method = "GET";
        req.url = cand.url;
        req.proxyUrl = proxyUrl;
        req.onProgress = progress;
        if (allowEtag && !etag.empty())
            req.headers.push_back("If-None-Match: " + etag);

        const HttpResult res = performHttp(req);
        if (!res.error.empty()) {
            errOut = res.error;
            log_msg("[collections] GET %s failed curl=%d http=%ld error=%s\n",
                    urlHostForDisplay(cand.url).c_str(), res.curlCode,
                    res.status, res.error.c_str());
            return FetchOutcome::Failed;
        }
        if (allowEtag && res.status == 304) {
            log_msg("[collections] GET %s HTTP 304 Not Modified (source=%s)\n",
                    urlHostForDisplay(cand.url).c_str(),
                    communityRefreshSourceName(cand.source));
            return FetchOutcome::NotModified;
        }
        if (res.status < 200 || res.status >= 300) {
            errOut = extractErrorMessage(res.body, res.status);
            log_msg("[collections] GET %s failed curl=%d http=%ld error=%s\n",
                    urlHostForDisplay(cand.url).c_str(), res.curlCode,
                    res.status, errOut.c_str());
            return FetchOutcome::Failed;
        }
        std::vector<CommunityCollection> parsed;
        int64_t generatedAt = 0;
        if (!parseCommunityIndexJson(res.body, parsed, generatedAt, errOut)) {
            log_msg("[collections] GET %s invalid payload: %s\n",
                    urlHostForDisplay(cand.url).c_str(), errOut.c_str());
            return FetchOutcome::Failed;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        const int64_t localNow = static_cast<int64_t>(std::time(nullptr));
        const bool cachedTimestampUntrusted =
            communityGeneratedAt_ > localNow + 86400;

        // Guard against a stale secondary Mirror (GitLab) overwriting a newer
        // PrimaryCdn cache (BUG-104). Never apply OlderThanCache to PrimaryCdn,
        // so a valid PrimaryCdn snapshot NEVER escalates to LiveWorker (workers.dev).
        // If cached communityGeneratedAt_ is >24h in the future (Switch clock was
        // ahead), treat it as untrusted and accept the fresh snapshot.
        if (cand.source == CommunityRefreshSource::Mirror &&
            !cachedTimestampUntrusted &&
            !communityCollections_.empty() &&
            communityGeneratedAt_ > 0 &&
            generatedAt < communityGeneratedAt_) {
            log_msg("[collections] ignoring older snapshot from %s "
                    "(source=%s generated_at=%lld < cached=%lld)\n",
                    urlHostForDisplay(cand.url).c_str(),
                    communityRefreshSourceName(cand.source),
                    static_cast<long long>(generatedAt),
                    static_cast<long long>(communityGeneratedAt_));
            return FetchOutcome::OlderThanCache;
        }

        bool modifiedPayload = false;
        std::unordered_map<std::string, CommunityCollection> prevById;
        prevById.reserve(communityCollections_.size());
        for (const CommunityCollection& prev : communityCollections_)
            prevById[prev.id] = prev;

        if (!cand.authoritative) {
            // Keep locally-unpublished collections hidden while CDN/mirror is still
            // serving the pre-unpublish snapshot, and prune once CDN moves ahead.
            if (!recentlyUnpublished_.empty()) {
                for (auto it = recentlyUnpublished_.begin(); it != recentlyUnpublished_.end(); ) {
                    if (generatedAt > it->second)
                        it = recentlyUnpublished_.erase(it);
                    else
                        ++it;
                }
                if (!recentlyUnpublished_.empty()) {
                    const size_t beforeSize = parsed.size();
                    parsed.erase(
                        std::remove_if(parsed.begin(), parsed.end(),
                                       [&](const CommunityCollection& c) {
                                           auto uit = recentlyUnpublished_.find(c.id);
                                           return uit != recentlyUnpublished_.end() &&
                                                  generatedAt <= uit->second;
                                       }),
                        parsed.end());
                    if (parsed.size() != beforeSize)
                        modifiedPayload = true;
                }
            }

            // Overlay locally-published collections whose remoteUpdatedAt > generatedAt
            // (not yet in the 6h CDN snapshot) so the author keeps seeing them without
            // bumping communityGeneratedAt_.
            const std::string localPubkey =
                (identity_ && identity_->hasIdentity()) ? identity_->pubkey() : std::string();
            for (const UserCollection& local : localCollections_) {
                if (!local.published || local.remoteId.empty() ||
                    local.remoteUpdatedAt <= generatedAt) {
                    continue;
                }
                auto parsedIt = std::find_if(
                    parsed.begin(), parsed.end(),
                    [&](const CommunityCollection& c) { return c.id == local.remoteId; });
                if (parsedIt != parsed.end() &&
                    parsedIt->updatedAt >= local.remoteUpdatedAt) {
                    continue;
                }

                CommunityCollection overlay;
                auto prevIt = prevById.find(local.remoteId);
                if (prevIt != prevById.end() &&
                    prevIt->second.updatedAt >= local.remoteUpdatedAt) {
                    overlay = prevIt->second;
                    if (local.remoteLikes > overlay.likes)
                        overlay.likes = local.remoteLikes;
                } else {
                    overlay.id = local.remoteId;
                    overlay.title = local.title;
                    overlay.description = local.description;
                    overlay.author = local.author;
                    overlay.pubkey =
                        (parsedIt != parsed.end() && !parsedIt->pubkey.empty())
                            ? parsedIt->pubkey
                            : localPubkey;
                    overlay.titleIds = local.titleIds;
                    overlay.notes = local.notes;
                    overlay.likes = std::max<int64_t>(0, local.remoteLikes);
                    overlay.createdAt =
                        (parsedIt != parsed.end() && parsedIt->createdAt > 0)
                            ? parsedIt->createdAt
                            : local.createdAt;
                    overlay.updatedAt = local.remoteUpdatedAt;
                }
                if (parsedIt != parsed.end()) {
                    if (parsedIt->likes > overlay.likes)
                        overlay.likes = parsedIt->likes;
                    *parsedIt = std::move(overlay);
                } else {
                    parsed.push_back(std::move(overlay));
                }
                modifiedPayload = true;
            }
        }

        // Guard against stale mirror snapshots regressing locally-liked counts to 0
        // (BUG-087 #8), while reconciling stale local likes when authoritative Worker confirms 0.
        bool likesReconciled = false;
        for (CommunityCollection& col : parsed) {
            if (!likedSet_.count(col.id))
                continue;
            if (col.likes == 0) {
                if (!cand.authoritative) {
                    const auto prevIt = prevById.find(col.id);
                    col.likes = (prevIt != prevById.end() && prevIt->second.likes > 0)
                                    ? prevIt->second.likes
                                    : 1;
                    modifiedPayload = true;
                } else if (cachedTimestampUntrusted || generatedAt > communityGeneratedAt_) {
                    likedSet_.erase(col.id);
                    likedIds_.erase(
                        std::remove(likedIds_.begin(), likedIds_.end(), col.id),
                        likedIds_.end());
                    likesReconciled = true;
                }
            }
        }
        if (likesReconciled) {
            std::string localSaveErr;
            saveLocalLocked(localCollections_, likedIds_, localSaveErr);
        }

        sortCommunityCollections(parsed);
        std::string saveErr;
        const std::string cachePayload =
            modifiedPayload ? serializeCommunityIndex(parsed, generatedAt) : res.body;
        const std::string etagToPersist =
            (cand.source == CommunityRefreshSource::PrimaryCdn ||
             cand.source == CommunityRefreshSource::LiveWorker)
                ? res.etag
                : std::string();
        saveCommunityCacheLocked(cachePayload, etagToPersist, saveErr);
        const size_t count = parsed.size();
        communityCollections_ = std::move(parsed);
        communityGeneratedAt_ = generatedAt;
        if (!etagToPersist.empty()) {
            communityEtag_ = etagToPersist;
            communityEtagUrl_ = cand.url;
        }
        lastRefreshSource_ = cand.source;
        lastRefreshError_.clear();
        ++generation_;
        log_msg("[collections] refreshed %zu collections from %s (source=%s generated_at=%lld)\n",
                count, urlHostForDisplay(cand.url).c_str(),
                communityRefreshSourceName(cand.source),
                static_cast<long long>(generatedAt));
        return FetchOutcome::Updated;
    };

    std::string combinedErr;
    bool sawOlderSnapshot = false;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const Candidate& cand = candidates[i];
        const bool allowEtag =
            (!etagUrl.empty() && etagUrl == cand.url) ||
            (etagUrl.empty() && i == 0);
        std::string stepErr;
        const FetchOutcome outcome = tryFetch(cand, allowEtag, stepErr);
        if (outcome == FetchOutcome::Updated)
            return true;
        if (outcome == FetchOutcome::NotModified) {
            std::lock_guard<std::mutex> lock(mutex_);
            lastRefreshSource_ = cand.source;
            lastRefreshError_.clear();
            return true;
        }
        if (outcome == FetchOutcome::OlderThanCache) {
            sawOlderSnapshot = true;
            continue;
        }
        if (!stepErr.empty()) {
            if (!combinedErr.empty())
                combinedErr += "; ";
            combinedErr += urlHostForDisplay(cand.url) + ": " + stepErr;
        }
    }

    if (sawOlderSnapshot) {
        std::lock_guard<std::mutex> lock(mutex_);
        lastRefreshSource_ = CommunityRefreshSource::CacheOnly;
        lastRefreshError_.clear();
        log_msg("[collections] kept newer local cache (generated_at=%lld)\n",
                static_cast<long long>(communityGeneratedAt_));
        return true;
    }

    outError = combinedErr.empty()
                   ? "No community collection endpoints configured."
                   : combinedErr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lastRefreshSource_ = CommunityRefreshSource::None;
        lastRefreshError_ = outError;
    }
    log_msg("[collections] all community endpoints failed: %s\n", outError.c_str());
    return false;
}

UserCollectionsService::HttpResult UserCollectionsService::performHttp(
    const HttpRequest& req) const {
    HttpTransport fn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = httpTransport_;
    }
    if (fn)
        return fn(req);
    return defaultCurlTransport(req);
}

UserCollectionsService::HttpResult UserCollectionsService::performSignedRequest(
    const std::string& method,
    const std::string& apiPath,
    const std::string& body,
    const std::string& proxyUrl,
    std::string& outError) {
    HttpResult res;
    if (!identity_) {
        outError = "Identity service is not configured.";
        res.error = outError;
        return res;
    }

    std::string baseUrl;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        baseUrl = apiBaseUrl_;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        const int64_t localNow = static_cast<int64_t>(std::time(nullptr));
        SignedHeaders sig;
        if (!identity_->signRequest(method, apiPath, body, sig, outError, localNow)) {
            res.error = outError;
            return res;
        }

        HttpRequest req;
        req.method = method;
        req.url = baseUrl + apiPath;
        req.body = body;
        req.proxyUrl = proxyUrl;
        if (!body.empty())
            req.headers.push_back("Content-Type: application/json");
        req.headers.push_back("X-PubKey: " + sig.pubkey);
        req.headers.push_back("X-Timestamp: " + sig.timestamp);
        req.headers.push_back("X-Signature: " + sig.signature);

        res = performHttp(req);
        if (!res.error.empty()) {
            log_msg("[collections] %s %s failed curl=%d http=%ld error=%s\n",
                    method.c_str(), apiPath.c_str(), res.curlCode,
                    res.status, res.error.c_str());
            outError = res.error;
            return res;
        }
        if (res.status < 200 || res.status >= 300) {
            log_msg("[collections] %s %s http=%ld\n",
                    method.c_str(), apiPath.c_str(), res.status);
        }

        int64_t serverTime = 0;
        if (attempt == 0 && res.status == 401 &&
            extractClockSkewServerTime(res.body, serverTime)) {
            identity_->setClockOffsetSec(serverTime - localNow);
            continue;
        }
        break;
    }
    return res;
}

bool UserCollectionsService::publishCollection(const std::string& id,
                                               const std::string& proxyUrl,
                                               std::string& outError) {
    outError.clear();
    if (!identity_) {
        outError = "Identity service is not configured.";
        return false;
    }

    UserCollection col;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = std::find_if(localCollections_.begin(), localCollections_.end(),
                               [&](const UserCollection& c) { return c.id == id; });
        if (it == localCollections_.end()) {
            outError = "Collection not found.";
            return false;
        }
        col = *it;
    }

    std::string author = col.author;
    if (trimAsciiSpace(author).empty())
        author = identity_->author();

    std::string cleanTitle, cleanDesc, cleanAuthor;
    if (!validateCollectionFields(col.title, col.description, author, true,
                                  cleanTitle, cleanDesc, cleanAuthor, outError)) {
        return false;
    }
    std::vector<std::string> cleanIds;
    if (!normalizeTitleIdList(col.titleIds, true, cleanIds, outError))
        return false;
    std::unordered_map<std::string, std::string> cleanNotes;
    if (!normalizeNotesMap(col.notes, cleanIds, cleanNotes, outError))
        return false;

    const bool isUpdate = col.published && !col.remoteId.empty() &&
                          isValidCollectionId(col.remoteId);
    const std::string method = isUpdate ? "PUT" : "POST";
    const std::string apiPath = isUpdate
        ? ("/v1/collections/" + col.remoteId)
        : std::string("/v1/collections");

    Json payload = Json::object();
    if (!isUpdate)
        payload["id"] = col.id;
    payload["title"] = cleanTitle;
    payload["description"] = cleanDesc;
    payload["author"] = cleanAuthor;
    payload["title_ids"] = cleanIds;
    payload["notes"] = notesToJson(cleanNotes, cleanIds);
    const std::string rawBody = payload.dump();
    if (rawBody.size() > kMaxRequestBodyBytes) {
        outError = "Collection payload exceeds 32 KiB limit.";
        return false;
    }

    const HttpResult res = performSignedRequest(method, apiPath, rawBody, proxyUrl, outError);
    if (!res.error.empty())
        return false;
    if (res.status < 200 || res.status >= 300) {
        outError = extractErrorMessage(res.body, res.status);
        return false;
    }

    const Json resp = Json::parse(res.body, nullptr, false);
    if (!resp.is_object()) {
        outError = "Server returned invalid JSON.";
        return false;
    }
    CommunityCollection remote;
    if (!parseCommunityEntry(resp, remote, outError))
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it != next.end()) {
        it->published = true;
        it->remoteId = remote.id;
        it->remoteUpdatedAt = remote.updatedAt;
        it->remoteLikes = remote.likes;
        it->updatedAt = remote.updatedAt > 0 ? remote.updatedAt : it->updatedAt;
        if (!saveLocalLocked(next, likedIds_, outError))
            return false;
        localCollections_ = std::move(next);
    }
    recentlyUnpublished_.erase(remote.id);
    upsertCommunityInMemoryLocked(remote);
    ++generation_;
    return true;
}

bool UserCollectionsService::unpublishCollection(const std::string& id,
                                                 const std::string& proxyUrl,
                                                 std::string& outError) {
    outError.clear();
    std::string remoteId;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = std::find_if(localCollections_.begin(), localCollections_.end(),
                               [&](const UserCollection& c) { return c.id == id; });
        if (it == localCollections_.end()) {
            outError = "Collection not found.";
            return false;
        }
        if (!it->published || it->remoteId.empty()) {
            outError = "Collection is not published.";
            return false;
        }
        remoteId = it->remoteId;
    }

    const std::string apiPath = "/v1/collections/" + remoteId;
    const HttpResult res = performSignedRequest("DELETE", apiPath, "", proxyUrl, outError);
    if (!res.error.empty())
        return false;
    // If the collection was already removed server-side (e.g. moderation or another device),
    // treat 404 as already unpublished so the local collection doesn't get stuck published.
    if (res.status != 404 && (res.status < 200 || res.status >= 300)) {
        outError = extractErrorMessage(res.body, res.status);
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UserCollection> next = localCollections_;
    std::vector<std::string> nextLiked = likedIds_;
    nextLiked.erase(std::remove(nextLiked.begin(), nextLiked.end(), remoteId),
                    nextLiked.end());
    auto it = std::find_if(next.begin(), next.end(),
                           [&](const UserCollection& c) { return c.id == id; });
    if (it != next.end()) {
        it->published = false;
        it->remoteId.clear();
        it->remoteUpdatedAt = 0;
        it->remoteLikes = 0;
        if (!saveLocalLocked(next, nextLiked, outError))
            return false;
        localCollections_ = std::move(next);
        likedIds_ = std::move(nextLiked);
        likedSet_.erase(remoteId);
    } else if (nextLiked.size() != likedIds_.size()) {
        if (!saveLocalLocked(next, nextLiked, outError))
            return false;
        likedIds_ = std::move(nextLiked);
        likedSet_.erase(remoteId);
    }
    if (communityGeneratedAt_ > 0)
        recentlyUnpublished_[remoteId] = communityGeneratedAt_;
    removeCommunityInMemoryLocked(remoteId);
    ++generation_;
    return true;
}

bool UserCollectionsService::setCommunityLike(const std::string& collectionId,
                                              bool like,
                                              const std::string& proxyUrl,
                                              std::string& outError) {
    outError.clear();
    if (!isValidCollectionId(collectionId)) {
        outError = "Invalid collection ID.";
        return false;
    }

    const std::string method = like ? "POST" : "DELETE";
    const std::string apiPath = "/v1/collections/" + collectionId + "/like";
    const HttpResult res = performSignedRequest(method, apiPath, "", proxyUrl, outError);
    if (!res.error.empty())
        return false;
    if (res.status < 200 || res.status >= 300) {
        outError = extractErrorMessage(res.body, res.status);
        return false;
    }

    std::optional<int64_t> serverLikes;
    bool serverLiked = like;
    const Json resp = Json::parse(res.body, nullptr, false);
    if (resp.is_object()) {
        if (resp.contains("likes") && resp["likes"].is_number_integer())
            serverLikes = std::max<int64_t>(0, resp["likes"].get<int64_t>());
        if (resp.contains("liked") && resp["liked"].is_boolean())
            serverLiked = resp["liked"].get<bool>();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> nextLiked = likedIds_;
    auto it = std::find(nextLiked.begin(), nextLiked.end(), collectionId);
    if (serverLiked && it == nextLiked.end())
        nextLiked.push_back(collectionId);
    else if (!serverLiked && it != nextLiked.end())
        nextLiked.erase(it);

    std::vector<UserCollection> nextLocal = localCollections_;
    if (serverLikes.has_value()) {
        for (UserCollection& local : nextLocal) {
            if (local.remoteId == collectionId)
                local.remoteLikes = *serverLikes;
        }
    }

    if (!saveLocalLocked(nextLocal, nextLiked, outError))
        return false;

    localCollections_ = std::move(nextLocal);
    likedIds_ = std::move(nextLiked);
    likedSet_.clear();
    likedSet_.insert(likedIds_.begin(), likedIds_.end());

    if (serverLikes.has_value()) {
        bool updatedCommunity = false;
        for (CommunityCollection& col : communityCollections_) {
            if (col.id == collectionId) {
                col.likes = *serverLikes;
                updatedCommunity = true;
                break;
            }
        }
        if (updatedCommunity) {
            sortCommunityCollections(communityCollections_);
            // Persist updated like count to community_index.json so restart never
            // displays liked=true with stale likes=0 (BUG-087 #8).
            // Keep communityGeneratedAt_ tied to the actual snapshot timestamp.
            std::string cacheErr;
            saveCommunityCacheLocked(
                serializeCommunityIndex(communityCollections_, communityGeneratedAt_),
                "",
                cacheErr);
        }
    }
    ++generation_;
    return true;
}

bool UserCollectionsService::reportCommunityCollection(
    const std::string& collectionId,
    const std::string& reason,
    const std::string& proxyUrl,
    std::string& outError,
    bool* outAlreadyReported) {
    outError.clear();
    if (outAlreadyReported)
        *outAlreadyReported = false;
    if (!isValidCollectionId(collectionId)) {
        outError = "Invalid collection ID.";
        return false;
    }
    const std::string normReason = lowerAscii(trimAsciiSpace(reason));
    if (normReason != "spam" && normReason != "offensive" &&
        normReason != "links" && normReason != "broken") {
        outError = "Invalid report reason.";
        return false;
    }

    Json payload = Json::object();
    payload["reason"] = normReason;
    const std::string apiPath = "/v1/collections/" + collectionId + "/report";
    const HttpResult res =
        performSignedRequest("POST", apiPath, payload.dump(), proxyUrl, outError);
    if (!res.error.empty())
        return false;
    if (res.status < 200 || res.status >= 300) {
        outError = extractErrorMessage(res.body, res.status);
        return false;
    }
    if (outAlreadyReported) {
        const Json resp = Json::parse(res.body, nullptr, false);
        if (resp.is_object() && resp.contains("already_reported") &&
            resp["already_reported"].is_boolean()) {
            *outAlreadyReported = resp["already_reported"].get<bool>();
        }
    }
    return true;
}

std::string UserCollectionsService::buildShareUrl(
    const std::string& collectionId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const UserCollection& col : localCollections_) {
        if (col.id == collectionId) {
            if (col.published && !col.remoteId.empty())
                return apiBaseUrl_ + "/v1/collections/" + col.remoteId;
            return "pipensx://collection/" + col.id;
        }
    }
    for (const CommunityCollection& col : communityCollections_) {
        if (col.id == collectionId)
            return apiBaseUrl_ + "/v1/collections/" + col.id;
    }
    return "pipensx://collection/" + collectionId;
}

bool UserCollectionsService::saveLocalLocked(
    const std::vector<UserCollection>& collections,
    const std::vector<std::string>& likedIds,
    std::string& outError) const {
    const std::string content = serializeLocalStore(collections, likedIds);
    return atomicWriteFile(path_, content, "user collections", outError);
}

bool UserCollectionsService::saveCommunityCacheLocked(
    const std::string& rawJson,
    const std::string& etag,
    std::string& outError) const {
    if (!atomicWriteFile(communityCachePath_, rawJson, "community index cache", outError))
        return false;
    if (!etag.empty()) {
        std::string etagErr;
        atomicWriteFile(communityEtagPath_, etag + "\n", "community index etag", etagErr);
    }
    return true;
}

void UserCollectionsService::upsertCommunityInMemoryLocked(
    const CommunityCollection& col) {
    auto it = std::find_if(communityCollections_.begin(), communityCollections_.end(),
                           [&](const CommunityCollection& c) { return c.id == col.id; });
    if (it != communityCollections_.end())
        *it = col;
    else
        communityCollections_.push_back(col);
    sortCommunityCollections(communityCollections_);
    std::string cacheErr;
    saveCommunityCacheLocked(
        serializeCommunityIndex(communityCollections_, communityGeneratedAt_),
        "", cacheErr);
}

void UserCollectionsService::removeCommunityInMemoryLocked(
    const std::string& id) {
    auto it = std::find_if(communityCollections_.begin(), communityCollections_.end(),
                           [&](const CommunityCollection& c) { return c.id == id; });
    if (it != communityCollections_.end()) {
        communityCollections_.erase(it);
        std::string cacheErr;
        saveCommunityCacheLocked(
            serializeCommunityIndex(communityCollections_, communityGeneratedAt_),
            "", cacheErr);
    }
}

} // namespace pipensx
