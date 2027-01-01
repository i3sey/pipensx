#pragma once

#include "debrid_provider.hpp"

#include <cctype>
#include <cstdint>
#include <mutex>
#include <string>

namespace pipensx {

enum class CatalogFilter {
    All,
    Games,
};

enum class StreamSelection {
    AllFiles,
    PackagesOnly,
};

// Where stream installs commit content (PERF_PLAN 7.4). SystemMemory targets
// eMMC/NAND, whose write path is typically faster than SD.
enum class InstallLocation {
    SdCard,
    SystemMemory,
};

// Optional NCA header signature & content-ID verification (#129).
enum class NcaVerificationMode : uint8_t {
    Off = 0,
    Warn = 1,
    Block = 2,
};

enum class AppTheme { System, Dark, Light, LiquidGlass, Terminal, MaterialYou,
                      TerminalLight, MaterialYouDark, LiquidGlassLight };

inline bool isGlassTheme(AppTheme theme) {
    return theme == AppTheme::LiquidGlass || theme == AppTheme::LiquidGlassLight;
}

inline bool isTerminalTheme(AppTheme theme) {
    return theme == AppTheme::Terminal || theme == AppTheme::TerminalLight;
}

inline bool isMaterialTheme(AppTheme theme) {
    return theme == AppTheme::MaterialYou || theme == AppTheme::MaterialYouDark;
}

inline bool isSupportedThemeAccent(const std::string& accent) {
    return accent == "default" || accent == "green" || accent == "blue" ||
           accent == "purple" || accent == "amber" || accent == "rose";
}

inline const char* appThemeName(AppTheme theme) {
    switch (theme) {
        case AppTheme::System: return "system";
        case AppTheme::Dark: return "dark";
        case AppTheme::Light: return "light";
        case AppTheme::LiquidGlass: return "liquid_glass";
        case AppTheme::LiquidGlassLight: return "liquid_glass_light";
        case AppTheme::Terminal: return "terminal";
        case AppTheme::MaterialYou: return "material_you";
        case AppTheme::TerminalLight: return "terminal_light";
        case AppTheme::MaterialYouDark: return "material_you_dark";
    }
    return "invalid";
}

inline constexpr uint32_t kScreenOnMinutes[] = {0, 15, 20, 30, 60};

inline bool isSupportedScreenOnMinutes(uint64_t minutes) {
    for (uint32_t supported : kScreenOnMinutes)
        if (supported == minutes) return true;
    return false;
}

inline constexpr uint32_t kSlowSkipHours[] = {0, 1, 2, 6, 12, 24};

inline bool isSupportedSlowSkipHours(uint64_t hours) {
    for (uint32_t supported : kSlowSkipHours)
        if (supported == hours) return true;
    return false;
}

inline constexpr uint32_t kBatteryPausePercents[] = {0, 10, 15, 20};

inline bool isSupportedBatteryPausePercent(uint64_t percent) {
    for (uint32_t supported : kBatteryPausePercents)
        if (supported == percent) return true;
    return false;
}

enum class UltraNxSourcePreference : uint8_t {
    Ask = 0,
    PreferUltraNx = 1,
    PreferTorrent = 2,
};

struct AppSettingsData {
    // UI language: "auto" follows the console's system language, otherwise a
    // borealis locale directory name. Read before Application::init() to set
    // Platform::APP_LOCALE_DEFAULT; borealis loads translations once, so a
    // change only takes effect on the next launch.
    std::string language = "auto";
    AppTheme theme = AppTheme::Dark;
    std::string themeAccent = "default";
    CatalogFilter catalogFilter = CatalogFilter::Games;
    // HTTPS catalog URL, or a built-in mirror base to follow the UI language.
    // Empty selects GitHub. Validated at parse time; a hand-edited
    // settings.json cannot smuggle a non-HTTPS or credential-bearing URL.
    std::string catalogSourceUrl;
    bool refreshCatalogOnLaunch = false;
    uint64_t lastCatalogRefreshMs = 0;
    // Wall-clock seconds of the last successful catalogue download. 0 = never
    // refreshed on this console (a bundled dump does not count). Used by the
    // freshness badge and the "not today" auto-refresh — distinct from
    // lastCatalogRefreshMs, which is monotonic now_ms() for the daily gate.
    uint64_t lastCatalogRefreshWallSec = 0;
    uint64_t lastCollectionsRefreshWallSec = 0;
    uint64_t lastMetadataRefreshMs = 0;
    StreamSelection streamSelection = StreamSelection::AllFiles;
    InstallLocation installLocation = InstallLocation::SdCard;
    NcaVerificationMode ncaVerification = NcaVerificationMode::Warn;
    bool showCompletedDownloads = true;
    // Normal idle saver after five minutes; active transfers use the separate
    // blankScreenDuringTransfers selection even when this saver is disabled.
    bool screenSaverEnabled = true;
    bool blankScreenDuringTransfers = false;
    bool sleepAfterDownloads = false;
    bool completionSoundEnabled = false;
    uint32_t lowBatteryPausePercent = 0;
    // Legacy display fields retained for settings compatibility. Transfers
    // now use blankScreenDuringTransfers instead of these idle durations.
    bool keepScreenOnDuringTransfers = true;
    uint32_t screenOnMinutes = 0;
    bool extendedTelemetry = false;
    bool checkForUpdatesOnLaunch = true;
    bool confirmExit = true;
    bool warnOnActiveDownload = true;
    // Home tab is experimental; off until the user turns it on. Additive
    // key — older files keep this default.
    bool showHomeTab = false;
    // First-run disclaimer: catalog lists third-party releases. Shown once.
    bool catalogDisclaimerAcknowledged = false;
    // Web companion LAN server (plain HTTP, port 8080). The PIN gates
    // mutating endpoints (fail-closed when empty). A missing or invalid PIN
    // is replaced with a random 6-digit value on load/update so a fresh
    // install is never open on the LAN. Digits only, 4-8 long when set by
    // the user (enforced at parse time so a hand-edited settings.json
    // cannot smuggle odd values).
    bool webServerEnabled = true;
    std::string webServerPin;
    // How many torrents download at once. The default 1 is the serial
    // queue: nothing shares the link, so a single transfer runs at the speed
    // the swarm can actually give it. Raising it splits bandwidth, RAM budget
    // and SD throughput between tasks — opt-in, not something a stock install
    // does behind the user's back. Hand-edited values are clamped to the
    // supported range at parse time.
    uint32_t maxActiveDownloads = 1;
    // Debrid: transfers are fetched over HTTP(S) from a server instead of from
    // peers — TorBox / Real-Debrid / AllDebrid hosted, or a TorrServer the
    // user runs on their own LAN.
    // A fresh install starts debrid-first, so torrenting is off until the user
    // opts in; settings files older than v3 predate the switch and are
    // migrated to true so an upgrade does not silently stop them. The key and
    // the address are stored in the clear, like webServerPin — the SD card
    // offers nothing better to hide them behind.
    bool torrentingEnabled = false;
    bool liveSeedingEnabled = true;
    bool preferMse = true;
    uint32_t slowSkipHours = 0;
    bool seedingNoticeAcknowledged = false;
    std::string torboxApiKey;
    // Base URL of the TorrServer instance, e.g. "http://192.168.1.10:8090".
    std::string torrserverUrl;
    // Hand off TorrServer installs/updates to the local native sysmodule (nim)
    // so downloads continue natively on HOME after minimizing/closing pipensx.
    bool nativeBackgroundInstall = false;
    std::string realdebridApiKey;
    std::string alldebridApiKey;
    std::string debridlinkApiKey;
    std::string premiumizeApiKey;
    DebridProviderKind debridProvider = DebridProviderKind::TorBox;
    bool keepUncachedDebrid = false;
    // Opt-in direct HTTP game source (api.ultranx.ru). Disabled by default so
    // users without an account make zero requests and see no extra UI badges.
    bool ultraNxEnabled = false;
    bool catalogUltraNxOnly = false;
    UltraNxSourcePreference ultraNxPreference = UltraNxSourcePreference::Ask;
    std::string ultraNxDeviceToken;
    std::string ultraNxDeviceSn;
    bool ultraNxLegacyMigrationNotice = false;

    bool hasUltraNxAuth() const {
        for (unsigned char c : ultraNxDeviceToken) {
            if (!std::isspace(c))
                return true;
        }
        return false;
    }
    bool firstRunCompleted = false;
    // Onboarding/What's New version last dismissed by the user. 0 = never seen.
    // Bumped to 2 for the pipensx 2.0 guided intro screen so every user sees
    // it once after upgrading.
    uint32_t onboardingVersionSeen = 0;
    // Outbound proxy for HTTPS calls the app makes (catalog, artwork,
    // updates, hosted debrid). Empty = direct. Peer traffic does NOT go
    // through it: the torrent engine speaks raw TCP/uTP, not curl. Applied
    // via ALL_PROXY, so plain-HTTP LAN TorrServer requests would also be
    // proxied — leave this empty when using a LAN TorrServer, or point at a
    // proxy that can reach that host. Validated at parse time so a
    // hand-edited settings.json cannot smuggle an odd scheme.
    std::string proxyUrl;

    bool operator==(const AppSettingsData& other) const;
    bool operator!=(const AppSettingsData& other) const {
        return !(*this == other);
    }
};

// Supported values for AppSettingsData::language, in the order the Settings
// selector lists them. Anything else is rejected at parse time, so a hand-edited
// settings.json cannot leave the app pointing at a locale we do not ship.
inline constexpr const char* kLanguageValues[] = {
    "auto", "en-US", "ru", "pt-BR", "fr", "es", "zh-CN", "it", "ko"};

bool isSupportedLanguage(const std::string& value);

// True for a valid web PIN: empty (caller will auto-generate) or 4-8 ASCII digits.
bool isValidWebPin(const std::string& value);

// Random 6-digit numeric PIN for the LAN companion.
std::string generateWebPin();

// Empty (direct) or scheme://host[:port] with scheme one of http, https,
// socks4, socks5, socks5h. curl accepts far more than that; this is the
// subset worth supporting on a console, and rejecting the rest early beats
// every request failing with a curl error nobody can read.
bool isValidProxyUrl(const std::string& value);

// Empty (Langegen switch-games catalog) or https:// with a non-empty
// host and path, no userinfo, max 512 chars — same rules enforced at parse
// and in the UI.
bool isValidCatalogSourceUrl(const std::string& value);

// Custom URL, a localized built-in mirror base, or the default GitHub catalog.
std::string effectiveCatalogSourceUrl(const std::string& custom,
                                      const std::string& language = "auto",
                                      const std::string& appLocale = "en-US");

// Stores the active proxy URL in a mutex-protected helper applied per curl
// handle via CURLOPT_PROXY/CURLOPT_NOPROXY (empty clears it). Avoids runtime
// setenv()/unsetenv(), which is UB while background curl threads run.
void applyProxySetting(const std::string& proxyUrl);
std::string currentProxySetting();

// The supported range for AppSettingsData::maxActiveDownloads lives in
// download_manager.hpp: it is the engine's limit, and settings only validate
// against it. Include that header where you need clampMaxActiveDownloads.

bool dailyRefreshDue(uint64_t nowMs, uint64_t lastRefreshMs);

// True when `epochSec` falls on the local calendar day of `time(nullptr)`.
// epochSec <= 0 is never "today" (unknown / never refreshed).
bool isLocalToday(int64_t epochSec);

class AppSettings {
public:
    explicit AppSettings(std::string path,
                         std::string legacyTelemetryPath = {});

    bool load(std::string& error);
    bool update(const AppSettingsData& values, std::string& error);
    bool reset(std::string& error);

    const AppSettingsData& get() const { return values_; }
    AppSettingsData snapshot() const {
        std::lock_guard<std::mutex> lock(valuesMutex_);
        return values_;
    }
    uint64_t generation() const { return generation_; }
    const std::string& path() const { return path_; }

private:
    bool write(const AppSettingsData& values, std::string& error) const;

    std::string path_;
    std::string legacyTelemetryPath_;
    mutable std::mutex valuesMutex_;
    AppSettingsData values_;
    uint64_t generation_ = 0;
};

} // namespace pipensx
