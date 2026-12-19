#include "companion_settings.hpp"

#include <borealis/extern/nlohmann/json.hpp>

#include <string>
#include <unordered_set>

namespace pipensx {
namespace {

using Json = nlohmann::json;

const std::unordered_set<std::string> kAllowedKeys = {
    "maxActiveDownloads", "streamSelection",   "installLocation",
    "ncaVerification",
    "debridProvider",     "torboxApiKey",      "realdebridApiKey",
    "alldebridApiKey",    "debridlinkApiKey",  "premiumizeApiKey",
    "torrserverUrl",      "proxyUrl",
    "ultraNxEnabled",     "ultraNxUsername",   "ultraNxPassword",
    "catalogSourceUrl",
    "catalogFilter",      "refreshCatalogOnLaunch",
    "extendedTelemetry",
    "language",
    "torrentingEnabled", "liveSeedingEnabled", "keepUncachedDebrid",
    "showCompletedDownloads", "blankScreenDuringTransfers", "sleepAfterDownloads",
    "screenSaverEnabled", "confirmExit", "warnOnActiveDownload", "theme", "themeAccent",
};

const char* streamSelectionJson(StreamSelection value) {
    return value == StreamSelection::PackagesOnly ? "packagesOnly" : "allFiles";
}

const char* installLocationJson(InstallLocation value) {
    return value == InstallLocation::SystemMemory ? "systemMemory" : "sdCard";
}

const char* ncaVerificationJson(NcaVerificationMode value) {
    switch (value) {
        case NcaVerificationMode::Off: return "off";
        case NcaVerificationMode::Warn: return "warn";
        case NcaVerificationMode::Block: return "block";
    }
    return "warn";
}

const char* catalogFilterJson(CatalogFilter value) {
    return value == CatalogFilter::Games ? "games" : "all";
}

}  // namespace

const char* debridProviderJson(DebridProviderKind value) {
    switch (value) {
        case DebridProviderKind::TorrServer:
            return "torrserver";
        case DebridProviderKind::RealDebrid:
            return "realdebrid";
        case DebridProviderKind::AllDebrid:
            return "alldebrid";
        case DebridProviderKind::DebridLink:
            return "debridlink";
        case DebridProviderKind::Premiumize:
            return "premiumize";
        case DebridProviderKind::UltraNx:
            return "ultranx";
        case DebridProviderKind::TorBox:
            return "torbox";
    }
    return "torbox";
}

std::string companionSettingsJson(const AppSettingsData& values) {
    Json j;
    j["language"] = values.language;
    j["theme"] = values.theme == AppTheme::System ? "auto" : appThemeName(values.theme);
    j["themeAccent"] = values.themeAccent;
    j["torrentingEnabled"] = values.torrentingEnabled;
    j["liveSeedingEnabled"] = values.liveSeedingEnabled;
    j["keepUncachedDebrid"] = values.keepUncachedDebrid;
    j["showCompletedDownloads"] = values.showCompletedDownloads;
    j["blankScreenDuringTransfers"] = values.blankScreenDuringTransfers;
    j["sleepAfterDownloads"] = values.sleepAfterDownloads;
    j["screenSaverEnabled"] = values.screenSaverEnabled;
    j["confirmExit"] = values.confirmExit;
    j["warnOnActiveDownload"] = values.warnOnActiveDownload;
    j["maxActiveDownloads"] = values.maxActiveDownloads;
    j["streamSelection"] = streamSelectionJson(values.streamSelection);
    j["installLocation"] = installLocationJson(values.installLocation);
    j["ncaVerification"] = ncaVerificationJson(values.ncaVerification);
    j["debridProvider"] = debridProviderJson(values.debridProvider);
    j["torboxConfigured"] = !values.torboxApiKey.empty();
    j["realdebridConfigured"] = !values.realdebridApiKey.empty();
    j["alldebridConfigured"] = !values.alldebridApiKey.empty();
    j["debridlinkConfigured"] = !values.debridlinkApiKey.empty();
    j["premiumizeConfigured"] = !values.premiumizeApiKey.empty();
    j["ultraNxEnabled"] = values.ultraNxEnabled;
    j["ultraNxUsername"] = values.ultraNxUsername;
    j["ultraNxConfigured"] = !values.ultraNxPassword.empty() ||
                             !values.ultraNxAccessToken.empty();
    j["torrserverUrl"] = values.torrserverUrl;
    j["proxyUrl"] = values.proxyUrl;
    j["catalogSourceUrl"] = values.catalogSourceUrl;
    j["catalogFilter"] = catalogFilterJson(values.catalogFilter);
    j["refreshCatalogOnLaunch"] = values.refreshCatalogOnLaunch;
    j["extendedTelemetry"] = values.extendedTelemetry;
    return j.dump();
}

bool applyCompanionSettingsPatch(AppSettingsData& values,
                                 const std::string& jsonBody,
                                 std::string& error) {
    Json root = Json::parse(jsonBody, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "invalid JSON body";
        return false;
    }
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!kAllowedKeys.count(it.key())) {
            error = "unknown setting '" + it.key() + "'";
            return false;
        }
    }

    const std::pair<const char*, bool*> flags[] = {
        {"torrentingEnabled", &values.torrentingEnabled},
        {"liveSeedingEnabled", &values.liveSeedingEnabled},
        {"keepUncachedDebrid", &values.keepUncachedDebrid},
        {"ultraNxEnabled", &values.ultraNxEnabled},
        {"showCompletedDownloads", &values.showCompletedDownloads},
        {"blankScreenDuringTransfers", &values.blankScreenDuringTransfers},
        {"sleepAfterDownloads", &values.sleepAfterDownloads},
        {"screenSaverEnabled", &values.screenSaverEnabled},
        {"confirmExit", &values.confirmExit},
        {"warnOnActiveDownload", &values.warnOnActiveDownload},
    };
    for (const auto& flag : flags) {
        if (!root.contains(flag.first)) continue;
        if (!root[flag.first].is_boolean()) {
            error = std::string(flag.first) + " must be true or false";
            return false;
        }
        *flag.second = root[flag.first].get<bool>();
    }
    if (root.contains("theme")) {
        if (!root["theme"].is_string()) {
            error = "theme must be a string";
            return false;
        }
        const auto theme = root["theme"].get<std::string>();
        if (theme == "auto") values.theme = AppTheme::System;
        else if (theme == "dark") values.theme = AppTheme::Dark;
        else if (theme == "light") values.theme = AppTheme::Light;
        else if (theme == "liquid_glass_light") values.theme = AppTheme::LiquidGlassLight;
        else if (theme == "liquid_glass") values.theme = AppTheme::LiquidGlass;
        else if (theme == "terminal") values.theme = AppTheme::Terminal;
        else if (theme == "material_you") values.theme = AppTheme::MaterialYou;
        else if (theme == "terminal_light") values.theme = AppTheme::TerminalLight;
        else if (theme == "material_you_dark") values.theme = AppTheme::MaterialYouDark;
        else { error = "theme has an unknown value"; return false; }
    }
    if (root.contains("themeAccent")) {
        if (!root["themeAccent"].is_string() ||
            !isSupportedThemeAccent(root["themeAccent"].get<std::string>())) {
            error = "themeAccent has an unsupported value";
            return false;
        }
        values.themeAccent = root["themeAccent"].get<std::string>();
    }

    if (root.contains("maxActiveDownloads")) {
        if (!root["maxActiveDownloads"].is_number_unsigned()) {
            error = "maxActiveDownloads must be an unsigned number";
            return false;
        }
        values.maxActiveDownloads = clampMaxActiveDownloads(
            root["maxActiveDownloads"].get<uint64_t>());
    }
    if (root.contains("language")) {
        if (!root["language"].is_string() ||
            !isSupportedLanguage(root["language"].get<std::string>())) {
            error = "language has an unsupported value";
            return false;
        }
        values.language = root["language"].get<std::string>();
    }
    if (root.contains("streamSelection")) {
        if (!root["streamSelection"].is_string()) {
            error = "streamSelection must be a string";
            return false;
        }
        const std::string v = root["streamSelection"].get<std::string>();
        if (v == "allFiles")
            values.streamSelection = StreamSelection::AllFiles;
        else if (v == "packagesOnly")
            values.streamSelection = StreamSelection::PackagesOnly;
        else {
            error = "streamSelection has an unknown value";
            return false;
        }
    }
    if (root.contains("installLocation")) {
        if (!root["installLocation"].is_string()) {
            error = "installLocation must be a string";
            return false;
        }
        const std::string v = root["installLocation"].get<std::string>();
        if (v == "sdCard")
            values.installLocation = InstallLocation::SdCard;
        else if (v == "systemMemory")
            values.installLocation = InstallLocation::SystemMemory;
        else {
            error = "installLocation has an unknown value";
            return false;
        }
    }
    if (root.contains("ncaVerification")) {
        if (!root["ncaVerification"].is_string()) {
            error = "ncaVerification must be a string";
            return false;
        }
        const std::string v = root["ncaVerification"].get<std::string>();
        if (v == "off")
            values.ncaVerification = NcaVerificationMode::Off;
        else if (v == "warn")
            values.ncaVerification = NcaVerificationMode::Warn;
        else if (v == "block")
            values.ncaVerification = NcaVerificationMode::Block;
        else {
            error = "ncaVerification has an unknown value";
            return false;
        }
    }
    if (root.contains("debridProvider")) {
        if (!root["debridProvider"].is_string()) {
            error = "debridProvider must be a string";
            return false;
        }
        const std::string v = root["debridProvider"].get<std::string>();
        if (v == "torbox")
            values.debridProvider = DebridProviderKind::TorBox;
        else if (v == "torrserver")
            values.debridProvider = DebridProviderKind::TorrServer;
        else if (v == "realdebrid")
            values.debridProvider = DebridProviderKind::RealDebrid;
        else if (v == "alldebrid")
            values.debridProvider = DebridProviderKind::AllDebrid;
        else if (v == "debridlink")
            values.debridProvider = DebridProviderKind::DebridLink;
        else if (v == "premiumize")
            values.debridProvider = DebridProviderKind::Premiumize;
        else {
            error = "debridProvider has an unknown value";
            return false;
        }
    }
    if (root.contains("torboxApiKey")) {
        if (!root["torboxApiKey"].is_string()) {
            error = "torboxApiKey must be a string";
            return false;
        }
        values.torboxApiKey = root["torboxApiKey"].get<std::string>();
    }
    if (root.contains("realdebridApiKey")) {
        if (!root["realdebridApiKey"].is_string()) {
            error = "realdebridApiKey must be a string";
            return false;
        }
        values.realdebridApiKey = root["realdebridApiKey"].get<std::string>();
    }
    if (root.contains("alldebridApiKey")) {
        if (!root["alldebridApiKey"].is_string()) {
            error = "alldebridApiKey must be a string";
            return false;
        }
        values.alldebridApiKey = root["alldebridApiKey"].get<std::string>();
    }
    if (root.contains("debridlinkApiKey")) {
        if (!root["debridlinkApiKey"].is_string()) {
            error = "debridlinkApiKey must be a string";
            return false;
        }
        values.debridlinkApiKey = root["debridlinkApiKey"].get<std::string>();
    }
    if (root.contains("premiumizeApiKey")) {
        if (!root["premiumizeApiKey"].is_string()) {
            error = "premiumizeApiKey must be a string";
            return false;
        }
        values.premiumizeApiKey = root["premiumizeApiKey"].get<std::string>();
    }
    if (root.contains("ultraNxUsername")) {
        if (!root["ultraNxUsername"].is_string()) {
            error = "ultraNxUsername must be a string";
            return false;
        }
        const std::string nextUser = root["ultraNxUsername"].get<std::string>();
        if (nextUser != values.ultraNxUsername)
            values.ultraNxAccessToken.clear();
        values.ultraNxUsername = nextUser;
    }
    if (root.contains("ultraNxPassword")) {
        if (!root["ultraNxPassword"].is_string()) {
            error = "ultraNxPassword must be a string";
            return false;
        }
        values.ultraNxPassword = root["ultraNxPassword"].get<std::string>();
        values.ultraNxAccessToken.clear();
    }
    if (root.contains("torrserverUrl")) {
        if (!root["torrserverUrl"].is_string()) {
            error = "torrserverUrl must be a string";
            return false;
        }
        values.torrserverUrl = root["torrserverUrl"].get<std::string>();
    }
    if (root.contains("proxyUrl")) {
        if (!root["proxyUrl"].is_string()) {
            error = "proxyUrl must be a string";
            return false;
        }
        values.proxyUrl = root["proxyUrl"].get<std::string>();
        if (!isValidProxyUrl(values.proxyUrl)) {
            error = "proxyUrl is not a valid proxy URL";
            return false;
        }
    }
    if (root.contains("catalogSourceUrl")) {
        if (!root["catalogSourceUrl"].is_string()) {
            error = "catalogSourceUrl must be a string";
            return false;
        }
        values.catalogSourceUrl = root["catalogSourceUrl"].get<std::string>();
        if (!isValidCatalogSourceUrl(values.catalogSourceUrl)) {
            error = "catalogSourceUrl is not a valid HTTPS catalog URL";
            return false;
        }
    }
    if (root.contains("catalogFilter")) {
        if (!root["catalogFilter"].is_string()) {
            error = "catalogFilter must be a string";
            return false;
        }
        const std::string v = root["catalogFilter"].get<std::string>();
        if (v == "all")
            values.catalogFilter = CatalogFilter::All;
        else if (v == "games")
            values.catalogFilter = CatalogFilter::Games;
        else {
            error = "catalogFilter has an unknown value";
            return false;
        }
    }
    if (root.contains("refreshCatalogOnLaunch")) {
        if (!root["refreshCatalogOnLaunch"].is_boolean()) {
            error = "refreshCatalogOnLaunch must be true or false";
            return false;
        }
        values.refreshCatalogOnLaunch =
            root["refreshCatalogOnLaunch"].get<bool>();
    }
    if (root.contains("extendedTelemetry")) {
        if (!root["extendedTelemetry"].is_boolean()) {
            error = "extendedTelemetry must be true or false";
            return false;
        }
        values.extendedTelemetry = root["extendedTelemetry"].get<bool>();
    }
    return true;
}

}  // namespace pipensx
