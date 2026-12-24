#include "eshop_override_service.hpp"

extern "C" {
#include "core/util.h"
}

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace pipensx {
namespace {

constexpr const char* kEshopConfigContent =
    "[override_config]\noverride_key=!R\n";

bool fileExists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool readFileAll(const std::string& path, std::string& out) {
    out.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    in.seekg(0, std::ios::end);
    const std::streamoff sz = in.tellg();
    if (sz < 0)
        return false;
    out.resize(static_cast<size_t>(sz));
    in.seekg(0, std::ios::beg);
    if (sz > 0)
        in.read(out.data(), sz);
    return in.good() || in.eof();
}

bool filesHaveSameContent(const std::string& a, const std::string& b) {
    std::string sa, sb;
    if (!readFileAll(a, sa) || !readFileAll(b, sb))
        return false;
    return sa == sb;
}

bool makeParentDirs(const std::string& filePath) {
    const size_t slash = filePath.rfind('/');
    if (slash == std::string::npos || slash == 0)
        return true;
    const std::string dir = filePath.substr(0, slash);
    std::string cur;
    size_t i = 0;
    if (dir.rfind("sdmc:", 0) == 0) {
        cur = "sdmc:";
        i = 5;
        if (i < dir.size() && dir[i] == '/') {
            cur.push_back('/');
            ++i;
        }
    } else if (!dir.empty() && dir[0] == '/') {
        cur = "/";
        i = 1;
    }
    while (i <= dir.size()) {
        size_t next = dir.find('/', i);
        if (next == std::string::npos)
            next = dir.size();
        const std::string part = dir.substr(i, next - i);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/')
                cur.push_back('/');
            cur += part;
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                struct stat st{};
                if (stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
                    return false;
            }
        }
        i = next + 1;
    }
    return true;
}

bool writeFileAtomic(const std::string& dst, const void* data, size_t len,
                     std::string& error) {
    if (!makeParentDirs(dst)) {
        error = "Failed to create directory for " + dst;
        return false;
    }
    const std::string tmp = dst + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "Failed to open " + tmp + " for writing";
            return false;
        }
        if (len > 0)
            out.write(static_cast<const char*>(data),
                      static_cast<std::streamsize>(len));
        out.flush();
        if (!out.good()) {
            unlink(tmp.c_str());
            error = "Failed to write " + tmp;
            return false;
        }
    }
    if (rename(tmp.c_str(), dst.c_str()) != 0) {
        unlink(dst.c_str());
        if (rename(tmp.c_str(), dst.c_str()) != 0) {
            unlink(tmp.c_str());
            error = "Failed to replace " + dst;
            return false;
        }
    }
    return true;
}

bool copyFileIfChanged(const std::string& src, const std::string& dst,
                       std::string& error) {
    std::string data;
    if (!readFileAll(src, data)) {
        error = "Failed to read " + src;
        return false;
    }
    std::string existing;
    if (readFileAll(dst, existing) && existing == data)
        return true;
    return writeFileAtomic(dst, data.data(), data.size(), error);
}

std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() &&
           (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' ||
                     s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

uint32_t detectHosMajor() {
#ifdef __SWITCH__
    const u32 ver = hosversionGet();
    const uint32_t major = HOSVER_MAJOR(ver);
    return major > 0 ? major : 22u;
#else
    return 22u;
#endif
}

} // namespace

std::string eshopTargetTitleIdForHosMajor(uint32_t hosMajor) {
    return hosMajor >= 22u ? kEshopTitleIdHos22 : kEshopTitleIdLegacy;
}

std::string eshopAlternateTitleIdForHosMajor(uint32_t hosMajor) {
    return hosMajor >= 22u ? kEshopTitleIdLegacy : kEshopTitleIdHos22;
}

std::string eshopBundledPathForHosMajor(uint32_t hosMajor) {
    return hosMajor >= 22u ? "eshop-override/exefs-1042.nsp"
                           : "eshop-override/exefs-100b.nsp";
}

bool eshopConfigHasEscapeKey(const std::string& iniContent) {
    bool inSection = false;
    size_t pos = 0;
    while (pos < iniContent.size()) {
        size_t end = iniContent.find('\n', pos);
        if (end == std::string::npos)
            end = iniContent.size();
        const std::string line = trimAscii(iniContent.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        if (line.front() == '[' && line.back() == ']') {
            const std::string sec = trimAscii(line.substr(1, line.size() - 2));
            inSection = (sec == "override_config");
            continue;
        }
        if (!inSection)
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = trimAscii(line.substr(0, eq));
        const std::string val = trimAscii(line.substr(eq + 1));
        if (key == "override_key" && (val == "!R" || val == "!r"))
            return true;
    }
    return false;
}

bool parseEshopModeFlag(int argc, const char* const* argv) {
    if (argc <= 1 || !argv)
        return false;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::strcmp(argv[i], kEshopModeArg) == 0)
            return true;
    }
    return false;
}

EshopOverrideService::EshopOverrideService(std::string sdRoot,
                                           std::string romfsRoot,
                                           uint32_t hosMajorOverride)
    : sdRoot_(std::move(sdRoot)),
      romfsRoot_(std::move(romfsRoot)),
      hosMajor_(hosMajorOverride > 0 ? hosMajorOverride : detectHosMajor()) {}

std::string EshopOverrideService::sdPath(const std::string& rel) const {
    if (sdRoot_.empty())
        return rel;
    if (sdRoot_.back() == '/' || (!rel.empty() && rel.front() == '/'))
        return sdRoot_ + rel;
    return sdRoot_ + "/" + rel;
}

std::string EshopOverrideService::romfsPath(const std::string& rel) const {
    if (romfsRoot_.empty())
        return rel;
    if (romfsRoot_.back() == '/' || (!rel.empty() && rel.front() == '/'))
        return romfsRoot_ + rel;
    return romfsRoot_ + "/" + rel;
}

bool EshopOverrideService::commitSd() const {
#ifdef __SWITCH__
    if (sdRoot_.rfind("sdmc:", 0) == 0) {
        const Result rc = fsdevCommitDevice("sdmc");
        if (R_FAILED(rc)) {
            diagnostic_error("eshop_override", "commit_sdmc",
                             "result=0x%08x", rc);
            return false;
        }
    }
#endif
    return true;
}

void EshopOverrideService::removeTitleDir(const std::string& titleId) const {
    const std::string base = sdPath("atmosphere/contents/" + titleId);
    unlink((base + "/exefs.nsp").c_str());
    unlink((base + "/config.ini").c_str());
    rmdir(base.c_str());
}

EshopOverrideStatus EshopOverrideService::inspect() const {
    EshopOverrideStatus st;
    st.hosMajor = hosMajor_;
    st.targetTitleId = eshopTargetTitleIdForHosMajor(hosMajor_);
    const std::string altTitleId = eshopAlternateTitleIdForHosMajor(hosMajor_);

    const std::string bundledExefs =
        romfsPath(eshopBundledPathForHosMajor(hosMajor_));
    const std::string targetDir =
        sdPath("atmosphere/contents/" + st.targetTitleId);
    const std::string targetExefs = targetDir + "/exefs.nsp";
    const std::string targetCfg = targetDir + "/config.ini";
    const std::string altExefs =
        sdPath("atmosphere/contents/" + altTitleId + "/exefs.nsp");

    st.bundledAvailable = fileExists(bundledExefs);
    st.installed = fileExists(targetExefs);
    st.installedOnStaleTitleId = fileExists(altExefs);

    std::string cfgText;
    if (readFileAll(targetCfg, cfgText))
        st.configPresent = eshopConfigHasEscapeKey(cfgText);

    if (st.bundledAvailable && (st.installed || st.installedOnStaleTitleId)) {
        if (!st.installed || st.installedOnStaleTitleId || !st.configPresent) {
            st.updateAvailable = true;
        } else if (!filesHaveSameContent(bundledExefs, targetExefs)) {
            st.updateAvailable = true;
        }
    }
    return st;
}

bool EshopOverrideService::install(std::string& error) const {
    error.clear();
    const std::string bundledExefs =
        romfsPath(eshopBundledPathForHosMajor(hosMajor_));
    if (!fileExists(bundledExefs)) {
        error = "Bundled eShop loader binary not found in RomFS.";
        return false;
    }

    const std::string targetTitleId = eshopTargetTitleIdForHosMajor(hosMajor_);
    const std::string altTitleId = eshopAlternateTitleIdForHosMajor(hosMajor_);
    const std::string targetDir =
        sdPath("atmosphere/contents/" + targetTitleId);

    if (!copyFileIfChanged(bundledExefs, targetDir + "/exefs.nsp", error))
        return false;

    std::string existingCfg;
    if (!readFileAll(targetDir + "/config.ini", existingCfg) ||
        !eshopConfigHasEscapeKey(existingCfg)) {
        if (!writeFileAtomic(targetDir + "/config.ini", kEshopConfigContent,
                             std::strlen(kEshopConfigContent), error))
            return false;
    }

    // Clean up any stale override left from an older/newer firmware branch.
    removeTitleDir(altTitleId);
    commitSd();

    log_msg("[eshop_override] installed for %s (hos=%u)\n",
            targetTitleId.c_str(), hosMajor_);
    return true;
}

bool EshopOverrideService::uninstall(std::string& error) const {
    error.clear();
    removeTitleDir(kEshopTitleIdHos22);
    removeTitleDir(kEshopTitleIdLegacy);
    commitSd();
    log_msg("[eshop_override] uninstalled\n");
    return true;
}

} // namespace pipensx
