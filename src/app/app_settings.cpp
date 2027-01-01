#include "app_settings.hpp"
#include "curl_https.hpp"

#include "catalog_urls.hpp"
#include "download_manager.hpp"  // clampMaxActiveDownloads

#include <borealis/extern/nlohmann/json.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

extern "C" {
#include "../core/util.h"
}

namespace pipensx {
namespace {

using Json = nlohmann::json;

// Fill an empty PIN with a random 6-digit value. Returns true when a new PIN
// was written into `values` (caller should persist).
bool ensureWebPin(AppSettingsData& values) {
    if (!values.webServerPin.empty())
        return false;
    values.webServerPin = generateWebPin();
    return true;
}

const char* catalogFilterName(CatalogFilter value) {
    return value == CatalogFilter::Games ? "games" : "all";
}

const char* streamSelectionName(StreamSelection value) {
    return value == StreamSelection::PackagesOnly ? "packages_only" : "all_files";
}

const char* installLocationName(InstallLocation value) {
    return value == InstallLocation::SystemMemory ? "system_memory" : "sd_card";
}

const char* ncaVerificationName(NcaVerificationMode value) {
    switch (value) {
        case NcaVerificationMode::Off: return "off";
        case NcaVerificationMode::Warn: return "warn";
        case NcaVerificationMode::Block: return "block";
    }
    return "warn";
}

bool readString(const Json& root, const char* key, std::string& value,
                std::string& error) {
    if (!root.contains(key))
        return true;
    if (!root[key].is_string()) {
        error = std::string("Setting '") + key + "' must be a string.";
        return false;
    }
    value = root[key].get<std::string>();
    return true;
}

bool readBool(const Json& root, const char* key, bool& value,
              std::string& error) {
    if (!root.contains(key))
        return true;
    if (!root[key].is_boolean()) {
        error = std::string("Setting '") + key + "' must be true or false.";
        return false;
    }
    value = root[key].get<bool>();
    return true;
}

bool readUnsigned(const Json& root, const char* key, uint64_t& value,
                  std::string& error) {
    if (!root.contains(key))
        return true;
    if (!root[key].is_number_unsigned()) {
        error = std::string("Setting '") + key +
                "' must be an unsigned number.";
        return false;
    }
    value = root[key].get<uint64_t>();
    return true;
}

// Schema version written by this build. Bumped when a stored value has to be
// reinterpreted rather than merely added: parseSettings migrates anything
// older forward, so a bump is always paired with a rule below.
constexpr int kSettingsVersion = 6;

const char* themeName(AppTheme theme) {
    return appThemeName(theme);
}

void trimAsciiInPlace(std::string& s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
}

bool parseSettings(const std::string& text, AppSettingsData& values,
                   bool& needsRewrite, std::string& error) {
    needsRewrite = false;
    Json root = Json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Settings file is not valid JSON.";
        return false;
    }
    // No version key at all predates versioning, so it is a v1 file.
    int fileVersion = 1;
    if (root.contains("version")) {
        if (!root["version"].is_number_integer() || root["version"] < 1 ||
            root["version"] > kSettingsVersion) {
            error = "Settings file has an unsupported version.";
            return false;
        }
        fileVersion = root["version"].get<int>();
    }

    std::string catalog = catalogFilterName(values.catalogFilter);
    std::string selection = streamSelectionName(values.streamSelection);
    std::string install = installLocationName(values.installLocation);
    std::string ncaVerify = ncaVerificationName(values.ncaVerification);
    // v3 -> v4: older builds always blanked an idle panel during transfers.
    // Start with the new protection enabled indefinitely and the dark theme,
    // while retaining every existing provider/account and transfer setting.
    std::string theme = fileVersion < 4 ? "dark" : themeName(values.theme);
    uint64_t screenOnMinutes = fileVersion < 4 ? 0 : values.screenOnMinutes;
    uint64_t slowSkipHours = values.slowSkipHours;
    uint64_t lowBatteryPausePercent = values.lowBatteryPausePercent;
    if (fileVersion < 4) values.keepScreenOnDuringTransfers = true;
    if (!readString(root, "language", values.language, error) ||
        !readString(root, "catalog_filter", catalog, error) ||
        !readBool(root, "refresh_catalog_on_launch",
                  values.refreshCatalogOnLaunch, error) ||
        !readUnsigned(root, "last_catalog_refresh_ms",
                      values.lastCatalogRefreshMs, error) ||
        !readUnsigned(root, "last_catalog_refresh_wall_sec",
                      values.lastCatalogRefreshWallSec, error) ||
        !readUnsigned(root, "last_collections_refresh_wall_sec",
                      values.lastCollectionsRefreshWallSec, error) ||
        !readUnsigned(root, "last_metadata_refresh_ms",
                      values.lastMetadataRefreshMs, error) ||
        !readString(root, "stream_selection", selection, error) ||
        !readString(root, "install_location", install, error) ||
        !readString(root, "nca_verification", ncaVerify, error) ||
        !readBool(root, "show_completed_downloads",
                  values.showCompletedDownloads, error) ||
        !readBool(root, "blank_screen_during_transfers",
                  values.blankScreenDuringTransfers, error) ||
        !readBool(root, "sleep_after_downloads",
                  values.sleepAfterDownloads, error) ||
        !readBool(root, "completion_sound_enabled",
                  values.completionSoundEnabled, error) ||
        !readBool(root, "screen_saver_enabled",
                  values.screenSaverEnabled, error) ||
        !readBool(root, "keep_screen_on_during_transfers",
                  values.keepScreenOnDuringTransfers, error) ||
        !readUnsigned(root, "screen_on_minutes", screenOnMinutes, error) ||
        !readString(root, "theme", theme, error) ||
        !readString(root, "theme_accent", values.themeAccent, error) ||
        !readBool(root, "extended_telemetry", values.extendedTelemetry,
                  error) ||
        !readBool(root, "check_for_updates_on_launch",
                  values.checkForUpdatesOnLaunch, error) ||
        !readBool(root, "confirm_exit", values.confirmExit, error) ||
        !readBool(root, "warn_on_active_download",
                  values.warnOnActiveDownload, error) ||
        !readBool(root, "show_home_tab", values.showHomeTab, error) ||
        !readBool(root, "catalog_disclaimer_ack",
                  values.catalogDisclaimerAcknowledged, error) ||
        !readBool(root, "web_server_enabled", values.webServerEnabled,
                  error) ||
        !readString(root, "web_server_pin", values.webServerPin, error) ||
        !readBool(root, "torrenting_enabled", values.torrentingEnabled,
                  error) ||
        !readBool(root, "keep_uncached_debrid", values.keepUncachedDebrid, error) ||
        !readBool(root, "live_seeding_enabled", values.liveSeedingEnabled, error) ||
        !readBool(root, "prefer_mse", values.preferMse, error) ||
        !readUnsigned(root, "slow_skip_hours", slowSkipHours, error) ||
        !readUnsigned(root, "low_battery_pause_percent", lowBatteryPausePercent, error) ||
        !readBool(root, "seeding_notice_ack", values.seedingNoticeAcknowledged, error) ||
        !readString(root, "torbox_api_key", values.torboxApiKey, error) ||
        !readString(root, "realdebrid_api_key", values.realdebridApiKey,
                     error) ||
        !readString(root, "alldebrid_api_key", values.alldebridApiKey,
                     error) ||
        !readString(root, "debridlink_api_key", values.debridlinkApiKey,
                     error) ||
        !readString(root, "premiumize_api_key", values.premiumizeApiKey,
                     error) ||
        !readBool(root, "ultranx_enabled", values.ultraNxEnabled, error) ||
        !readBool(root, "catalog_ultranx_only", values.catalogUltraNxOnly, error) ||
        !readString(root, "ultranx_device_token", values.ultraNxDeviceToken,
                    error) ||
        !readString(root, "ultranx_device_sn", values.ultraNxDeviceSn, error) ||
        !readBool(root, "ultranx_legacy_migration_notice",
                  values.ultraNxLegacyMigrationNotice, error)) {
        return false;
    }
    trimAsciiInPlace(values.ultraNxDeviceToken);
    trimAsciiInPlace(values.ultraNxDeviceSn);

    // v5 -> v6: hard migration from legacy notUltraNX username/password/JWT
    // auth to third-party app pairing codes (DeviceID device_token).
    if (fileVersion < 6) {
        bool hasLegacyKey = false;
        bool hasLegacyValue = false;
        for (const char* key :
             {"ultranx_username", "ultranx_password", "ultranx_access_token"}) {
            if (!root.contains(key))
                continue;
            hasLegacyKey = true;
            if (root[key].is_string()) {
                std::string val = root[key].get<std::string>();
                trimAsciiInPlace(val);
                if (!val.empty())
                    hasLegacyValue = true;
            }
        }
        if (hasLegacyKey)
            needsRewrite = true;
        if (hasLegacyValue && !values.hasUltraNxAuth())
            values.ultraNxLegacyMigrationNotice = true;
    }
    std::string ultraNxPref;
    if (!readString(root, "ultranx_preference", ultraNxPref, error))
        return false;
    if (ultraNxPref == "ultranx")
        values.ultraNxPreference = UltraNxSourcePreference::PreferUltraNx;
    else if (ultraNxPref == "torrent")
        values.ultraNxPreference = UltraNxSourcePreference::PreferTorrent;
    else
        values.ultraNxPreference = UltraNxSourcePreference::Ask;

    // v4 -> v5: transfer blanking is now an explicit Downloads button.
    // Old idle durations must not silently opt users into that persistent mode.
    if (fileVersion < 5) {
        values.blankScreenDuringTransfers = false;
        values.sleepAfterDownloads = false;
    }
    if (!isSupportedScreenOnMinutes(screenOnMinutes)) {
        error = "Setting 'screen_on_minutes' must be 0, 15, 20, 30 or 60.";
        return false;
    }
    values.screenOnMinutes = static_cast<uint32_t>(screenOnMinutes);
    if (!isSupportedSlowSkipHours(slowSkipHours)) {
        error = "Setting 'slow_skip_hours' must be 0, 1, 2, 6, 12 or 24.";
        return false;
    }
    values.slowSkipHours = static_cast<uint32_t>(slowSkipHours);
    if (!isSupportedBatteryPausePercent(lowBatteryPausePercent)) {
        error = "Setting 'low_battery_pause_percent' must be 0, 10, 15 or 20.";
        return false;
    }
    values.lowBatteryPausePercent = static_cast<uint32_t>(lowBatteryPausePercent);
    if (theme == "system") values.theme = AppTheme::System;
    else if (theme == "dark") values.theme = AppTheme::Dark;
    else if (theme == "light") values.theme = AppTheme::Light;
    else if (theme == "liquid_glass_light") values.theme = AppTheme::LiquidGlassLight;
    else if (theme == "liquid_glass") values.theme = AppTheme::LiquidGlass;
    else if (theme == "terminal") values.theme = AppTheme::Terminal;
    else if (theme == "material_you") values.theme = AppTheme::MaterialYou;
    else if (theme == "terminal_light") values.theme = AppTheme::TerminalLight;
    else if (theme == "material_you_dark") values.theme = AppTheme::MaterialYouDark;
    else { error = "Unsupported application theme."; return false; }
    if (!isSupportedThemeAccent(values.themeAccent)) {
        error = "Unsupported theme accent.";
        return false;
    }
    uint64_t maxActive = values.maxActiveDownloads;
    if (!readUnsigned(root, "max_active_downloads", maxActive, error))
        return false;
    values.maxActiveDownloads = clampMaxActiveDownloads(maxActive);
    // v1 -> v2: concurrent downloads became opt-in. Nothing splits the link
    // between engines, so the count a v1 build wrote — its default 2 included
    // — is not a choice we can tell apart from one the user made. Everyone
    // lands back on the serial queue. The migration is idempotent and the
    // file is not rewritten here: the first update() from the UI stamps
    // kSettingsVersion, so a count the user raises afterwards sticks.
    if (fileVersion < 2)
        values.maxActiveDownloads = kMinActiveDownloads;
    if (!isValidWebPin(values.webServerPin))
        values.webServerPin.clear();
    // v3 keys: absent in an older file, so only read them when present and
    // otherwise leave the struct defaults in place.
    if (root.contains("torrserver_url")) {
        if (!readString(root, "torrserver_url", values.torrserverUrl, error))
            return false;
    }
    if (!readBool(root, "native_background_install",
                  values.nativeBackgroundInstall, error))
        return false;
    if (root.contains("debrid_provider")) {
        std::string provider = "torbox";
        if (!readString(root, "debrid_provider", provider, error))
            return false;
        // Unknown values land on TorBox so a typo cannot leave the app with
        // a kind that cannot fetch anything.
        values.debridProvider = provider == "torrserver"
            ? DebridProviderKind::TorrServer
            : provider == "realdebrid"
            ? DebridProviderKind::RealDebrid
            : provider == "alldebrid"
            ? DebridProviderKind::AllDebrid
            : provider == "debridlink"
            ? DebridProviderKind::DebridLink
            : provider == "premiumize"
            ? DebridProviderKind::Premiumize
            : provider == "ultranx"
            ? DebridProviderKind::UltraNx
            : DebridProviderKind::TorBox;
    }
    if (root.contains("first_run_completed")) {
        if (!readBool(root, "first_run_completed",
                      values.firstRunCompleted, error))
            return false;
    }
    if (root.contains("onboarding_version_seen")) {
        uint64_t onboardingVer = 0;
        if (!readUnsigned(root, "onboarding_version_seen", onboardingVer,
                          error))
            return false;
        values.onboardingVersionSeen = static_cast<uint32_t>(
            onboardingVer > 1000000ULL ? 1000000ULL : onboardingVer);
    }
    if (!readString(root, "proxy_url", values.proxyUrl, error))
        return false;
    if (!isValidProxyUrl(values.proxyUrl))
        values.proxyUrl.clear();
    if (!readString(root, "catalog_source_url", values.catalogSourceUrl,
                    error))
        return false;
    if (!isValidCatalogSourceUrl(values.catalogSourceUrl))
        values.catalogSourceUrl.clear();
    // v2 -> v3: debrid arrived and the struct default flipped torrenting off,
    // but a pre-v3 file was written by a build where torrenting was the only
    // way to download anything. Migrate it back on rather than silently
    // stopping an install that already works.
    if (fileVersion < 3)
        values.torrentingEnabled = true;

    // Exit warning dependency: no confirm -> no download warning.
    if (!values.confirmExit)
        values.warnOnActiveDownload = false;

    if (!isSupportedLanguage(values.language)) {
        error = "Setting 'language' has an unknown value.";
        return false;
    }
    if (catalog == "all")
        values.catalogFilter = CatalogFilter::All;
    else if (catalog == "games")
        values.catalogFilter = CatalogFilter::Games;
    else {
        error = "Setting 'catalog_filter' has an unknown value.";
        return false;
    }
    if (selection == "all_files")
        values.streamSelection = StreamSelection::AllFiles;
    else if (selection == "packages_only")
        values.streamSelection = StreamSelection::PackagesOnly;
    else {
        error = "Setting 'stream_selection' has an unknown value.";
        return false;
    }
    if (install == "sd_card")
        values.installLocation = InstallLocation::SdCard;
    else if (install == "system_memory")
        values.installLocation = InstallLocation::SystemMemory;
    else {
        error = "Setting 'install_location' has an unknown value.";
        return false;
    }
    if (ncaVerify == "off")
        values.ncaVerification = NcaVerificationMode::Off;
    else if (ncaVerify == "warn")
        values.ncaVerification = NcaVerificationMode::Warn;
    else if (ncaVerify == "block")
        values.ncaVerification = NcaVerificationMode::Block;
    else {
        error = "Setting 'nca_verification' has an unknown value.";
        return false;
    }
    return true;
}

std::string serializeSettings(const AppSettingsData& values) {
    Json root;
    root["version"] = kSettingsVersion;
    root["language"] = values.language;
    root["catalog_filter"] = catalogFilterName(values.catalogFilter);
    root["refresh_catalog_on_launch"] = values.refreshCatalogOnLaunch;
    root["last_catalog_refresh_ms"] = values.lastCatalogRefreshMs;
    root["last_catalog_refresh_wall_sec"] = values.lastCatalogRefreshWallSec;
    root["last_collections_refresh_wall_sec"] = values.lastCollectionsRefreshWallSec;
    root["last_metadata_refresh_ms"] = values.lastMetadataRefreshMs;
    root["stream_selection"] = streamSelectionName(values.streamSelection);
    root["install_location"] = installLocationName(values.installLocation);
    root["nca_verification"] = ncaVerificationName(values.ncaVerification);
    root["show_completed_downloads"] = values.showCompletedDownloads;
    root["blank_screen_during_transfers"] = values.blankScreenDuringTransfers;
    root["sleep_after_downloads"] = values.sleepAfterDownloads;
    root["completion_sound_enabled"] = values.completionSoundEnabled;
    root["screen_saver_enabled"] = values.screenSaverEnabled;
    root["keep_screen_on_during_transfers"] = values.keepScreenOnDuringTransfers;
    root["screen_on_minutes"] = values.screenOnMinutes;
    root["theme"] = themeName(values.theme);
    root["theme_accent"] = values.themeAccent;
    root["extended_telemetry"] = values.extendedTelemetry;
    root["check_for_updates_on_launch"] = values.checkForUpdatesOnLaunch;
    root["confirm_exit"] = values.confirmExit;
    root["warn_on_active_download"] = values.warnOnActiveDownload;
    root["show_home_tab"] = values.showHomeTab;
    root["catalog_disclaimer_ack"] = values.catalogDisclaimerAcknowledged;
    root["web_server_enabled"] = values.webServerEnabled;
    root["web_server_pin"] = values.webServerPin;
    root["max_active_downloads"] = values.maxActiveDownloads;
    root["torrenting_enabled"] = values.torrentingEnabled;
    root["keep_uncached_debrid"] = values.keepUncachedDebrid;
    root["live_seeding_enabled"] = values.liveSeedingEnabled;
    root["prefer_mse"] = values.preferMse;
    root["slow_skip_hours"] = values.slowSkipHours;
    root["low_battery_pause_percent"] = values.lowBatteryPausePercent;
    root["seeding_notice_ack"] = values.seedingNoticeAcknowledged;
    root["torbox_api_key"] = values.torboxApiKey;
    root["torrserver_url"] = values.torrserverUrl;
    root["native_background_install"] = values.nativeBackgroundInstall;
    root["realdebrid_api_key"] = values.realdebridApiKey;
    root["alldebrid_api_key"] = values.alldebridApiKey;
    root["debridlink_api_key"] = values.debridlinkApiKey;
    root["premiumize_api_key"] = values.premiumizeApiKey;
    root["ultranx_enabled"] = values.ultraNxEnabled;
    root["catalog_ultranx_only"] = values.catalogUltraNxOnly;
    root["ultranx_preference"] =
        values.ultraNxPreference == UltraNxSourcePreference::PreferUltraNx
            ? "ultranx"
            : values.ultraNxPreference == UltraNxSourcePreference::PreferTorrent
                  ? "torrent"
                  : "ask";
    root["ultranx_device_token"] = values.ultraNxDeviceToken;
    root["ultranx_device_sn"] = values.ultraNxDeviceSn;
    root["ultranx_legacy_migration_notice"] = values.ultraNxLegacyMigrationNotice;
    root["debrid_provider"] =
        values.debridProvider == DebridProviderKind::TorrServer
            ? "torrserver"
            : values.debridProvider == DebridProviderKind::RealDebrid
            ? "realdebrid"
            : values.debridProvider == DebridProviderKind::AllDebrid
            ? "alldebrid"
            : values.debridProvider == DebridProviderKind::DebridLink
            ? "debridlink"
            : values.debridProvider == DebridProviderKind::Premiumize
            ? "premiumize"
            : values.debridProvider == DebridProviderKind::UltraNx
            ? "ultranx"
            : "torbox";
    root["first_run_completed"] = values.firstRunCompleted;
    root["onboarding_version_seen"] = values.onboardingVersionSeen;
    root["proxy_url"] = values.proxyUrl;
    root["catalog_source_url"] = values.catalogSourceUrl;
    return root.dump(2) + "\n";
}

} // namespace

bool isSupportedLanguage(const std::string& value) {
    for (const char* supported : kLanguageValues) {
        if (value == supported)
            return true;
    }
    return false;
}

bool isValidWebPin(const std::string& value) {
    if (value.empty())
        return true;
    if (value.size() < 4 || value.size() > 8)
        return false;
    for (char c : value) {
        if (c < '0' || c > '9')
            return false;
    }
    return true;
}

std::string generateWebPin() {
    uint8_t bytes[4];
    rand_bytes(bytes, sizeof(bytes));
    uint32_t value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
                     ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    value %= 1000000u;
    char pin[7];
    std::snprintf(pin, sizeof(pin), "%06u", value);
    return pin;
}

bool isValidCatalogSourceUrl(const std::string& value) {
    if (value.empty())
        return true;
    if (value.size() > 512)
        return false;
    if (value.compare(0, 8, "https://") != 0)
        return false;
    if (value.find('@') != std::string::npos)
        return false;
    const size_t path = value.find('/', 8);
    if (path == std::string::npos || path + 1 >= value.size())
        return false;
    return true;
}

std::string effectiveCatalogSourceUrl(const std::string& custom,
                                      const std::string& language,
                                      const std::string& appLocale) {
    if (custom == kCatalogGitLabBaseUrl || custom == kCatalogGitVerseBaseUrl) {
        const std::string localized = catalogSourceUrlForLanguage(
            language.empty() || language == "auto" ? appLocale : language);
        return custom + langegenCatalogFile(localized);
    }
    if (!custom.empty())
        return custom;
    return catalogSourceUrlForLanguage(
        language.empty() || language == "auto" ? appLocale : language);
}

bool isValidProxyUrl(const std::string& value) {
    if (value.empty())
        return true;
    static const char* kSchemes[] = {"http://", "https://", "socks4://",
                                     "socks5://", "socks5h://"};
    const char* rest = nullptr;
    for (const char* scheme : kSchemes) {
        size_t length = std::strlen(scheme);
        if (value.size() > length && value.compare(0, length, scheme) == 0) {
            rest = value.c_str() + length;
            break;
        }
    }
    if (!rest)
        return false;
    // host[:port] and nothing else — no path, no credentials, no spaces. The
    // string ends up in an environment variable, so keep it boring.
    std::string authority(rest);
    if (authority.find_first_of("/ \t@?#") != std::string::npos)
        return false;
    size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        std::string port = authority.substr(colon + 1);
        if (port.empty() || port.size() > 5)
            return false;
        for (char c : port)
            if (c < '0' || c > '9')
                return false;
        if (std::stoi(port) == 0 || std::stoi(port) > 65535)
            return false;
        authority.resize(colon);
    }
    return !authority.empty();
}

void applyProxySetting(const std::string& proxyUrl) {
    curlSetProxy(proxyUrl);
}

std::string currentProxySetting() {
    return curlGetProxy();
}

bool AppSettingsData::operator==(const AppSettingsData& other) const {
    return language == other.language &&
           theme == other.theme &&
           themeAccent == other.themeAccent &&
           catalogFilter == other.catalogFilter &&
           catalogSourceUrl == other.catalogSourceUrl &&
           refreshCatalogOnLaunch == other.refreshCatalogOnLaunch &&
           lastCatalogRefreshMs == other.lastCatalogRefreshMs &&
           lastCatalogRefreshWallSec == other.lastCatalogRefreshWallSec &&
           lastCollectionsRefreshWallSec == other.lastCollectionsRefreshWallSec &&
           lastMetadataRefreshMs == other.lastMetadataRefreshMs &&
           streamSelection == other.streamSelection &&
           installLocation == other.installLocation &&
           ncaVerification == other.ncaVerification &&
           showCompletedDownloads == other.showCompletedDownloads &&
           blankScreenDuringTransfers == other.blankScreenDuringTransfers &&
           sleepAfterDownloads == other.sleepAfterDownloads &&
           completionSoundEnabled == other.completionSoundEnabled &&
           lowBatteryPausePercent == other.lowBatteryPausePercent &&
           screenSaverEnabled == other.screenSaverEnabled &&
           keepScreenOnDuringTransfers == other.keepScreenOnDuringTransfers &&
           screenOnMinutes == other.screenOnMinutes &&
           extendedTelemetry == other.extendedTelemetry &&
           checkForUpdatesOnLaunch == other.checkForUpdatesOnLaunch &&
           confirmExit == other.confirmExit &&
           warnOnActiveDownload == other.warnOnActiveDownload &&
           showHomeTab == other.showHomeTab &&
           catalogDisclaimerAcknowledged ==
               other.catalogDisclaimerAcknowledged &&
           webServerEnabled == other.webServerEnabled &&
           webServerPin == other.webServerPin &&
           maxActiveDownloads == other.maxActiveDownloads &&
           torrentingEnabled == other.torrentingEnabled &&
           liveSeedingEnabled == other.liveSeedingEnabled &&
           preferMse == other.preferMse &&
           slowSkipHours == other.slowSkipHours &&
           seedingNoticeAcknowledged == other.seedingNoticeAcknowledged &&
           torboxApiKey == other.torboxApiKey &&
           torrserverUrl == other.torrserverUrl &&
           nativeBackgroundInstall == other.nativeBackgroundInstall &&
           realdebridApiKey == other.realdebridApiKey &&
           alldebridApiKey == other.alldebridApiKey &&
           debridlinkApiKey == other.debridlinkApiKey &&
           premiumizeApiKey == other.premiumizeApiKey &&
           debridProvider == other.debridProvider &&
           keepUncachedDebrid == other.keepUncachedDebrid &&
           ultraNxEnabled == other.ultraNxEnabled &&
           catalogUltraNxOnly == other.catalogUltraNxOnly &&
           ultraNxPreference == other.ultraNxPreference &&
           ultraNxDeviceToken == other.ultraNxDeviceToken &&
           ultraNxDeviceSn == other.ultraNxDeviceSn &&
           ultraNxLegacyMigrationNotice == other.ultraNxLegacyMigrationNotice &&
           firstRunCompleted == other.firstRunCompleted &&
           onboardingVersionSeen == other.onboardingVersionSeen &&
           proxyUrl == other.proxyUrl;
}

bool dailyRefreshDue(uint64_t nowMs, uint64_t lastRefreshMs) {
    constexpr uint64_t kDayMs = 24ULL * 60ULL * 60ULL * 1000ULL;
    return lastRefreshMs == 0 || nowMs < lastRefreshMs ||
           nowMs - lastRefreshMs >= kDayMs;
}

bool isLocalToday(int64_t epochSec) {
    if (epochSec <= 0)
        return false;
    const time_t now = time(nullptr);
    const time_t then = static_cast<time_t>(epochSec);
    std::tm nowTm {};
    std::tm thenTm {};
    bool localOk = false;
#if defined(_WIN32)
    localOk = localtime_s(&nowTm, &now) == 0 &&
              localtime_s(&thenTm, &then) == 0;
#else
    localOk = localtime_r(&now, &nowTm) && localtime_r(&then, &thenTm);
#endif
    if (localOk)
        return nowTm.tm_year == thenTm.tm_year &&
               nowTm.tm_yday == thenTm.tm_yday;
    // newlib on the Switch can lack TZ; UTC day still answers "today".
    constexpr time_t kDay = 86400;
    return (now / kDay) == (then / kDay);
}

AppSettings::AppSettings(std::string path, std::string legacyTelemetryPath)
    : path_(std::move(path)),
      legacyTelemetryPath_(std::move(legacyTelemetryPath)) {}

bool AppSettings::load(std::string& error) {
    {
        std::lock_guard<std::mutex> lock(valuesMutex_);
        values_ = AppSettingsData{};
    }
    error.clear();

    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        if (errno != ENOENT) {
            error = std::string("Unable to open settings: ") +
                    std::strerror(errno);
            return false;
        }
        if (!legacyTelemetryPath_.empty() &&
            access(legacyTelemetryPath_.c_str(), F_OK) == 0) {
            AppSettingsData migrated;
            migrated.extendedTelemetry = true;
            ensureWebPin(migrated);
            if (!write(migrated, error))
                return false;
            {
                std::lock_guard<std::mutex> lock(valuesMutex_);
                values_ = migrated;
            }
            unlink(legacyTelemetryPath_.c_str());
        } else {
            AppSettingsData fresh;
            ensureWebPin(fresh);
            if (!write(fresh, error))
                return false;
            {
                std::lock_guard<std::mutex> lock(valuesMutex_);
                values_ = fresh;
            }
        }
        ++generation_;
        return true;
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        error = "Unable to read settings file.";
        return false;
    }
    AppSettingsData parsed;
    bool needsRewrite = false;
    if (!parseSettings(buffer.str(), parsed, needsRewrite, error))
        return false;
    if (ensureWebPin(parsed) || needsRewrite) {
        // Persist the generated PIN or migrated v6 settings when possible,
        // erasing legacy plaintext credentials from SD on first load.
        std::string writeError;
        if (!write(parsed, writeError)) {
            diagnostic_error("settings", "migrate_or_pin", "error=%s",
                             writeError.c_str());
        }
    }
    {
        std::lock_guard<std::mutex> lock(valuesMutex_);
        values_ = parsed;
    }
    ++generation_;
    return true;
}

bool AppSettings::write(const AppSettingsData& values,
                        std::string& error) const {
    std::string temporary = path_ + ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            error = "Unable to create settings file.";
            return false;
        }
        output << serializeSettings(values);
        output.flush();
        if (!output.good()) {
            unlink(temporary.c_str());
            error = "Unable to write settings file.";
            return false;
        }
    }
    if (rename(temporary.c_str(), path_.c_str()) == 0)
        return true;

    int renameError = errno;
    if ((unlink(path_.c_str()) == 0 || errno == ENOENT) &&
        rename(temporary.c_str(), path_.c_str()) == 0) {
        return true;
    }
    int finalError = errno;
    unlink(temporary.c_str());
    error = std::string("Unable to replace settings file: ") +
            std::strerror(finalError ? finalError : renameError);
    return false;
}

bool AppSettings::update(const AppSettingsData& values, std::string& error) {
    AppSettingsData next = values;
    if (!isSupportedThemeAccent(next.themeAccent)) {
        error = "Unsupported theme accent.";
        return false;
    }
    if (!isSupportedScreenOnMinutes(next.screenOnMinutes)) {
        error = "Screen-on duration must be 0, 15, 20, 30 or 60 minutes.";
        return false;
    }
    if (std::string(appThemeName(next.theme)) == "invalid") {
        error = "Unsupported application theme.";
        return false;
    }
    if (!isValidWebPin(next.webServerPin)) {
        error = "Web companion PIN must be 4-8 digits.";
        return false;
    }
    ensureWebPin(next);
    if (!write(next, error))
        return false;
    {
        std::lock_guard<std::mutex> lock(valuesMutex_);
        values_ = next;
    }
    ++generation_;
    return true;
}

bool AppSettings::reset(std::string& error) {
    return update(AppSettingsData{}, error);
}

} // namespace pipensx
