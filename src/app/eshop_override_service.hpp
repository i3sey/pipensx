#pragma once

#include <cstdint>
#include <string>

namespace pipensx {

inline constexpr const char* kEshopTitleIdHos22 = "0100000000001042";
inline constexpr const char* kEshopTitleIdLegacy = "010000000000100B";
inline constexpr const char* kEshopModeArg = "--eshop-mode";

struct EshopOverrideStatus {
    bool bundledAvailable = false;
    bool installed = false;
    bool installedOnStaleTitleId = false;
    bool configPresent = false;
    bool updateAvailable = false;
    std::string targetTitleId;
    uint32_t hosMajor = 0;

    bool fullyInstalled() const {
        return installed && configPresent && !installedOnStaleTitleId;
    }
};

// Pure helpers (unit-tested on PC).
std::string eshopTargetTitleIdForHosMajor(uint32_t hosMajor);
std::string eshopAlternateTitleIdForHosMajor(uint32_t hosMajor);
std::string eshopBundledPathForHosMajor(uint32_t hosMajor);
bool eshopConfigHasEscapeKey(const std::string& iniContent);
bool parseEshopModeFlag(int argc, const char* const* argv);

class EshopOverrideService {
public:
    explicit EshopOverrideService(std::string sdRoot = "sdmc:",
                                  std::string romfsRoot = "romfs:",
                                  uint32_t hosMajorOverride = 0);

    EshopOverrideStatus inspect() const;
    bool install(std::string& error) const;
    bool uninstall(std::string& error) const;

private:
    std::string sdPath(const std::string& rel) const;
    std::string romfsPath(const std::string& rel) const;
    bool commitSd() const;
    void removeTitleDir(const std::string& titleId) const;

    std::string sdRoot_;
    std::string romfsRoot_;
    uint32_t hosMajor_;
};

} // namespace pipensx
