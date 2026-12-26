#include "sysmodule_manager.hpp"

#include "curl_https.hpp"
#include "remote_archive.hpp"
#include "../core/client_identity.h"

extern "C" {
#include "../core/util.h"
}

#include <borealis/extern/nlohmann/json.hpp>
#include <curl/curl.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace pipensx {
namespace {

using Json = nlohmann::json;

constexpr uint64_t kKiB = 1024ULL;
constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kMaxArchiveDownloadBytes = 64ULL * kMiB;
constexpr uint64_t kMaxArchiveExtractBytes = 128ULL * kMiB;
constexpr uint64_t kMaxGithubJsonBytes = 512ULL * kKiB;

std::string upperAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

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

bool isRegularFile(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool isDirectory(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string parentDirOf(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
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
                if (!isDirectory(cur))
                    return false;
            }
        }
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    return true;
}

bool readFileAll(const std::string& path, std::string& out, size_t maxBytes = 4 * 1024 * 1024) {
    out.clear();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    std::array<char, 8192> buf;
    size_t n = 0;
    while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) {
        if (out.size() + n > maxBytes) {
            std::fclose(f);
            return false;
        }
        out.append(buf.data(), n);
    }
    const bool ok = !std::ferror(f);
    std::fclose(f);
    return ok;
}

bool writeFileAtomic(const std::string& path, const void* data, size_t size,
                     std::string& error) {
    const std::string dir = parentDirOf(path);
    if (!dir.empty() && !ensureDirRecursive(dir)) {
        error = "Unable to create directory: " + dir;
        return false;
    }
    const std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        error = "Unable to open file for writing: " + path;
        return false;
    }
    bool ok = (size == 0) || (std::fwrite(data, 1, size, f) == size);
    if (std::fflush(f) != 0)
        ok = false;
    if (std::fclose(f) != 0)
        ok = false;
    if (!ok) {
        unlink(tmp.c_str());
        error = "Write failed: " + path;
        return false;
    }
    if (rename(tmp.c_str(), path.c_str()) == 0)
        return true;
    // Switch FAT32 fsdev rejects rename() when destination already exists.
    if ((unlink(path.c_str()) == 0 || errno == ENOENT) &&
        rename(tmp.c_str(), path.c_str()) == 0)
        return true;
    unlink(tmp.c_str());
    error = "Unable to replace file: " + path;
    return false;
}

void removeTree(const std::string& path) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path.c_str());
        return;
    }
    DIR* dir = opendir(path.c_str());
    if (!dir)
        return;
    while (dirent* ent = readdir(dir)) {
        const std::string name = ent->d_name;
        if (name != "." && name != "..")
            removeTree(path + "/" + name);
    }
    closedir(dir);
    rmdir(path.c_str());
}

void pruneEmptyParents(const std::string& filePath, const std::string& stopRoot) {
    std::string dir = parentDirOf(filePath);
    while (!dir.empty() && dir.size() > stopRoot.size()) {
        if (rmdir(dir.c_str()) != 0)
            break;
        dir = parentDirOf(dir);
    }
}

bool safeRelativePath(const std::string& path) {
    if (path.empty() || path.size() > 240 || path.front() == '/' || path.back() == '/')
        return false;
    size_t pos = 0;
    while (pos < path.size()) {
        const size_t end = path.find('/', pos);
        const std::string part = path.substr(pos, end == std::string::npos ? end : end - pos);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ')
            return false;
        for (unsigned char c : part) {
            if (c < 32 || c == 127 || std::strchr("\\:*?\"<>|", c))
                return false;
        }
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    return true;
}

bool allowedSysmoduleDestPath(const std::string& path) {
    if (!safeRelativePath(path))
        return false;
    const std::string low = lowerAscii(path);
    if (low.rfind("switch/pipensx/", 0) == 0 || low == "switch/pipensx.nro")
        return false;
    return low.rfind("atmosphere/", 0) == 0 ||
           low.rfind("switch/", 0) == 0 ||
           low.rfind("config/", 0) == 0 ||
           low.rfind("emuiibo/", 0) == 0 ||
           low.rfind("saltysd/", 0) == 0;
}

bool shouldPreserveExistingConfig(const std::string& relPath) {
    const std::string low = lowerAscii(relPath);
    if (low.rfind("config/", 0) != 0)
        return false;
    return low.size() > 4 &&
           (low.compare(low.size() - 4, 4, ".ini") == 0 ||
            low.compare(low.size() - 5, 5, ".json") == 0 ||
            low.compare(low.size() - 4, 4, ".cfg") == 0);
}

bool isHttpsUrl(const std::string& url) {
    return url.rfind("https://", 0) == 0 && url.size() > 8;
}

uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readLe64(const uint8_t* p) {
    return static_cast<uint64_t>(readLe32(p)) |
           (static_cast<uint64_t>(readLe32(p + 4)) << 32);
}

uint64_t alignPage4k(uint64_t bytes) {
    return (bytes + 0xFFFULL) & ~0xFFFULL;
}

bool defaultFetchText(const std::string& url, std::string& body, std::string& error) {
    body.clear();
    if (!isHttpsUrl(url)) {
        error = "HTTPS URL required.";
        return false;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        error = "Unable to initialize HTTP client.";
        return false;
    }
    struct WriteCtx {
        std::string* out;
        size_t limit;
    } ctx{&body, static_cast<size_t>(kMaxGithubJsonBytes)};

    auto writeCb = +[](char* data, size_t size, size_t count, void* user) -> size_t {
        auto* c = static_cast<WriteCtx*>(user);
        const size_t n = size * count;
        if (c->out->size() + n > c->limit)
            return 0;
        c->out->append(data, n);
        return n;
    };

    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    curlPinHttpsOnly(curl);
    curlApplyTrustedSsl(curl);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);

    const CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK || status != 200) {
        error = "HTTP " + std::to_string(status) + ": " + curl_easy_strerror(rc);
        return false;
    }
    return true;
}

bool defaultDownloadFile(const std::string& url,
                         const std::string& destPath,
                         const std::atomic<bool>& cancelled,
                         const std::function<void(uint64_t, uint64_t)>& progress,
                         std::string& error) {
    if (!isHttpsUrl(url)) {
        error = "Download requires HTTPS.";
        return false;
    }
    if (!ensureDirRecursive(parentDirOf(destPath))) {
        error = "Unable to create temporary download folder.";
        return false;
    }
    FILE* out = std::fopen(destPath.c_str(), "wb");
    if (!out) {
        error = "Unable to create download file.";
        return false;
    }

    struct DlCtx {
        FILE* file;
        const std::atomic<bool>* cancelled;
        const std::function<void(uint64_t, uint64_t)>* progress;
        uint64_t received = 0;
        uint64_t limit = kMaxArchiveDownloadBytes;
    } ctx{out, &cancelled, &progress};

    auto writeCb = +[](char* data, size_t size, size_t count, void* user) -> size_t {
        auto* c = static_cast<DlCtx*>(user);
        const size_t n = size * count;
        if (c->cancelled->load() || n > c->limit - c->received)
            return 0;
        if (std::fwrite(data, 1, n, c->file) != n)
            return 0;
        c->received += n;
        return n;
    };

    auto xferCb = +[](void* user, curl_off_t total, curl_off_t now,
                      curl_off_t, curl_off_t) -> int {
        auto* c = static_cast<DlCtx*>(user);
        if (c->cancelled->load())
            return 1;
        if (c->progress && *c->progress) {
            (*c->progress)(now > 0 ? static_cast<uint64_t>(now) : c->received,
                           total > 0 ? static_cast<uint64_t>(total) : 0);
        }
        return 0;
    };

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::fclose(out);
        unlink(destPath.c_str());
        error = "Unable to initialize HTTP client.";
        return false;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    curlPinHttpsOnly(curl);
    curlApplyTrustedSsl(curl);
    CurlSocketTuning tuning;
    curlTuneDownloadSocket(curl, &tuning);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 6L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 25L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    const CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);

    const bool closed = std::fclose(out) == 0;
    if (cancelled.load()) {
        unlink(destPath.c_str());
        error = "Cancelled.";
        return false;
    }
    if (rc != CURLE_OK || status != 200 || !closed || ctx.received == 0) {
        unlink(destPath.c_str());
        error = "Download HTTP " + std::to_string(status) + ": " + curl_easy_strerror(rc);
        return false;
    }
    return true;
}

bool versionsDiffer(const std::string& installed, const std::string& available) {
    if (installed.empty() || available.empty())
        return false;
    auto stripV = [](std::string s) {
        s = trimAscii(s);
        if (!s.empty() && (s[0] == 'v' || s[0] == 'V'))
            s.erase(0, 1);
        return lowerAscii(s);
    };
    return stripV(installed) != stripV(available);
}

#ifdef __SWITCH__
bool querySwitchPool(u64 poolId, SysmoduleRamPool& out) {
    u64 total = 0;
    u64 used = 0;
    const Result rcTotal = svcGetSystemInfo(
        &total, SystemInfoType_TotalPhysicalMemorySize, INVALID_HANDLE, poolId);
    const Result rcUsed = svcGetSystemInfo(
        &used, SystemInfoType_UsedPhysicalMemorySize, INVALID_HANDLE, poolId);
    if (R_FAILED(rcTotal) || R_FAILED(rcUsed) || total == 0)
        return false;
    out.totalBytes = total;
    out.usedBytes = std::min(used, total);
    out.freeBytes = total >= out.usedBytes ? total - out.usedBytes : 0;
    out.valid = true;
    return true;
}
#endif

struct ToolboxMeta {
    std::string name;
    std::string tid;
    std::string version;
    bool hasRequiresReboot = false;
    bool requiresReboot = true;
};

bool readToolboxJson(const std::string& path, ToolboxMeta& out) {
    std::string text;
    if (!readFileAll(path, text, 16384))
        return false;
    const Json root = Json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object())
        return false;
    out.name = root.value("name", std::string());
    out.tid = normalizeSysmoduleTid(root.value("tid", std::string()));
    out.version = root.value("version", std::string());
    if (root.contains("requires_reboot") && root["requires_reboot"].is_boolean()) {
        out.hasRequiresReboot = true;
        out.requiresReboot = root["requires_reboot"].get<bool>();
    }
    return true;
}

struct ReceiptMeta {
    std::string version;
    std::vector<std::string> files;
};

bool readReceipt(const std::string& path, ReceiptMeta& out) {
    std::string text;
    if (!readFileAll(path, text, 512 * 1024))
        return false;
    const Json root = Json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object())
        return false;
    out.version = root.value("version", std::string());
    out.files.clear();
    if (root.contains("files") && root["files"].is_array()) {
        for (const auto& item : root["files"]) {
            if (item.is_string())
                out.files.push_back(item.get<std::string>());
        }
    }
    return true;
}

} // namespace

uint64_t SysmoduleInfo::effectiveRamBytes() const {
    if (transientBootOnly && !running)
        return 0;
    if (measuredLiveDeltaBytes > 0)
        return measuredLiveDeltaBytes;
    return std::max(measuredExefsBytes, estimatedRamBytes);
}

const std::string& SysmoduleInfo::localizedDescription(const std::string& language) const {
    if (language == "ru" && !descriptionRu.empty())
        return descriptionRu;
    return descriptionEn.empty() ? descriptionRu : descriptionEn;
}

const std::vector<SysmoduleCatalogEntry>& builtinSysmoduleCatalog() {
    static const std::vector<SysmoduleCatalogEntry> kCatalog = {
        {
            "pipensx-native-install",
            "4200000000004155",
            "pipensx Native Install",
            "pipensx",
            SysmoduleCategory::Native,
            "Native Horizon OS background game & update installer via notUltraNX and TorrServer. Installs games directly on HOME even while playing or in sleep mode.",
            "Нативный фоновый загрузчик игр и обновлений через notUltraNX и TorrServer. Качает прямо на экране HOME даже после закрытия pipensx и в режиме сна.",
            "",
            "",
            {},
            PIPENSX_VERSION,
            "",
            kNativeFootprintBytes,
            true,
            true,
            false,
            false,
        },
        {
            "nx-ovlloader",
            "420000000007E51A",
            "nx-ovlloader (Ultrahand)",
            "ppkantorski / WerWolv",
            SysmoduleCategory::System,
            "Overlay loader required to run Ultrahand and Tesla in-game menus (Status Monitor, sys-clk overlay, etc.).",
            "Загрузчик оверлеев для меню Ultrahand и Tesla прямо поверх игр (Status Monitor, sys-clk, SaltyNX и др.).",
            "ppkantorski/nx-ovlloader",
            "",
            {"debug"},
            "v2.0.4",
            "https://github.com/ppkantorski/nx-ovlloader/releases/download/v2.0.4/nx-ovlloader.zip",
            6ULL * kMiB,
            false,
            false,
            true,
            false,
        },
        {
            "sys-patch",
            "420000000000000B",
            "sys-patch",
            "impeeza / ITotalJustice",
            SysmoduleCategory::System,
            "Automatic on-boot signature, FS, ES and loader patcher. Runs briefly at boot and exits, using 0 MB afterwards.",
            "Автоматический патчер подписей (FS/ES/LDR) при загрузке. Срабатывает на старте и выгружается — 0 МБ в фоне.",
            "impeeza/sys-patch",
            "",
            {"debug"},
            "v1.6.3.0",
            "https://github.com/impeeza/sys-patch/releases/download/v1.6.3.0/sys-patch-v1.6.3.0.zip",
            256ULL * kKiB,
            false,
            false,
            false,
            true,
        },
        {
            "saltynx",
            "0000000000534C56",
            "SaltyNX",
            "masagrator",
            SysmoduleCategory::Performance,
            "Lightweight background plugin injector powering FPSLocker, ReverseNX-RT and 60 FPS patches.",
            "Лёгкий инжектор плагинов в игры — основа для FPSLocker, ReverseNX-RT и патчей на 60 FPS.",
            "masagrator/SaltyNX",
            "",
            {"debug"},
            "2.1.5",
            "https://github.com/masagrator/SaltyNX/releases/download/2.1.5/SaltyNX.zip",
            512ULL * kKiB,
            true,
            false,
            false,
            false,
        },
        {
            "sys-clk",
            "00FF0000636C6BFF",
            "sys-clk",
            "RetroNX",
            SysmoduleCategory::Performance,
            "Per-game CPU, GPU and RAM clock profiles for docked and handheld modes, with manager app and overlay.",
            "Разгон и даунклок CPU, GPU и памяти отдельно для каждой игры в доке и портативе + оверлей.",
            "retronx-team/sys-clk",
            "",
            {"debug"},
            "2.0.2",
            "https://github.com/retronx-team/sys-clk/releases/download/2.0.2/sys-clk-2.0.2.zip",
            640ULL * kKiB,
            false,
            false,
            false,
            false,
        },
        {
            "fizeau",
            "0100000000000F12",
            "Fizeau",
            "averne",
            SysmoduleCategory::Performance,
            "Adjust display color temperature, night-light dusk/dawn schedule, saturation, gamma and brightness.",
            "Настройка цветовой температуры, ночного режима по расписанию, насыщенности и гаммы экрана.",
            "averne/Fizeau",
            "",
            {"debug"},
            "v2.8.3",
            "https://github.com/averne/Fizeau/releases/download/v2.8.3/Fizeau-2.8.3-5bf3f0d.zip",
            512ULL * kKiB,
            true,
            false,
            false,
            false,
        },
        {
            "missioncontrol",
            "010000000000BD00",
            "MissionControl",
            "ndeadly",
            SysmoduleCategory::Controllers,
            "Connect DualSense, DualShock 4, Xbox One/Series, Wii U Pro and 8BitDo controllers natively over Bluetooth.",
            "Нативное подключение DualSense, DualShock 4, Xbox One/Series, Wii U Pro и других геймпадов по Bluetooth.",
            "ndeadly/MissionControl",
            "",
            {"debug"},
            "v0.16.2",
            "https://github.com/ndeadly/MissionControl/releases/download/v0.16.2/MissionControl-0.16.2-master-ae377e66.zip",
            1536ULL * kKiB,
            true,
            false,
            false,
            false,
        },
        {
            "sys-con",
            "690000000000000D",
            "sys-con",
            "o0Zz / cathery",
            SysmoduleCategory::Controllers,
            "Use wired and USB-dongle third-party controllers (Xbox 360/One, DualShock 3/4, DualSense) directly via USB.",
            "Поддержка проводных и USB-донгл геймпадов (Xbox 360/One, DualShock 3/4, DualSense) через USB.",
            "o0Zz/sys-con",
            "",
            {"debug"},
            "2.1.3",
            "https://github.com/o0Zz/sys-con/releases/download/2.1.3/sys-con-2.1.3.zip",
            1024ULL * kKiB,
            true,
            false,
            false,
            false,
        },
        {
            "emuiibo",
            "0100000000000352",
            "emuiibo",
            "XorTroll",
            SysmoduleCategory::Controllers,
            "Virtual Amiibo NFC emulation sysmodule with overlay support — swap amiibo figures without physical tags.",
            "Эмуляция виртуальных Amiibo без физических NFC-меток с удобным переключением через оверлей.",
            "XorTroll/emuiibo",
            "",
            {"debug"},
            "1.1.3",
            "https://github.com/XorTroll/emuiibo/releases/download/1.1.3/emuiibo.zip",
            1280ULL * kKiB,
            true,
            false,
            false,
            false,
        },
        {
            "ldn-mitm",
            "4200000000000010",
            "ldn_mitm",
            "spacemeowx2",
            SysmoduleCategory::Network,
            "Redirects local wireless (LDN) multiplayer over LAN/internet (lan-play) for games without native LAN mode.",
            "Перенаправляет локальный мультиплеер (LDN) по сети LAN/интернету (lan-play) даже в играх без LAN-режима.",
            "spacemeowx2/ldn_mitm",
            "",
            {"debug"},
            "v1.25.1",
            "https://github.com/spacemeowx2/ldn_mitm/releases/download/v1.25.1/ldn_mitm_v1.25.1.zip",
            2ULL * kMiB,
            true,
            false,
            false,
            false,
        },
        {
            "sys-ftpd-light",
            "420000000000000E",
            "sys-ftpd-light",
            "cathery",
            SysmoduleCategory::Network,
            "Lightweight background FTP server for transferring files to/from your SD card over Wi-Fi anytime.",
            "Лёгкий фоновый FTP-сервер для беспроводной передачи файлов на SD-карту по Wi-Fi в любой момент.",
            "cathery/sys-ftpd-light",
            "",
            {"debug"},
            "1.0.5",
            "https://github.com/cathery/sys-ftpd-light/releases/download/1.0.5/sys-ftpd-1.0.5.zip",
            1536ULL * kKiB,
            false,
            false,
            false,
            false,
        },
        {
            "sysdvr",
            "00FF0000A53BB665",
            "SysDVR",
            "exelix11",
            SysmoduleCategory::Media,
            "Stream live Switch gameplay video and audio to PC, Linux or Android over USB or RTSP Wi-Fi.",
            "Стриминг видео и звука с Switch на ПК или Android по USB или Wi-Fi (RTSP) без карты захвата.",
            "exelix11/SysDVR",
            "sysdvr.zip",
            {"client", "usb-only", "debug"},
            "v6.3",
            "https://github.com/exelix11/SysDVR/releases/download/v6.3/SysDVR.zip",
            4ULL * kMiB,
            false,
            false,
            false,
            false,
        },
        {
            "sys-tune",
            "4200000000000000",
            "sys-tune",
            "HookedBehemoth",
            SysmoduleCategory::Media,
            "Background audio player sysmodule — play MP3, FLAC and WAV playlists from SD while playing games.",
            "Фоновый музыкальный плеер — слушай свои MP3, FLAC и WAV с SD-карты прямо во время игр.",
            "HookedBehemoth/sys-tune",
            "",
            {"debug"},
            "v2.0.0",
            "https://github.com/HookedBehemoth/sys-tune/releases/download/v2.0.0/sys-tune-2.0.0-702cdd0.zip",
            2ULL * kMiB,
            false,
            false,
            false,
            false,
        },
        {
            "sys-botbase",
            "430000000000000B",
            "sys-botbase",
            "olliz0r",
            SysmoduleCategory::Network,
            "Remote TCP scripting, input automation and live memory inspection daemon for PC tools.",
            "Сетевой TCP-демон для автоматизации ввода, скриптов и удалённой отладки памяти с ПК.",
            "olliz0r/sys-botbase",
            "",
            {"debug"},
            "v2.5",
            "https://github.com/olliz0r/sys-botbase/releases/download/v2.5/sys-botbase25.zip",
            5ULL * kMiB,
            false,
            false,
            false,
            false,
        },
    };
    return kCatalog;
}

std::string normalizeSysmoduleTid(const std::string& raw) {
    std::string s = trimAscii(raw);
    if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0)
        s.erase(0, 2);
    if (s.size() != 16)
        return {};
    for (unsigned char c : s) {
        if (!std::isxdigit(c))
            return {};
    }
    return upperAscii(s);
}

bool parseSysmoduleTid(const std::string& raw, uint64_t& out) {
    const std::string norm = normalizeSysmoduleTid(raw);
    if (norm.empty())
        return false;
    char* end = nullptr;
    const unsigned long long val = std::strtoull(norm.c_str(), &end, 16);
    if (!end || *end != '\0')
        return false;
    out = static_cast<uint64_t>(val);
    return true;
}

bool parseExefsRamFootprint(const std::string& exefsNspPath,
                            uint64_t& ramBytesOut) {
    ramBytesOut = 0;
    FILE* f = std::fopen(exefsNspPath.c_str(), "rb");
    if (!f)
        return false;

    uint8_t header[16];
    if (std::fread(header, 1, sizeof(header), f) != sizeof(header) ||
        std::memcmp(header, "PFS0", 4) != 0) {
        std::fclose(f);
        return false;
    }

    const uint32_t fileCount = readLe32(header + 4);
    const uint32_t strTableSize = readLe32(header + 8);
    if (fileCount == 0 || fileCount > 64 || strTableSize > 65536) {
        std::fclose(f);
        return false;
    }

    const size_t entriesBytes = static_cast<size_t>(fileCount) * 24;
    std::vector<uint8_t> table(entriesBytes + strTableSize);
    if (std::fread(table.data(), 1, table.size(), f) != table.size()) {
        std::fclose(f);
        return false;
    }

    const uint64_t dataBase = 16ULL + entriesBytes + strTableSize;
    uint64_t totalRam = 0;
    bool foundMain = false, foundStack = false;

    for (uint32_t i = 0; i < fileCount; ++i) {
        const uint8_t* ent = table.data() + static_cast<size_t>(i) * 24;
        const uint64_t fileOff = readLe64(ent);
        const uint64_t fileSz = readLe64(ent + 8);
        const uint32_t nameOff = readLe32(ent + 16);
        if (nameOff >= strTableSize)
            continue;
        const char* namePtr =
            reinterpret_cast<const char*>(table.data() + entriesBytes + nameOff);
        const size_t maxName = strTableSize - nameOff;
        const void* nul = std::memchr(namePtr, '\0', maxName);
        const std::string name(
            namePtr,
            nul ? static_cast<size_t>(static_cast<const char*>(nul) - namePtr)
                : maxName);

        if (name == "main.npdm" && fileSz >= 0x20) {
            uint8_t meta[0x20];
            if (fseeko(f, static_cast<off_t>(dataBase + fileOff), SEEK_SET) == 0 &&
                std::fread(meta, 1, sizeof(meta), f) == sizeof(meta) &&
                std::memcmp(meta, "META", 4) == 0) {
                const uint32_t stackSize = readLe32(meta + 0x1C);
                totalRam += alignPage4k(stackSize);
                foundStack = stackSize != 0;
            }
        } else if (fileSz >= 0x40) {
            uint8_t nso[0x40];
            if (fseeko(f, static_cast<off_t>(dataBase + fileOff), SEEK_SET) == 0 &&
                std::fread(nso, 1, sizeof(nso), f) == sizeof(nso) &&
                std::memcmp(nso, "NSO0", 4) == 0) {
                const uint64_t textSz = readLe32(nso + 0x18);
                const uint64_t roSz = readLe32(nso + 0x28);
                const uint64_t dataSz = readLe32(nso + 0x38);
                const uint64_t bssSz = readLe32(nso + 0x3C);
                totalRam += alignPage4k(textSz) + alignPage4k(roSz) +
                            alignPage4k(dataSz + bssSz);
                if (name == "main" && textSz) foundMain = true;
            }
        }
    }

    std::fclose(f);
    if (!foundMain || !foundStack || totalRam == 0)
        return false;
    ramBytesOut = totalRam;
    return true;
}

bool parseGithubLatestRelease(const std::string& jsonBody,
                              const SysmoduleCatalogEntry& entry,
                              SysmoduleReleaseInfo& out,
                              std::string& error) {
    out = SysmoduleReleaseInfo{};
    const Json root = Json::parse(jsonBody, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Invalid GitHub release metadata.";
        return false;
    }
    const std::string tag = root.value("tag_name", std::string());
    if (!root.contains("assets") || !root["assets"].is_array()) {
        error = "GitHub release has no downloadable assets.";
        return false;
    }

    const std::string must = lowerAscii(entry.assetMustContain);
    for (const auto& asset : root["assets"]) {
        if (!asset.is_object())
            continue;
        const std::string name = asset.value("name", std::string());
        const std::string url = asset.value("browser_download_url", std::string());
        const uint64_t sz = asset.value("size", static_cast<uint64_t>(0));
        const std::string low = lowerAscii(name);
        if (low.size() < 4 || low.compare(low.size() - 4, 4, ".zip") != 0)
            continue;
        if (!isHttpsUrl(url))
            continue;
        if (!must.empty() && low.find(must) == std::string::npos)
            continue;
        bool excluded = false;
        for (const std::string& bad : entry.assetExclude) {
            if (!bad.empty() && low.find(lowerAscii(bad)) != std::string::npos) {
                excluded = true;
                break;
            }
        }
        if (excluded)
            continue;
        out.version = tag;
        out.assetName = name;
        out.downloadUrl = url;
        out.assetSize = sz;
        return true;
    }

    error = "No matching ZIP release asset found for " + entry.name + ".";
    return false;
}

uint64_t detectOverlayLoaderHeapBytes(const std::string& sdRoot) {
    auto joinSd = [&](const std::string& rel) {
        if (sdRoot.empty())
            return rel;
        if (sdRoot.back() == '/')
            return sdRoot + rel;
        return sdRoot + "/" + rel;
    };

    // 1. Check nx-ovlloader heap_size.bin (4-byte little-endian bytes or MB).
    std::string binData;
    if (readFileAll(joinSd("config/nx-ovlloader/heap_size.bin"), binData, 16) &&
        binData.size() >= 4) {
        const uint32_t raw = readLe32(reinterpret_cast<const uint8_t*>(binData.data()));
        if (raw >= 2 * kMiB && raw <= 32 * kMiB)
            return raw;
        if (raw >= 2 && raw <= 32)
            return static_cast<uint64_t>(raw) * kMiB;
    }

    // 2. Check Ultrahand config.ini memory setting.
    std::string ini;
    if (readFileAll(joinSd("config/ultrahand/config.ini"), ini, 65536)) {
        std::istringstream in(ini);
        std::string line;
        while (std::getline(in, line)) {
            const std::string t = trimAscii(line);
            const size_t eq = t.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = lowerAscii(trimAscii(t.substr(0, eq)));
            if (key == "custom_overlay_memory_mb" || key == "overlay_memory_mb" ||
                key == "memory_mb") {
                const long mb = std::strtol(trimAscii(t.substr(eq + 1)).c_str(), nullptr, 10);
                if (mb >= 4 && mb <= 32)
                    return static_cast<uint64_t>(mb) * kMiB;
            }
        }
    }

    return 6ULL * kMiB;
}

SystemMemorySnapshot queryHorizonSystemMemory() {
    SystemMemorySnapshot snap;
#ifdef __SWITCH__
    // svcGetSystemInfo is syscall 0x6F (privileged). Verify hint before calling
    // so restricted environments degrade gracefully instead of aborting.
    if (!envIsSyscallHinted(0x6F))
        return snap;

    querySwitchPool(PhysicalMemorySystemInfo_System, snap.system);
    querySwitchPool(PhysicalMemorySystemInfo_SystemUnsafe, snap.systemUnsafe);
    querySwitchPool(PhysicalMemorySystemInfo_Applet, snap.applet);
    querySwitchPool(PhysicalMemorySystemInfo_Application, snap.application);
    snap.available = snap.system.valid;
#endif
    return snap;
}

SysmoduleRamBreakdown buildSysmoduleRamBreakdown(
    const SystemMemorySnapshot& memory,
    const std::vector<SysmoduleInfo>& modules) {
    SysmoduleRamBreakdown out;
    out.memoryAvailable = memory.available && memory.system.valid;
    out.totalBytes = memory.system.totalBytes;
    out.usedBytes = memory.system.usedBytes;
    out.freeBytes = memory.system.freeBytes;

    std::vector<SysmoduleRamSegment> runningSegs;
    uint64_t sumMods = 0;
    for (const auto& mod : modules) {
        if (!mod.running)
            continue;
        const uint64_t bytes = mod.effectiveRamBytes();
        if (bytes == 0)
            continue;
        SysmoduleRamSegment seg;
        seg.titleId = mod.titleId;
        seg.label = mod.name;
        seg.bytes = bytes;
        seg.isNativePipensx = mod.bundledNative;
        runningSegs.push_back(std::move(seg));
        sumMods += bytes;
    }

    // Sort active sysmodules largest first so the sidebar highlights the biggest consumers.
    std::sort(runningSegs.begin(), runningSegs.end(),
              [](const SysmoduleRamSegment& a, const SysmoduleRamSegment& b) {
                  if (a.bytes != b.bytes)
                      return a.bytes > b.bytes;
                  return a.label < b.label;
              });

    if (out.memoryAvailable) {
        // If estimated footprints slightly exceed kernel usedBytes (e.g. shared
        // pages or conservative estimate), scale estimates cleanly to fit inside
        // actual kernel usedBytes while leaving room for OS base if possible.
        if (sumMods > out.usedBytes && sumMods > 0) {
            const double ratio =
                static_cast<double>(out.usedBytes) / static_cast<double>(sumMods);
            uint64_t adjusted = 0;
            for (auto& seg : runningSegs) {
                seg.bytes = static_cast<uint64_t>(static_cast<double>(seg.bytes) * ratio);
                adjusted += seg.bytes;
            }
            sumMods = std::min(adjusted, out.usedBytes);
        }
        out.sysmodulesBytes = sumMods;
        out.osBaseBytes = out.usedBytes >= sumMods ? out.usedBytes - sumMods : 0;
    } else {
        out.sysmodulesBytes = sumMods;
        out.osBaseBytes = 0;
    }

    if (out.memoryAvailable && out.osBaseBytes > 0) {
        SysmoduleRamSegment osSeg;
        osSeg.label = "Horizon OS / AMS";
        osSeg.bytes = out.osBaseBytes;
        osSeg.isOsBase = true;
        out.segments.push_back(std::move(osSeg));
    }
    for (auto& seg : runningSegs)
        out.segments.push_back(std::move(seg));

    return out;
}

SysmoduleManager::SysmoduleManager(std::string appRoot,
                                   std::string sdRoot,
                                   std::string romfsRoot,
                                   Hooks hooks)
    : appRoot_(std::move(appRoot)),
      sdRoot_(std::move(sdRoot)),
      romfsRoot_(std::move(romfsRoot)),
      hooks_(std::move(hooks)) {}

std::string SysmoduleManager::sdPath(const std::string& rel) const {
    if (sdRoot_.empty())
        return rel;
    if (sdRoot_.back() == '/' || (!rel.empty() && rel.front() == '/'))
        return sdRoot_ + rel;
    return sdRoot_ + "/" + rel;
}

std::string SysmoduleManager::receiptPath(const std::string& tidUpper) const {
    return appRoot_ + "/sysmodules/" + tidUpper + ".json";
}

bool SysmoduleManager::commitSd() const {
#ifdef __SWITCH__
    if (sdRoot_.rfind("sdmc:", 0) == 0) {
        const Result rc = fsdevCommitDevice("sdmc");
        if (R_FAILED(rc)) {
            diagnostic_error("sysmods", "commit_sdmc", "result=0x%08x", rc);
            return false;
        }
    }
#endif
    return true;
}

SystemMemorySnapshot SysmoduleManager::queryMemory() const {
    if (hooks_.queryMemory)
        return hooks_.queryMemory();
    return queryHorizonSystemMemory();
}

std::vector<SysmoduleInfo> SysmoduleManager::scan(bool probeNativeLive) const {
    std::vector<SysmoduleInfo> result;
    std::unordered_map<std::string, size_t> indexByTid;

    // 1. Seed from built-in curated catalog.
    const auto& catalog = builtinSysmoduleCatalog();
    result.reserve(catalog.size() + 8);
    for (const auto& entry : catalog) {
        SysmoduleInfo info;
        info.id = entry.id;
        info.titleId = normalizeSysmoduleTid(entry.titleId);
        parseSysmoduleTid(info.titleId, info.programId);
        info.name = entry.name;
        info.author = entry.author;
        info.category = entry.category;
        info.descriptionEn = entry.descriptionEn;
        info.descriptionRu = entry.descriptionRu;
        info.githubRepo = entry.githubRepo;
        info.catalogVersion = entry.fallbackVersion;
        info.inCatalog = true;
        info.bundledNative = entry.bundledNative;
        info.protectedFromStop = entry.protectedFromStop;
        info.transientBootOnly = entry.transientBootOnly;
        info.requiresReboot = entry.requiresReboot;
        info.estimatedRamBytes = entry.estimatedRamBytes;
        if (info.titleId == "420000000007E51A") {
            info.estimatedRamBytes = detectOverlayLoaderHeapBytes(sdRoot_);
        }
        indexByTid[info.titleId] = result.size();
        result.push_back(std::move(info));
    }

    // 2. Scan sdmc:/atmosphere/contents/* for installed sysmodules (both catalog & custom).
    const std::string contentsDir = sdPath("atmosphere/contents");
    if (DIR* dir = opendir(contentsDir.c_str())) {
        while (dirent* ent = readdir(dir)) {
            const std::string folder = ent->d_name;
            if (folder == "." || folder == "..")
                continue;
            const std::string tidUpper = normalizeSysmoduleTid(folder);
            if (tidUpper.empty())
                continue;
            // Companion reloader helper shipped inside nx-ovlloader.zip (belongs to 420000000007E51A).
            if (tidUpper == "420000000007E51B")
                continue;
            const std::string base = contentsDir + "/" + folder;
            const std::string exefsPath = base + "/exefs.nsp";
            const std::string toolboxPath = base + "/toolbox.json";
            const std::string bootFlagPath = base + "/flags/boot2.flag";
            const bool hasExefs = isRegularFile(exefsPath);
            const bool hasToolbox = isRegularFile(toolboxPath);
            if (!hasExefs && !hasToolbox)
                continue;

            auto it = indexByTid.find(tidUpper);
            SysmoduleInfo* info = nullptr;
            if (it != indexByTid.end()) {
                info = &result[it->second];
            } else {
                // Only add unknown folders that actually look like a sysmodule
                // (exefs.nsp or toolbox.json — skips plain LayeredFS game mods).
                SysmoduleInfo custom;
                custom.id = "custom-" + lowerAscii(tidUpper);
                custom.titleId = tidUpper;
                parseSysmoduleTid(tidUpper, custom.programId);
                custom.name = tidUpper;
                custom.author = "Custom";
                custom.category = SysmoduleCategory::Other;
                custom.descriptionEn = "Custom sysmodule detected on SD card.";
                custom.descriptionRu = "Сторонний сис-модуль, обнаруженный на SD-карте.";
                custom.inCatalog = false;
                custom.requiresReboot = true;
                indexByTid[tidUpper] = result.size();
                result.push_back(std::move(custom));
                info = &result.back();
            }

            info->installed = hasExefs;
            info->bootEnabled = isRegularFile(bootFlagPath);

            ToolboxMeta tb;
            if (hasToolbox && readToolboxJson(toolboxPath, tb)) {
                if (!info->inCatalog && !tb.name.empty())
                    info->name = tb.name;
                if (!tb.version.empty() && info->installedVersion.empty())
                    info->installedVersion = tb.version;
                if (!info->inCatalog && tb.hasRequiresReboot)
                    info->requiresReboot = tb.requiresReboot;
            }

            if (hasExefs) {
                uint64_t exefsBytes = 0;
                if (parseExefsRamFootprint(exefsPath, exefsBytes))
                    info->measuredExefsBytes = exefsBytes;
            }

            ReceiptMeta receipt;
            if (readReceipt(receiptPath(tidUpper), receipt)) {
                if (!receipt.version.empty())
                    info->installedVersion = receipt.version;
            }
        }
        closedir(dir);
    }

    // 3. Attach detailed native-install inspection for pipensx Native Install.
    const std::string nativeTid = normalizeSysmoduleTid(kNativeSysmoduleTitleId);
    auto nativeIt = indexByTid.find(nativeTid);
    if (nativeIt != indexByTid.end()) {
        SysmoduleInfo& native = result[nativeIt->second];
        NativeInstallService svc(sdRoot_, romfsRoot_, hooks_.nativeHttp);
        native.nativeInstall = svc.inspectInstallStatus();
        native.installed = native.nativeInstall.exefsInstalled;
        native.bootEnabled = native.nativeInstall.bootFlagEnabled;
        native.updateAvailable = native.nativeInstall.updateAvailable;
        native.incomplete = native.installed && !native.nativeInstall.fullyInstalled();
        if (probeNativeLive && native.installed) {
            std::string err;
            if (svc.probeLiveStatus(native.nativeLive, err) &&
                native.nativeLive.reachable) {
                native.running = true;
                if (!native.nativeLive.version.empty())
                    native.installedVersion = native.nativeLive.version;
            }
        }
    }

    // 4. Probe live process state via pm:dmnt (or test hook).
    if (hooks_.isRunning) {
        for (auto& mod : result) {
            if (mod.programId != 0 && !mod.running)
                mod.running = hooks_.isRunning(mod.programId);
        }
    } else {
#ifdef __SWITCH__
        if (R_SUCCEEDED(pmdmntInitialize())) {
            for (auto& mod : result) {
                if (mod.programId == 0)
                    continue;
                u64 pid = 0;
                if (R_SUCCEEDED(pmdmntGetProcessId(&pid, mod.programId)) && pid > 0)
                    mod.running = true;
            }
            pmdmntExit();
        }
#endif
    }

    // 5. Check simple version delta against built-in catalog version for GitHub modules.
    for (auto& mod : result) {
        if (mod.inCatalog && !mod.bundledNative && mod.installed &&
            !mod.installedVersion.empty() && !mod.catalogVersion.empty()) {
            mod.updateAvailable = versionsDiffer(mod.installedVersion, mod.catalogVersion);
        }
    }

    return result;
}

bool SysmoduleManager::setBootEnabled(const std::string& titleId,
                                      bool enabled,
                                      std::string& error) const {
    const std::string tid = normalizeSysmoduleTid(titleId);
    if (tid.empty()) {
        error = "Invalid Title ID.";
        return false;
    }

    if (enabled && tid == kNativeSysmoduleTitleId && !checkNativeStart(error))
        return false;

    // Locate the actual directory name on SD (preserve existing case if present).
    std::string folderName = tid;
    const std::string contentsDir = sdPath("atmosphere/contents");
    if (DIR* dir = opendir(contentsDir.c_str())) {
        while (dirent* ent = readdir(dir)) {
            if (normalizeSysmoduleTid(ent->d_name) == tid) {
                folderName = ent->d_name;
                break;
            }
        }
        closedir(dir);
    }

    const std::string base = contentsDir + "/" + folderName;
    if (!isDirectory(base)) {
        error = "Sysmodule is not installed.";
        return false;
    }
    const std::string flagPath = base + "/flags/boot2.flag";
    if (enabled) {
        if (!writeFileAtomic(flagPath, "", 0, error))
            return false;
    } else {
        if (unlink(flagPath.c_str()) != 0 && errno != ENOENT) {
            error = "Unable to remove boot2.flag.";
            return false;
        }
    }
    commitSd();
    log_msg("[sysmods] setBootEnabled tid=%s enabled=%d\n", tid.c_str(), enabled ? 1 : 0);
    return true;
}

bool SysmoduleManager::checkNativeStart(std::string& error) const {
    if (!checkNativeHos(error)) return false;
    NativeInstallService svc(sdRoot_, romfsRoot_, hooks_.nativeHttp);
    const auto status = svc.inspectInstallStatus();
    uint64_t footprint = 0;
    if (!status.bundledAvailable || !status.exefsInstalled || status.updateAvailable ||
        !parseExefsRamFootprint(sdPath(std::string("atmosphere/contents/") +
            kNativeSysmoduleTitleId + "/exefs.nsp"), footprint) || footprint > kNativeFootprintBytes) {
        error = "Update the background module before starting it.";
        return false;
    }
    const auto mem = queryMemory();
    NativeSysmoduleLiveStatus live;
    std::string ignored;
    const bool running =
        svc.probeLiveStatus(live, ignored) && live.reachable && live.protocol == 2;
    if (!evaluateNativeSystemRam(mem.available && mem.system.valid,
                                  mem.system.freeBytes, running).sufficient) {
        error = "Cannot confirm sufficient free System RAM.";
        return false;
    }
    return true;
}

bool SysmoduleManager::startRunning(const std::string& titleId,
                                    uint64_t* ramDeltaOut,
                                    std::string& error) const {
    if (ramDeltaOut)
        *ramDeltaOut = 0;
    uint64_t pidTid = 0;
    if (!parseSysmoduleTid(titleId, pidTid)) {
        error = "Invalid Title ID.";
        return false;
    }
    if (normalizeSysmoduleTid(titleId) == kNativeSysmoduleTitleId && !checkNativeStart(error))
        return false;
    const SystemMemorySnapshot before = queryMemory();
    bool ok = false;
    if (hooks_.startProcess) {
        ok = hooks_.startProcess(pidTid, error);
    } else {
#ifdef __SWITCH__
        Result rc = pmshellInitialize();
        if (R_FAILED(rc)) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "pm:shell unavailable (0x%08x).", rc);
            error = buf;
            return false;
        }
        NcmProgramLocation loc{};
        loc.program_id = pidTid;
        loc.storageID = NcmStorageId_None;
        u64 pid = 0;
        rc = pmshellLaunchProgram(0, &loc, &pid);
        pmshellExit();
        if (R_FAILED(rc)) {
            diagnostic_error("sysmods", "start", "tid=%016llx result=0x%08x",
                             static_cast<unsigned long long>(pidTid), rc);
            char buf[80];
            std::snprintf(buf, sizeof(buf), "Unable to start sysmodule (0x%08x).", rc);
            error = buf;
            return false;
        }
        ok = true;
#else
        error = "Live sysmodule launch is only available on Switch.";
        return false;
#endif
    }
    if (ok && ramDeltaOut && before.available) {
        const SystemMemorySnapshot after = queryMemory();
        if (after.available && after.system.usedBytes > before.system.usedBytes)
            *ramDeltaOut = after.system.usedBytes - before.system.usedBytes;
    }
    return ok;
}

bool SysmoduleManager::stopRunning(const std::string& titleId,
                                   uint64_t* ramDeltaOut,
                                   std::string& error) const {
    if (ramDeltaOut)
        *ramDeltaOut = 0;
    const std::string tid = normalizeSysmoduleTid(titleId);
    uint64_t pidTid = 0;
    if (tid.empty() || !parseSysmoduleTid(tid, pidTid)) {
        error = "Invalid Title ID.";
        return false;
    }
    if (tid == "420000000007E51A") {
        error = "nx-ovlloader cannot be stopped live.";
        return false;
    }
    const SystemMemorySnapshot before = queryMemory();
    bool ok = false;
    if (hooks_.stopProcess) {
        ok = hooks_.stopProcess(pidTid, error);
    } else {
#ifdef __SWITCH__
        Result rc = pmshellInitialize();
        if (R_FAILED(rc)) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "pm:shell unavailable (0x%08x).", rc);
            error = buf;
            return false;
        }
        rc = pmshellTerminateProgram(pidTid);
        pmshellExit();
        if (R_FAILED(rc)) {
            diagnostic_error("sysmods", "stop", "tid=%016llx result=0x%08x",
                             static_cast<unsigned long long>(pidTid), rc);
            char buf[80];
            std::snprintf(buf, sizeof(buf), "Unable to stop sysmodule (0x%08x).", rc);
            error = buf;
            return false;
        }
        ok = true;
#else
        error = "Live sysmodule stop is only available on Switch.";
        return false;
#endif
    }
    if (ok && ramDeltaOut && before.available) {
        const SystemMemorySnapshot after = queryMemory();
        if (after.available && before.system.usedBytes > after.system.usedBytes)
            *ramDeltaOut = before.system.usedBytes - after.system.usedBytes;
    }
    return ok;
}

SysmoduleInstallResult SysmoduleManager::installFromCatalog(
    const std::string& titleId,
    const std::string& torrserverUrl,
    const std::atomic<bool>& cancelled,
    const ProgressCallback& progress) const {
    SysmoduleInstallResult res;
    const std::string tid = normalizeSysmoduleTid(titleId);
    const SysmoduleCatalogEntry* entry = nullptr;
    for (const auto& item : builtinSysmoduleCatalog()) {
        if (normalizeSysmoduleTid(item.titleId) == tid) {
            entry = &item;
            break;
        }
    }
    if (!entry) {
        res.error = "Sysmodule not found in catalog.";
        return res;
    }

    // Special path: bundled pipensx Native Install delegates to NativeInstallService.
    if (entry->bundledNative) {
        if (progress)
            progress(0, 100, "installing");
        NativeInstallService svc(sdRoot_, romfsRoot_, hooks_.nativeHttp);
        bool needsReboot = false;
        std::string err;
        if (!svc.installSysmodule(torrserverUrl, needsReboot, err)) {
            res.error = err.empty() ? "Native sysmodule installation failed." : err;
            return res;
        }
        res.ok = true;
        res.needsReboot = needsReboot;
        res.installedVersion = PIPENSX_VERSION;
        if (progress)
            progress(100, 100, "done");
        return res;
    }

    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 1. Resolve latest GitHub release (fall back to pinned release URL on API error).
    if (progress)
        progress(0, 0, "resolving");
    SysmoduleReleaseInfo release;
    release.version = entry->fallbackVersion;
    release.downloadUrl = entry->fallbackUrl;

    if (!entry->githubRepo.empty()) {
        const std::string apiUrl =
            "https://api.github.com/repos/" + entry->githubRepo + "/releases/latest";
        std::string jsonBody;
        std::string apiErr;
        const bool fetched = hooks_.fetchText
            ? hooks_.fetchText(apiUrl, jsonBody, apiErr)
            : defaultFetchText(apiUrl, jsonBody, apiErr);
        if (fetched) {
            SysmoduleReleaseInfo latest;
            std::string parseErr;
            if (parseGithubLatestRelease(jsonBody, *entry, latest, parseErr)) {
                release = std::move(latest);
            } else {
                log_msg("[sysmods] github parse fallback repo=%s err=%s\n",
                        entry->githubRepo.c_str(), parseErr.c_str());
            }
        } else {
            log_msg("[sysmods] github api fallback repo=%s err=%s\n",
                    entry->githubRepo.c_str(), apiErr.c_str());
        }
    }

    if (release.downloadUrl.empty()) {
        res.error = "No download URL available for " + entry->name + ".";
        return res;
    }

    // 2. Download ZIP archive to staging folder.
    const std::string tmpDir = appRoot_ + "/sysmodules/tmp";
    if (!ensureDirRecursive(tmpDir)) {
        res.error = "Unable to create temporary staging directory.";
        return res;
    }
    const std::string zipPath = tmpDir + "/" + entry->id + ".zip";
    unlink(zipPath.c_str());
    struct ZipCleanup {
        std::string path;
        ~ZipCleanup() { unlink(path.c_str()); }
    } cleanup{zipPath};

    if (progress)
        progress(0, release.assetSize, "downloading");
    std::string dlErr;
    auto dlProg = [&](uint64_t received, uint64_t total) {
        if (progress)
            progress(received, total > 0 ? total : release.assetSize, "downloading");
    };
    const bool downloaded = hooks_.downloadFile
        ? hooks_.downloadFile(release.downloadUrl, zipPath, cancelled, dlProg, dlErr)
        : defaultDownloadFile(release.downloadUrl, zipPath, cancelled, dlProg, dlErr);
    if (!downloaded) {
        res.error = dlErr.empty() ? "Download failed." : dlErr;
        return res;
    }
    if (cancelled.load()) {
        res.error = "Cancelled.";
        return res;
    }

    // 3. Open ZIP with RemoteArchive over local file.
    if (progress)
        progress(0, 100, "extracting");
    struct stat st {};
    if (stat(zipPath.c_str(), &st) != 0 || st.st_size <= 0) {
        res.error = "Downloaded archive is empty.";
        return res;
    }
    const uint64_t zipSize = static_cast<uint64_t>(st.st_size);
    RangeFetcher localReader = [&](const std::string&, uint64_t offset, uint64_t end,
                                   const std::function<bool(const uint8_t*, size_t)>& sink,
                                   const std::function<bool()>& stopped,
                                   std::string& e) -> bool {
        FILE* in = std::fopen(zipPath.c_str(), "rb");
        if (!in) {
            e = "Unable to open downloaded ZIP.";
            return false;
        }
        bool ok = offset <= end && end <= zipSize &&
                  fseeko(in, static_cast<off_t>(offset), SEEK_SET) == 0;
        std::array<uint8_t, 32768> buf;
        while (ok && offset < end) {
            const size_t chunk =
                static_cast<size_t>(std::min<uint64_t>(buf.size(), end - offset));
            ok = !stopped() && std::fread(buf.data(), 1, chunk, in) == chunk &&
                 sink(buf.data(), chunk);
            offset += chunk;
        }
        std::fclose(in);
        if (!ok && e.empty())
            e = "Unable to read ZIP payload.";
        return ok;
    };

    auto stopped = [&] { return cancelled.load(); };
    RemoteArchive archive("local", zipSize, localReader);
    if (!archive.open(stopped, res.error))
        return res;

    // 4. Normalize archive member paths & strip single wrapper folder (e.g. SdOut/, Fizeau-*/).
    std::vector<std::string> paths;
    paths.reserve(archive.entries().size());
    for (const auto& member : archive.entries()) {
        std::string p = member.path;
        std::replace(p.begin(), p.end(), '\\', '/');
        while (!p.empty() && p.front() == '/')
            p.erase(0, 1);
        paths.push_back(std::move(p));
    }

    static const std::set<std::string> kSdTopFolders = {
        "atmosphere", "switch", "config", "emuiibo", "saltysd", "bootloader"};
    std::string prefix;
    for (int depth = 0; depth < 2; ++depth) {
        std::set<std::string> roots;
        bool allNested = true;
        for (const auto& p : paths) {
            if (p.empty() || p.back() == '/' || p.rfind("__MACOSX/", 0) == 0)
                continue;
            if (p.rfind(prefix, 0) != 0)
                continue;
            const std::string rel = p.substr(prefix.size());
            const size_t slash = rel.find('/');
            if (slash == std::string::npos) {
                allNested = false;
                break;
            }
            roots.insert(rel.substr(0, slash));
        }
        if (!allNested || roots.size() != 1)
            break;
        const std::string top = lowerAscii(*roots.begin());
        if (kSdTopFolders.count(top))
            break;
        prefix += *roots.begin() + "/";
    }

    std::vector<std::pair<size_t, std::string>> toExtract;
    uint64_t totalExtractBytes = 0;
    for (size_t i = 0; i < archive.entries().size(); ++i) {
        const auto& member = archive.entries()[i];
        std::string rel = paths[i];
        if (rel.empty() || rel.back() == '/' || rel.rfind("__MACOSX/", 0) == 0)
            continue;
        if (!prefix.empty()) {
            if (rel.rfind(prefix, 0) != 0)
                continue;
            rel.erase(0, prefix.size());
        }
        if (member.symlink || !allowedSysmoduleDestPath(rel))
            continue;
        if (member.bytes > kMaxArchiveExtractBytes - totalExtractBytes) {
            res.error = "Sysmodule archive exceeds extraction size limit.";
            return res;
        }
        if (!archive.prepare(i, stopped, res.error))
            return res;
        totalExtractBytes += member.bytes;
        toExtract.emplace_back(i, std::move(rel));
    }

    if (toExtract.empty()) {
        res.error = "Archive contains no installable Switch sysmodule files.";
        return res;
    }

    // 5. Extract files atomically, preserving existing user config files.
    std::vector<std::string> installedFiles;
    installedFiles.reserve(toExtract.size() + 1);
    bool hasToolbox = false;
    bool hasBootFlag = false;
    std::string installedTidFolder = tid;

    for (size_t idx = 0; idx < toExtract.size(); ++idx) {
        if (cancelled.load()) {
            res.error = "Cancelled.";
            return res;
        }
        const size_t memberIdx = toExtract[idx].first;
        const std::string& rel = toExtract[idx].second;
        const std::string dest = sdPath(rel);
        const std::string lowRel = lowerAscii(rel);
        if (lowRel.find("atmosphere/contents/") == 0) {
            const std::string rest = rel.substr(std::strlen("atmosphere/contents/"));
            const size_t slash = rest.find('/');
            if (slash == 16 && normalizeSysmoduleTid(rest.substr(0, 16)) == tid)
                installedTidFolder = rest.substr(0, 16);
        }
        if (lowRel.size() >= 12 &&
            lowRel.compare(lowRel.size() - 12, 12, "toolbox.json") == 0)
            hasToolbox = true;
        if (lowRel.size() >= 10 &&
            lowRel.compare(lowRel.size() - 10, 10, "boot2.flag") == 0)
            hasBootFlag = true;

        if (shouldPreserveExistingConfig(rel) && isRegularFile(dest)) {
            installedFiles.push_back(rel);
            continue;
        }

        if (!ensureDirRecursive(parentDirOf(dest))) {
            res.error = "Unable to create directory for " + rel;
            return res;
        }

        const std::string tmpOut = dest + ".tmp";
        FILE* out = std::fopen(tmpOut.c_str(), "wb");
        if (!out) {
            res.error = "Unable to create file: " + rel;
            return res;
        }
        bool writeOk = archive.read(
            memberIdx, 0, archive.entries()[memberIdx].bytes,
            [&](const uint8_t* data, size_t len) {
                return std::fwrite(data, 1, len, out) == len;
            },
            stopped, res.error);
        if (std::fflush(out) != 0)
            writeOk = false;
        if (std::fclose(out) != 0)
            writeOk = false;
        if (!writeOk) {
            unlink(tmpOut.c_str());
            if (res.error.empty())
                res.error = "Failed to extract " + rel;
            return res;
        }
        if (rename(tmpOut.c_str(), dest.c_str()) != 0) {
            if ((unlink(dest.c_str()) != 0 && errno != ENOENT) ||
                rename(tmpOut.c_str(), dest.c_str()) != 0) {
                unlink(tmpOut.c_str());
                res.error = "Unable to commit extracted file: " + rel;
                return res;
            }
        }
        installedFiles.push_back(rel);
        if (progress)
            progress(idx + 1, toExtract.size(), "extracting");
    }

    // Ensure toolbox.json exists so ovl-sysmodules/Ultrahand also see this module.
    if (!hasToolbox) {
        const std::string tbRel =
            "atmosphere/contents/" + installedTidFolder + "/toolbox.json";
        const Json tb = {
            {"name", entry->name},
            {"tid", tid},
            {"requires_reboot", entry->requiresReboot},
            {"version", release.version},
        };
        const std::string tbBody = tb.dump(2) + "\n";
        std::string tbErr;
        if (writeFileAtomic(sdPath(tbRel), tbBody.data(), tbBody.size(), tbErr))
            installedFiles.push_back(tbRel);
    }

    // Ensure boot2.flag exists for archives that omit it (e.g. sys-tune).
    if (!hasBootFlag) {
        const std::string flagRel =
            "atmosphere/contents/" + installedTidFolder + "/flags/boot2.flag";
        std::string flagErr;
        if (writeFileAtomic(sdPath(flagRel), "", 0, flagErr))
            installedFiles.push_back(flagRel);
    }

    // 6. Save install receipt so Uninstall cleanly removes all files.
    Json receipt = {
        {"id", entry->id},
        {"tid", tid},
        {"name", entry->name},
        {"repo", entry->githubRepo},
        {"version", release.version},
        {"files", installedFiles},
    };
    const std::string receiptStr = receipt.dump(2) + "\n";
    std::string receiptErr;
    writeFileAtomic(receiptPath(tid), receiptStr.data(), receiptStr.size(), receiptErr);

    commitSd();
    log_msg("[sysmods] installed id=%s tid=%s version=%s files=%zu\n",
            entry->id.c_str(), tid.c_str(), release.version.c_str(),
            installedFiles.size());

    res.ok = true;
    res.needsReboot = entry->requiresReboot;
    res.installedVersion = release.version;
    if (progress)
        progress(toExtract.size(), toExtract.size(), "done");
    return res;
}

bool SysmoduleManager::uninstall(const std::string& titleId,
                                 std::string& error) const {
    const std::string tid = normalizeSysmoduleTid(titleId);
    if (tid.empty()) {
        error = "Invalid Title ID.";
        return false;
    }

    // Special path for bundled pipensx Native Install.
    if (tid == normalizeSysmoduleTid(kNativeSysmoduleTitleId)) {
        NativeInstallService svc(sdRoot_, romfsRoot_, hooks_.nativeHttp);
        if (!svc.uninstallSysmodule(error))
            return false;
        unlink(receiptPath(tid).c_str());
        return true;
    }

    // Attempt live stop first for non-protected modules so files aren't locked.
    if (tid != "420000000007E51A") {
        std::string ignored;
        stopRunning(tid, nullptr, ignored);
    }

    // Remove every file recorded in the install receipt (excluding shared user configs
    // only if untouched? Remove all tracked files cleanly so patches/overlays don't linger).
    ReceiptMeta receipt;
    if (readReceipt(receiptPath(tid), receipt)) {
        for (const std::string& rel : receipt.files) {
            if (!allowedSysmoduleDestPath(rel))
                continue;
            const std::string full = sdPath(rel);
            unlink(full.c_str());
            pruneEmptyParents(full, sdRoot_);
        }
        unlink(receiptPath(tid).c_str());
    }

    // Also remove the atmosphere/contents/<TID> tree directly (handles custom/pre-existing installs).
    const std::string contentsDir = sdPath("atmosphere/contents");
    if (DIR* dir = opendir(contentsDir.c_str())) {
        std::vector<std::string> matches;
        while (dirent* ent = readdir(dir)) {
            if (normalizeSysmoduleTid(ent->d_name) == tid)
                matches.push_back(contentsDir + "/" + ent->d_name);
        }
        closedir(dir);
        for (const auto& folder : matches)
            removeTree(folder);
    }

    commitSd();
    log_msg("[sysmods] uninstalled tid=%s\n", tid.c_str());
    return true;
}

} // namespace pipensx
