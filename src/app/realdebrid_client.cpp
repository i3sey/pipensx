#include "../core/client_identity.h"
#include "realdebrid_client.hpp"
#include "curl_handle_pool.hpp"
#include "curl_https.hpp"

#include <borealis/extern/nlohmann/json.hpp>

#include <curl/curl.h>

#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>

extern "C" {
#include "../core/util.h"
}

namespace pipensx {
namespace {

using Json = nlohmann::json;

constexpr const char* kBaseUrl = "https://api.real-debrid.com/rest/1.0";

size_t writeBody(char* data, size_t size, size_t count, void* user) {
    auto* body = static_cast<std::string*>(user);
    body->append(data, size * count);
    return size * count;
}

bool curlTransport(CurlHandlePool<2>& pool, const RdHttpRequest& request,
                   RdHttpResponse& response, std::string& error) {
    std::string endpoint = request.url;
    size_t baseLen = std::strlen(kBaseUrl);
    if (endpoint.compare(0, baseLen, kBaseUrl) == 0)
        endpoint = endpoint.substr(baseLen);
    log_msg("[realdebrid] %s %s\n", request.method.c_str(), endpoint.c_str());
    auto lease = pool.acquire();
    CURL* curl = lease.get();
    if (!curl) {
        error = "Unable to initialize HTTP.";
        return false;
    }
    curl_slist* headers = nullptr;
    std::string auth = "Authorization: Bearer " + request.apiKey;
    headers = curl_slist_append(headers, auth.c_str());
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 2L);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curlPinHttpsOnly(curl);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
    curlApplyTrustedSsl(curl);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);

    if (request.method == "POST") {
        if (!request.body.empty()) {
            headers = curl_slist_append(headers,
                "Content-Type: application/x-www-form-urlencoded");
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
        } else {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
        }
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    } else if (request.method == "PUT") {
        if (!request.uploadFilePath.empty()) {
            FILE* file = fopen(request.uploadFilePath.c_str(), "rb");
            if (!file) {
                error = "Unable to open torrent file for upload.";
                curl_slist_free_all(headers);
                return false;
            }
            fseek(file, 0, SEEK_END);
            long fileSize = ftell(file);
            rewind(file);
            curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(curl, CURLOPT_READDATA, file);
            curl_easy_setopt(curl, CURLOPT_INFILESIZE, fileSize);
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            CURLcode result = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
            fclose(file);
            curl_slist_free_all(headers);
            if (result != CURLE_OK)
                error = std::string("Real-Debrid request failed: ") +
                        curl_easy_strerror(result);
            log_msg("[realdebrid] %s %s -> HTTP %ld (%s)\n",
                    request.method.c_str(), endpoint.c_str(), response.status,
                    result == CURLE_OK ? "ok" : curl_easy_strerror(result));
            return result == CURLE_OK;
        }
    } else if (request.method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }

    CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    curl_slist_free_all(headers);
    if (result != CURLE_OK)
        error = std::string("Real-Debrid request failed: ") +
                curl_easy_strerror(result);
    log_msg("[realdebrid] %s %s -> HTTP %ld (%s)\n",
            request.method.c_str(), endpoint.c_str(), response.status,
            result == CURLE_OK ? "ok" : curl_easy_strerror(result));
    return result == CURLE_OK;
}

RdTransport makeCurlTransport() {
    auto pool = std::make_shared<CurlHandlePool<2>>();
    return [pool](const RdHttpRequest& request,
                  RdHttpResponse& response, std::string& error) {
        return curlTransport(*pool, request, response, error);
    };
}

bool parseJson(const std::string& text, Json& root, std::string& error) {
    root = Json::parse(text, nullptr, false);
    if (root.is_discarded()) {
        error = "Real-Debrid returned an invalid response.";
        return false;
    }
    return true;
}

bool readStringField(const Json& obj, const char* key, std::string& value) {
    if (obj.contains(key) && obj[key].is_string()) {
        value = obj[key].get<std::string>();
        return true;
    }
    return false;
}

bool readNumberField(const Json& obj, const char* key, uint64_t& value) {
    if (obj.contains(key) && obj[key].is_number()) {
        value = obj[key].get<uint64_t>();
        return true;
    }
    return false;
}

bool checkAuthError(const std::string& body, long status,
                    std::string& error) {
    if (status == 204)
        return true;
    if (status < 200 || status >= 300) {
        std::string detail;
        Json root;
        if (parseJson(body, root, error) && root.is_object()) {
            if (root.contains("error") && root["error"].is_string())
                detail = root["error"].get<std::string>();
            else {
                uint64_t code = 0;
                if (readNumberField(root, "error_code", code))
                    detail = "error_code " + std::to_string(code);
            }
        }
        if (status == 401 || status == 403)
            error = "Real-Debrid key rejected - relink in Settings.";
        else
            error = detail.empty()
                ? "Real-Debrid request failed (HTTP " +
                  std::to_string(status) + ")."
                : detail;
        log_msg("[realdebrid] error HTTP %ld: %s\n", status,
                detail.empty() ? error.c_str() : detail.c_str());
        return false;
    }
    return true;
}

} // namespace

RdClient::RdClient(std::string apiKey, RdTransport transport)
    : apiKey_(std::move(apiKey)),
      transport_(transport ? std::move(transport) : makeCurlTransport()) {}

const std::string& RdClient::apiKey() const { return apiKey_; }

bool RdClient::parseUserResponse(const std::string& json, std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!root.is_object() || !root.contains("id")) {
        error = "Real-Debrid key is not valid.";
        return false;
    }
    return true;
}

bool RdClient::parseAddMagnetResponse(const std::string& json,
                                      std::string& torrentId,
                                      std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!root.is_object()) {
        error = "Real-Debrid did not return a torrent id.";
        return false;
    }
    if (!readStringField(root, "id", torrentId)) {
        error = "Real-Debrid did not return a torrent id.";
        return false;
    }
    return true;
}

bool RdClient::parseAddTorrentResponse(const std::string& json,
                                       std::string& torrentId,
                                       std::string& error) {
    return parseAddMagnetResponse(json, torrentId, error);
}

bool RdClient::parseInfo(const std::string& json, RdTorrentInfo& info,
                         std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!root.is_object()) {
        error = "Real-Debrid returned an invalid torrent entry.";
        return false;
    }
    info = RdTorrentInfo{};
    if (!readStringField(root, "id", info.id)) {
        error = "Real-Debrid returned an invalid torrent entry.";
        return false;
    }
    readStringField(root, "hash", info.hash);
    readStringField(root, "filename", info.filename);
    readNumberField(root, "bytes", info.bytes);
    // Real-Debrid documents progress as an integer percent 0..100. Always
    // scale — a bare "> 1.0" guard would treat progress=1 (1%) as 100%.
    if (root.contains("progress") && root["progress"].is_number()) {
        info.progress = root["progress"].get<double>() / 100.0;
        if (info.progress < 0.0)
            info.progress = 0.0;
        if (info.progress > 1.0)
            info.progress = 1.0;
    }
    readStringField(root, "status", info.status);
    if (root.contains("files") && root["files"].is_array()) {
        for (const Json& file : root["files"]) {
            if (!file.is_object())
                continue;
            RdFile entry;
            readStringField(file, "path", entry.path);
            if (file.contains("id")) {
                if (file["id"].is_number())
                    entry.id = std::to_string(file["id"].get<uint64_t>());
                else if (file["id"].is_string())
                    entry.id = file["id"].get<std::string>();
            }
            readNumberField(file, "bytes", entry.bytes);
            if (file.contains("selected") && file["selected"].is_number_integer()) {
                if (file["selected"] == 0)
                    entry.selected = 0;
                else if (file["selected"] == 1)
                    entry.selected = 1;
            }
            info.files.push_back(std::move(entry));
        }
    }
    if (root.contains("links") && root["links"].is_array()) {
        for (const Json& link : root["links"])
            if (link.is_string())
                info.links.push_back(link.get<std::string>());
    }
    return true;
}

bool RdClient::parseTorrentList(const std::string& json,
                                std::vector<RdTorrentInfo>& torrents,
                                std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!root.is_array()) {
        error = "Real-Debrid returned an invalid torrent list.";
        return false;
    }
    torrents.clear();
    torrents.reserve(root.size());
    for (const Json& row : root) {
        if (!row.is_object())
            continue;
        RdTorrentInfo info;
        if (!readStringField(row, "id", info.id) ||
            !readStringField(row, "hash", info.hash))
            continue;
        readStringField(row, "filename", info.filename);
        readStringField(row, "status", info.status);
        readNumberField(row, "bytes", info.bytes);
        if (row.contains("progress") && row["progress"].is_number()) {
            info.progress = row["progress"].get<double>() / 100.0;
            if (info.progress < 0.0) info.progress = 0.0;
            if (info.progress > 1.0) info.progress = 1.0;
        }
        if (row.contains("links") && row["links"].is_array()) {
            for (const Json& link : row["links"])
                if (link.is_string())
                    info.links.push_back(link.get<std::string>());
        }
        torrents.push_back(std::move(info));
    }
    return true;
}

bool RdClient::parseUnrestrict(const std::string& json, RdUnrestrict& out,
                               std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!root.is_object()) {
        error = "Real-Debrid returned an invalid unrestrict response.";
        return false;
    }
    out = RdUnrestrict{};
    if (root.contains("download") && root["download"].is_string())
        out.url = root["download"].get<std::string>();
    else if (root.contains("link") && root["link"].is_string())
        out.url = root["link"].get<std::string>();
    if (out.url.empty()) {
        error = "Real-Debrid did not return a download link.";
        return false;
    }
    readStringField(root, "filename", out.filename);
    readStringField(root, "mimeType", out.mimeType);
    readNumberField(root, "filesize", out.filesize);
    return true;
}

bool RdClient::validateKey(std::string& error) {
    RdHttpRequest request;
    request.method = "GET";
    request.url = std::string(kBaseUrl) + "/user";
    request.apiKey = apiKey_;
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    return parseUserResponse(response.body, error);
}

bool RdClient::createFromMagnet(const std::string& magnet,
                                std::string& torrentId,
                                std::string& error) {
    char* escaped = curl_easy_escape(nullptr, magnet.c_str(),
                                     static_cast<int>(magnet.size()));
    if (!escaped) {
        error = "Unable to encode magnet link.";
        return false;
    }
    RdHttpRequest request;
    request.method = "POST";
    request.url = std::string(kBaseUrl) + "/torrents/addMagnet";
    request.apiKey = apiKey_;
    request.body = std::string("magnet=") + escaped;
    curl_free(escaped);
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    return parseAddMagnetResponse(response.body, torrentId, error);
}

bool RdClient::createFromFile(const std::string& torrentPath,
                              std::string& torrentId,
                              std::string& error) {
    RdHttpRequest request;
    request.method = "PUT";
    request.url = std::string(kBaseUrl) + "/torrents/addTorrent";
    request.apiKey = apiKey_;
    request.uploadFilePath = torrentPath;
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    return parseAddTorrentResponse(response.body, torrentId, error);
}

bool RdClient::findTorrentByHash(const std::string& hash,
                                 std::string& torrentId,
                                 std::string& error) {
    torrentId.clear();
    RdHttpRequest request;
    request.method = "GET";
    request.url = std::string(kBaseUrl) + "/torrents?limit=5000";
    request.apiKey = apiKey_;
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    std::vector<RdTorrentInfo> torrents;
    if (!parseTorrentList(response.body, torrents, error))
        return false;

    auto sameHash = [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            const unsigned char ca = static_cast<unsigned char>(a[i]);
            const unsigned char cb = static_cast<unsigned char>(b[i]);
            if (std::tolower(ca) != std::tolower(cb)) return false;
        }
        return true;
    };
    auto reusable = [](const std::string& status) {
        return status != "error" && status != "magnet_error" &&
               status != "virus" && status != "dead";
    };

    // The API returns newest torrents first. Prefer a finished copy if the
    // account contains duplicates, otherwise reuse the first live entry.
    for (const RdTorrentInfo& info : torrents) {
        if (sameHash(info.hash, hash) && reusable(info.status) &&
            info.status == "downloaded") {
            torrentId = info.id;
            return true;
        }
    }
    for (const RdTorrentInfo& info : torrents) {
        if (sameHash(info.hash, hash) && reusable(info.status)) {
            torrentId = info.id;
            return true;
        }
    }
    return true;
}

bool RdClient::fetchInfo(const std::string& torrentId, RdTorrentInfo& info,
                         std::string& error) {
    RdHttpRequest request;
    request.method = "GET";
    request.url = std::string(kBaseUrl) + "/torrents/info/" + torrentId;
    request.apiKey = apiKey_;
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    return parseInfo(response.body, info, error);
}

bool RdClient::selectFiles(const std::string& torrentId,
                           const std::vector<std::string>& fileIds,
                           std::string& error,
                           bool* alreadyDone) {
    if (alreadyDone)
        *alreadyDone = false;
    std::string files;
    for (size_t i = 0; i < fileIds.size(); ++i) {
        if (i > 0)
            files += ",";
        files += fileIds[i];
    }
    RdHttpRequest request;
    request.method = "POST";
    request.url = std::string(kBaseUrl) + "/torrents/selectFiles/" + torrentId;
    request.apiKey = apiKey_;
    request.body = "files=" + files;
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    if (alreadyDone)
        *alreadyDone = response.status == 202;
    return true;
}

bool RdClient::unrestrictLink(const std::string& link, RdUnrestrict& out,
                              std::string& error) {
    char* escaped = curl_easy_escape(nullptr, link.c_str(),
                                     static_cast<int>(link.size()));
    if (!escaped) {
        error = "Unable to encode download link.";
        return false;
    }
    RdHttpRequest request;
    request.method = "POST";
    request.url = std::string(kBaseUrl) + "/unrestrict/link";
    request.apiKey = apiKey_;
    request.body = std::string("link=") + escaped;
    curl_free(escaped);
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    return parseUnrestrict(response.body, out, error);
}

bool RdClient::remove(const std::string& torrentId, std::string& error) {
    RdHttpRequest request;
    request.method = "DELETE";
    request.url = std::string(kBaseUrl) + "/torrents/delete/" + torrentId;
    request.apiKey = apiKey_;
    RdHttpResponse response;
    if (!transport_(request, response, error))
        return false;
    if (!checkAuthError(response.body, response.status, error))
        return false;
    return true;
}

} // namespace pipensx
