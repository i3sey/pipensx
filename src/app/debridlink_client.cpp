#include "../core/client_identity.h"
#include "curl_handle_pool.hpp"
#include "curl_https.hpp"
#include "debridlink_client.hpp"

#include <borealis/extern/nlohmann/json.hpp>

#include <curl/curl.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

extern "C" {
#include "../core/util.h"
}

namespace pipensx {
namespace {

using Json = nlohmann::json;

constexpr const char* kBaseUrl = "https://debrid-link.com/api/v2";

size_t writeBody(char* data, size_t size, size_t count, void* user) {
    auto* body = static_cast<std::string*>(user);
    body->append(data, size * count);
    return size * count;
}

std::string logEndpoint(const std::string& url) {
    const char* host = "https://debrid-link.com";
    size_t hostLen = std::strlen(host);
    if (url.compare(0, hostLen, host) == 0)
        return url.substr(hostLen);
    return url;
}

std::string urlEncode(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

bool curlTransport(CurlHandlePool<2>& pool, const DlHttpRequest& request,
                   DlHttpResponse& response, std::string& error) {
    const std::string endpoint = logEndpoint(request.url);
    log_msg("[debridlink] %s %s\n", request.method.c_str(), endpoint.c_str());
    auto lease = pool.acquire();
    CURL* curl = lease.get();
    if (!curl) {
        error = "Unable to initialize HTTP.";
        return false;
    }
    curl_slist* headers = nullptr;
    curl_mime* mime = nullptr;
    std::string auth = "Authorization: Bearer " + request.apiKey;
    headers = curl_slist_append(headers, auth.c_str());
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 2L);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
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

    if (!request.uploadFilePath.empty()) {
        mime = curl_mime_init(curl);
        curl_mimepart* filePart = curl_mime_addpart(mime);
        curl_mime_name(filePart, "file");
        curl_mime_filedata(filePart, request.uploadFilePath.c_str());
        curl_mimepart* asyncPart = curl_mime_addpart(mime);
        curl_mime_name(asyncPart, "async");
        curl_mime_data(asyncPart, "true", CURL_ZERO_TERMINATED);
        curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    } else if (request.method == "POST") {
        if (!request.body.empty()) {
            headers = curl_slist_append(headers,
                "Content-Type: application/x-www-form-urlencoded");
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
        } else {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
        }
    } else if (request.method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    if (mime)
        curl_mime_free(mime);
    curl_slist_free_all(headers);
    if (result != CURLE_OK)
        error = std::string("Debrid-Link request failed: ") +
                curl_easy_strerror(result);
    log_msg("[debridlink] %s %s -> HTTP %ld (%s)\n",
            request.method.c_str(), endpoint.c_str(), response.status,
            result == CURLE_OK ? "ok" : curl_easy_strerror(result));
    return result == CURLE_OK;
}

DlTransport makeCurlTransport() {
    auto pool = std::make_shared<CurlHandlePool<2>>();
    return [pool](const DlHttpRequest& request,
                  DlHttpResponse& response, std::string& error) {
        return curlTransport(*pool, request, response, error);
    };
}

bool parseJson(const std::string& text, Json& root, std::string& error) {
    root = Json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Debrid-Link returned an invalid response.";
        return false;
    }
    return true;
}

std::string mapErrorCode(const std::string& code) {
    if (code == "badToken" || code == "unauthorized")
        return "Debrid-Link key rejected - relink in Settings.";
    if (code == "freeServerOverload" || code == "maxTorrent" ||
        code == "maxLink")
        return "Debrid-Link account limit reached — remove old torrents and retry.";
    if (code == "notFree" || code == "needPremium")
        return "Debrid-Link premium is required — free accounts cannot add torrents.";
    return code.empty() ? "Debrid-Link request failed." : code;
}

bool checkEnvelope(const Json& root, std::string& error) {
    if (root.contains("success") && root["success"].is_boolean()) {
        if (!root["success"].get<bool>()) {
            std::string code;
            if (root.contains("error") && root["error"].is_string())
                code = root["error"].get<std::string>();
            error = mapErrorCode(code);
            return false;
        }
        return true;
    }
    error = "Debrid-Link returned an invalid response.";
    return false;
}

bool checkHttpStatus(const DlHttpResponse& response, std::string& error) {
    if (response.status >= 200 && response.status < 300)
        return true;
    if (response.status == 401 || response.status == 403) {
        error = "Debrid-Link key rejected - relink in Settings.";
        return false;
    }
    if (response.status == 429) {
        error = "Debrid-Link rate limit — retry shortly.";
        return false;
    }
    Json root = Json::parse(response.body, nullptr, false);
    if (!root.is_discarded() && root.is_object() &&
        root.contains("error") && root["error"].is_string()) {
        error = mapErrorCode(root["error"].get<std::string>());
        return false;
    }
    error = "Debrid-Link request failed (HTTP " +
            std::to_string(response.status) + ").";
    return false;
}

bool readIdField(const Json& obj, const char* key, std::string& out) {
    if (!obj.contains(key))
        return false;
    if (obj[key].is_string()) {
        out = obj[key].get<std::string>();
        return !out.empty();
    }
    if (obj[key].is_number_integer()) {
        out = std::to_string(obj[key].get<int64_t>());
        return true;
    }
    return false;
}

} // namespace

DlClient::DlClient(std::string apiKey, DlTransport transport)
    : apiKey_(std::move(apiKey)),
      transport_(transport ? std::move(transport) : makeCurlTransport()) {}

const std::string& DlClient::apiKey() const { return apiKey_; }

bool DlClient::parseAccountResponse(const std::string& json,
                                    std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!checkEnvelope(root, error))
        return false;
    if (!root.contains("value") || !root["value"].is_object()) {
        error = "Debrid-Link returned an invalid account response.";
        return false;
    }
    const Json& val = root["value"];
    if (val.contains("accountType") && val["accountType"].is_number_integer() &&
        val["accountType"].get<int>() == 0) {
        error = "Debrid-Link premium is required — free accounts cannot add torrents.";
        return false;
    }
    return true;
}

bool DlClient::parseAddResponse(const std::string& json,
                                std::string& torrentId,
                                std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!checkEnvelope(root, error))
        return false;
    if (!root.contains("value") || !root["value"].is_object() ||
        !readIdField(root["value"], "id", torrentId)) {
        error = "Debrid-Link did not return a torrent id.";
        return false;
    }
    return true;
}

bool DlClient::parseSeedboxList(const std::string& json,
                                const std::string& torrentId,
                                DlTorrentInfo& info,
                                std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!checkEnvelope(root, error))
        return false;
    if (!root.contains("value") || !root["value"].is_array()) {
        error = "Debrid-Link returned an invalid seedbox list.";
        return false;
    }
    const Json* found = nullptr;
    for (const Json& item : root["value"]) {
        if (!item.is_object())
            continue;
        std::string itemId;
        if (readIdField(item, "id", itemId) &&
            (torrentId.empty() || itemId == torrentId)) {
            found = &item;
            break;
        }
    }
    if (!found) {
        error = "Debrid-Link torrent not found.";
        return false;
    }
    info = DlTorrentInfo{};
    readIdField(*found, "id", info.id);
    if (found->contains("name") && (*found)["name"].is_string())
        info.name = (*found)["name"].get<std::string>();
    if (found->contains("totalSize") && (*found)["totalSize"].is_number())
        info.bytes = (*found)["totalSize"].get<uint64_t>();
    if (found->contains("downloadPercent") &&
        (*found)["downloadPercent"].is_number())
        info.progress = (*found)["downloadPercent"].get<double>();
    if (found->contains("status") && (*found)["status"].is_number_integer())
        info.status = (*found)["status"].get<int>();

    if (found->contains("files") && (*found)["files"].is_array()) {
        for (const Json& f : (*found)["files"]) {
            if (!f.is_object())
                continue;
            DlFile file;
            readIdField(f, "id", file.id);
            if (f.contains("name") && f["name"].is_string())
                file.name = f["name"].get<std::string>();
            if (f.contains("downloadUrl") && f["downloadUrl"].is_string())
                file.downloadUrl = f["downloadUrl"].get<std::string>();
            if (f.contains("size") && f["size"].is_number())
                file.bytes = f["size"].get<uint64_t>();
            if (f.contains("downloadPercent") &&
                f["downloadPercent"].is_number())
                file.downloadPercent = f["downloadPercent"].get<double>();
            if (file.id.empty())
                file.id = file.downloadUrl;
            info.files.push_back(std::move(file));
        }
    }
    return true;
}

bool DlClient::validateKey(std::string& error) {
    DlHttpRequest req{"GET", std::string(kBaseUrl) + "/account/infos",
                      apiKey_, {}, {}};
    DlHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseAccountResponse(resp.body, error);
}

bool DlClient::createFromMagnet(const std::string& magnet,
                                std::string& torrentId,
                                std::string& error) {
    DlHttpRequest req{
        "POST",
        std::string(kBaseUrl) + "/seedbox/add",
        apiKey_,
        "url=" + urlEncode(magnet) + "&async=true",
        {},
    };
    DlHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseAddResponse(resp.body, torrentId, error);
}

bool DlClient::createFromFile(const std::string& torrentPath,
                              std::string& torrentId,
                              std::string& error) {
    DlHttpRequest req{
        "POST",
        std::string(kBaseUrl) + "/seedbox/add",
        apiKey_,
        {},
        torrentPath,
    };
    DlHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseAddResponse(resp.body, torrentId, error);
}

bool DlClient::fetchInfo(const std::string& torrentId, DlTorrentInfo& info,
                         std::string& error) {
    DlHttpRequest req{
        "GET",
        std::string(kBaseUrl) + "/seedbox/list?ids=" + urlEncode(torrentId),
        apiKey_,
        {},
        {},
    };
    DlHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseSeedboxList(resp.body, torrentId, info, error);
}

bool DlClient::remove(const std::string& torrentId, std::string& error) {
    DlHttpRequest req{
        "DELETE",
        std::string(kBaseUrl) + "/seedbox/" + urlEncode(torrentId) + "/remove",
        apiKey_,
        {},
        {},
    };
    DlHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    Json root;
    if (!parseJson(resp.body, root, error))
        return false;
    return checkEnvelope(root, error);
}

} // namespace pipensx
