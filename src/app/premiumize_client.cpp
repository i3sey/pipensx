#include "../core/client_identity.h"
#include "curl_handle_pool.hpp"
#include "curl_https.hpp"
#include "premiumize_client.hpp"

#include <borealis/extern/nlohmann/json.hpp>

#include <curl/curl.h>

#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>

extern "C" {
#include "../core/util.h"
}

namespace pipensx {
namespace {

using Json = nlohmann::json;

constexpr const char* kBaseUrl = "https://www.premiumize.me/api";

size_t writeBody(char* data, size_t size, size_t count, void* user) {
    auto* body = static_cast<std::string*>(user);
    body->append(data, size * count);
    return size * count;
}

std::string logEndpoint(const std::string& url) {
    const char* host = "https://www.premiumize.me";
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

bool curlTransport(CurlHandlePool<2>& pool, const PmHttpRequest& request,
                   PmHttpResponse& response, std::string& error) {
    const std::string endpoint = logEndpoint(request.url);
    log_msg("[premiumize] %s %s\n", request.method.c_str(), endpoint.c_str());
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
        curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    } else if (request.method == "POST") {
        if (!request.body.empty()) {
            headers = curl_slist_append(headers,
                "Content-Type: application/x-www-form-urlencoded");
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
        } else {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
        }
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    if (mime)
        curl_mime_free(mime);
    curl_slist_free_all(headers);
    if (result != CURLE_OK)
        error = std::string("Premiumize request failed: ") +
                curl_easy_strerror(result);
    log_msg("[premiumize] %s %s -> HTTP %ld (%s)\n",
            request.method.c_str(), endpoint.c_str(), response.status,
            result == CURLE_OK ? "ok" : curl_easy_strerror(result));
    return result == CURLE_OK;
}

PmTransport makeCurlTransport() {
    auto pool = std::make_shared<CurlHandlePool<2>>();
    return [pool](const PmHttpRequest& request,
                  PmHttpResponse& response, std::string& error) {
        return curlTransport(*pool, request, response, error);
    };
}

bool parseJson(const std::string& text, Json& root, std::string& error) {
    root = Json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Premiumize returned an invalid response.";
        return false;
    }
    return true;
}

bool checkStatusEnvelope(const Json& root, std::string& error) {
    if (!root.contains("status") || !root["status"].is_string()) {
        error = "Premiumize returned an invalid response.";
        return false;
    }
    const std::string st = root["status"].get<std::string>();
    if (st == "success")
        return true;
    std::string msg;
    if (root.contains("message") && root["message"].is_string())
        msg = root["message"].get<std::string>();
    if (msg.find("Not logged in") != std::string::npos ||
        msg.find("Invalid") != std::string::npos) {
        error = "Premiumize key rejected - relink in Settings.";
    } else {
        error = msg.empty() ? "Premiumize request failed." : msg;
    }
    return false;
}

bool checkHttpStatus(const PmHttpResponse& response, std::string& error) {
    if (response.status >= 200 && response.status < 300)
        return true;
    if (response.status == 401 || response.status == 403) {
        error = "Premiumize key rejected - relink in Settings.";
        return false;
    }
    if (response.status == 429) {
        error = "Premiumize rate limit — retry shortly.";
        return false;
    }
    Json root = Json::parse(response.body, nullptr, false);
    if (!root.is_discarded() && root.is_object() &&
        root.contains("message") && root["message"].is_string()) {
        error = root["message"].get<std::string>();
        return false;
    }
    error = "Premiumize request failed (HTTP " +
            std::to_string(response.status) + ").";
    return false;
}

std::string readString(const Json& obj, const char* key) {
    if (obj.contains(key) && obj[key].is_string())
        return obj[key].get<std::string>();
    return {};
}

} // namespace

PmClient::PmClient(std::string apiKey, PmTransport transport)
    : apiKey_(std::move(apiKey)),
      transport_(transport ? std::move(transport) : makeCurlTransport()) {}

const std::string& PmClient::apiKey() const { return apiKey_; }

bool PmClient::parseAccountResponse(const std::string& json,
                                    std::string& error,
                                    int64_t nowUnixSeconds) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!checkStatusEnvelope(root, error))
        return false;
    if (root.contains("premium_until")) {
        const Json& pu = root["premium_until"];
        const int64_t now = nowUnixSeconds >= 0
            ? nowUnixSeconds
            : static_cast<int64_t>(std::time(nullptr));
        const bool expiredNumber =
            pu.is_number() &&
            (pu.get<double>() <= 0.0 ||
             (now > 0 && pu.get<double>() < static_cast<double>(now)));
        if ((pu.is_boolean() && !pu.get<bool>()) || pu.is_null() ||
            expiredNumber) {
            error = "Premiumize premium is required — free accounts cannot add torrents.";
            return false;
        }
    }
    return true;
}

bool PmClient::parseCreateResponse(const std::string& json,
                                   std::string& transferId,
                                   std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!checkStatusEnvelope(root, error))
        return false;
    transferId = readString(root, "id");
    if (transferId.empty()) {
        error = "Premiumize did not return a transfer id.";
        return false;
    }
    return true;
}

bool PmClient::parseTransferList(const std::string& json,
                                 const std::string& transferId,
                                 PmTransferInfo& info,
                                 std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!checkStatusEnvelope(root, error))
        return false;
    if (!root.contains("transfers") || !root["transfers"].is_array()) {
        error = "Premiumize returned an invalid transfer list.";
        return false;
    }
    const Json* found = nullptr;
    for (const Json& t : root["transfers"]) {
        if (!t.is_object())
            continue;
        const std::string tid = readString(t, "id");
        if (!tid.empty() && (transferId.empty() || tid == transferId)) {
            found = &t;
            break;
        }
    }
    if (!found) {
        error = "Premiumize transfer not found.";
        return false;
    }
    info = PmTransferInfo{};
    info.id = readString(*found, "id");
    info.name = readString(*found, "name");
    info.status = readString(*found, "status");
    info.message = readString(*found, "message");
    info.folderId = readString(*found, "folder_id");
    info.fileId = readString(*found, "file_id");
    if (found->contains("progress") && (*found)["progress"].is_number()) {
        double p = (*found)["progress"].get<double>();
        if (p <= 1.0 && p >= 0.0)
            p *= 100.0;
        info.progress = p;
    }
    return true;
}

bool PmClient::parseFolderList(
    const std::string& json, const std::string& prefix,
    std::vector<PmFile>& files,
    std::vector<std::pair<std::string, std::string>>& subfolders,
    std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (!checkStatusEnvelope(root, error))
        return false;
    if (!root.contains("content") || !root["content"].is_array()) {
        error = "Premiumize returned an invalid folder listing.";
        return false;
    }
    for (const Json& item : root["content"]) {
        if (!item.is_object())
            continue;
        const std::string type = readString(item, "type");
        const std::string name = readString(item, "name");
        const std::string id = readString(item, "id");
        const std::string relPath = prefix.empty() ? name : (prefix + "/" + name);
        if (type == "folder") {
            if (!id.empty())
                subfolders.emplace_back(id, relPath);
        } else if (type == "file") {
            PmFile f;
            f.id = id;
            f.path = relPath;
            f.link = readString(item, "link");
            if (item.contains("size") && item["size"].is_number())
                f.bytes = item["size"].get<uint64_t>();
            files.push_back(std::move(f));
        }
    }
    return true;
}

bool PmClient::parseItemDetails(const std::string& json,
                                PmFile& file,
                                std::string& error) {
    Json root;
    if (!parseJson(json, root, error))
        return false;
    if (root.contains("status") && root["status"].is_string() &&
        root["status"].get<std::string>() != "success") {
        return checkStatusEnvelope(root, error);
    }
    file = PmFile{};
    file.id = readString(root, "id");
    file.path = readString(root, "name");
    file.link = readString(root, "link");
    if (root.contains("size") && root["size"].is_number())
        file.bytes = root["size"].get<uint64_t>();
    if (file.link.empty()) {
        error = "Premiumize did not return a download link for the item.";
        return false;
    }
    return true;
}

bool PmClient::validateKey(std::string& error) {
    PmHttpRequest req{"GET", std::string(kBaseUrl) + "/account/info",
                      apiKey_, {}, {}};
    PmHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseAccountResponse(resp.body, error);
}

bool PmClient::createFromMagnet(const std::string& magnet,
                                std::string& transferId,
                                std::string& error) {
    PmHttpRequest req{
        "POST",
        std::string(kBaseUrl) + "/transfer/create",
        apiKey_,
        "src=" + urlEncode(magnet),
        {},
    };
    PmHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseCreateResponse(resp.body, transferId, error);
}

bool PmClient::createFromFile(const std::string& torrentPath,
                              std::string& transferId,
                              std::string& error) {
    PmHttpRequest req{
        "POST",
        std::string(kBaseUrl) + "/transfer/create",
        apiKey_,
        {},
        torrentPath,
    };
    PmHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseCreateResponse(resp.body, transferId, error);
}

bool PmClient::fetchTransfer(const std::string& transferId,
                             PmTransferInfo& info,
                             std::string& error) {
    PmHttpRequest req{"GET", std::string(kBaseUrl) + "/transfer/list",
                      apiKey_, {}, {}};
    PmHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseTransferList(resp.body, transferId, info, error);
}

bool PmClient::fetchFolderFiles(const std::string& folderId,
                                std::vector<PmFile>& files,
                                std::string& error) {
    files.clear();
    std::vector<std::pair<std::string, std::string>> queue;
    queue.emplace_back(folderId, "");
    size_t visited = 0;
    constexpr size_t kMaxFolders = 64;
    while (!queue.empty() && visited < kMaxFolders) {
        const auto current = queue.back();
        queue.pop_back();
        ++visited;
        PmHttpRequest req{
            "GET",
            std::string(kBaseUrl) + "/folder/list?id=" + urlEncode(current.first),
            apiKey_,
            {},
            {},
        };
        PmHttpResponse resp;
        if (!transport_(req, resp, error))
            return false;
        if (!checkHttpStatus(resp, error))
            return false;
        std::vector<std::pair<std::string, std::string>> sub;
        if (!parseFolderList(resp.body, current.second, files, sub, error))
            return false;
        for (auto& s : sub)
            queue.push_back(std::move(s));
    }
    return true;
}

bool PmClient::fetchItemFile(const std::string& itemId, PmFile& file,
                             std::string& error) {
    PmHttpRequest req{
        "GET",
        std::string(kBaseUrl) + "/item/details?id=" + urlEncode(itemId),
        apiKey_,
        {},
        {},
    };
    PmHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    return parseItemDetails(resp.body, file, error);
}

bool PmClient::remove(const std::string& transferId, std::string& error) {
    PmHttpRequest req{
        "POST",
        std::string(kBaseUrl) + "/transfer/delete",
        apiKey_,
        "id=" + urlEncode(transferId),
        {},
    };
    PmHttpResponse resp;
    if (!transport_(req, resp, error))
        return false;
    if (!checkHttpStatus(resp, error))
        return false;
    Json root;
    if (!parseJson(resp.body, root, error))
        return false;
    return checkStatusEnvelope(root, error);
}

} // namespace pipensx
