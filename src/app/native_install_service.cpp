#include "native_install_service.hpp"

#include "../core/client_identity.h"

extern "C" {
#include "../core/sha256.h"
#include "../core/util.h"
}

#include <borealis/extern/nlohmann/json.hpp>
#include <curl/curl.h>

#ifdef __SWITCH__
#include "sysmodule_manager.hpp"
#include <switch.h>
#include <switch-ipcext.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace pipensx {
namespace {

using Json = nlohmann::json;

std::string lowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trimAscii(const std::string& s) {
    const size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    const size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

bool isHexString(const std::string& s, size_t exactLen) {
    if (s.size() != exactLen)
        return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c))
            return false;
    }
    return true;
}

bool parseHexU64(const std::string& hex, uint64_t& out) {
    if (!isHexString(hex, 16))
        return false;
    char* end = nullptr;
    unsigned long long val = std::strtoull(hex.c_str(), &end, 16);
    if (!end || *end != '\0')
        return false;
    out = static_cast<uint64_t>(val);
    return true;
}

std::string formatTidLower(uint64_t tid) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx",
                  static_cast<unsigned long long>(tid));
    return std::string(buf);
}

bool fileExists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool ensureDirRecursive(const std::string& path) {
    if (path.empty())
        return false;
    std::string cur;
    size_t pos = 0;
    if (path.rfind("sdmc:", 0) == 0) {
        cur = "sdmc:";
        pos = 5;
        if (pos < path.size() && path[pos] == '/') {
            cur.push_back('/');
            ++pos;
        }
    } else if (path[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= path.size()) {
        const size_t slash = path.find('/', pos);
        const std::string part =
            slash == std::string::npos ? path.substr(pos)
                                       : path.substr(pos, slash - pos);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/' && cur.back() != ':')
                cur.push_back('/');
            cur += part;
            if (mkdir(cur.c_str(), 0777) != 0 && errno != EEXIST) {
                struct stat st {};
                if (stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
                    return false;
            }
        }
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    return true;
}

std::string parentDirOf(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos)
        return {};
    return path.substr(0, slash);
}

bool readFileAll(const std::string& path, std::string& out) {
    out.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (!in.good() && !in.eof())
        return false;
    out = ss.str();
    return true;
}

bool writeFileAtomic(const std::string& path, const void* data, size_t size,
                     std::string& error) {
    const std::string dir = parentDirOf(path);
    if (!dir.empty() && !ensureDirRecursive(dir)) {
        error = "Unable to create directory: " + dir;
        return false;
    }
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "Unable to open file for writing: " + path;
            return false;
        }
        if (size > 0) {
            out.write(static_cast<const char*>(data),
                      static_cast<std::streamsize>(size));
        }
        out.flush();
        if (!out.good()) {
            out.close();
            unlink(tmp.c_str());
            error = "Write failed: " + path;
            return false;
        }
    }
    if (rename(tmp.c_str(), path.c_str()) == 0)
        return true;
    // Switch FAT32 fsdev refuses rename() over an existing destination.
    if ((unlink(path.c_str()) == 0 || errno == ENOENT) &&
        rename(tmp.c_str(), path.c_str()) == 0)
        return true;
    unlink(tmp.c_str());
    error = "Unable to replace file: " + path;
    return false;
}

bool sha256File(const std::string& path, uint8_t digest[32]) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    uint8_t buf[16384];
    while (true) {
        const size_t n = std::fread(buf, 1, sizeof(buf), f);
        if (n > 0)
            sha256_update(&ctx, buf, n);
        if (n < sizeof(buf)) {
            if (std::ferror(f)) {
                std::fclose(f);
                return false;
            }
            break;
        }
    }
    std::fclose(f);
    sha256_final(&ctx, digest);
    return true;
}

bool filesHaveSameContent(const std::string& a, const std::string& b) {
    struct stat sa {};
    struct stat sb {};
    if (stat(a.c_str(), &sa) != 0 || stat(b.c_str(), &sb) != 0)
        return false;
    if (sa.st_size != sb.st_size)
        return false;
    uint8_t da[32];
    uint8_t db[32];
    return sha256File(a, da) && sha256File(b, db) &&
           std::memcmp(da, db, 32) == 0;
}

bool copyFileIfChanged(const std::string& src, const std::string& dst,
                       bool& changed, std::string& error) {
    changed = false;
    if (filesHaveSameContent(src, dst))
        return true;
    std::string bytes;
    if (!readFileAll(src, bytes)) {
        error = "Missing bundled asset: " + src;
        return false;
    }
    if (!writeFileAtomic(dst, bytes.data(), bytes.size(), error))
        return false;
    changed = true;
    return true;
}

bool directoryHasIpsFiles(const std::string& dirPath) {
    DIR* dir = opendir(dirPath.c_str());
    if (!dir)
        return false;
    bool found = false;
    while (dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name.size() > 4 &&
            lowerAscii(name.substr(name.size() - 4)) == ".ips") {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

bool ipsDirectoryNeedsUpdate(const std::string& srcDir,
                             const std::string& dstDir) {
    DIR* dir = opendir(srcDir.c_str());
    if (!dir)
        return false;
    bool needsUpdate = false;
    while (dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name == "." || name == "..")
            continue;
        if (name.size() <= 4 ||
            lowerAscii(name.substr(name.size() - 4)) != ".ips")
            continue;
        if (!filesHaveSameContent(srcDir + "/" + name, dstDir + "/" + name)) {
            needsUpdate = true;
            break;
        }
    }
    closedir(dir);
    return needsUpdate;
}

bool copyIpsDirectory(const std::string& srcDir, const std::string& dstDir,
                      const std::string& dstRelPrefix,
                      bool& anyChanged,
                      std::vector<std::string>& installedRelPaths,
                      std::string& error) {
    DIR* dir = opendir(srcDir.c_str());
    if (!dir)
        return true; // Optional on PC / custom builds.
    if (!ensureDirRecursive(dstDir)) {
        closedir(dir);
        error = "Unable to create patch directory: " + dstDir;
        return false;
    }
    while (dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name == "." || name == "..")
            continue;
        if (name.size() <= 4 ||
            lowerAscii(name.substr(name.size() - 4)) != ".ips")
            continue;
        bool changed = false;
        if (!copyFileIfChanged(srcDir + "/" + name, dstDir + "/" + name,
                               changed, error)) {
            closedir(dir);
            return false;
        }
        installedRelPaths.push_back(dstRelPrefix + "/" + name);
        if (changed)
            anyChanged = true;
    }
    closedir(dir);
    return true;
}

std::string findIpsFileForBuildId(const std::string& dirPath,
                                  const std::string& buildId,
                                  std::string* matchedFilenameOut = nullptr) {
    if (buildId.empty())
        return {};
    const std::string directName = buildId + ".ips";
    const std::string directPath = dirPath + "/" + directName;
    if (fileExists(directPath)) {
        if (matchedFilenameOut)
            *matchedFilenameOut = directName;
        return directPath;
    }
    const std::string padded = padSslBuildId64(buildId);
    if (padded != buildId) {
        const std::string paddedName = padded + ".ips";
        const std::string paddedPath = dirPath + "/" + paddedName;
        if (fileExists(paddedPath)) {
            if (matchedFilenameOut)
                *matchedFilenameOut = paddedName;
            return paddedPath;
        }
    }
    return {};
}

bool writeBytesIfChanged(const std::string& dst,
                         const std::vector<uint8_t>& bytes,
                         bool& changed,
                         std::string& error) {
    changed = false;
    std::string existing;
    if (readFileAll(dst, existing) &&
        existing.size() == bytes.size() &&
        std::memcmp(existing.data(), bytes.data(), bytes.size()) == 0) {
        return true;
    }
    if (!writeFileAtomic(dst, bytes.data(), bytes.size(), error))
        return false;
    changed = true;
    return true;
}

void removeDirectoryFiles(const std::string& dirPath) {
    DIR* dir = opendir(dirPath.c_str());
    if (!dir)
        return;
    std::vector<std::string> entries;
    while (dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name == "." || name == "..")
            continue;
        entries.push_back(dirPath + "/" + name);
    }
    closedir(dir);
    for (const auto& path : entries)
        unlink(path.c_str());
    rmdir(dirPath.c_str());
}

bool dnsMitmPatternMatches(const std::string& pattern, const std::string& host) {
    // Atmosphère dns_mitm wildcard matcher:
    // '*' matches 0+ chars (including '.'); '%' matches 1+ non-'.' chars.
    const size_t plen = pattern.size();
    const size_t hlen = host.size();
    std::vector<uint8_t> dp((plen + 1) * (hlen + 1), 0);
    auto at = [&](size_t i, size_t j) -> uint8_t& {
        return dp[i * (hlen + 1) + j];
    };
    at(0, 0) = 1;
    for (size_t i = 1; i <= plen; ++i) {
        if (pattern[i - 1] == '*')
            at(i, 0) = at(i - 1, 0);
    }
    for (size_t i = 1; i <= plen; ++i) {
        const char pc = static_cast<char>(
            std::tolower(static_cast<unsigned char>(pattern[i - 1])));
        for (size_t j = 1; j <= hlen; ++j) {
            const char hc = static_cast<char>(
                std::tolower(static_cast<unsigned char>(host[j - 1])));
            if (pc == '*') {
                at(i, j) = (at(i - 1, j) || at(i, j - 1)) ? 1 : 0;
            } else if (pc == '%') {
                if (hc != '.') {
                    at(i, j) = (at(i - 1, j - 1) || at(i, j - 1)) ? 1 : 0;
                }
            } else if (pc == hc) {
                at(i, j) = at(i - 1, j - 1);
            }
        }
    }
    return at(plen, hlen) != 0;
}

std::string simulateDnsMitmResolve(const std::string& hostsContent,
                                   const std::string& queryHost) {
    // Atmosphère dns_mitm prepends parsed entries via emplace(begin), so the
    // LAST matching entry in the hosts file wins.
    std::string resolved;
    std::istringstream in(hostsContent);
    std::string line;
    while (std::getline(in, line)) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos)
            line.erase(hash);
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty())
            continue;
        std::istringstream ls(trimmed);
        std::string ip;
        std::string pattern;
        if (!(ls >> ip >> pattern))
            continue;
        if (dnsMitmPatternMatches(pattern, queryHost))
            resolved = ip;
    }
    return resolved;
}

constexpr const char* kRequiredNimProbeHosts[] = {
    "receive-lp1.dg.srv.nintendo.net",
    "receive-lp1.er.srv.nintendo.net",
    "realtime-receive-lp1.dg.srv.nintendo.net",
    "atum.hac.lp1.d4c.nintendo.net",
    "atum-4ff.hac.lp1.d4c.nintendo.net",
    "atum-eda.hac.lp1.d4c.nintendo.net",
    "atum-5a8.hac.lp1.d4c.nintendo.net",
    "atum-f03.hac.lp1.d4c.nintendo.net",
    "atumn.hac.lp1.d4c.nintendo.net",
    "aqua.hac.lp1.d4c.nintendo.net",
    "veer.hac.lp1.d4c.nintendo.net",
    "superfly.hac.lp1.d4c.nintendo.net",
    "sun.hac.lp1.d4c.nintendo.net",
    "tagaya.hac.lp1.eshop.nintendo.net",
    "pushmo.hac.lp1.eshop.nintendo.net",
    "pegasus.hac.lp1.pegasus.srv.nintendo.net",
    "dragons.hac.lp1.dragons.nintendo.net",
    "dragonst.hac.lp1.dragons.nintendo.net",
    "tigers.hac.lp1.dragons.nintendo.net",
    "dauth-lp1.ndas.srv.nintendo.net",
    "dcert-lp1.ndas.srv.nintendo.net",
    "aauth-lp1.ndas.srv.nintendo.net",
    "bvc-hac-lp1.cdn.nintendo.net",
    "ctest.cdn.nintendo.net",
    "api.hac.lp1.ctest.srv.nintendo.net",
};

size_t writeBody(char* data, size_t size, size_t count, void* user) {
    auto* body = static_cast<std::string*>(user);
    body->append(data, size * count);
    return size * count;
}

bool performSingleCurl(const std::string& url,
                       bool useTls,
                       const NativeHttpRequest& req,
                       NativeHttpResponse& resp,
                       CURLcode& rcOut,
                       char errbuf[CURL_ERROR_SIZE]) {
    resp = NativeHttpResponse{};
    errbuf[0] = '\0';
    CURL* curl = curl_easy_init();
    if (!curl) {
        rcOut = CURLE_FAILED_INIT;
        std::snprintf(errbuf, CURL_ERROR_SIZE, "Unable to initialize HTTP client.");
        return false;
    }
    curl_slist* headers = nullptr;
    if (req.method == "POST") {
        headers = curl_slist_append(headers, "Content-Type: application/json");
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(req.body.size()));
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    if (useTls) {
        // Self-signed localhost cert on 127.0.0.1:443 served by our own sysmodule.
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,
                     req.timeoutSeconds > 0 ? req.timeoutSeconds : 5L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    rcOut = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    if (headers)
        curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return rcOut == CURLE_OK;
}

bool defaultCurlTransport(const NativeHttpRequest& req,
                          NativeHttpResponse& resp,
                          std::string& error) {
    char errbuf[CURL_ERROR_SIZE] = {};
    CURLcode rc = CURLE_OK;

    // Prefer dedicated plaintext loopback control port (127.0.0.1:4155).
    const std::string ctrlUrl = "http://127.0.0.1:4155" + req.path;
    if (performSingleCurl(ctrlUrl, /*useTls=*/false, req, resp, rc, errbuf))
        return true;

    // Transparently fall back to legacy HTTPS on 127.0.0.1:443 so consoles that
    // have not rebooted into the updated sysmodule yet keep working.
    if (rc == CURLE_COULDNT_CONNECT) {
        const std::string legacyUrl = "https://127.0.0.1" + req.path;
        if (performSingleCurl(legacyUrl, /*useTls=*/true, req, resp, rc, errbuf))
            return true;
    }

    log_msg("[native_install] http %s %s failed rc=%d (%s) detail='%s' status=%ld body=%zu\n",
            req.method.c_str(), req.path.c_str(), static_cast<int>(rc),
            curl_easy_strerror(rc), errbuf, resp.status, resp.body.size());
    error = "Local sysmodule unreachable (" + req.method + " " + req.path +
            ", curl rc=" + std::to_string(static_cast<int>(rc)) + "): " +
            (errbuf[0] ? errbuf : curl_easy_strerror(rc));
    return false;
}

bool isTransientTransportError(const std::string& error) {
    // defaultCurlTransport embeds "curl rc=<N>": retry only transient connect
    // (CURLE_COULDNT_CONNECT=7) or timeout (CURLE_OPERATION_TIMEDOUT=28).
    if (error.find("curl rc=") != std::string::npos) {
        return error.find("curl rc=7)") != std::string::npos ||
               error.find("curl rc=28)") != std::string::npos;
    }
    const std::string low = lowerAscii(error);
    return low.find("connect") != std::string::npos ||
           low.find("timeout") != std::string::npos ||
           low.find("timed out") != std::string::npos ||
           low.find("refused") != std::string::npos ||
           low.find("unreachable") != std::string::npos;
}

bool performHttpWithRetry(const NativeHttpTransport& http,
                          const NativeHttpRequest& req,
                          NativeHttpResponse& resp,
                          std::string& error) {
    static constexpr int kBackoffMs[] = {250, 500, 1000, 1500};
    constexpr int kMaxAttempts =
        1 + static_cast<int>(sizeof(kBackoffMs) / sizeof(kBackoffMs[0]));
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        resp = NativeHttpResponse{};
        error.clear();
        if (http(req, resp, error))
            return true;
        if (attempt + 1 < kMaxAttempts && isTransientTransportError(error)) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(kBackoffMs[attempt]));
            continue;
        }
        return false;
    }
    return false;
}

bool endsWithCi(const std::string& s, const char* suffix) {
    const size_t slen = std::strlen(suffix);
    if (s.size() < slen)
        return false;
    const std::string tail = lowerAscii(s.substr(s.size() - slen));
    return tail == lowerAscii(suffix);
}

std::string basenameOf(const std::string& path) {
    const size_t pos = path.find_last_of("/\\");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

bool extractVersionTag(const std::string& base, uint32_t& verOut) {
    for (size_t i = 0; i + 2 < base.size(); ++i) {
        const char c = base[i];
        if ((c == 'v' || c == 'V') &&
            std::isdigit(static_cast<unsigned char>(base[i + 1]))) {
            const char prev = (i > 0) ? base[i - 1] : '[';
            if (prev == '[' || prev == '(' || prev == '.' || prev == '_' ||
                prev == ' ' || prev == '-') {
                char* end = nullptr;
                const unsigned long v =
                    std::strtoul(base.c_str() + i + 1, &end, 10);
                if (end && end > base.c_str() + i + 1 &&
                    (*end == ']' || *end == ')' || *end == '.' || *end == '_' ||
                     *end == ' ' || *end == '\0')) {
                    verOut = static_cast<uint32_t>(v);
                    return true;
                }
            }
        }
    }
    return false;
}

bool extractSwitchTid(const std::string& base, uint64_t& tidOut) {
    for (size_t i = 0; i + 16 <= base.size(); ++i) {
        if (i > 0 && std::isxdigit(static_cast<unsigned char>(base[i - 1])))
            continue;
        if (i + 16 < base.size() &&
            std::isxdigit(static_cast<unsigned char>(base[i + 16])))
            continue;
        if (base[i] != '0' || base[i + 1] != '1')
            continue;
        const std::string cand = base.substr(i, 16);
        uint64_t val = 0;
        if (parseHexU64(cand, val)) {
            tidOut = val;
            return true;
        }
    }
    return false;
}

const char* kDefaultConfigBody =
    "tls_chunk=1408\n"
    "sndbuf=262144\n"
    "rcvbuf=65536\n"
    "tcp_maxseg=1460\n"
    "tcp_nodelay=1\n"
    "yield_us=0\n"
    "worker_prio=56\n"
    "timeout_sec=45\n"
    "bsd_mode=system\n";

} // namespace

std::string parseTorrserverConfigUrl(const std::string& content) {
    std::istringstream in(content);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == '#')
            continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos)
            continue;
        if (trimAscii(trimmed.substr(0, eq)) == "url")
            return trimAscii(trimmed.substr(eq + 1));
    }
    return {};
}

std::string mergeTorrserverConfig(const std::string& existingContent,
                                  const std::string& torrserverUrl) {
    const std::string normalized =
        torrserverUrl.empty()
            ? std::string("http://torrserver.home")
            : TorrserverProvider::normalizeBaseUrl(torrserverUrl);
    if (trimAscii(existingContent).empty()) {
        return "url=" + normalized + "\n" + kDefaultConfigBody;
    }

    std::istringstream in(existingContent);
    std::ostringstream out;
    std::string line;
    bool replacedUrl = false;
    bool hasTlsChunk = false;
    bool hasBsdMode = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string trimmed = trimAscii(line);
        const size_t eq = trimmed.find('=');
        if (!trimmed.empty() && trimmed[0] != '#' && eq != std::string::npos) {
            const std::string key = trimAscii(trimmed.substr(0, eq));
            if (key == "url") {
                if (!replacedUrl) {
                    out << "url=" << normalized << "\n";
                    replacedUrl = true;
                }
                continue;
            }
            if (key == "tls_chunk")
                hasTlsChunk = true;
            if (key == "bsd_mode")
                hasBsdMode = true;
        }
        out << line << "\n";
    }
    if (!replacedUrl) {
        const std::string body = out.str();
        out.str("");
        out.clear();
        out << "url=" << normalized << "\n" << body;
    }
    if (!hasTlsChunk)
        out << "tls_chunk=1408\nsndbuf=262144\nrcvbuf=65536\ntcp_maxseg=1460\n"
               "tcp_nodelay=1\nyield_us=0\nworker_prio=56\ntimeout_sec=45\n";
    if (!hasBsdMode)
        out << "bsd_mode=system\n";
    return out.str();
}

bool hostsContentHasNimRedirect(const std::string& content) {
    return simulateDnsMitmResolve(content, "atum.hac.lp1.d4c.nintendo.net") ==
           "127.0.0.1";
}

bool simulateDnsMitmResolvesAllNimDomains(const std::string& hostsContent) {
    for (const char* host : kRequiredNimProbeHosts) {
        if (simulateDnsMitmResolve(hostsContent, host) != "127.0.0.1")
            return false;
    }
    return true;
}

namespace {

bool parseIniU32Value(const std::string& raw, uint32_t& out) {
    std::string v = trimAscii(raw);
    const size_t bang = v.find('!');
    if (bang != std::string::npos)
        v = trimAscii(v.substr(bang + 1));
    if (v.empty())
        return false;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(v.c_str(), &end, 0);
    if (!end || *end != '\0')
        return false;
    out = static_cast<uint32_t>(parsed);
    return true;
}

struct BgtcSetting {
    const char* key;
    const char* value;
};

constexpr BgtcSetting kFactoryBgtcSettings[] = {
    {"enable_halfawake", "u32!0x1"},
    {"minimum_interval_normal", "u32!0x4b0"},
    {"minimum_interval_save", "u32!0x15180"},
    {"battery_threshold_save", "u32!0x14"},
    {"battery_threshold_stop", "u32!0x14"},
};

constexpr BgtcSetting kFactoryNsNotificationSettings[] = {
    {"enable_download_task_list", "u8!0x1"},
    {"enable_download_ticket", "u8!0x1"},
    {"retry_interval_min", "u32!0x3c"},
    {"retry_interval_max", "u32!0xe10"},
};

} // namespace

bool systemSettingsHasHalfAwakeEnabled(const std::string& iniContent) {
    // Missing file or absent [bgtc] section means Horizon OS uses factory defaults.
    bool inBgtc = false;
    bool hasEnable = false;
    uint32_t enableVal = 1;
    uint32_t minNormal = 0x4b0;
    uint32_t battStop = 0x14;

    std::istringstream in(iniContent);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
            continue;
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inBgtc = (sec == "bgtc");
            continue;
        }
        if (!inBgtc)
            continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = lowerAscii(trimAscii(trimmed.substr(0, eq)));
        const std::string val = trimmed.substr(eq + 1);
        uint32_t parsed = 0;
        if (!parseIniU32Value(val, parsed))
            continue;
        if (key == "enable_halfawake") {
            hasEnable = true;
            enableVal = parsed;
        } else if (key == "minimum_interval_normal") {
            minNormal = parsed;
        } else if (key == "battery_threshold_stop") {
            battStop = parsed;
        }
    }
    if (hasEnable && enableVal == 0)
        return false;
    if (minNormal >= 0x7FFFFFFFu)
        return false;
    if (battStop >= 100u)
        return false;
    return true;
}

std::string enableHalfAwakeInSystemSettings(const std::string& iniContent) {
    constexpr size_t kNumKeys =
        sizeof(kFactoryBgtcSettings) / sizeof(kFactoryBgtcSettings[0]);
    bool seenKey[kNumKeys] = {};
    bool foundBgtcSection = false;
    bool inBgtc = false;

    std::istringstream in(iniContent);
    std::ostringstream out;
    std::string line;
    auto flushMissingBgtcKeys = [&] {
        for (size_t i = 0; i < kNumKeys; ++i) {
            if (!seenKey[i]) {
                out << kFactoryBgtcSettings[i].key << "="
                    << kFactoryBgtcSettings[i].value << "\n";
                seenKey[i] = true;
            }
        }
    };

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string trimmed = trimAscii(line);
        if (!trimmed.empty() && trimmed.front() == '[' && trimmed.back() == ']') {
            if (inBgtc)
                flushMissingBgtcKeys();
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inBgtc = (sec == "bgtc");
            if (inBgtc)
                foundBgtcSection = true;
            out << line << "\n";
            continue;
        }
        if (inBgtc && !trimmed.empty() && trimmed[0] != ';' && trimmed[0] != '#') {
            const size_t eq = trimmed.find('=');
            if (eq != std::string::npos) {
                const std::string key =
                    lowerAscii(trimAscii(trimmed.substr(0, eq)));
                bool replaced = false;
                for (size_t i = 0; i < kNumKeys; ++i) {
                    if (key == kFactoryBgtcSettings[i].key) {
                        if (!seenKey[i]) {
                            out << kFactoryBgtcSettings[i].key << "="
                                << kFactoryBgtcSettings[i].value << "\n";
                            seenKey[i] = true;
                        }
                        replaced = true;
                        break;
                    }
                }
                if (replaced)
                    continue;
            }
        }
        out << line << "\n";
    }
    if (inBgtc) {
        flushMissingBgtcKeys();
    } else if (!foundBgtcSection) {
        std::string cur = out.str();
        if (!trimAscii(cur).empty() && cur.back() != '\n')
            out << "\n";
        if (!trimAscii(cur).empty())
            out << "\n";
        out << "[bgtc]\n";
        flushMissingBgtcKeys();
    }
    return out.str();
}

bool systemSettingsHasDnsMitmEnabled(const std::string& iniContent) {
    bool inAtmosphere = false;
    std::istringstream in(iniContent);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
            continue;
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inAtmosphere = (sec == "atmosphere");
            continue;
        }
        if (!inAtmosphere)
            continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = lowerAscii(trimAscii(trimmed.substr(0, eq)));
        if (key != "enable_dns_mitm")
            continue;
        uint32_t parsed = 1;
        if (parseIniU32Value(trimmed.substr(eq + 1), parsed) && parsed == 0)
            return false;
    }
    return true;
}

bool systemSettingsHasNotificationsEnabled(const std::string& iniContent) {
    // Missing file or absent [ns.notification] keys means Horizon OS uses
    // factory defaults (enabled). UltraNX/Kefir disable download task list /
    // tickets and set retry intervals to 0x7FFFFFFF, which blocks nim.
    bool inNsNotif = false;
    bool hasTaskList = false;
    bool hasTicket = false;
    uint32_t taskListVal = 1;
    uint32_t ticketVal = 1;
    uint32_t retryMin = 0x3c;
    uint32_t retryMax = 0xe10;

    std::istringstream in(iniContent);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
            continue;
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inNsNotif = (sec == "ns.notification");
            continue;
        }
        if (!inNsNotif)
            continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = lowerAscii(trimAscii(trimmed.substr(0, eq)));
        uint32_t parsed = 0;
        if (!parseIniU32Value(trimmed.substr(eq + 1), parsed))
            continue;
        if (key == "enable_download_task_list") {
            hasTaskList = true;
            taskListVal = parsed;
        } else if (key == "enable_download_ticket") {
            hasTicket = true;
            ticketVal = parsed;
        } else if (key == "retry_interval_min") {
            retryMin = parsed;
        } else if (key == "retry_interval_max") {
            retryMax = parsed;
        }
    }
    if (hasTaskList && taskListVal == 0)
        return false;
    if (hasTicket && ticketVal == 0)
        return false;
    if (retryMin >= 0x7FFFFFFFu || retryMax >= 0x7FFFFFFFu)
        return false;
    return true;
}

std::string enableNotificationsInSystemSettings(const std::string& iniContent) {
    constexpr size_t kNumKeys =
        sizeof(kFactoryNsNotificationSettings) /
        sizeof(kFactoryNsNotificationSettings[0]);
    bool seenKey[kNumKeys] = {};
    bool foundSection = false;
    bool inSection = false;

    std::istringstream in(iniContent);
    std::ostringstream out;
    std::string line;
    auto flushMissingKeys = [&] {
        for (size_t i = 0; i < kNumKeys; ++i) {
            if (!seenKey[i]) {
                out << kFactoryNsNotificationSettings[i].key << "="
                    << kFactoryNsNotificationSettings[i].value << "\n";
                seenKey[i] = true;
            }
        }
    };

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string trimmed = trimAscii(line);
        if (!trimmed.empty() && trimmed.front() == '[' && trimmed.back() == ']') {
            if (inSection)
                flushMissingKeys();
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inSection = (sec == "ns.notification");
            if (inSection)
                foundSection = true;
            out << line << "\n";
            continue;
        }
        if (inSection && !trimmed.empty() && trimmed[0] != ';' &&
            trimmed[0] != '#') {
            const size_t eq = trimmed.find('=');
            if (eq != std::string::npos) {
                const std::string key =
                    lowerAscii(trimAscii(trimmed.substr(0, eq)));
                bool replaced = false;
                for (size_t i = 0; i < kNumKeys; ++i) {
                    if (key == kFactoryNsNotificationSettings[i].key) {
                        if (!seenKey[i]) {
                            out << kFactoryNsNotificationSettings[i].key << "="
                                << kFactoryNsNotificationSettings[i].value
                                << "\n";
                            seenKey[i] = true;
                        }
                        replaced = true;
                        break;
                    }
                }
                if (replaced)
                    continue;
            }
        }
        out << line << "\n";
    }
    if (inSection) {
        flushMissingKeys();
    } else if (!foundSection) {
        const std::string cur = out.str();
        if (!trimAscii(cur).empty()) {
            if (cur.back() != '\n')
                out << "\n";
            out << "\n";
        }
        out << "[ns.notification]\n";
        flushMissingKeys();
    }
    return out.str();
}

std::string prepareNativeSystemSettings(const std::string& iniContent) {
    const bool halfAwakeOk = systemSettingsHasHalfAwakeEnabled(iniContent);
    const bool notifOk = systemSettingsHasNotificationsEnabled(iniContent);
    const bool dnsMitmOk = systemSettingsHasDnsMitmEnabled(iniContent);
    if (halfAwakeOk && notifOk && dnsMitmOk)
        return iniContent;

    std::string result =
        halfAwakeOk ? iniContent : enableHalfAwakeInSystemSettings(iniContent);
    if (!notifOk)
        result = enableNotificationsInSystemSettings(result);
    if (dnsMitmOk)
        return result;

    // Flip explicit [atmosphere] enable_dns_mitm=u8!0x0 -> u8!0x1 while leaving
    // every other section and key untouched.
    std::istringstream in(result);
    std::ostringstream out;
    std::string line;
    bool inAtmosphere = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string trimmed = trimAscii(line);
        if (!trimmed.empty() && trimmed.front() == '[' && trimmed.back() == ']') {
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inAtmosphere = (sec == "atmosphere");
            out << line << "\n";
            continue;
        }
        if (inAtmosphere && !trimmed.empty() && trimmed[0] != ';' &&
            trimmed[0] != '#') {
            const size_t eq = trimmed.find('=');
            if (eq != std::string::npos &&
                lowerAscii(trimAscii(trimmed.substr(0, eq))) ==
                    "enable_dns_mitm") {
                out << "enable_dns_mitm=u8!0x1\n";
                continue;
            }
        }
        out << line << "\n";
    }
    return out.str();
}

bool exosphereHasMemModeEnabled(const std::string& iniContent) {
    bool inExosphere = false;
    std::istringstream in(iniContent);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
            continue;
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inExosphere = (sec == "exosphere");
            continue;
        }
        if (!inExosphere)
            continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos)
            continue;
        if (lowerAscii(trimAscii(trimmed.substr(0, eq))) != "enable_mem_mode")
            continue;
        uint32_t parsed = 0;
        if (parseIniU32Value(trimmed.substr(eq + 1), parsed))
            return parsed != 0;
    }
    return false;
}

std::string setExosphereMemModeEnabled(const std::string& iniContent) {
    if (exosphereHasMemModeEnabled(iniContent))
        return iniContent;

    std::istringstream in(iniContent);
    std::ostringstream out;
    std::string line;
    bool foundSection = false;
    bool inExosphere = false;
    bool wroteKey = false;

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string trimmed = trimAscii(line);
        if (!trimmed.empty() && trimmed.front() == '[' && trimmed.back() == ']') {
            if (inExosphere && !wroteKey) {
                out << "enable_mem_mode=1\n";
                wroteKey = true;
            }
            const std::string sec =
                lowerAscii(trimAscii(trimmed.substr(1, trimmed.size() - 2)));
            inExosphere = (sec == "exosphere");
            if (inExosphere)
                foundSection = true;
            out << line << "\n";
            continue;
        }
        if (inExosphere && !trimmed.empty() && trimmed[0] != ';' &&
            trimmed[0] != '#') {
            const size_t eq = trimmed.find('=');
            if (eq != std::string::npos &&
                lowerAscii(trimAscii(trimmed.substr(0, eq))) ==
                    "enable_mem_mode") {
                if (!wroteKey) {
                    out << "enable_mem_mode=1\n";
                    wroteKey = true;
                }
                continue;
            }
        }
        out << line << "\n";
    }
    if (inExosphere && !wroteKey) {
        out << "enable_mem_mode=1\n";
        wroteKey = true;
    } else if (!foundSection) {
        const std::string cur = out.str();
        if (!trimAscii(cur).empty()) {
            if (cur.back() != '\n')
                out << "\n";
            out << "\n";
        }
        out << "[exosphere]\n";
        out << "enable_mem_mode=1\n";
    }
    return out.str();
}

bool prodKeysContentHasRequiredKeys(const std::string& content) {
    bool hasHeaderKey = false;
    bool hasAppKaek = false;
    std::istringstream in(content);
    std::string line;
    while (std::getline(in, line)) {
        const size_t hashPos = line.find('#');
        if (hashPos != std::string::npos)
            line.erase(hashPos);
        const size_t eqPos = line.find('=');
        if (eqPos == std::string::npos)
            continue;
        const std::string key = lowerAscii(trimAscii(line.substr(0, eqPos)));
        const std::string val = trimAscii(line.substr(eqPos + 1));
        static constexpr char kKaekPrefix[] = "key_area_key_application_";
        static constexpr size_t kKaekPrefixLen = sizeof(kKaekPrefix) - 1;
        if (key == "header_key" && isHexString(val, 64)) {
            hasHeaderKey = true;
        } else if (key.size() == kKaekPrefixLen + 2 &&
                   key.rfind(kKaekPrefix, 0) == 0 &&
                   isHexString(key.substr(kKaekPrefixLen, 2), 2) &&
                   isHexString(val, 32)) {
            hasAppKaek = true;
        }
        if (hasHeaderKey && hasAppKaek)
            return true;
    }
    return false;
}

std::string removeManagedHostsBlock(const std::string& existingContent) {
    std::istringstream in(existingContent);
    std::ostringstream out;
    std::string line;
    bool skipping = false;
    bool removedAny = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string trimmed = trimAscii(line);
        if (trimmed == kNativeHostsMarkerStart) {
            skipping = true;
            removedAny = true;
            continue;
        }
        if (trimmed == kNativeHostsMarkerEnd) {
            skipping = false;
            continue;
        }
        if (!skipping)
            out << line << "\n";
    }
    std::string result = out.str();
    if (removedAny) {
        size_t lead = 0;
        while (lead < result.size() && result[lead] == '\n')
            ++lead;
        if (lead > 0)
            result.erase(0, lead);
    }
    while (result.size() >= 2 && result[result.size() - 1] == '\n' &&
           result[result.size() - 2] == '\n') {
        result.pop_back();
    }
    return result;
}

std::string mergeManagedHostsBlock(const std::string& existingContent,
                                   const std::string& managedBlockContent) {
    const std::string stripped = removeManagedHostsBlock(existingContent);
    // If the user already configured working manual 127.0.0.1 nim hosts outside
    // our managed markers (winning under last-match-wins), leave their file
    // untouched so we do not create duplicate entries.
    if (stripped == existingContent &&
        simulateDnsMitmResolvesAllNimDomains(stripped))
        return existingContent;

    // Place our managed 127.0.0.1 nim block AFTER existing user rules because
    // Atmosphère dns_mitm uses LAST-MATCH-WINS (entries are emplaced at the
    // front of the rule list): a catch-all `0.0.0.0 *nintendo*` rule above
    // stays in effect for every other Nintendo domain while our 25 nim hosts
    // below override it to 127.0.0.1.
    std::ostringstream out;
    if (!trimAscii(stripped).empty()) {
        out << stripped;
        if (stripped.back() != '\n')
            out << "\n";
        out << "\n";
    }
    out << kNativeHostsMarkerStart << "\n";
    std::istringstream blockIn(managedBlockContent);
    std::string line;
    while (std::getline(blockIn, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        out << line << "\n";
    }
    out << kNativeHostsMarkerEnd << "\n";
    return out.str();
}

std::vector<NativeInstallTaskSpec> selectNativePackages(
    const std::vector<DebridFile>& files,
    const std::string& infoHash,
    const std::string& baseTitleId,
    bool wantBase,
    bool wantPatch,
    const std::string& targetPatchVersion) {
    std::vector<NativeInstallTaskSpec> result;
    uint64_t baseTidVal = 0;
    const std::string normBase = lowerAscii(trimAscii(baseTitleId));
    const std::string normHash = lowerAscii(trimAscii(infoHash));
    if (!parseHexU64(normBase, baseTidVal) || !isHexString(normHash, 40))
        return result;
    baseTidVal &= ~0xFFFULL;
    const uint64_t patchTidVal = baseTidVal | 0x800ULL;
    const std::string baseHex = formatTidLower(baseTidVal);
    const std::string patchHex = formatTidLower(patchTidVal);

    uint32_t desiredPatchVer = 0;
    bool haveDesiredPatchVer = false;
    if (!targetPatchVersion.empty()) {
        std::string vstr = trimAscii(targetPatchVersion);
        if (!vstr.empty() && (vstr[0] == 'v' || vstr[0] == 'V'))
            vstr = vstr.substr(1);
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(vstr.c_str(), &end, 10);
        if (end && end > vstr.c_str() && *end == '\0' && parsed > 0) {
            desiredPatchVer = static_cast<uint32_t>(parsed);
            haveDesiredPatchVer = true;
        }
    }

    bool haveBase = false;
    NativeInstallTaskSpec bestBase;
    bool havePatch = false;
    bool patchExactMatch = false;
    NativeInstallTaskSpec bestPatch;

    std::vector<const DebridFile*> untaggedPackages;
    for (const DebridFile& file : files) {
        const std::string base = basenameOf(file.path);
        const bool isNsp = endsWithCi(base, ".nsp");
        const bool isNsz = endsWithCi(base, ".nsz");
        if (!isNsp && !isNsz)
            continue;
        char* fidEnd = nullptr;
        const unsigned long fid = std::strtoul(file.id.c_str(), &fidEnd, 10);
        if (!fidEnd || fidEnd == file.id.c_str() || *fidEnd != '\0' || fid == 0)
            continue;

        uint64_t tid = 0;
        if (!extractSwitchTid(base, tid)) {
            untaggedPackages.push_back(&file);
            continue;
        }
        const uint64_t fam = tid & ~0xFFFULL;
        const uint64_t low = tid & 0xFFFULL;
        if (fam != baseTidVal)
            continue;

        uint32_t ver = 0;
        const bool hasVer = extractVersionTag(base, ver);
        if (low == 0x000ULL && wantBase) {
            if (!hasVer || (ver != 0 && (ver % 65536u) != 0))
                ver = 0;
            NativeInstallTaskSpec cand;
            cand.isPatch = false;
            cand.baseTitleId = baseHex;
            cand.titleId = baseHex;
            cand.version = ver;
            cand.hash = normHash;
            cand.fileId = static_cast<uint32_t>(fid);
            cand.fileSize = file.bytes;
            cand.isNsz = isNsz;
            cand.displayPath = file.path;
            if (!haveBase || cand.version > bestBase.version ||
                (cand.version == bestBase.version && !cand.isNsz && bestBase.isNsz)) {
                bestBase = std::move(cand);
                haveBase = true;
            }
        } else if (low == 0x800ULL && wantPatch) {
            if (!hasVer || ver == 0)
                continue;
            NativeInstallTaskSpec cand;
            cand.isPatch = true;
            cand.baseTitleId = baseHex;
            cand.titleId = patchHex;
            cand.version = ver;
            cand.hash = normHash;
            cand.fileId = static_cast<uint32_t>(fid);
            cand.fileSize = file.bytes;
            cand.isNsz = isNsz;
            cand.displayPath = file.path;

            const bool isExact = haveDesiredPatchVer && ver == desiredPatchVer;
            if (!havePatch) {
                bestPatch = std::move(cand);
                havePatch = true;
                patchExactMatch = isExact;
            } else if (isExact && !patchExactMatch) {
                bestPatch = std::move(cand);
                patchExactMatch = true;
            } else if (isExact == patchExactMatch) {
                if (cand.version > bestPatch.version ||
                    (cand.version == bestPatch.version && !cand.isNsz &&
                     bestPatch.isNsz)) {
                    bestPatch = std::move(cand);
                }
            }
        }
    }

    // Fallback for single-package torrents whose filename omits the [01...] TID.
    if (!haveBase && !havePatch && untaggedPackages.size() == 1) {
        const DebridFile& file = *untaggedPackages[0];
        const std::string base = basenameOf(file.path);
        const bool isNsz = endsWithCi(base, ".nsz");
        const uint32_t fid =
            static_cast<uint32_t>(std::strtoul(file.id.c_str(), nullptr, 10));
        uint32_t ver = 0;
        const bool hasVer = extractVersionTag(base, ver);
        if (wantPatch && !wantBase && hasVer && ver > 0) {
            NativeInstallTaskSpec cand;
            cand.isPatch = true;
            cand.baseTitleId = baseHex;
            cand.titleId = patchHex;
            cand.version = ver;
            cand.hash = normHash;
            cand.fileId = fid;
            cand.fileSize = file.bytes;
            cand.isNsz = isNsz;
            cand.displayPath = file.path;
            bestPatch = std::move(cand);
            havePatch = true;
        } else if (wantBase && (!hasVer || ver == 0)) {
            NativeInstallTaskSpec cand;
            cand.isPatch = false;
            cand.baseTitleId = baseHex;
            cand.titleId = baseHex;
            cand.version = 0;
            cand.hash = normHash;
            cand.fileId = fid;
            cand.fileSize = file.bytes;
            cand.isNsz = isNsz;
            cand.displayPath = file.path;
            bestBase = std::move(cand);
            haveBase = true;
        }
    }

    if (wantBase && haveBase)
        result.push_back(std::move(bestBase));
    if (wantPatch && havePatch)
        result.push_back(std::move(bestPatch));
    return result;
}

bool parseNativeLiveStatusJson(const std::string& json,
                               NativeSysmoduleLiveStatus& out) {
    out = NativeSysmoduleLiveStatus{};
    Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object())
        return false;
    if (!root.value("ok", false))
        return false;
    out.reachable = true;
    out.version = root.value("version", std::string());
    out.protocol = root.value("protocol", 0);
    out.torrserverUrl = root.value("torrserver_url", std::string());
    out.torrserverOk = root.value("torrserver_ok", false);
    out.torrserverVersion = root.value("torrserver_version", std::string());
    out.indexedTitles = root.value("indexed_titles", static_cast<size_t>(0));
    out.pinnedTasks = root.value("pinned_tasks", static_cast<size_t>(0));
    out.activeStreams = root.value("active_streams", 0);
    out.activeTid = root.value("active_tid", std::string());
    out.activeBytes = root.value("active_bytes", static_cast<uint64_t>(0));
    out.activeTotal = root.value("active_total", static_cast<uint64_t>(0));
    out.activePhase = root.value("active_phase", std::string());
    out.activeSpeedBps = root.value("active_speed_bps", static_cast<uint64_t>(0));
    out.ffDone = root.value("ff_done", static_cast<uint64_t>(0));
    out.ffTarget = root.value("ff_target", static_cast<uint64_t>(0));
    out.retryCount = root.value("retry_count", static_cast<uint32_t>(0));
    return true;
}

bool parseNativePinnedTasksJson(const std::string& json,
                                std::vector<NativePinnedTask>& out) {
    out.clear();
    Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object())
        return false;
    if (!root.contains("tasks") || !root["tasks"].is_array())
        return false;
    for (const auto& item : root["tasks"]) {
        if (!item.is_object())
            continue;
        NativePinnedTask t;
        t.baseTitleId = lowerAscii(item.value("base_tid", std::string()));
        t.titleId = lowerAscii(item.value("title_id", std::string()));
        if (t.baseTitleId.empty() || t.titleId.empty())
            continue;
        t.isPatch = item.value("is_patch", false);
        t.version = item.value("version", static_cast<uint32_t>(0));
        t.hash = lowerAscii(item.value("hash", std::string()));
        t.fileId = item.value("file_id", static_cast<uint32_t>(0));
        t.fileSize = item.value("file_size", static_cast<uint64_t>(0));
        t.isNsz = item.value("is_nsz", false);
        t.direct = item.value("direct", false);
        out.push_back(std::move(t));
    }
    return true;
}

NativeInstallService::NativeInstallService(std::string sdRoot,
                                           std::string romfsRoot,
                                           NativeHttpTransport httpTransport,
                                           TsTransport torrserverTransport,
                                           SwitchMmcTarget mmcTarget,
                                           SslBuildIdProvider sslBuildIdProvider,
                                           SslNsoProvider sslNsoProvider)
    : sdRoot_(std::move(sdRoot)),
      romfsRoot_(std::move(romfsRoot)),
      http_(httpTransport ? std::move(httpTransport) : defaultCurlTransport),
      tsTransport_(std::move(torrserverTransport)),
      mmcTarget_(mmcTarget),
      sslBuildIdProvider_(std::move(sslBuildIdProvider)),
      sslNsoProvider_(std::move(sslNsoProvider)) {
#ifdef __SWITCH__
    if (!sslBuildIdProvider_)
        sslBuildIdProvider_ = detectConsoleSslBuildId;
    if (!sslNsoProvider_)
        sslNsoProvider_ = readConsoleSslMainNso;
#endif
}

std::string NativeInstallService::sdPath(const std::string& rel) const {
    if (sdRoot_.empty())
        return rel;
    if (sdRoot_.back() == '/' || (!rel.empty() && rel.front() == '/'))
        return sdRoot_ + rel;
    return sdRoot_ + "/" + rel;
}

std::string NativeInstallService::romfsPath(const std::string& rel) const {
    if (romfsRoot_.empty())
        return rel;
    if (romfsRoot_.back() == '/' || (!rel.empty() && rel.front() == '/'))
        return romfsRoot_ + rel;
    return romfsRoot_ + "/" + rel;
}

bool NativeInstallService::isSysmmcActive() const {
    if (mmcTarget_ == SwitchMmcTarget::SysMmc)
        return true;
    if (mmcTarget_ == SwitchMmcTarget::EmuMmc)
        return false;
#ifdef __SWITCH__
    if (R_SUCCEEDED(splInitialize())) {
        u64 emummcType = 0;
        // Exosphere custom SplConfigItem 65007 (ExosphereEmummcType):
        // 0 = sysMMC, >0 = emuMMC.
        const Result rc =
            splGetConfig(static_cast<SplConfigItem>(65007), &emummcType);
        splExit();
        if (R_SUCCEEDED(rc))
            return emummcType == 0;
    }
#endif
    return false;
}

std::string NativeInstallService::activeHostsRelPath() const {
    if (isSysmmcActive())
        return "atmosphere/hosts/sysmmc.txt";

    // Atmosphère dns_mitm checks emummc_%04x.txt before emummc.txt when an
    // emuMMC-ID-specific file exists. Reuse it if present so we don't write
    // into an ignored emummc.txt.
    const std::string hostsDir = sdPath("atmosphere/hosts");
    if (DIR* dir = opendir(hostsDir.c_str())) {
        std::string specific;
        while (dirent* ent = readdir(dir)) {
            const std::string name = ent->d_name;
            const std::string lower = lowerAscii(name);
            if (lower.size() == 15 && lower.rfind("emummc_", 0) == 0 &&
                lower.substr(11) == ".txt" &&
                isHexString(lower.substr(7, 4), 4)) {
                specific = "atmosphere/hosts/" + name;
                break;
            }
        }
        closedir(dir);
        if (!specific.empty())
            return specific;
    }
    return "atmosphere/hosts/emummc.txt";
}

std::string NativeInstallService::findSystemSettingsBackupPath() const {
    const std::string primary = sdPath("atmosphere/config/system_settings.ini.bak");
    if (fileExists(primary))
        return primary;
    return {};
}

std::string NativeInstallService::findExosphereBackupPath() const {
    const std::string primary = sdPath("exosphere.ini.bak");
    if (fileExists(primary))
        return primary;
    return {};
}

bool NativeInstallService::syncHostsFile(bool& changed,
                                         std::string& error) const {
    changed = false;
    const std::string hostsTplSrc = romfsPath("native-install/hosts-emummc.txt");
    std::string hostsTpl;
    if (!readFileAll(hostsTplSrc, hostsTpl))
        return true;

    const std::string hostsDst = sdPath(activeHostsRelPath());
    std::string existingHosts;
    const bool targetExists = readFileAll(hostsDst, existingHosts);
    if (!targetExists) {
        // Atmosphère dns_mitm stops reading default.txt as soon as emummc.txt
        // (or sysmmc.txt) exists. Inherit default.txt so we never silently
        // disable a user's existing Nintendo DNS blocks.
        std::string defaultHosts;
        if (readFileAll(sdPath("atmosphere/hosts/default.txt"), defaultHosts) &&
            !trimAscii(defaultHosts).empty()) {
            existingHosts = std::move(defaultHosts);
        }
    }

    const std::string mergedHosts =
        mergeManagedHostsBlock(existingHosts, hostsTpl);
    if (!targetExists || mergedHosts != existingHosts) {
        if (!writeFileAtomic(hostsDst, mergedHosts.data(), mergedHosts.size(),
                             error))
            return false;
        changed = true;
    }
    return true;
}

bool NativeInstallService::syncSystemSettingsFile(bool& changed,
                                                  std::string& error) const {
    changed = false;
    const std::string iniPath = sdPath("atmosphere/config/system_settings.ini");
    std::string existing;
    readFileAll(iniPath, existing);
    const std::string updated = prepareNativeSystemSettings(existing);
    if (updated == existing)
        return true;

    if (!existing.empty()) {
        const std::string bakPath = iniPath + ".bak";
        if (!fileExists(bakPath)) {
            std::string bakErr;
            if (!writeFileAtomic(bakPath, existing.data(), existing.size(),
                                 bakErr)) {
                error = bakErr.empty()
                            ? "Unable to save backup of system_settings.ini."
                            : bakErr;
                return false;
            }
        }
    }
    if (!writeFileAtomic(iniPath, updated.data(), updated.size(), error))
        return false;
    changed = true;
    log_msg("[native_install] prepared system_settings.ini ([bgtc] + dns_mitm, backup preserved)\n");
    return true;
}

bool NativeInstallService::commitSd() const {
#ifdef __SWITCH__
    if (sdRoot_.rfind("sdmc:", 0) == 0) {
        const Result rc = fsdevCommitDevice("sdmc");
        if (R_FAILED(rc)) {
            diagnostic_error("native_install", "commit_sdmc",
                             "result=0x%08x", rc);
            return false;
        }
    }
#endif
    return true;
}

bool NativeInstallService::syncSslPatches(
    bool& changed,
    std::vector<std::string>& installedRelPaths,
    std::string& error) const {
    changed = false;
    installedRelPaths.clear();
    error.clear();

    const std::string caSrc =
        romfsPath("native-install/patches/disable_ca_verification");
    const std::string pkiSrc =
        romfsPath("native-install/patches/ignore_blank_client_pki");
    const std::string caRelDir =
        "atmosphere/exefs_patches/disable_ca_verification";
    const std::string pkiRelDir =
        "atmosphere/exefs_patches/ignore_blank_client_pki";
    const std::string caDst = sdPath(caRelDir);
    const std::string pkiDst = sdPath(pkiRelDir);

    std::string detectedBuildId;
    std::string detectErr;
    if (sslBuildIdProvider_)
        sslBuildIdProvider_(detectedBuildId, detectErr);

    if (detectedBuildId.empty()) {
        // Fallback for PC tests or environments where ssl Build ID cannot be
        // queried: copy the bundled RomFS patch sets.
        if (!copyIpsDirectory(caSrc, caDst, caRelDir, changed,
                              installedRelPaths, error))
            return false;
        if (!copyIpsDirectory(pkiSrc, pkiDst, pkiRelDir, changed,
                              installedRelPaths, error))
            return false;
        return true;
    }

    std::string caFileName;
    std::string pkiFileName;
    const std::string bundledCa =
        findIpsFileForBuildId(caSrc, detectedBuildId, &caFileName);
    const std::string bundledPki =
        findIpsFileForBuildId(pkiSrc, detectedBuildId, &pkiFileName);

    if (!bundledCa.empty() && !bundledPki.empty()) {
        if (!ensureDirRecursive(caDst) || !ensureDirRecursive(pkiDst)) {
            error = "Unable to create SSL patch directories.";
            return false;
        }
        bool caChanged = false;
        bool pkiChanged = false;
        if (!copyFileIfChanged(bundledCa, caDst + "/" + caFileName, caChanged,
                               error))
            return false;
        if (!copyFileIfChanged(bundledPki, pkiDst + "/" + pkiFileName,
                               pkiChanged, error))
            return false;
        installedRelPaths.push_back(caRelDir + "/" + caFileName);
        installedRelPaths.push_back(pkiRelDir + "/" + pkiFileName);
        changed = caChanged || pkiChanged;
        log_msg("[native_install] installed bundled SSL patches for %s (changed=%d)\n",
                detectedBuildId.c_str(), changed ? 1 : 0);
        return true;
    }

    // Dynamic on-device generation for an unbundled HOS ssl Build ID.
    if (!sslNsoProvider_) {
        error = "SSL patches are not bundled for Build ID " + detectedBuildId +
                " and on-device generation is unavailable.";
        return false;
    }
    std::vector<uint8_t> nsoBytes;
    if (!sslNsoProvider_(nsoBytes, error)) {
        error = "Unable to read console ssl binary for " + detectedBuildId +
                ": " + error;
        return false;
    }
    GeneratedSslPatches gen;
    if (!generateSslPatchesFromNso(nsoBytes, gen, error)) {
        error = "Unable to generate SSL patches for " + detectedBuildId +
                ": " + error;
        return false;
    }
    if (gen.buildId != detectedBuildId) {
        error = "Console ssl Build ID mismatch (running=" + detectedBuildId +
                ", NSO=" + gen.buildId + ").";
        return false;
    }
    if (!ensureDirRecursive(caDst) || !ensureDirRecursive(pkiDst)) {
        error = "Unable to create SSL patch directories.";
        return false;
    }
    const std::string outName = gen.buildId + ".ips";
    bool caChanged = false;
    bool pkiChanged = false;
    if (!writeBytesIfChanged(caDst + "/" + outName, gen.disableCaIps,
                             caChanged, error))
        return false;
    if (!writeBytesIfChanged(pkiDst + "/" + outName, gen.ignorePkiIps,
                             pkiChanged, error))
        return false;
    installedRelPaths.push_back(caRelDir + "/" + outName);
    installedRelPaths.push_back(pkiRelDir + "/" + outName);
    changed = caChanged || pkiChanged;
    log_msg("[native_install] generated on-device SSL patches for %s "
            "(ca=0x%x/0x%x/0x%x pki=0x%x changed=%d)\n",
            gen.buildId.c_str(), gen.caOffset1, gen.caOffset2, gen.caOffset3,
            gen.pkiOffset, changed ? 1 : 0);
    return true;
}

bool NativeInstallService::recordInstallManifest(
    const std::string& hostsRelPath,
    const std::vector<std::string>& ipsRelPaths,
    std::string& error) const {
    const std::string manifestPath =
        sdPath("switch/pipensx/native_install_manifest.json");
    std::vector<std::string> mergedIps = ipsRelPaths;
    std::string existingText;
    if (readFileAll(manifestPath, existingText)) {
        Json prev = Json::parse(existingText, nullptr, false);
        if (prev.is_object() && prev.contains("ips_files") &&
            prev["ips_files"].is_array()) {
            for (const auto& item : prev["ips_files"]) {
                if (item.is_string())
                    mergedIps.push_back(item.get<std::string>());
            }
        }
    }
    std::sort(mergedIps.begin(), mergedIps.end());
    mergedIps.erase(std::unique(mergedIps.begin(), mergedIps.end()),
                    mergedIps.end());

    Json root;
    root["version"] = 1;
    root["hosts_file"] = hostsRelPath;
    root["ips_files"] = mergedIps;
    const std::string dumped = root.dump(2) + "\n";
    return writeFileAtomic(manifestPath, dumped.data(), dumped.size(), error);
}

NativeSysmoduleInstallStatus NativeInstallService::inspectInstallStatus() const {
    NativeSysmoduleInstallStatus st;
    const std::string bundledExefs = romfsPath("native-install/exefs.nsp");
    const std::string installedExefs =
        sdPath(std::string("atmosphere/contents/") + kNativeSysmoduleTitleId +
               "/exefs.nsp");
    const std::string bootFlag =
        sdPath(std::string("atmosphere/contents/") + kNativeSysmoduleTitleId +
               "/flags/boot2.flag");
    st.activeMmcIsSysmmc = isSysmmcActive();
    const std::string hostsActive = sdPath(activeHostsRelPath());
    const std::string hostsDefault = sdPath("atmosphere/hosts/default.txt");
    const std::string caSrc =
        romfsPath("native-install/patches/disable_ca_verification");
    const std::string pkiSrc =
        romfsPath("native-install/patches/ignore_blank_client_pki");
    const std::string caDir =
        sdPath("atmosphere/exefs_patches/disable_ca_verification");
    const std::string pkiDir =
        sdPath("atmosphere/exefs_patches/ignore_blank_client_pki");
    const std::string cfgPath = sdPath("switch/torrserver-sys.cfg");

    st.bundledAvailable = fileExists(bundledExefs);
    st.exefsInstalled = fileExists(installedExefs);
    st.bootFlagEnabled = fileExists(bootFlag);

    // Inspect SSL patches against the console's exact ssl Build ID when
    // available (always on Switch, optional in PC tests).
    std::string detectErr;
    if (sslBuildIdProvider_)
        sslBuildIdProvider_(st.sslPatch.detectedBuildId, detectErr);
    st.sslPatch.canGenerateOnDevice = static_cast<bool>(sslNsoProvider_);

    bool sslNeedsUpdate = false;
    if (!st.sslPatch.detectedBuildId.empty()) {
        const std::string& bid = st.sslPatch.detectedBuildId;
        const std::string bundledCa = findIpsFileForBuildId(caSrc, bid);
        const std::string bundledPki = findIpsFileForBuildId(pkiSrc, bid);
        const std::string installedCa = findIpsFileForBuildId(caDir, bid);
        const std::string installedPki = findIpsFileForBuildId(pkiDir, bid);

        st.sslPatch.caBundledInRomfs = !bundledCa.empty();
        st.sslPatch.pkiBundledInRomfs = !bundledPki.empty();
        st.sslPatch.caPatchInstalled = !installedCa.empty();
        st.sslPatch.pkiPatchInstalled = !installedPki.empty();
        st.sslPatch.generatedOnDevice =
            st.sslPatch.bothInstalled() && !st.sslPatch.bothBundled();
        st.sslPatchesInstalled = st.sslPatch.bothInstalled();

        if (!st.sslPatchesInstalled) {
            sslNeedsUpdate = true;
        } else {
            if (!bundledCa.empty() && !filesHaveSameContent(bundledCa, installedCa))
                sslNeedsUpdate = true;
            if (!bundledPki.empty() && !filesHaveSameContent(bundledPki, installedPki))
                sslNeedsUpdate = true;
        }
    } else {
        st.sslPatch.caPatchInstalled = directoryHasIpsFiles(caDir);
        st.sslPatch.pkiPatchInstalled = directoryHasIpsFiles(pkiDir);
        st.sslPatch.caBundledInRomfs = directoryHasIpsFiles(caSrc);
        st.sslPatch.pkiBundledInRomfs = directoryHasIpsFiles(pkiSrc);
        st.sslPatchesInstalled = st.sslPatch.bothInstalled();
        sslNeedsUpdate =
            ipsDirectoryNeedsUpdate(caSrc, caDir) ||
            ipsDirectoryNeedsUpdate(pkiSrc, pkiDir);
    }

    if (st.bundledAvailable && st.exefsInstalled) {
        st.updateAvailable =
            !filesHaveSameContent(bundledExefs, installedExefs) ||
            sslNeedsUpdate;
    }

    // Match Atmosphère dns_mitm lookup order: active MMC file takes priority;
    // default.txt is only read when the MMC-specific file does not exist.
    std::string hostsText;
    if (readFileAll(hostsActive, hostsText)) {
        st.hostsConfigured = simulateDnsMitmResolvesAllNimDomains(hostsText);
    } else if (readFileAll(hostsDefault, hostsText)) {
        st.hostsConfigured = simulateDnsMitmResolvesAllNimDomains(hostsText);
    }

    std::string sysSettingsText;
    if (readFileAll(sdPath("atmosphere/config/system_settings.ini"),
                    sysSettingsText)) {
        st.sleepDownloadsEnabled =
            systemSettingsHasHalfAwakeEnabled(sysSettingsText);
        st.notificationsEnabled =
            systemSettingsHasNotificationsEnabled(sysSettingsText);
        st.dnsMitmEnabled = systemSettingsHasDnsMitmEnabled(sysSettingsText);
    } else {
        st.sleepDownloadsEnabled = true;
        st.notificationsEnabled = true;
        st.dnsMitmEnabled = true;
    }
    st.systemSettingsBackupPresent = !findSystemSettingsBackupPath().empty();

    std::string exoText;
    if (readFileAll(sdPath("exosphere.ini"), exoText)) {
        st.exosphereMemModeEnabled = exosphereHasMemModeEnabled(exoText);
    }
    st.exosphereBackupPresent = !findExosphereBackupPath().empty();

    std::string foundKeysPath;
    st.prodKeysPresent = findValidProdKeys(&foundKeysPath);
    st.prodKeysPath = std::move(foundKeysPath);

    std::string cfgText;
    if (readFileAll(cfgPath, cfgText)) {
        st.configUrl = parseTorrserverConfigUrl(cfgText);
    }
    return st;
}

bool NativeInstallService::findValidProdKeys(std::string* pathOut) const {
    static const char* const kRelPaths[] = {
        "switch/prod.keys",
        "prod.keys",
        "switch/pipensx/prod.keys",
    };
    for (const char* rel : kRelPaths) {
        const std::string full = sdPath(rel);
        std::string text;
        if (readFileAll(full, text) && prodKeysContentHasRequiredKeys(text)) {
            if (pathOut)
                *pathOut = full;
            return true;
        }
    }
    if (pathOut)
        pathOut->clear();
    return false;
}

bool NativeInstallService::checkProdKeys(std::string& error) const {
    if (findValidProdKeys(nullptr))
        return true;
    error = "prod.keys not found or incomplete. Dump keys with Lockpick_RCM "
            "to sdmc:/switch/prod.keys and try again.";
    return false;
}

bool checkNativeHos(std::string& error) {
#ifdef __SWITCH__
    unsigned major, minor, micro;
    queryConsoleHosVersion(major, minor, micro);
    if (!supportsNativeBackground(major)) {
        error = "Background installation requires HOS 23.0.0 or later.";
        return false;
    }
#else
    (void)error;
#endif
    return true;
}

bool NativeInstallService::installSysmodule(const std::string& torrserverUrl,
                                            bool& needsReboot,
                                            std::string& error) const {
    needsReboot = false;
    error.clear();

    const std::string bundledExefs = romfsPath("native-install/exefs.nsp");
    if (!fileExists(bundledExefs)) {
        error = "Bundled sysmodule binary not found in RomFS.";
        return false;
    }

    const std::string contentBase =
        sdPath(std::string("atmosphere/contents/") + kNativeSysmoduleTitleId);
    const std::string exefsDst = contentBase + "/exefs.nsp";
    const std::string bootFlagDst = contentBase + "/flags/boot2.flag";
    const std::string toolboxSrc = romfsPath("native-install/toolbox.json");
    const std::string toolboxDst = contentBase + "/toolbox.json";

    if (!checkNativeHos(error)) return false;
    if (!checkProdKeys(error)) return false;
#ifdef __SWITCH__
    uint64_t footprint = 0;
    const bool parsedFootprint = parseExefsRamFootprint(bundledExefs, footprint);
    if (!parsedFootprint || footprint > kNativeFootprintBytes) {
        log_msg("[native_install] bundled exefs.nsp footprint check failed "
                "parsed=%d footprint=%llu limit=%llu\n",
                parsedFootprint ? 1 : 0,
                static_cast<unsigned long long>(footprint),
                static_cast<unsigned long long>(kNativeFootprintBytes));
        error = "Unverified background module size.";
        return false;
    }
    NativeSysmoduleLiveStatus beforeInstall;
    std::string ignored;
    const bool running = probeLiveStatus(beforeInstall, ignored);
    if (running && (beforeInstall.protocol != 2 || !filesHaveSameContent(bundledExefs, exefsDst))) {
        error = "Stop the old background module before updating.";
        return false;
    }
    const auto mem = queryHorizonSystemMemory();
    if (!evaluateNativeSystemRam(mem.available && mem.system.valid,
                                  mem.system.freeBytes, running).sufficient) {
        error = "Cannot confirm sufficient free System RAM.";
        return false;
    }
#endif

    bool exefsChanged = false;
    if (!copyFileIfChanged(bundledExefs, exefsDst, exefsChanged, error))
        return false;
    if (exefsChanged)
        needsReboot = true;

    if (!fileExists(bootFlagDst)) {
        if (!writeFileAtomic(bootFlagDst, "", 0, error))
            return false;
        needsReboot = true;
    }

    if (fileExists(toolboxSrc)) {
        bool ignored = false;
        if (!copyFileIfChanged(toolboxSrc, toolboxDst, ignored, error))
            return false;
    }

    // Merge Atmosphère dns_mitm hosts block into the active MMC hosts file
    // (emummc.txt or sysmmc.txt), preserving existing entries & default.txt.
    bool hostsChanged = false;
    if (!syncHostsFile(hostsChanged, error))
        return false;
    if (hostsChanged)
        needsReboot = true;

    // Install SSL patches required for local HTTPS mirror + blank PRODINFO
    // (bundled <BUILD_ID>.ips first, else dynamic on-device AArch64 patcher).
    bool patchesChanged = false;
    std::vector<std::string> installedIpsRelPaths;
    if (!syncSslPatches(patchesChanged, installedIpsRelPaths, error))
        return false;
    if (patchesChanged)
        needsReboot = true;

    // Automatically ensure [bgtc] half-awake, [ns.notification] download task
    // list + ticket + retries, and enable_dns_mitm in system_settings.ini
    // (saving a one-time .bak backup; telemetry & network_update untouched).
    bool sysSettingsChanged = false;
    if (!syncSystemSettingsFile(sysSettingsChanged, error))
        return false;
    if (sysSettingsChanged)
        needsReboot = true;

    // Sync TorrServer URL & proven loopback profile into torrserver-sys.cfg.
    const std::string cfgPath = sdPath("switch/torrserver-sys.cfg");
    std::string existingCfg;
    readFileAll(cfgPath, existingCfg);
    const std::string mergedCfg =
        mergeTorrserverConfig(existingCfg, torrserverUrl);
    if (mergedCfg != existingCfg) {
        if (!writeFileAtomic(cfgPath, mergedCfg.data(), mergedCfg.size(), error))
            return false;
    }

    if (!recordInstallManifest(activeHostsRelPath(), installedIpsRelPaths, error))
        return false;

    commitSd();

    // If sysmodule is not currently reachable on 127.0.0.1:443, a reboot is
    // needed to load it (or if it is already running and unchanged, reload it).
    NativeSysmoduleLiveStatus live;
    std::string probeErr;
    if (!probeLiveStatus(live, probeErr)) {
        needsReboot = true;
    } else if (!needsReboot) {
        std::string reloadErr;
        reloadSysmodule(live, reloadErr);
    }

    log_msg("[native_install] installed sysmodule (needsReboot=%d mmc=%s url=%s)\n",
            needsReboot ? 1 : 0, isSysmmcActive() ? "sysmmc" : "emummc",
            torrserverUrl.c_str());
    return true;
}

bool NativeInstallService::uninstallSysmodule(std::string& error) const {
    error.clear();

#ifdef __SWITCH__
    // Stop the running sysmodule cleanly before deleting its files on SD.
    uint64_t sysTid = 0;
    if (parseHexU64(kNativeSysmoduleTitleId, sysTid)) {
        if (R_SUCCEEDED(pmshellInitialize())) {
            const Result termRc = pmshellTerminateProgram(sysTid);
            pmshellExit();
            log_msg("[native_install] pmshellTerminateProgram(%016llx) rc=0x%08x\n",
                    static_cast<unsigned long long>(sysTid), termRc);
        }
        if (R_SUCCEEDED(pmdmntInitialize())) {
            for (int i = 0; i < 15; ++i) {
                u64 pid = 0;
                if (R_FAILED(pmdmntGetProcessId(&pid, sysTid)) || pid == 0)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            pmdmntExit();
        }
    }
#endif

    const std::string contentBase =
        sdPath(std::string("atmosphere/contents/") + kNativeSysmoduleTitleId);
    unlink((contentBase + "/exefs.nsp").c_str());
    unlink((contentBase + "/flags/boot2.flag").c_str());
    unlink((contentBase + "/toolbox.json").c_str());
    rmdir((contentBase + "/flags").c_str());
    rmdir(contentBase.c_str());

    // Remove runtime config, log, and cache directory created by the sysmodule.
    unlink(sdPath("switch/torrserver-sys.cfg").c_str());
    unlink(sdPath("switch/torrserver-sys.log").c_str());
    removeDirectoryFiles(sdPath("switch/torrserver-cache"));

    // Remove only manifest-tracked IPS patches written by pipensx (never
    // touch unrelated user patches in exefs_patches).
    std::vector<std::string> hostRelPaths = {
        "atmosphere/hosts/emummc.txt",
        "atmosphere/hosts/sysmmc.txt",
    };
    const std::string manifestPath =
        sdPath("switch/pipensx/native_install_manifest.json");
    std::string manifestText;
    if (readFileAll(manifestPath, manifestText)) {
        Json root = Json::parse(manifestText, nullptr, false);
        if (root.is_object()) {
            if (root.contains("ips_files") && root["ips_files"].is_array()) {
                for (const auto& item : root["ips_files"]) {
                    if (!item.is_string())
                        continue;
                    const std::string rel = item.get<std::string>();
                    if (!rel.empty())
                        unlink(sdPath(rel).c_str());
                }
            }
            if (root.contains("hosts_file") && root["hosts_file"].is_string()) {
                const std::string hf = root["hosts_file"].get<std::string>();
                if (!hf.empty())
                    hostRelPaths.push_back(hf);
            }
        }
        unlink(manifestPath.c_str());
    }
    rmdir(sdPath("atmosphere/exefs_patches/disable_ca_verification").c_str());
    rmdir(sdPath("atmosphere/exefs_patches/ignore_blank_client_pki").c_str());

    // Also include any emummc_XXXX.txt present in atmosphere/hosts/.
    const std::string hostsDir = sdPath("atmosphere/hosts");
    if (DIR* dir = opendir(hostsDir.c_str())) {
        while (dirent* ent = readdir(dir)) {
            const std::string name = ent->d_name;
            const std::string lower = lowerAscii(name);
            if (lower.size() == 15 && lower.rfind("emummc_", 0) == 0 &&
                lower.substr(11) == ".txt") {
                hostRelPaths.push_back("atmosphere/hosts/" + name);
            }
        }
        closedir(dir);
    }
    std::sort(hostRelPaths.begin(), hostRelPaths.end());
    hostRelPaths.erase(std::unique(hostRelPaths.begin(), hostRelPaths.end()),
                       hostRelPaths.end());

    // Remove only our managed block from active MMC host files. If removing
    // it leaves the file empty or identical to default.txt (seeded during
    // install), remove the MMC-specific file so Atmosphère reads default.txt.
    std::string defaultHosts;
    const bool hasDefault =
        readFileAll(sdPath("atmosphere/hosts/default.txt"), defaultHosts);
    for (const std::string& rel : hostRelPaths) {
        const std::string hostsDst = sdPath(rel);
        std::string existingHosts;
        if (!readFileAll(hostsDst, existingHosts))
            continue;
        const std::string cleaned = removeManagedHostsBlock(existingHosts);
        if (cleaned == existingHosts)
            continue;
        if (trimAscii(cleaned).empty() ||
            (hasDefault && trimAscii(cleaned) == trimAscii(defaultHosts))) {
            unlink(hostsDst.c_str());
        } else if (!writeFileAtomic(hostsDst, cleaned.data(), cleaned.size(),
                                    error)) {
            return false;
        }
    }

    // Restore original system_settings.ini and legacy exosphere.ini from our
    // backups if either was saved.
    if (!findSystemSettingsBackupPath().empty() ||
        !findExosphereBackupPath().empty()) {
        bool ignoredReboot = false;
        if (!restoreConfigBackups(ignoredReboot, error))
            return false;
    }

    commitSd();
    log_msg("[native_install] uninstalled sysmodule\n");
    return true;
}

bool NativeInstallService::syncConfig(const std::string& torrserverUrl,
                                      std::string& error) const {
    error.clear();
    const std::string cfgPath = sdPath("switch/torrserver-sys.cfg");
    std::string existingCfg;
    readFileAll(cfgPath, existingCfg);
    const std::string mergedCfg =
        mergeTorrserverConfig(existingCfg, torrserverUrl);
    if (mergedCfg != existingCfg) {
        if (!writeFileAtomic(cfgPath, mergedCfg.data(), mergedCfg.size(), error))
            return false;
        commitSd();
    }
    NativeSysmoduleLiveStatus live;
    std::string ignored;
    reloadSysmodule(live, ignored);
    return true;
}

bool NativeInstallService::ensureAtmosphereConfigs(bool& needsReboot,
                                                   std::string& error) const {
    needsReboot = false;
    error.clear();
    bool hostsChanged = false;
    if (!syncHostsFile(hostsChanged, error))
        return false;
    bool sysChanged = false;
    if (!syncSystemSettingsFile(sysChanged, error))
        return false;
    if (hostsChanged || sysChanged) {
        commitSd();
        needsReboot = true;
    }
    return true;
}

bool NativeInstallService::enableSleepDownloads(bool& needsReboot,
                                                std::string& error) const {
    needsReboot = false;
    error.clear();
    bool changed = false;
    if (!syncSystemSettingsFile(changed, error))
        return false;
    if (changed) {
        commitSd();
        needsReboot = true;
    }
    return true;
}

bool NativeInstallService::restoreSystemSettingsBackup(
    bool& needsReboot,
    std::string& error) const {
    needsReboot = false;
    error.clear();
    const std::string bakPath = findSystemSettingsBackupPath();
    if (bakPath.empty())
        return true;
    std::string backupContent;
    if (!readFileAll(bakPath, backupContent)) {
        error = "Unable to read backup file: " + bakPath;
        return false;
    }
    const std::string iniPath = sdPath("atmosphere/config/system_settings.ini");
    if (!writeFileAtomic(iniPath, backupContent.data(), backupContent.size(),
                         error))
        return false;
    unlink(bakPath.c_str());
    commitSd();
    needsReboot = true;
    log_msg("[native_install] restored system_settings.ini from backup\n");
    return true;
}

bool NativeInstallService::enableExosphereMemMode(bool& needsReboot,
                                                  std::string& error) const {
    needsReboot = false;
    error.clear();
    const std::string iniPath = sdPath("exosphere.ini");
    std::string existing;
    readFileAll(iniPath, existing);
    const std::string updated = setExosphereMemModeEnabled(existing);
    if (updated == existing)
        return true;

    if (!existing.empty()) {
        const std::string bakPath = iniPath + ".bak";
        if (!fileExists(bakPath)) {
            std::string bakErr;
            if (!writeFileAtomic(bakPath, existing.data(), existing.size(),
                                 bakErr)) {
                error = bakErr.empty()
                            ? "Unable to save backup of exosphere.ini."
                            : bakErr;
                return false;
            }
        }
    }
    if (!writeFileAtomic(iniPath, updated.data(), updated.size(), error))
        return false;
    commitSd();
    needsReboot = true;
    log_msg("[native_install] enabled enable_mem_mode=1 in exosphere.ini (backup preserved)\n");
    return true;
}

bool NativeInstallService::restoreConfigBackups(bool& needsReboot,
                                                std::string& error) const {
    needsReboot = false;
    error.clear();
    bool anyRestored = false;

    if (!findSystemSettingsBackupPath().empty()) {
        bool sysReboot = false;
        if (!restoreSystemSettingsBackup(sysReboot, error))
            return false;
        if (sysReboot)
            anyRestored = true;
    }

    const std::string exoBak = findExosphereBackupPath();
    if (!exoBak.empty()) {
        std::string backupContent;
        if (!readFileAll(exoBak, backupContent)) {
            error = "Unable to read backup file: " + exoBak;
            return false;
        }
        const std::string exoPath = sdPath("exosphere.ini");
        if (!writeFileAtomic(exoPath, backupContent.data(),
                             backupContent.size(), error))
            return false;
        unlink(exoBak.c_str());
        commitSd();
        anyRestored = true;
        log_msg("[native_install] restored exosphere.ini from backup\n");
    }

    needsReboot = anyRestored;
    return true;
}

bool NativeInstallService::probeLiveStatus(NativeSysmoduleLiveStatus& out,
                                           std::string& error) const {
    out = NativeSysmoduleLiveStatus{};
    error.clear();
    NativeHttpRequest req;
    req.method = "GET";
    req.path = "/pipensx/status";
    req.timeoutSeconds = 6;
    NativeHttpResponse resp;
    if (!performHttpWithRetry(http_, req, resp, error))
        return false;
    if (resp.status != 200) {
        error = "Sysmodule returned HTTP " + std::to_string(resp.status) + ".";
        return false;
    }
    if (!parseNativeLiveStatusJson(resp.body, out)) {
        log_msg("[native_install] status parse failed status=%ld body='%.200s'\n",
                resp.status, resp.body.c_str());
        error = "Sysmodule returned an unexpected status payload.";
        return false;
    }
    return true;
}

bool NativeInstallService::reloadSysmodule(NativeSysmoduleLiveStatus& out,
                                           std::string& error,
                                           bool tasksOnly) const {
    out = NativeSysmoduleLiveStatus{};
    error.clear();
    NativeHttpRequest req;
    req.method = "POST";
    req.path = "/pipensx/reload";
    req.body = tasksOnly ? "{\"tasks_only\":true}" : "{}";
    req.timeoutSeconds = 8;
    NativeHttpResponse resp;
    if (!performHttpWithRetry(http_, req, resp, error))
        return false;
    if (resp.status != 200) {
        error = "Sysmodule reload returned HTTP " +
                std::to_string(resp.status) + ".";
        return false;
    }
    if (!parseNativeLiveStatusJson(resp.body, out)) {
        error = "Sysmodule returned an unexpected reload payload.";
        return false;
    }
    return true;
}

bool NativeInstallService::fetchPinnedTasks(
    std::vector<NativePinnedTask>& out,
    std::string& error) const {
    out.clear();
    error.clear();
    NativeHttpRequest req;
    req.method = "GET";
    req.path = "/pipensx/tasks";
    req.timeoutSeconds = 6;
    NativeHttpResponse resp;
    if (!performHttpWithRetry(http_, req, resp, error))
        return false;
    if (resp.status != 200) {
        error = "Sysmodule returned HTTP " + std::to_string(resp.status) + ".";
        return false;
    }
    if (!parseNativePinnedTasksJson(resp.body, out)) {
        error = "Sysmodule returned an unexpected tasks payload.";
        return false;
    }
    return true;
}

bool NativeInstallService::removeTasksFileFamily(
    const std::string& baseTitleId,
    std::string& error) const {
    const std::string targetBase = lowerAscii(trimAscii(baseTitleId));
    if (!isHexString(targetBase, 16))
        return true;
    const std::string path = sdPath("switch/torrserver-cache/tasks.txt");
    std::string existing;
    if (!readFileAll(path, existing))
        return true;

    std::istringstream in(existing);
    std::ostringstream out;
    std::string line;
    bool changed = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::string btid;
        if (line.rfind("TASK ", 0) == 0) {
            std::istringstream ls(line.substr(5));
            int isP = 0;
            ls >> isP >> btid;
        } else if (line.rfind("URLTASK ", 0) == 0) {
            std::istringstream ls(line.substr(8));
            int isP = 0;
            ls >> isP >> btid;
        }
        if (!btid.empty() && lowerAscii(btid) == targetBase) {
            changed = true;
            continue;
        }
        if (!line.empty())
            out << line << '\n';
    }
    if (!changed)
        return true;
    const std::string body = out.str();
    if (!writeFileAtomic(path, body.data(), body.size(), error))
        return false;
    commitSd();
    return true;
}

bool NativeInstallService::removePinnedTask(
    const std::string& baseTitleId,
    std::string& error) const {
    error.clear();
    const std::string normBase = lowerAscii(trimAscii(baseTitleId));
    if (!isHexString(normBase, 16)) {
        error = "Invalid Title ID.";
        return false;
    }
    removeTasksFileFamily(normBase, error);

    Json payload;
    payload["base_tid"] = normBase;
    NativeHttpRequest req;
    req.method = "POST";
    req.path = "/pipensx/task/delete";
    req.body = payload.dump();
    req.timeoutSeconds = 6;
    NativeHttpResponse resp;
    std::string httpErr;
    if (!performHttpWithRetry(http_, req, resp, httpErr)) {
        error = httpErr;
        return false;
    }
    if (resp.status != 200) {
        error = "Sysmodule returned HTTP " + std::to_string(resp.status) + ".";
        return false;
    }
    return true;
}

bool NativeInstallService::upsertTasksFile(
    const std::vector<NativeInstallTaskSpec>& tasks,
    bool clearFamily,
    std::string& error) const {
    if (tasks.empty())
        return true;
    const std::string path = sdPath("switch/torrserver-cache/tasks.txt");
    std::vector<NativeInstallTaskSpec> current;
    std::string existing;
    if (readFileAll(path, existing)) {
        std::istringstream in(existing);
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("TASK ", 0) == 0) {
                std::istringstream ls(line.substr(5));
                NativeInstallTaskSpec e;
                int isP = 0, isN = 0;
                if (ls >> isP >> e.baseTitleId >> e.titleId >> e.version >>
                    e.hash >> e.fileId >> e.fileSize >> isN) {
                    e.isPatch = (isP != 0);
                    e.isNsz = (isN != 0);
                    e.baseTitleId = lowerAscii(e.baseTitleId);
                    e.titleId = lowerAscii(e.titleId);
                    e.hash = lowerAscii(e.hash);
                    current.push_back(std::move(e));
                }
            } else if (line.rfind("URLTASK ", 0) == 0) {
                std::istringstream ls(line.substr(8));
                NativeInstallTaskSpec e;
                int isP = 0, isN = 0;
                if (ls >> isP >> e.baseTitleId >> e.titleId >> e.version >>
                    e.fileSize >> isN >> e.directUrl) {
                    e.isPatch = (isP != 0);
                    e.isNsz = (isN != 0);
                    e.baseTitleId = lowerAscii(e.baseTitleId);
                    e.titleId = lowerAscii(e.titleId);
                    current.push_back(std::move(e));
                }
            }
        }
    }

    if (clearFamily) {
        const std::string targetBase = lowerAscii(tasks.front().baseTitleId);
        current.erase(
            std::remove_if(current.begin(), current.end(),
                           [&](const NativeInstallTaskSpec& item) {
                               return item.baseTitleId == targetBase;
                           }),
            current.end());
    }

    for (const NativeInstallTaskSpec& incoming : tasks) {
        const std::string normTid = lowerAscii(incoming.titleId);
        bool updated = false;
        for (NativeInstallTaskSpec& slot : current) {
            if (slot.titleId == normTid) {
                slot = incoming;
                slot.baseTitleId = lowerAscii(slot.baseTitleId);
                slot.titleId = normTid;
                slot.hash = lowerAscii(slot.hash);
                updated = true;
                break;
            }
        }
        if (!updated) {
            NativeInstallTaskSpec copy = incoming;
            copy.baseTitleId = lowerAscii(copy.baseTitleId);
            copy.titleId = normTid;
            copy.hash = lowerAscii(copy.hash);
            current.push_back(std::move(copy));
        }
    }

    if (current.size() > 16) {
        error = "Background task list is full.";
        return false;
    }
    std::ostringstream out;
    for (const NativeInstallTaskSpec& e : current) {
        if (!e.directUrl.empty()) {
            out << "URLTASK " << (e.isPatch ? 1 : 0) << ' ' << e.baseTitleId
                << ' ' << e.titleId << ' ' << e.version << ' ' << e.fileSize
                << ' ' << (e.isNsz ? 1 : 0) << ' ' << e.directUrl << '\n';
        } else {
            out << "TASK " << (e.isPatch ? 1 : 0) << ' ' << e.baseTitleId << ' '
                << e.titleId << ' ' << e.version << ' ' << e.hash << ' '
                << e.fileId << ' ' << e.fileSize << ' ' << (e.isNsz ? 1 : 0)
                << '\n';
        }
    }
    const std::string body = out.str();
    if (!writeFileAtomic(path, body.data(), body.size(), error))
        return false;
    commitSd();
    return true;
}

bool NativeInstallService::checkPackages(NativeHandoffResult& result) const {
    auto& tasks = result.tasks;
    auto& error = result.error;
    for (size_t i = 0; i < tasks.size(); ++i) {
        NativeInstallTaskSpec& t = tasks[i];
        if (t.directUrl.size() >= 2048 || t.directUrl.find_first_of(" \t\r\n") != std::string::npos) {
            error = "Invalid direct download URL.";
            return false;
        }
        Json payload;
        payload["base_tid"] = lowerAscii(t.baseTitleId);
        payload["title_id"] = lowerAscii(t.titleId);
        payload["is_patch"] = t.isPatch;
        payload["version"] = t.version;
        if (!t.directUrl.empty()) {
            payload["direct_url"] = t.directUrl;
        } else {
            payload["hash"] = lowerAscii(t.hash);
            payload["file_id"] = t.fileId;
        }
        payload["file_size"] = t.fileSize;
        payload["is_nsz"] = t.isNsz;

        NativeHttpRequest req;
        req.method = "POST";
        req.path = "/pipensx/task/check";
        req.body = payload.dump();
        // Cold-starting a torrent on TorrServer for PFS0+CNMT can take ~25s.
        req.timeoutSeconds = 60;

        NativeHttpResponse resp;
        if (!performHttpWithRetry(http_, req, resp, error))
            return false;
        if (resp.status != 200) {
            Json errJson = Json::parse(resp.body, nullptr, false);
            if (!errJson.is_discarded() && errJson.is_object() &&
                errJson.contains("error") && errJson["error"].is_string()) {
                error = errJson["error"].get<std::string>();
                result.windowTooLarge = resp.status == 422 && error == "ncz_window_too_large";
                if (result.windowTooLarge) error = "NCZ window exceeds the background memory limit.";
            } else {
                error = "Sysmodule rejected task (HTTP " +
                        std::to_string(resp.status) + ").";
            }
            return false;
        }
        Json data = Json::parse(resp.body, nullptr, false);
        if (!data.is_object() || data["ok"] != true || data["prepared"] != true) {
            error = "Incomplete package metadata.";
            return false;
        }
        if (data["required_system_version"].is_number_unsigned())
            result.requiredSystemVersion = std::max(result.requiredSystemVersion,
                data["required_system_version"].get<uint32_t>());
        if (data["key_generation"].is_number_unsigned() && data["key_generation"] <= 255)
            result.requiredKeyGeneration = std::max(result.requiredKeyGeneration,
                data["key_generation"].get<uint8_t>());
        if (data.contains("cnmt_version") && data["cnmt_version"].is_number_unsigned()) {
            const uint32_t cnmtVer = data["cnmt_version"].get<uint32_t>();
            if (cnmtVer > 0 && (t.isPatch || t.version == 0) && t.version != cnmtVer) {
                log_msg("[native_install] adopting cnmt_version=%u (was %u) for %s\n",
                        cnmtVer, t.version, t.titleId.c_str());
                t.version = cnmtVer;
            }
        }
    }
    return true;
}

bool NativeInstallService::startCheckedDownload(const std::string& baseTitleId, bool updateOnly,
                                               InstallLocation location, NativeHandoffResult& result) const {
    const std::string path = sdPath("switch/torrserver-cache/tasks.txt");
    std::string previous;
    const bool existed = fileExists(path);
    if (existed && !readFileAll(path, previous)) {
        result.error = "Unable to read the current background task list.";
        return false;
    }
    if (!upsertTasksFile(result.tasks, true, result.error)) return false;
    NativeSysmoduleLiveStatus live;
    if (reloadSysmodule(live, result.error, true) && live.protocol == 2 &&
        triggerSystemDownload(baseTitleId, updateOnly, location, result.error))
        return true;

    if (result.error.empty()) result.error = "Background module changed during installation.";
    std::string ignored;
    const bool restored = existed
        ? writeFileAtomic(path, previous.data(), previous.size(), ignored)
        : unlink(path.c_str()) == 0 || errno == ENOENT;
    if (restored) {
        commitSd();
        reloadSysmodule(live, ignored, true);
    } else {
        result.error += " Could not restore the previous task list.";
    }
    return false;
}

#ifdef __SWITCH__
bool hasInstalledBaseApplicationInNcm(u64 baseTid) {
    baseTid &= ~0xFFFULL;
    const NcmStorageId storages[] = {NcmStorageId_SdCard,
                                     NcmStorageId_BuiltInUser};
    bool openedAny = false;
    for (NcmStorageId sid : storages) {
        NcmContentMetaDatabase db{};
        if (R_FAILED(ncmOpenContentMetaDatabase(&db, sid)))
            continue;
        openedAny = true;
        s32 total = 0;
        s32 written = 0;
        const Result rc = ncmContentMetaDatabaseList(
            &db, &total, &written, nullptr, 0,
            NcmContentMetaType_Application, baseTid, baseTid, baseTid,
            NcmContentInstallType_Unknown);
        ncmContentMetaDatabaseClose(&db);
        if (R_SUCCEEDED(rc) && total > 0)
            return true;
    }
    // Fail open if neither NCM database could be opened.
    return !openedAny;
}

struct BackedUpPatchMeta {
    NcmStorageId storage = NcmStorageId_SdCard;
    NcmContentMetaKey key{};
    std::vector<uint8_t> bytes;
};

struct SupersededPatchBackup {
    std::vector<BackedUpPatchMeta> entries;
    std::vector<NsExtContentStorageMetaKey> origNsRecords;
    bool nsRecordPruned = false;
};

void cancelStaleNativeDownload(u64 tid) {
    const Result dlRc = nsCancelApplicationDownload(tid);
    const Result deltaRc = nsCancelApplicationApplyDelta(tid);
    log_msg("[native_install] cancel stale tid=%016llx dl=0x%08x delta=0x%08x\n",
            static_cast<unsigned long long>(tid), dlRc, deltaRc);
}

void stripSupersededPatchesForNativeUpdate(u64 baseTid,
                                           SupersededPatchBackup& backup) {
    const u64 patchTid = baseTid | 0x800ULL;
    const NcmStorageId storages[2] = {NcmStorageId_SdCard,
                                      NcmStorageId_BuiltInUser};

    for (NcmStorageId sid : storages) {
        NcmContentMetaDatabase db{};
        if (R_FAILED(ncmOpenContentMetaDatabase(&db, sid)))
            continue;
        s32 total = 0;
        s32 written = 0;
        std::vector<NcmContentMetaKey> keys(16);
        const Result listRc = ncmContentMetaDatabaseList(
            &db, &total, &written, keys.data(), static_cast<s32>(keys.size()),
            NcmContentMetaType_Patch, 0, patchTid, patchTid,
            NcmContentInstallType_Unknown);
        log_msg("[native_install] scan patch tid=%016llx storage=%u rc=0x%08x total=%d written=%d\n",
                static_cast<unsigned long long>(patchTid),
                static_cast<unsigned>(sid), listRc, total, written);
        if (R_SUCCEEDED(listRc) && written > 0) {
            bool modified = false;
            for (s32 i = 0; i < written; ++i) {
                u64 metaSize = 0;
                if (R_FAILED(ncmContentMetaDatabaseGetSize(&db, &metaSize,
                                                           &keys[i])) ||
                    metaSize == 0 || metaSize > 1024 * 1024)
                    continue;
                BackedUpPatchMeta item;
                item.storage = sid;
                item.key = keys[i];
                item.bytes.resize(static_cast<size_t>(metaSize));
                u64 outSize = 0;
                if (R_FAILED(ncmContentMetaDatabaseGet(
                        &db, &keys[i], &outSize, item.bytes.data(),
                        item.bytes.size())) ||
                    outSize == 0)
                    continue;
                item.bytes.resize(static_cast<size_t>(outSize));
                if (R_SUCCEEDED(ncmContentMetaDatabaseRemove(&db, &keys[i]))) {
                    backup.entries.push_back(std::move(item));
                    modified = true;
                }
            }
            if (modified)
                ncmContentMetaDatabaseCommit(&db);
        }
        ncmContentMetaDatabaseClose(&db);
    }

    if (backup.entries.empty())
        return;

    // Prune the removed Patch keys from ns's application record too so both
    // ns and nim agree that no older patch is installed (prevents nim from
    // requesting stripped DeltaFragment NCAs that are absent in scene NSPs).
    std::vector<NsExtContentStorageMetaKey> kept;
    u64 offset = 0;
    while (true) {
        std::vector<NsExtContentStorageMetaKey> page(32);
        u32 got = 0;
        const Result rc = nsextListApplicationRecordContentMeta(
            offset, baseTid, page.data(), page.size(), &got);
        if (R_FAILED(rc) || got == 0)
            break;
        for (u32 i = 0; i < got; ++i) {
            backup.origNsRecords.push_back(page[i]);
            const bool isOldPatch =
                page[i].meta_key.type == NcmContentMetaType_Patch &&
                page[i].meta_key.id == patchTid;
            if (!isOldPatch)
                kept.push_back(page[i]);
        }
        offset += got;
        if (got < page.size())
            break;
    }

    if (!kept.empty() && kept.size() < backup.origNsRecords.size()) {
        const Result delRc = nsextDeleteApplicationRecord(baseTid);
        if (R_SUCCEEDED(delRc)) {
            const Result pushRc = nsextPushApplicationRecord(
                baseTid, NsExtApplicationEvent_Present, kept.data(),
                kept.size());
            if (R_SUCCEEDED(pushRc)) {
                backup.nsRecordPruned = true;
            } else {
                // Restore immediately if pushing the pruned list failed.
                nsextPushApplicationRecord(
                    baseTid, NsExtApplicationEvent_Present,
                    backup.origNsRecords.data(), backup.origNsRecords.size());
            }
        }
    }

    log_msg("[native_install] stripped %zu superseded patch meta(s) for "
            "%016llx (ns_pruned=%d)\n",
            backup.entries.size(), static_cast<unsigned long long>(baseTid),
            backup.nsRecordPruned ? 1 : 0);
}

void restoreSupersededPatches(u64 baseTid, const SupersededPatchBackup& backup) {
    if (backup.entries.empty())
        return;
    for (const auto& item : backup.entries) {
        NcmContentMetaDatabase db{};
        if (R_FAILED(ncmOpenContentMetaDatabase(&db, item.storage)))
            continue;
        if (R_SUCCEEDED(ncmContentMetaDatabaseSet(
                &db, &item.key, item.bytes.data(), item.bytes.size()))) {
            ncmContentMetaDatabaseCommit(&db);
        }
        ncmContentMetaDatabaseClose(&db);
    }
    if (backup.nsRecordPruned && !backup.origNsRecords.empty()) {
        nsextDeleteApplicationRecord(baseTid);
        nsextPushApplicationRecord(baseTid, NsExtApplicationEvent_Present,
                                   backup.origNsRecords.data(),
                                   backup.origNsRecords.size());
    }
    log_msg("[native_install] restored %zu superseded patch meta(s) for "
            "%016llx\n",
            backup.entries.size(), static_cast<unsigned long long>(baseTid));
}
#endif

bool NativeInstallService::triggerSystemDownload(
    const std::string& baseTitleId,
    bool updateOnly,
    InstallLocation location,
    std::string& error) const {
    error.clear();
    uint64_t tid = 0;
    if (!parseHexU64(lowerAscii(trimAscii(baseTitleId)), tid)) {
        error = "Invalid Title ID.";
        return false;
    }
    tid &= ~0xFFFULL;

#ifdef __SWITCH__
    // Clear any previously aborted/stalled download or delta task so ns does
    // not reject the new request with 0x00010410.
    cancelStaleNativeDownload(tid);

    SupersededPatchBackup patchBackup;
    if (updateOnly)
        stripSupersededPatchesForNativeUpdate(tid, patchBackup);

    // Horizon OS ns/nim requires IsAnyInternetRequestAccepted == 1 when the
    // task is queued, and then the NifmRequest MUST be closed immediately so
    // it does not keep nim background downloads paused.
    NifmRequest nifmReq{};
    bool nifmOpen = false;
    const Result reqRc = nifmCreateRequest(&nifmReq, true);
    if (R_SUCCEEDED(reqRc)) {
        nifmOpen = true;
        const Result subRc = nifmRequestSubmitAndWait(&nifmReq);
        log_msg("[native_install] nifmSubmitAndWait rc=0x%08x\n", subRc);
    } else {
        log_msg("[native_install] nifmCreateRequest rc=0x%08x\n", reqRc);
    }

    Result rc = 0;
    if (updateOnly) {
        AsyncResult ar{};
        rc = nsRequestUpdateApplication2(&ar, tid);
        log_msg("[native_install] cmd85 RequestUpdateApplication2 tid=%016llx rc=0x%08x\n",
                static_cast<unsigned long long>(tid), rc);
        if (R_SUCCEEDED(rc)) {
            const Result wr = eventWait(&ar.event, 30000000000ULL);
            if (R_SUCCEEDED(wr)) {
                rc = asyncResultGet(&ar);
                log_msg("[native_install] cmd85 async result=0x%08x\n", rc);
            } else {
                rc = wr;
                log_msg("[native_install] cmd85 eventWait rc=0x%08x\n", wr);
            }
            asyncResultClose(&ar);
        }
        if (rc == 0x00000410) {
            log_msg("[native_install] cmd85 0x00000410 tid=%016llx has_base_in_ncm=%d\n",
                    static_cast<unsigned long long>(tid),
                    hasInstalledBaseApplicationInNcm(tid) ? 1 : 0);
        }
    } else {
        Service am{};
        rc = nsGetApplicationManagerInterface(&am);
        if (R_SUCCEEDED(rc)) {
            const u8 storageId =
                (location == InstallLocation::SystemMemory)
                    ? static_cast<u8>(NcmStorageId_BuiltInUser)
                    : static_cast<u8>(NcmStorageId_SdCard);
            struct {
                u8 storage_id;
                u8 pad[7];
                u64 app_id;
            } in16 = {storageId, {0}, tid};
            rc = serviceDispatchIn(&am, 82, in16);
            log_msg("[native_install] cmd82 DownloadApplication tid=%016llx storage=%u rc=0x%08x\n",
                    static_cast<unsigned long long>(tid),
                    static_cast<unsigned>(storageId), rc);
            serviceClose(&am);
        } else {
            log_msg("[native_install] nsGetApplicationManagerInterface rc=0x%08x\n",
                    rc);
        }

        // Do not call nsRequestDownloadApplicationControlData() synchronously
        // here: cmd82 DownloadApplication already triggers ns/nim's own
        // ApplicationControlTask (/c1/a/d/<tid>) as soon as nifmRequestClose()
        // runs, populating the HOME tile icon and title from 0% without adding
        // a 4-6s blocking stall to the preparation spinner.
    }

    if (nifmOpen)
        nifmRequestClose(&nifmReq);

    if (R_FAILED(rc)) {
        if (updateOnly && !patchBackup.entries.empty())
            restoreSupersededPatches(tid, patchBackup);
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      updateOnly
                          ? "System update request failed (0x%08x)."
                          : "System download request failed (0x%08x).",
                      rc);
        error = buf;
        diagnostic_error("native_install", formatTidLower(tid).c_str(),
                         "update_only=%d result=0x%08x",
                         updateOnly ? 1 : 0, rc);
        return false;
    }
    return true;
#else
    (void)location;
    (void)updateOnly;
    return true;
#endif
}

NativeHandoffResult NativeInstallService::handoff(
    const NativeHandoffRequest& req,
    std::atomic<bool>& cancelled,
    const NativeHandoffProgress& progress) const {
    NativeHandoffResult res;
    res.updateOnly = req.updateOnly;
    if (!checkNativeHos(res.error)) return res;
    if (!checkProdKeys(res.error)) return res;

    if (req.torrserverUrl.empty()) {
        res.error = "TorrServer address is not configured.";
        return res;
    }
    if (req.baseTitleId.empty()) {
        res.error = "Game Title ID is missing.";
        return res;
    }

    // 1. Make sure sysmodule is running & synced with current TorrServer URL.
    NativeSysmoduleLiveStatus live;
    std::string liveErr;
    if (!probeLiveStatus(live, liveErr)) {
        res.error = "Native install sysmodule is not running. Install it in "
                    "Settings -> Source and restart the console.";
        if (!liveErr.empty())
            res.error += " (" + liveErr + ")";
        return res;
    }
    if (live.protocol != 2) {
        res.error = "Update the background module and restart it before installing.";
        return res;
    }
    const std::string normalizedUrl =
        TorrserverProvider::normalizeBaseUrl(req.torrserverUrl);
    if (lowerAscii(live.torrserverUrl) != lowerAscii(normalizedUrl)) {
        std::string syncErr;
        syncConfig(normalizedUrl, syncErr);
    }

    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 2. Add/wake torrent on TorrServer and fetch file_stats.
    if (progress)
        progress(NativeHandoffStage::SubmittingTorrent);

    TorrserverProvider provider(normalizedUrl, tsTransport_);
    std::string magnet = req.magnetUri;
    if (magnet.empty() && isHexString(req.infoHash, 40))
        magnet = "magnet:?xt=urn:btih:" + lowerAscii(req.infoHash);
    if (magnet.empty()) {
        res.error = "No torrent magnet available for this release.";
        return res;
    }

    std::string hash;
    if (!provider.createFromMagnet(magnet, hash, res.error))
        return res;
    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    if (progress)
        progress(NativeHandoffStage::FetchingFiles);

    DebridInfo info;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(35);
    while (true) {
        if (cancelled.load()) {
            res.error = "Cancelled.";
            return res;
        }
        std::string fetchErr;
        if (!provider.fetchInfo(hash, info, fetchErr)) {
            res.error = fetchErr;
            return res;
        }
        if (!info.files.empty())
            break;
        if (std::chrono::steady_clock::now() >= deadline) {
            res.error = "Timed out waiting for TorrServer file list.";
            return res;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    // 3. Pick Base and/or Patch NSP/NSZ package(s) for this Title ID.
    bool effectiveUpdateOnly = req.updateOnly;
#ifdef __SWITCH__
    if (effectiveUpdateOnly) {
        uint64_t baseTidVal = 0;
        if (parseHexU64(lowerAscii(trimAscii(req.baseTitleId)), baseTidVal) &&
            !hasInstalledBaseApplicationInNcm(baseTidVal)) {
            log_msg("[native_install] updateOnly requested for %016llx but no base Application in NCM -> full install (cmd82)\n",
                    static_cast<unsigned long long>(baseTidVal & ~0xFFFULL));
            effectiveUpdateOnly = false;
            res.updateOnly = false;
        }
    }
#endif
    const bool wantBase = !effectiveUpdateOnly;
    const bool wantPatch = true;
    res.tasks = selectNativePackages(info.files, hash, req.baseTitleId,
                                     wantBase, wantPatch,
                                     req.targetPatchVersion);
    if (res.tasks.empty()) {
        res.error = effectiveUpdateOnly
                        ? "No matching update NSP/NSZ found in this torrent."
                        : "No matching game NSP/NSZ found in this torrent.";
        return res;
    }
    if (!effectiveUpdateOnly) {
        bool hasBase = false;
        for (const auto& t : res.tasks) {
            if (!t.isPatch)
                hasBase = true;
        }
        if (!hasBase) {
            res.error = "No matching base game NSP/NSZ found in this torrent.";
            return res;
        }
    }

    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 4. Validate every package before changing the pinned family.
    if (progress)
        progress(NativeHandoffStage::PreparingMetadata);
    if (!checkPackages(res)) {
        return res;
    }

    {
        unsigned hosMaj = 0, hosMin = 0, hosMic = 0;
        queryConsoleHosVersion(hosMaj, hosMin, hosMic);
        res.hosCheck = evaluateHosCompatibility(
            res.requiredSystemVersion, res.requiredKeyGeneration,
            hosMaj, hosMin, hosMic);
        if (res.hosCheck.verdict == HosCompatVerdict::BlockKeyGeneration) {
            res.error = "Requires HOS " + res.hosCheck.requiredHosText +
                        ", console has " + res.hosCheck.consoleHosText + ".";
            return res;
        }
        if (res.hosCheck.verdict == HosCompatVerdict::WarnCnmtVersion &&
            !req.ignoreHosWarning) {
            res.needsHosConfirmation = true;
            res.error = "Requires HOS " + res.hosCheck.requiredHosText +
                        ", console has " + res.hosCheck.consoleHosText + ".";
            return res;
        }
    }

    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 5. Hand off to Horizon OS nim.
    if (progress)
        progress(NativeHandoffStage::StartingSystemDownload);
    if (!startCheckedDownload(req.baseTitleId, effectiveUpdateOnly, req.installLocation, res)) {
        return res;
    }

    res.ok = true;
    return res;
}

NativeHandoffResult NativeInstallService::handoffUltraNx(
    const NativeUltraNxHandoffRequest& req,
    std::atomic<bool>& cancelled,
    const NativeHandoffProgress& progress) const {
    NativeHandoffResult res;
    res.updateOnly = req.updateOnly;
    if (!checkNativeHos(res.error)) return res;
    if (!checkProdKeys(res.error)) return res;

    if (!req.creds.hasAuth()) {
        res.error = "notUltraNX account is not signed in.";
        return res;
    }
    const std::string baseTid = lowerAscii(req.baseTitleId);
    if (!isHexString(baseTid, 16)) {
        res.error = "Game Title ID is missing.";
        return res;
    }

    bool effectiveUpdateOnly = req.updateOnly;
#ifdef __SWITCH__
    if (effectiveUpdateOnly) {
        uint64_t baseTidVal = 0;
        if (parseHexU64(baseTid, baseTidVal) &&
            !hasInstalledBaseApplicationInNcm(baseTidVal)) {
            if (req.game.hasBase) {
                log_msg("[native_install] updateOnly requested for %016llx (notUltraNX) but no base Application in NCM -> full install (cmd82)\n",
                        static_cast<unsigned long long>(baseTidVal & ~0xFFFULL));
                effectiveUpdateOnly = false;
                res.updateOnly = false;
            } else {
                res.error = "Base game is not installed on console storage; install the full game instead of update only.";
                return res;
            }
        }
    }
#endif
    const bool wantBase = !effectiveUpdateOnly;
    if (wantBase && !req.game.hasBase) {
        res.error = "Base game package is not available on notUltraNX.";
        return res;
    }
    if (effectiveUpdateOnly && !req.game.hasUpdate) {
        res.error = "Update package is not available on notUltraNX.";
        return res;
    }

    // 1. Make sure native install sysmodule is running (TorrServer not required).
    NativeSysmoduleLiveStatus live;
    std::string liveErr;
    if (!probeLiveStatus(live, liveErr)) {
        res.error = "Native install sysmodule is not running. Install it in "
                    "Settings -> Source and restart the console.";
        if (!liveErr.empty())
            res.error += " (" + liveErr + ")";
        return res;
    }

    if (live.protocol != 2) {
        res.error = "Update the background module and restart it before installing.";
        return res;
    }
    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 2. Resolve direct HTTPS download URL(s) from notUltraNX.
    if (progress)
        progress(NativeHandoffStage::FetchingFiles);

    UltraNxClient client(req.creds, req.transport, req.onAuthInvalid);
    auto isNszExt = [](const std::string& ext) {
        std::string lo = lowerAscii(ext);
        if (!lo.empty() && lo[0] == '.')
            lo.erase(lo.begin());
        return lo == "nsz";
    };

    if (wantBase && req.game.hasBase) {
        std::string url;
        if (!client.resolveDownloadUrl(baseTid, "base", url, res.error))
            return res;
        NativeInstallTaskSpec spec;
        spec.isPatch = false;
        spec.baseTitleId = baseTid;
        spec.titleId = baseTid;
        spec.version = 0;
        spec.fileSize = req.game.baseSize;
        spec.isNsz = isNszExt(req.game.baseExtension);
        spec.directUrl = std::move(url);
        spec.displayPath = "notUltraNX base";
        res.tasks.push_back(std::move(spec));
    }

    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    if (req.game.hasUpdate) {
        std::string url;
        std::string updErr;
        if (client.resolveDownloadUrl(baseTid, "update", url, updErr)) {
            uint64_t tidVal = std::strtoull(baseTid.c_str(), nullptr, 16);
            tidVal = (tidVal & ~0xFFFULL) | 0x800ULL;
            char patchBuf[17];
            std::snprintf(patchBuf, sizeof(patchBuf), "%016llx",
                          static_cast<unsigned long long>(tidVal));
            uint32_t ver = 0;
            const std::string dec = req.game.updateVersionDecimal();
            if (!dec.empty())
                ver = static_cast<uint32_t>(std::strtoul(dec.c_str(), nullptr, 10));
            NativeInstallTaskSpec spec;
            spec.isPatch = true;
            spec.baseTitleId = baseTid;
            spec.titleId = patchBuf;
            spec.version = ver;
            spec.fileSize = req.game.updateSize;
            spec.isNsz = isNszExt(req.game.updateExtension);
            spec.directUrl = std::move(url);
            spec.displayPath = "notUltraNX update";
            res.tasks.push_back(std::move(spec));
        } else if (effectiveUpdateOnly) {
            res.error = updErr;
            return res;
        }
    }

    if (res.tasks.empty()) {
        res.error = effectiveUpdateOnly
                        ? "No matching update found on notUltraNX."
                        : "No matching game package found on notUltraNX.";
        return res;
    }

    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 3. Validate every package before changing the pinned family.
    if (progress)
        progress(NativeHandoffStage::PreparingMetadata);
    if (!checkPackages(res)) {
        return res;
    }

    {
        unsigned hosMaj = 0, hosMin = 0, hosMic = 0;
        queryConsoleHosVersion(hosMaj, hosMin, hosMic);
        res.hosCheck = evaluateHosCompatibility(
            res.requiredSystemVersion, res.requiredKeyGeneration,
            hosMaj, hosMin, hosMic);
        if (res.hosCheck.verdict == HosCompatVerdict::BlockKeyGeneration) {
            res.error = "Requires HOS " + res.hosCheck.requiredHosText +
                        ", console has " + res.hosCheck.consoleHosText + ".";
            return res;
        }
        if (res.hosCheck.verdict == HosCompatVerdict::WarnCnmtVersion &&
            !req.ignoreHosWarning) {
            res.needsHosConfirmation = true;
            res.error = "Requires HOS " + res.hosCheck.requiredHosText +
                        ", console has " + res.hosCheck.consoleHosText + ".";
            return res;
        }
    }

    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 4. Hand off to Horizon OS nim.
    if (progress)
        progress(NativeHandoffStage::StartingSystemDownload);
    if (!startCheckedDownload(baseTid, effectiveUpdateOnly, req.installLocation, res)) {
        return res;
    }

    res.ok = true;
    return res;
}

} // namespace pipensx
