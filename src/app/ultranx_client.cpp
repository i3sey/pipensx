#include "../core/client_identity.h"
#include "ultranx_client.hpp"
#include "curl_handle_pool.hpp"
#include "curl_https.hpp"

#include <borealis/extern/nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#include <curl/curl.h>

extern "C" {
#include "../core/util.h"
}

namespace pipensx {
namespace {

using Json = nlohmann::json;

size_t writeBody(char* data, size_t size, size_t count, void* user) {
    auto* body = static_cast<std::string*>(user);
    body->append(data, size * count);
    return size * count;
}

size_t writeHeader(char* buffer, size_t size, size_t nitems, void* user) {
    const size_t total = size * nitems;
    auto* location = static_cast<std::string*>(user);
    std::string line(buffer, total);
    // Match case-insensitive "location:" header.
    if (line.size() > 9) {
        std::string prefix = line.substr(0, 9);
        std::transform(prefix.begin(), prefix.end(), prefix.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (prefix == "location:") {
            std::string val = line.substr(9);
            while (!val.empty() &&
                   (val.front() == ' ' || val.front() == '\t'))
                val.erase(val.begin());
            while (!val.empty() &&
                   (val.back() == '\r' || val.back() == '\n' ||
                    val.back() == ' ' || val.back() == '\t'))
                val.pop_back();
            *location = std::move(val);
        }
    }
    return total;
}

bool curlTransport(CurlHandlePool<2>& pool, const UltraNxHttpRequest& request,
                   UltraNxHttpResponse& response, std::string& error) {
    std::string endpoint = request.url;
    const size_t baseLen = std::strlen(UltraNxClient::kBaseUrl);
    if (endpoint.compare(0, baseLen, UltraNxClient::kBaseUrl) == 0)
        endpoint = endpoint.substr(baseLen);
    log_msg("[ultranx] %s %s\n", request.method.c_str(), endpoint.c_str());

    auto lease = pool.acquire();
    CURL* curl = lease.get();
    if (!curl) {
        error = "Unable to initialize HTTP.";
        return false;
    }

    curl_slist* headers = nullptr;
    std::string auth;
    if (!request.authorization.empty()) {
        auth = "Authorization: " + request.authorization;
        headers = curl_slist_append(headers, auth.c_str());
    }
    if (request.method == "POST") {
        const std::string ct =
            "Content-Type: " +
            (request.contentType.empty() ? std::string("application/json")
                                         : request.contentType);
        headers = curl_slist_append(headers, ct.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(request.body.size()));
    }

    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, 2L);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    if (headers)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION,
                     request.followRedirects ? 1L : 0L);
    curlPinHttpsOnly(curl);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
    if (!request.followRedirects) {
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, writeHeader);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.location);
    }
    curlApplyTrustedSsl(curl);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);

    CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    if (headers)
        curl_slist_free_all(headers);
    if (result != CURLE_OK) {
        error = std::string("notUltraNX request failed: ") +
                curl_easy_strerror(result);
    }
    return result == CURLE_OK;
}

UltraNxTransport makeCurlTransport() {
    auto pool = std::make_shared<CurlHandlePool<2>>();
    return [pool](const UltraNxHttpRequest& request,
                  UltraNxHttpResponse& response, std::string& error) {
        return curlTransport(*pool, request, response, error);
    };
}

std::string pickLocalizedName(const Json& obj) {
    if (!obj.contains("name"))
        return {};
    const Json& n = obj["name"];
    if (n.is_string())
        return n.get<std::string>();
    if (!n.is_object())
        return {};
    for (const char* key : {"en", "default", "ru"}) {
        if (n.contains(key) && n[key].is_string() &&
            !n[key].get<std::string>().empty())
            return n[key].get<std::string>();
    }
    for (auto it = n.begin(); it != n.end(); ++it) {
        if (it.value().is_string() && !it.value().get<std::string>().empty())
            return it.value().get<std::string>();
    }
    return {};
}

bool parseFilesObject(const Json& obj, const std::string& fallbackTitleId,
                      UltraNxGameFiles& out) {
    out = UltraNxGameFiles{};
    std::string tid;
    if (obj.contains("title_id") && obj["title_id"].is_string())
        tid = obj["title_id"].get<std::string>();
    else
        tid = fallbackTitleId;
    out.titleId = UltraNxClient::normalizeTitleId(tid);
    if (!UltraNxClient::isValidTitleId(out.titleId))
        return false;
    out.name = pickLocalizedName(obj);
    if (obj.contains("release_date") && obj["release_date"].is_number_unsigned()) {
        const uint64_t rd = obj["release_date"].get<uint64_t>();
        if (rd <= 99999999ull)
            out.releaseDate = static_cast<uint32_t>(rd);
    }

    if (!obj.contains("files") || !obj["files"].is_object())
        return true;
    const Json& f = obj["files"];
    if (f.contains("full_size") && f["full_size"].is_number_unsigned())
        out.fullSize = f["full_size"].get<uint64_t>();
    if (f.contains("has_base") && f["has_base"].is_boolean())
        out.hasBase = f["has_base"].get<bool>();
    if (f.contains("base_size") && f["base_size"].is_number_unsigned())
        out.baseSize = f["base_size"].get<uint64_t>();
    if (f.contains("base_extension") && f["base_extension"].is_string())
        out.baseExtension = f["base_extension"].get<std::string>();
    if (f.contains("has_update") && f["has_update"].is_boolean())
        out.hasUpdate = f["has_update"].get<bool>();
    if (f.contains("update_size") && f["update_size"].is_number_unsigned())
        out.updateSize = f["update_size"].get<uint64_t>();
    if (f.contains("update_version") && f["update_version"].is_string())
        out.updateVersion = f["update_version"].get<std::string>();
    if (f.contains("update_extension") && f["update_extension"].is_string())
        out.updateExtension = f["update_extension"].get<std::string>();
    if (f.contains("has_dlcs") && f["has_dlcs"].is_boolean())
        out.hasDlcs = f["has_dlcs"].get<bool>();
    if (f.contains("dlcs_size") && f["dlcs_size"].is_number_unsigned())
        out.dlcsSize = f["dlcs_size"].get<uint64_t>();
    if (f.contains("updated_at") && f["updated_at"].is_string())
        out.updatedAt = f["updated_at"].get<std::string>();
    if (f.contains("dlcs") && f["dlcs"].is_array()) {
        for (const Json& d : f["dlcs"]) {
            if (!d.is_object())
                continue;
            UltraNxDlcFile dlc;
            if (d.contains("name") && d["name"].is_string())
                dlc.name = d["name"].get<std::string>();
            if (d.contains("size") && d["size"].is_number_unsigned())
                dlc.size = d["size"].get<uint64_t>();
            if (d.contains("resource_id") && d["resource_id"].is_string())
                dlc.resourceId = d["resource_id"].get<std::string>();
            if (d.contains("extension") && d["extension"].is_string())
                dlc.extension = d["extension"].get<std::string>();
            if (!dlc.resourceId.empty())
                out.dlcs.push_back(std::move(dlc));
        }
    }
    if (f.contains("has_mods") && f["has_mods"].is_boolean())
        out.hasMods = f["has_mods"].get<bool>();
    if (f.contains("mods_size") && f["mods_size"].is_number_unsigned())
        out.modsSize = f["mods_size"].get<uint64_t>();
    if (f.contains("mods") && f["mods"].is_array()) {
        for (const Json& m : f["mods"]) {
            if (!m.is_object())
                continue;
            UltraNxModFile mod;
            if (m.contains("name") && m["name"].is_string())
                mod.name = m["name"].get<std::string>();
            if (m.contains("size") && m["size"].is_number_unsigned())
                mod.size = m["size"].get<uint64_t>();
            if (m.contains("resource_id") && m["resource_id"].is_string())
                mod.resourceId = m["resource_id"].get<std::string>();
            if (m.contains("extension") && m["extension"].is_string())
                mod.extension = m["extension"].get<std::string>();
            if (!mod.resourceId.empty())
                out.mods.push_back(std::move(mod));
        }
    }
    return true;
}

bool ensureParentDir(const std::string& filePath) {
    size_t slash = filePath.find_last_of('/');
    if (slash == std::string::npos)
        return true;
    std::string dir = filePath.substr(0, slash);
    if (dir.empty())
        return true;
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
        return true;
    size_t pos = 0;
    while (pos < dir.size()) {
        size_t next = dir.find('/', pos + 1);
        std::string part =
            next == std::string::npos ? dir : dir.substr(0, next);
        if (!part.empty() && part != "/" && part.back() != ':')
            mkdir(part.c_str(), 0755);
        if (next == std::string::npos)
            break;
        pos = next;
    }
    return stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

} // namespace

std::string UltraNxGameFiles::updateVersionDecimal() const {
    if (!hasUpdate)
        return {};
    return UltraNxClient::parseUpdateVersionDecimal(updateVersion);
}

std::string encodeUltraNxCredential(const UltraNxCredentials& creds) {
    if (!creds.hasAuth())
        return {};
    Json root;
    root["dt"] = creds.deviceToken;
    root["sn"] = creds.deviceSn;
    return root.dump();
}

bool decodeUltraNxCredential(const std::string& encoded,
                             UltraNxCredentials& out) {
    out = UltraNxCredentials{};
    if (encoded.empty())
        return false;
    Json root = Json::parse(encoded, nullptr, false);
    if (root.is_discarded() || !root.is_object())
        return false;
    if (root.contains("dt") && root["dt"].is_string())
        out.deviceToken = root["dt"].get<std::string>();
    if (root.contains("sn") && root["sn"].is_string())
        out.deviceSn = root["sn"].get<std::string>();
    return out.hasAuth();
}

UltraNxClient::UltraNxClient(UltraNxCredentials creds,
                             UltraNxTransport transport,
                             UltraNxAuthInvalidCallback onAuthInvalid)
    : creds_(std::move(creds)),
      transport_(transport ? std::move(transport) : makeCurlTransport()),
      onAuthInvalid_(std::move(onAuthInvalid)) {}

std::string UltraNxClient::normalizeTitleId(const std::string& titleId) {
    std::string out;
    out.reserve(titleId.size());
    for (unsigned char c : titleId) {
        if (std::isxdigit(c))
            out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

bool UltraNxClient::isValidTitleId(const std::string& titleId) {
    if (titleId.size() != 16)
        return false;
    for (unsigned char c : titleId) {
        if (!std::isxdigit(c))
            return false;
    }
    return true;
}

std::string UltraNxClient::parseUpdateVersionDecimal(const std::string& raw) {
    if (raw.empty())
        return {};
    size_t start = 0;
    if (raw[0] == 'v' || raw[0] == 'V')
        start = 1;
    if (start >= raw.size())
        return {};
    for (size_t i = start; i < raw.size(); ++i) {
        if (raw[i] < '0' || raw[i] > '9')
            return {};
    }
    return raw.substr(start);
}

std::string UltraNxClient::urlEncodeForm(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                          c == '.' || c == '~';
        if (safe) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string UltraNxClient::parseApiError(const std::string& json, long status) {
    Json root = Json::parse(json, nullptr, false);
    if (!root.is_discarded() && root.is_object()) {
        for (const char* key : {"detail", "error", "message"}) {
            if (root.contains(key) && root[key].is_string() &&
                !root[key].get<std::string>().empty())
                return root[key].get<std::string>();
        }
    }
    if (status == 401)
        return "notUltraNX authentication required or expired.";
    if (status == 403)
        return "notUltraNX access denied (check subscription or account status).";
    if (status == 404)
        return "File or game not found on notUltraNX.";
    if (status > 0)
        return "notUltraNX HTTP error " + std::to_string(status) + ".";
    return "notUltraNX request failed.";
}

std::string UltraNxClient::parsePairError(const std::string& json,
                                         long status) {
    std::string detail;
    Json root = Json::parse(json, nullptr, false);
    if (!root.is_discarded() && root.is_object()) {
        for (const char* key : {"detail", "error", "message"}) {
            if (root.contains(key) && root[key].is_string() &&
                !root[key].get<std::string>().empty()) {
                detail = root[key].get<std::string>();
                break;
            }
        }
    }
    std::string low = detail;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (status == 400) {
        if (low.find("maximum number of connected consoles") !=
            std::string::npos) {
            return "All notUltraNX console slots are full. Unlink a device in "
                   "your profile on not.ultranx.ru and try again.";
        }
        return "Invalid, expired, or already used pairing code. Generate a "
               "new code in your profile on not.ultranx.ru.";
    }
    if (status == 401) {
        return "notUltraNX app client ID is invalid or revoked. Check for "
               "pipensx updates.";
    }
    if (status == 429) {
        return "Too many notUltraNX pairing requests (HTTP 429). Retry later.";
    }
    if (status == 503) {
        return "notUltraNX pairing is temporarily unavailable. Retry later.";
    }
    if (!detail.empty())
        return detail;
    return parseApiError(json, status);
}

bool UltraNxClient::parsePairResponse(const std::string& json,
                                      UltraNxPairResult& out,
                                      std::string& error) {
    out = UltraNxPairResult{};
    Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "notUltraNX returned an invalid pairing response.";
        return false;
    }
    if (root.contains("sn") && root["sn"].is_string())
        out.sn = root["sn"].get<std::string>();
    if (root.contains("device_id") && root["device_id"].is_string())
        out.deviceId = root["device_id"].get<std::string>();
    if (root.contains("device_token") && root["device_token"].is_string())
        out.deviceToken = root["device_token"].get<std::string>();
    if (root.contains("authorization") && root["authorization"].is_string())
        out.authorization = root["authorization"].get<std::string>();
    if (root.contains("app_name") && root["app_name"].is_string())
        out.appName = root["app_name"].get<std::string>();

    if (out.deviceToken.empty() &&
        out.authorization.compare(0, 9, "DeviceID ") == 0) {
        out.deviceToken = out.authorization.substr(9);
    }
    if (out.deviceToken.empty()) {
        error = parsePairError(json, 0);
        return false;
    }
    if (out.authorization.empty())
        out.authorization = "DeviceID " + out.deviceToken;
    return true;
}

bool UltraNxClient::parseAmountResponse(const std::string& json,
                                        uint64_t& amountOut,
                                        std::string& error) {
    Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        !root.contains("amount") || !root["amount"].is_number_unsigned()) {
        error = "notUltraNX returned an invalid catalog amount.";
        return false;
    }
    amountOut = root["amount"].get<uint64_t>();
    return true;
}

bool UltraNxClient::parseGameObject(const std::string& json,
                                    const std::string& fallbackTitleId,
                                    UltraNxGameFiles& out,
                                    std::string& error) {
    Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "notUltraNX returned an invalid game response.";
        return false;
    }
    if (!parseFilesObject(root, fallbackTitleId, out)) {
        error = "notUltraNX game response is missing a valid title_id.";
        return false;
    }
    return true;
}

bool UltraNxClient::parseIndexPage(
    const std::string& json,
    std::unordered_map<std::string, UltraNxGameFiles>& out,
    size_t& pageCount, std::string& error) {
    pageCount = 0;
    Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "notUltraNX returned an invalid index page.";
        return false;
    }
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!it.value().is_object())
            continue;
        ++pageCount;
        UltraNxGameFiles entry;
        if (parseFilesObject(it.value(), it.key(), entry) &&
            entry.hasAnyDownloadable()) {
            out[entry.titleId] = std::move(entry);
        }
    }
    return true;
}

bool UltraNxClient::send(const UltraNxHttpRequest& request,
                         UltraNxHttpResponse& response, std::string& error) {
    return transport_(request, response, error);
}

bool UltraNxClient::pair(const std::string& code, UltraNxPairResult& out,
                         std::string& error) {
    out = UltraNxPairResult{};
    std::string trimmed = code;
    while (!trimmed.empty() &&
           std::isspace(static_cast<unsigned char>(trimmed.front())))
        trimmed.erase(trimmed.begin());
    while (!trimmed.empty() &&
           std::isspace(static_cast<unsigned char>(trimmed.back())))
        trimmed.pop_back();
    if (trimmed.empty()) {
        error = "Enter the 8-character pairing code from not.ultranx.ru.";
        return false;
    }
    Json payload;
    payload["client_id"] = kClientId;
    payload["code"] = trimmed;

    UltraNxHttpRequest req;
    req.method = "POST";
    req.url = std::string(kBaseUrl) + "/auth/apps/pair";
    req.contentType = "application/json";
    req.body = payload.dump();

    UltraNxHttpResponse resp;
    if (!send(req, resp, error))
        return false;
    if (resp.status != 200) {
        error = parsePairError(resp.body, resp.status);
        return false;
    }
    if (!parsePairResponse(resp.body, out, error))
        return false;
    creds_.deviceToken = out.deviceToken;
    creds_.deviceSn = out.sn;
    return true;
}

bool UltraNxClient::ensureAuthenticated(std::string& error) {
    if (creds_.hasAuth())
        return true;
    error = "Link notUltraNX in Settings -> Source first.";
    return false;
}

bool UltraNxClient::fetchAmount(uint64_t& amountOut, std::string& error) {
    UltraNxHttpRequest req;
    req.method = "GET";
    req.url = std::string(kBaseUrl) + "/games/amount";
    if (creds_.hasAuth())
        req.authorization = creds_.authorizationHeader();
    UltraNxHttpResponse resp;
    if (!send(req, resp, error))
        return false;
    if (resp.status != 200) {
        error = parseApiError(resp.body, resp.status);
        return false;
    }
    return parseAmountResponse(resp.body, amountOut, error);
}

bool UltraNxClient::fetchIndexPage(
    uint32_t limit, uint32_t offset,
    std::unordered_map<std::string, UltraNxGameFiles>& out,
    size_t& pageCount, std::string& error) {
    UltraNxHttpRequest req;
    req.method = "GET";
    req.url = std::string(kBaseUrl) +
              "/games/?fields=title_id,name,release_date,files&limit=" +
              std::to_string(limit) + "&offset=" + std::to_string(offset);
    if (creds_.hasAuth())
        req.authorization = creds_.authorizationHeader();
    UltraNxHttpResponse resp;
    if (!send(req, resp, error))
        return false;
    if (resp.status != 200) {
        error = parseApiError(resp.body, resp.status);
        return false;
    }
    return parseIndexPage(resp.body, out, pageCount, error);
}

bool UltraNxClient::fetchFullIndex(
    std::unordered_map<std::string, UltraNxGameFiles>& out, std::string& error,
    const std::atomic<bool>* cancelled,
    const std::function<void(float)>& progress) {
    out.clear();
    uint64_t total = 0;
    std::string amountErr;
    const bool haveTotal = fetchAmount(total, amountErr);
    if (cancelled && cancelled->load()) {
        error = "Cancelled.";
        return false;
    }
    constexpr uint32_t kPageSize = 1000;
    constexpr uint32_t kMaxPages = 32; // safety cap (32,000 games)
    uint32_t offset = 0;
    for (uint32_t page = 0; page < kMaxPages; ++page) {
        if (cancelled && cancelled->load()) {
            error = "Cancelled.";
            return false;
        }
        size_t pageCount = 0;
        if (!fetchIndexPage(kPageSize, offset, out, pageCount, error))
            return false;
        offset += static_cast<uint32_t>(pageCount);
        if (progress && haveTotal && total > 0) {
            float frac = static_cast<float>(offset) / static_cast<float>(total);
            if (frac > 1.0f) frac = 1.0f;
            progress(frac);
        }
        if (pageCount < kPageSize)
            break;
        if (haveTotal && offset >= total)
            break;
    }
    if (progress)
        progress(1.0f);
    return true;
}

bool UltraNxClient::fetchGame(const std::string& titleId,
                              UltraNxGameFiles& out, std::string& error) {
    const std::string norm = normalizeTitleId(titleId);
    if (!isValidTitleId(norm)) {
        error = "Invalid Title ID for notUltraNX.";
        return false;
    }
    UltraNxHttpRequest req;
    req.method = "GET";
    req.url = std::string(kBaseUrl) + "/games/by_title_id/" + norm;
    if (creds_.hasAuth())
        req.authorization = creds_.authorizationHeader();
    UltraNxHttpResponse resp;
    if (!send(req, resp, error))
        return false;
    if (resp.status != 200) {
        error = parseApiError(resp.body, resp.status);
        return false;
    }
    return parseGameObject(resp.body, norm, out, error);
}

bool UltraNxClient::resolveDownloadUrl(const std::string& titleId,
                                       const std::string& fileId,
                                       std::string& urlOut,
                                       std::string& error) {
    const std::string norm = normalizeTitleId(titleId);
    if (!isValidTitleId(norm) || fileId.empty()) {
        error = "Invalid notUltraNX download parameters.";
        return false;
    }
    if (!ensureAuthenticated(error))
        return false;

    UltraNxHttpRequest req;
    req.method = "GET";
    req.url = std::string(kBaseUrl) + "/games/download/" + norm + "/" +
              urlEncodeForm(fileId);
    req.authorization = creds_.authorizationHeader();
    req.followRedirects = false;

    UltraNxHttpResponse resp;
    if (!send(req, resp, error))
        return false;

    if (resp.status == 401) {
        log_msg("[ultranx] 401 on download resolve; clearing invalid pairing\n");
        creds_.deviceToken.clear();
        creds_.deviceSn.clear();
        if (onAuthInvalid_)
            onAuthInvalid_();
        error = "notUltraNX pairing is invalid (device unlinked in profile or "
                "app revoked). Link again in Settings -> Source.";
        return false;
    }
    if (resp.status == 404) {
        error = "File or game not found on notUltraNX. Refresh the notUltraNX "
                "index.";
        return false;
    }
    if (resp.status == 429) {
        error = "notUltraNX rate limit exceeded (HTTP 429). Retry later.";
        return false;
    }

    if (resp.status == 302 || resp.status == 301 || resp.status == 303 ||
        resp.status == 307 || resp.status == 308) {
        if (resp.location.empty()) {
            error = "File is not available on notUltraNX.";
            return false;
        }
        if (resp.location.compare(0, 8, "https://") != 0) {
            error = "notUltraNX returned a non-HTTPS download URL.";
            return false;
        }
        urlOut = resp.location;
        log_msg("[ultranx] resolved %s/%s -> %s\n", norm.c_str(),
                fileId.c_str(), urlHostForDisplay(urlOut).c_str());
        return true;
    }

    error = parseApiError(resp.body, resp.status);
    return false;
}

// --- UltraNxIndexService ---

UltraNxIndexService::UltraNxIndexService(std::string rootPath)
    : rootPath_(std::move(rootPath)) {}

std::string UltraNxIndexService::cachePath() const {
    return rootPath_ + "/catalog/ultranx_index.json";
}

std::string UltraNxIndexService::serializeCache(
    const std::unordered_map<std::string, UltraNxGameFiles>& items) {
    Json root = Json::object();
    root["version"] = kCacheVersion;
    Json games = Json::object();
    for (const auto& kv : items) {
        const UltraNxGameFiles& g = kv.second;
        Json f = Json::object();
        if (g.hasBase) {
            f["has_base"] = true;
            f["base_size"] = g.baseSize;
            if (!g.baseExtension.empty())
                f["base_extension"] = g.baseExtension;
        }
        if (g.hasUpdate) {
            f["has_update"] = true;
            f["update_size"] = g.updateSize;
            if (!g.updateVersion.empty())
                f["update_version"] = g.updateVersion;
            if (!g.updateExtension.empty())
                f["update_extension"] = g.updateExtension;
        }
        if (!g.dlcs.empty()) {
            f["has_dlcs"] = true;
            f["dlcs_size"] = g.dlcsSize;
            Json dlcs = Json::array();
            for (const auto& d : g.dlcs) {
                Json dj = Json::object();
                dj["name"] = d.name;
                dj["size"] = d.size;
                dj["resource_id"] = d.resourceId;
                if (!d.extension.empty())
                    dj["extension"] = d.extension;
                dlcs.push_back(std::move(dj));
            }
            f["dlcs"] = std::move(dlcs);
        }
        if (!g.mods.empty()) {
            f["has_mods"] = true;
            f["mods_size"] = g.modsSize;
            Json mods = Json::array();
            for (const auto& m : g.mods) {
                Json mj = Json::object();
                mj["name"] = m.name;
                mj["size"] = m.size;
                mj["resource_id"] = m.resourceId;
                if (!m.extension.empty())
                    mj["extension"] = m.extension;
                mods.push_back(std::move(mj));
            }
            f["mods"] = std::move(mods);
        }
        if (g.fullSize > 0)
            f["full_size"] = g.fullSize;
        if (!g.updatedAt.empty())
            f["updated_at"] = g.updatedAt;
        Json entry = Json::object();
        entry["title_id"] = g.titleId;
        if (!g.name.empty())
            entry["name"] = g.name;
        if (g.releaseDate > 0)
            entry["release_date"] = g.releaseDate;
        entry["files"] = std::move(f);
        games[g.titleId] = std::move(entry);
    }
    root["games"] = std::move(games);
    return root.dump();
}

bool UltraNxIndexService::parseCache(
    const std::string& json,
    std::unordered_map<std::string, UltraNxGameFiles>& out,
    std::string& error,
    int* cacheVersionOut) {
    out.clear();
    if (cacheVersionOut)
        *cacheVersionOut = 1;
    Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        !root.contains("games") || !root["games"].is_object()) {
        error = "Invalid notUltraNX index cache.";
        return false;
    }
    if (cacheVersionOut && root.contains("version") &&
        root["version"].is_number_integer()) {
        *cacheVersionOut = root["version"].get<int>();
    }
    const Json& games = root["games"];
    for (auto it = games.begin(); it != games.end(); ++it) {
        if (!it.value().is_object())
            continue;
        UltraNxGameFiles entry;
        if (parseFilesObject(it.value(), it.key(), entry) &&
            entry.hasAnyDownloadable()) {
            out[entry.titleId] = std::move(entry);
        }
    }
    return true;
}

bool UltraNxIndexService::saveCache(const std::string& json,
                                    std::string& error) const {
    const std::string path = cachePath();
    if (!ensureParentDir(path)) {
        error = "Unable to create catalog cache directory.";
        return false;
    }
    const std::string tmp = path + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            error = "Unable to write notUltraNX index cache.";
            return false;
        }
        ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
        if (!ofs.good()) {
            error = "Failed writing notUltraNX index cache.";
            return false;
        }
    }
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        // Switch FAT32 fsdev rejects rename() over an existing destination.
        unlink(path.c_str());
        if (rename(tmp.c_str(), path.c_str()) != 0) {
            unlink(tmp.c_str());
            error = "Unable to commit notUltraNX index cache.";
            return false;
        }
    }
    return true;
}

bool UltraNxIndexService::load(std::string& error) {
    const std::string path = cachePath();
    struct stat st{};
    if (stat(path.c_str(), &st) != 0)
        return false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        error = "Unable to read notUltraNX index cache.";
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::unordered_map<std::string, UltraNxGameFiles> parsed;
    int cacheVersion = 1;
    if (!parseCache(ss.str(), parsed, error, &cacheVersion))
        return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        index_ = std::move(parsed);
        lastUpdatedEpochSec_ = static_cast<int64_t>(st.st_mtime);
    }
    needsRefresh_.store(cacheVersion < kCacheVersion);
    generation_.fetch_add(1);
    return true;
}

bool UltraNxIndexService::refresh(UltraNxClient& client, std::string& error,
                                  const std::atomic<bool>* cancelled,
                                  const std::function<void(float)>& progress) {
    std::unordered_map<std::string, UltraNxGameFiles> fetched;
    if (!client.fetchFullIndex(fetched, error, cancelled, progress))
        return false;
    const std::string serialized = serializeCache(fetched);
    std::string saveErr;
    if (!saveCache(serialized, saveErr)) {
        log_msg("[ultranx] cache save warning: %s\n", saveErr.c_str());
    }
    const int64_t nowSec = static_cast<int64_t>(std::time(nullptr));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        index_ = std::move(fetched);
        lastUpdatedEpochSec_ = nowSec;
    }
    needsRefresh_.store(false);
    generation_.fetch_add(1);
    log_msg("[ultranx] index refreshed: %zu games\n", count());
    return true;
}

void UltraNxIndexService::clear() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        index_.clear();
        lastUpdatedEpochSec_ = 0;
    }
    needsRefresh_.store(false);
    generation_.fetch_add(1);
}

bool UltraNxIndexService::hasTitle(const std::string& titleId) const {
    const std::string norm = UltraNxClient::normalizeTitleId(titleId);
    if (norm.size() != 16)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    return index_.find(norm) != index_.end();
}

std::optional<UltraNxGameFiles> UltraNxIndexService::find(
    const std::string& titleId) const {
    const std::string norm = UltraNxClient::normalizeTitleId(titleId);
    if (norm.size() != 16)
        return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = index_.find(norm);
    if (it == index_.end())
        return std::nullopt;
    return it->second;
}

std::string UltraNxIndexService::updateVersionDecimal(
    const std::string& titleId) const {
    auto entry = find(titleId);
    if (!entry)
        return {};
    return entry->updateVersionDecimal();
}

std::unordered_set<std::string> UltraNxIndexService::titleIds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::unordered_set<std::string> out;
    out.reserve(index_.size());
    for (const auto& kv : index_)
        out.insert(kv.first);
    return out;
}

std::vector<UltraNxGameFiles> UltraNxIndexService::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UltraNxGameFiles> out;
    out.reserve(index_.size());
    for (const auto& kv : index_)
        out.push_back(kv.second);
    return out;
}

size_t UltraNxIndexService::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return index_.size();
}

int64_t UltraNxIndexService::lastUpdatedEpochSec() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastUpdatedEpochSec_;
}

} // namespace pipensx
