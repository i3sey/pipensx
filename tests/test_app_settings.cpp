#include "app/app_settings.hpp"
#include "app/catalog_urls.hpp"
#include "app/display_policy.hpp"
#include "app/download_power_policy.hpp"
#include "app/companion_settings.hpp"
#include "app/download_manager.hpp"  // clampMaxActiveDownloads

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <string>
#include <unistd.h>

using pipensx::AppSettings;
using pipensx::AppSettingsData;
using pipensx::CatalogFilter;
using pipensx::DebridProviderKind;
using pipensx::StreamSelection;
using pipensx::InstallLocation;
using pipensx::dailyRefreshDue;
using pipensx::isLocalToday;
using pipensx::isValidProxyUrl;
using pipensx::isValidCatalogSourceUrl;
using pipensx::effectiveCatalogSourceUrl;
using pipensx::applyProxySetting;
using pipensx::applyCompanionSettingsPatch;
using pipensx::companionSettingsJson;

namespace {

const char* SettingsPath = "/tmp/pipensx-settings-test.json";
const char* LegacyPath = "/tmp/pipensx-settings-test.enabled";

void cleanup() {
    unlink(SettingsPath);
    unlink("/tmp/pipensx-settings-test.json.tmp");
    unlink(LegacyPath);
}

void testCompanionSettingsPatchWhitelist() {
    AppSettingsData values;
    std::string telemetryError;
    assert(applyCompanionSettingsPatch(values, "{\"extendedTelemetry\":true}", telemetryError));
    assert(values.extendedTelemetry);
    assert(companionSettingsJson(values).find("\"extendedTelemetry\":true") != std::string::npos);
    assert(!applyCompanionSettingsPatch(values, "{\"extendedTelemetry\":1}", telemetryError));
    assert(values.extendedTelemetry);
    assert(applyCompanionSettingsPatch(values, "{\"extendedTelemetry\":false}", telemetryError));
    assert(!values.extendedTelemetry);
    values.torboxApiKey = "keep-me";
    values.maxActiveDownloads = 1;
    std::string error;
    assert(!applyCompanionSettingsPatch(values, "not-json", error));
    error.clear();
    assert(!applyCompanionSettingsPatch(values, "{\"unknownField\":\"ru\"}", error));
    assert(error.find("unknown") != std::string::npos);
    assert(applyCompanionSettingsPatch(values, "{\"language\":\"pt-BR\"}", error));
    assert(values.language == "pt-BR");
    assert(!applyCompanionSettingsPatch(values, "{\"language\":\"de\"}", error));
    assert(values.language == "pt-BR");
    assert(!applyCompanionSettingsPatch(values, "{\"language\":false}", error));
    assert(companionSettingsJson(values).find("\"language\":\"pt-BR\"") != std::string::npos);
    error.clear();
    assert(applyCompanionSettingsPatch(
        values,
        "{\"maxActiveDownloads\":4,\"torboxApiKey\":\"new-key\","
        "\"catalogFilter\":\"all\",\"refreshCatalogOnLaunch\":true}",
        error));
    assert(values.maxActiveDownloads == 4);
    assert(values.torboxApiKey == "new-key");
    assert(values.catalogFilter == CatalogFilter::All);
    assert(values.refreshCatalogOnLaunch);
    error.clear();
    assert(applyCompanionSettingsPatch(
        values, "{\"debridProvider\":\"alldebrid\",\"alldebridApiKey\":\"ad\"}",
        error));
    assert(values.debridProvider == DebridProviderKind::AllDebrid);
    assert(values.alldebridApiKey == "ad");
    std::string configured = companionSettingsJson(values);
    assert(configured.find("\"alldebridConfigured\":true") != std::string::npos);
    assert(configured.find("alldebridApiKey") == std::string::npos);
    error.clear();
    assert(applyCompanionSettingsPatch(values, "{\"torboxApiKey\":\"\"}", error));
    assert(values.torboxApiKey.empty());
    error.clear();
    assert(!applyCompanionSettingsPatch(
        values, "{\"proxyUrl\":\"ftp://nope\"}", error));
    std::string json = companionSettingsJson(values);
    assert(json.find("torboxApiKey") == std::string::npos);
    assert(json.find("realdebridApiKey") == std::string::npos);
    assert(json.find("alldebridApiKey") == std::string::npos);
    assert(json.find("\"torboxConfigured\":false") != std::string::npos);
    assert(applyCompanionSettingsPatch(values,
        "{\"torrentingEnabled\":true,\"liveSeedingEnabled\":false,"
        "\"keepUncachedDebrid\":true,\"blankScreenDuringTransfers\":true,"
        "\"sleepAfterDownloads\":true,\"theme\":\"light\"}", error));
    assert(values.torrentingEnabled && !values.liveSeedingEnabled);
    assert(values.keepUncachedDebrid && values.blankScreenDuringTransfers);
    assert(values.sleepAfterDownloads && values.theme == pipensx::AppTheme::Light);
    const std::string expanded = companionSettingsJson(values);
    assert(expanded.find("\"sleepAfterDownloads\":true") != std::string::npos);
    assert(expanded.find("\"theme\":\"light\"") != std::string::npos);
    assert(!applyCompanionSettingsPatch(values, "{\"liveSeedingEnabled\":1}", error));
    assert(!values.liveSeedingEnabled);
    assert(!applyCompanionSettingsPatch(values, "{\"theme\":\"neon\"}", error));
    assert(values.theme == pipensx::AppTheme::Light);
}

void testMissingFileUsesSafeDefaults() {
    cleanup();
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    const AppSettingsData& values = settings.get();
    assert(values.catalogFilter == CatalogFilter::Games);
    assert(!values.refreshCatalogOnLaunch);
    assert(values.lastCatalogRefreshMs == 0);
    assert(values.lastCatalogRefreshWallSec == 0);
    assert(values.lastMetadataRefreshMs == 0);
    assert(values.streamSelection == StreamSelection::AllFiles);
    assert(values.installLocation == InstallLocation::SdCard);
    assert(values.showCompletedDownloads);
    assert(!values.extendedTelemetry);
    assert(values.checkForUpdatesOnLaunch);
    assert(!values.showHomeTab);
    assert(values.maxActiveDownloads == 1);
    // "auto" keeps the console's system language, so a Russian Switch gets a
    // Russian UI on first launch with no user action.
    assert(values.language == "auto");
    assert(!values.catalogDisclaimerAcknowledged);
    // Torrenting stays off until the user opts in on the first-run screen.
    assert(!values.torrentingEnabled);
    assert(values.torboxApiKey.empty());
    assert(values.torrserverUrl.empty());
    assert(values.realdebridApiKey.empty());
    assert(values.alldebridApiKey.empty());
    assert(values.debridProvider == DebridProviderKind::TorBox);
    assert(!values.firstRunCompleted);
    assert(values.onboardingVersionSeen == 0);
    // Fresh install gets a random companion PIN so mutations are never open.
    assert(values.webServerPin.size() == 6);
    assert(pipensx::isValidWebPin(values.webServerPin));
    assert(!values.webServerPin.empty());
    assert(access(SettingsPath, F_OK) == 0);
}

void testUpdatePersistsEveryPublicSetting() {
    cleanup();
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    AppSettingsData changed = settings.get();
    changed.language = "ru";
    changed.theme = pipensx::AppTheme::Light;
    changed.keepScreenOnDuringTransfers = false;
    changed.screenOnMinutes = 20;
    changed.screenSaverEnabled = false;
    changed.catalogFilter = CatalogFilter::All;
    changed.refreshCatalogOnLaunch = true;
    changed.lastCatalogRefreshMs = 123456;
    changed.lastCatalogRefreshWallSec = 1700000000;
    changed.lastMetadataRefreshMs = 234567;
    changed.streamSelection = StreamSelection::PackagesOnly;
    changed.installLocation = InstallLocation::SystemMemory;
    changed.showCompletedDownloads = false;
    changed.extendedTelemetry = true;
    changed.checkForUpdatesOnLaunch = false;
    changed.showHomeTab = true;
    changed.webServerEnabled = false;
    changed.webServerPin = "12345678";
    changed.maxActiveDownloads = 3;
    changed.catalogDisclaimerAcknowledged = true;
    changed.torrentingEnabled = true;
    changed.keepUncachedDebrid = true;
    changed.torboxApiKey = "0a1b2c3d-4e5f-6789-abcd-ef0123456789";
    changed.realdebridApiKey = "rd-token-example";
    changed.alldebridApiKey = "ad-key-example";
    changed.torrserverUrl = "http://192.168.1.10:8090";
    changed.catalogSourceUrl =
        "https://cdn.example.com/repo/switch_games.json";
    changed.debridProvider = DebridProviderKind::TorrServer;
    changed.firstRunCompleted = true;
    changed.onboardingVersionSeen = 2;
    assert(settings.update(changed, error));

    AppSettings restored(SettingsPath, LegacyPath);
    assert(restored.load(error));
    assert(restored.get() == changed);
}

void testOldSettingsJsonDefaultsRefreshTimes() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << "{"
               << "\"version\":1,"
               << "\"catalog_filter\":\"games\","
               << "\"refresh_catalog_on_launch\":true,"
               << "\"stream_selection\":\"all_files\","
               << "\"install_location\":\"sd_card\","
               << "\"show_completed_downloads\":true,"
               << "\"extended_telemetry\":false,"
               << "\"catalog_disclaimer_ack\":true"
               << "}";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().refreshCatalogOnLaunch);
    assert(settings.get().lastCatalogRefreshMs == 0);
    assert(settings.get().lastCatalogRefreshWallSec == 0);
    assert(settings.get().lastMetadataRefreshMs == 0);
    assert(settings.get().catalogDisclaimerAcknowledged);
    assert(settings.get().checkForUpdatesOnLaunch);
    assert(!settings.get().showHomeTab);
    assert(!settings.get().keepUncachedDebrid);
}

void testInvalidFileFailsClosedToDefaults() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << "{not-json";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(!settings.load(error));
    assert(!error.empty());
    assert(settings.get() == AppSettingsData{});
}

// A hand-edited settings.json must not leave the app pointing at a locale we
// do not ship: borealis would log a load failure and fall back per-key, which
// reads as a half-translated UI rather than an error.
void testUnknownLanguageIsRejected() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":1,"language":"klingon"})";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(!settings.load(error));
    assert(!error.empty());
    assert(settings.get() == AppSettingsData{});

    for (const char* supported : pipensx::kLanguageValues)
        assert(pipensx::isSupportedLanguage(supported));
    assert(!pipensx::isSupportedLanguage("klingon"));
}

void testLegacyTelemetryFlagMigratesOnce() {
    cleanup();
    {
        std::ofstream output(LegacyPath);
        output << "enabled\n";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().extendedTelemetry);
    assert(!settings.get().webServerPin.empty());
    assert(access(SettingsPath, F_OK) == 0);
    assert(access(LegacyPath, F_OK) != 0);
}

// A hand-edited PIN that is not 4-8 digits is replaced with a generated PIN
// rather than leaving the companion open on the LAN.
void testInvalidWebPinIsCleared() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":1,"web_server_pin":"letters"})";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().webServerPin.size() == 6);
    assert(pipensx::isValidWebPin(settings.get().webServerPin));
    assert(settings.get().webServerEnabled);

    assert(pipensx::isValidWebPin(""));
    assert(pipensx::isValidWebPin("1234"));
    assert(pipensx::isValidWebPin("12345678"));
    assert(!pipensx::isValidWebPin("123"));
    assert(!pipensx::isValidWebPin("123456789"));
    assert(!pipensx::isValidWebPin("12a4"));

    const std::string generated = pipensx::generateWebPin();
    assert(generated.size() == 6);
    assert(pipensx::isValidWebPin(generated));
}

// Clearing the PIN via update() regenerates one instead of storing empty.
void testUpdateEmptyPinRegenerates() {
    cleanup();
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    AppSettingsData values = settings.get();
    const std::string previous = values.webServerPin;
    values.webServerPin.clear();
    assert(settings.update(values, error));
    assert(settings.get().webServerPin.size() == 6);
    assert(pipensx::isValidWebPin(settings.get().webServerPin));
    (void)previous;
}

// A hand-edited count outside [1,4] degrades to the nearest supported value
// rather than failing the whole settings load.
void testMaxActiveDownloadsClamped() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":2,"max_active_downloads":99})";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().maxActiveDownloads == pipensx::kMaxActiveDownloads);

    assert(pipensx::clampMaxActiveDownloads(0) == 1);
    assert(pipensx::clampMaxActiveDownloads(1) == 1);
    assert(pipensx::clampMaxActiveDownloads(4) == 4);
    assert(pipensx::clampMaxActiveDownloads(5) == 4);
    assert(pipensx::clampMaxActiveDownloads(UINT64_MAX) == 4);
}

// v1 -> v2: every stored download count goes back to the serial queue, and
// everything else in the file comes through untouched. Raising the count
// afterwards has to survive a restart — the update() that persists it also
// stamps the new version, which is what ends the reset.
void testVersionOneResetsActiveDownloads() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":1,"max_active_downloads":4,)"
               << R"("language":"ru","web_server_pin":"4242"})";
    }
    {
        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(settings.load(error));
        assert(settings.get().maxActiveDownloads == 1);
        assert(settings.get().language == "ru");
        assert(settings.get().webServerPin == "4242");
    }
    // update() stamps the new version, so a deliberate 4 now sticks.
    {
        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(settings.load(error));
        AppSettingsData values = settings.get();
        values.maxActiveDownloads = 4;
        assert(settings.update(values, error));
    }
    {
        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(settings.load(error));
        assert(settings.get().maxActiveDownloads == 4);
    }
}

// A file from a build newer than this one is not something we can safely
// reinterpret, so it fails closed instead of being silently downgraded.
void testFutureVersionIsRejected() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":99,"language":"ru"})";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(!settings.load(error));
    assert(!error.empty());
}

void testDailyRefreshDue() {
    const uint64_t day = 24ULL * 60ULL * 60ULL * 1000ULL;
    assert(dailyRefreshDue(1000, 0));
    assert(!dailyRefreshDue(day + 999, 1000));
    assert(dailyRefreshDue(day + 1000, 1000));
    assert(dailyRefreshDue(999, 1000));
}

void testIsLocalToday() {
    assert(!isLocalToday(0));
    assert(!isLocalToday(-1));
    assert(isLocalToday(static_cast<int64_t>(time(nullptr))));
    assert(!isLocalToday(static_cast<int64_t>(time(nullptr)) - 48 * 60 * 60));
}

void testLegacyDebridKeysTolerated() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << "{\"version\":1,\"torrenting_enabled\":true,"
               << "\"torbox_api_key\":\"abc\"}";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().torrentingEnabled);
    assert(settings.get().torboxApiKey == "abc");
}

void testAlldebridProviderPersists() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << "{\"version\":3,\"debrid_provider\":\"alldebrid\","
               << "\"alldebrid_api_key\":\"ad-key\"}";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().debridProvider == DebridProviderKind::AllDebrid);
    assert(settings.get().alldebridApiKey == "ad-key");
    AppSettingsData values = settings.get();
    values.alldebridApiKey = "ad-key-2";
    assert(settings.update(values, error));
    AppSettings restored(SettingsPath, LegacyPath);
    assert(restored.load(error));
    assert(restored.get().debridProvider == DebridProviderKind::AllDebrid);
    assert(restored.get().alldebridApiKey == "ad-key-2");
}

// v2 -> v3: the struct default flipped torrenting off when debrid landed. A
// file written before that has no say in the matter, so it must migrate to on
// rather than leave an existing install unable to download anything.
void testPreV3FileKeepsTorrentingOn() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << "{\"version\":2,\"web_server_enabled\":true}";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().torrentingEnabled);
}

void testVersionThreeHonoursTorrentingOff() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << "{\"version\":3,\"torrenting_enabled\":false}";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(!settings.get().torrentingEnabled);
}

void testProxyUrlValidation() {
    assert(isValidProxyUrl(""));
    assert(isValidProxyUrl("socks5://192.168.1.2:10808"));
    assert(isValidProxyUrl("socks5h://proxy.lan:1080"));
    assert(isValidProxyUrl("http://10.0.0.1:3128"));
    assert(isValidProxyUrl("https://proxy.example.com"));
    // No scheme, unsupported scheme, or anything past host:port.
    assert(!isValidProxyUrl("192.168.1.2:10808"));
    assert(!isValidProxyUrl("ftp://proxy:21"));
    assert(!isValidProxyUrl("socks5://proxy:1080/path"));
    assert(!isValidProxyUrl("socks5://user@proxy:1080"));
    assert(!isValidProxyUrl("socks5://proxy:0"));
    assert(!isValidProxyUrl("socks5://proxy:70000"));
    assert(!isValidProxyUrl("socks5://proxy:abc"));
    assert(!isValidProxyUrl("socks5://"));
    assert(!isValidProxyUrl("socks5://host with space:1080"));
}

// A hand-edited settings.json must not be able to smuggle a proxy the
// validator would reject through the parser.
void testInvalidProxyUrlIsCleared() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":3,"proxy_url":"ftp://nope:21"})";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().proxyUrl.empty());
}

void testInvalidCatalogSourceUrlIsCleared() {
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":3,"catalog_source_url":"ftp://nope/catalog.json"})";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().catalogSourceUrl.empty());
}

void testCatalogSourceUrlValidation() {
    assert(isValidCatalogSourceUrl(""));
    assert(isValidCatalogSourceUrl(
        "https://cdn.example.com/repo/catalog.json"));
    assert(!isValidCatalogSourceUrl(
        "http://cdn.example.com/repo/catalog.json"));
    assert(!isValidCatalogSourceUrl("https://"));
    assert(!isValidCatalogSourceUrl(
        "https://user:pass@cdn.example.com/repo/catalog.json"));
    assert(!isValidCatalogSourceUrl(std::string(513, 'a')));
    assert(effectiveCatalogSourceUrl("") ==
           "https://raw.githubusercontent.com/Langegen/switch-game-collection/main/"
           "EN_catalog.json");
    assert(effectiveCatalogSourceUrl("", "en") ==
           "https://raw.githubusercontent.com/Langegen/switch-game-collection/main/"
           "EN_catalog.json");
    assert(effectiveCatalogSourceUrl("", "es") ==
           "https://raw.githubusercontent.com/Langegen/switch-game-collection/main/"
           "ES_catalog.json");
    assert(effectiveCatalogSourceUrl("https://cdn.example.com/x.json") ==
           "https://cdn.example.com/x.json");
}

void testCatalogLanguageSelection() {
    const struct {
        const char* locale;
        const char* filename;
        const char* diffKey;
    } cases[] = {
        {"en-US", "EN_catalog.json", "en"},
        {"en-GB", "EN_catalog.json", "en"},
        {"fr", "FR_catalog.json", "fr"},
        {"fr-CA", "FR_catalog.json", "fr"},
        {"ru", "RU_catalog.json", "ru"},
        {"ru-RU", "RU_catalog.json", "ru"},
        {"es-419", "ES_catalog.json", "es"},
        {"de", "DE_catalog.json", "de"},
        {"it", "IT_catalog.json", "it"},
        {"pt-BR", "PT_BR_catalog.json", "pt_br"},
        {"zh-CN", "ZH_Hans_catalog.json", "zh_hans"},
        {"ko", "EN_catalog.json", "en"},
        {"ja", "EN_catalog.json", "en"},
        {"unknown", "EN_catalog.json", "en"},
        {"", "EN_catalog.json", "en"},
        {"auto", "EN_catalog.json", "en"},
    };
    for (const auto& item : cases) {
        for (const char* mirror : {pipensx::kCatalogGitLabBaseUrl,
                                   pipensx::kCatalogGitVerseBaseUrl}) {
            assert(isValidCatalogSourceUrl(mirror));
            assert(effectiveCatalogSourceUrl(mirror, "auto", item.locale) ==
                   std::string(mirror) + item.filename);
            assert(effectiveCatalogSourceUrl(mirror, "ru", item.locale) ==
                   std::string(mirror) + "RU_catalog.json");
        }
        const std::string expected =
            std::string(pipensx::kCatalogCollectionBaseUrl) + item.filename;
        assert(effectiveCatalogSourceUrl("", "auto", item.locale) == expected);
        assert(effectiveCatalogSourceUrl("", "", item.locale) == expected);
        assert(effectiveCatalogSourceUrl("", item.locale, "en-US") == expected);
        assert(pipensx::catalogDiffLangKey(item.locale) == item.diffKey);
        assert(effectiveCatalogSourceUrl("", "ru", item.locale) ==
               pipensx::kDefaultCatalogUrl);
        for (const std::string& custom : {
                 std::string("https://cdn.example.com/x.json"),
                 std::string(pipensx::kDefaultCatalogUrl)}) {
            assert(effectiveCatalogSourceUrl(custom, "auto", item.locale) == custom);
            assert(effectiveCatalogSourceUrl(custom, item.locale, "en-US") == custom);
        }
    }
}

void testProxySettingUsesThreadSafeStore() {
    const char* beforeAll = std::getenv("ALL_PROXY");
    const std::string savedAll = beforeAll ? beforeAll : "";
    const char* beforeNo = std::getenv("NO_PROXY");
    const std::string savedNo = beforeNo ? beforeNo : "";

    applyProxySetting("socks5://192.168.1.2:10808");
    assert(pipensx::currentProxySetting() == "socks5://192.168.1.2:10808");
    // Must not mutate process environ via setenv()/unsetenv() at runtime.
    const char* afterAll = std::getenv("ALL_PROXY");
    assert((afterAll ? std::string(afterAll) : "") == savedAll);
    const char* afterNo = std::getenv("NO_PROXY");
    assert((afterNo ? std::string(afterNo) : "") == savedNo);

    applyProxySetting("");
    assert(pipensx::currentProxySetting().empty());
}

} // namespace

void testDisplaySettingsMigrationAndRestart() {
    cleanup();
    {
        std::ofstream old(SettingsPath);
        old << R"({"version":3,"language":"pt-BR","screen_saver_enabled":true,)"
            << R"("torrenting_enabled":false,"max_active_downloads":3,)"
            << R"("debrid_provider":"realdebrid","realdebrid_api_key":"saved-test-key"})";
    }
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    assert(settings.get().theme == pipensx::AppTheme::Dark);
    assert(settings.get().keepScreenOnDuringTransfers);
    assert(settings.get().screenOnMinutes == 0);
    assert(settings.get().realdebridApiKey == "saved-test-key");
    assert(settings.get().debridProvider == DebridProviderKind::RealDebrid);
    assert(!settings.get().torrentingEnabled);
    assert(settings.get().maxActiveDownloads == 3);
    AppSettingsData chosen = settings.get();
    assert(!chosen.blankScreenDuringTransfers && !chosen.sleepAfterDownloads);
    chosen.blankScreenDuringTransfers = true;
    chosen.sleepAfterDownloads = true;
    chosen.theme = pipensx::AppTheme::System;
    chosen.keepScreenOnDuringTransfers = false;
    chosen.screenOnMinutes = 15;
    assert(settings.update(chosen, error));
    AppSettings restarted(SettingsPath, LegacyPath);
    assert(restarted.load(error));
    assert(restarted.get() == chosen);
    // Re-enable a timed mode and verify it survives another launch.
    chosen.keepScreenOnDuringTransfers = true;
    chosen.screenOnMinutes = 20;
    chosen.theme = pipensx::AppTheme::Dark;
    assert(restarted.update(chosen, error));
    AppSettings restartedAgain(SettingsPath, LegacyPath);
    assert(restartedAgain.load(error));
    assert(restartedAgain.get() == chosen);
}

void testCustomThemesSurviveRestartAndCompanion() {
    for (auto theme : {pipensx::AppTheme::System, pipensx::AppTheme::Dark,
                       pipensx::AppTheme::Light, pipensx::AppTheme::LiquidGlass, pipensx::AppTheme::LiquidGlassLight,
                       pipensx::AppTheme::Terminal, pipensx::AppTheme::MaterialYou,
                       pipensx::AppTheme::TerminalLight, pipensx::AppTheme::MaterialYouDark}) {
      for (const auto* accent : {"default", "green", "blue", "purple", "amber", "rose"}) {
        cleanup();
        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(settings.load(error));
        auto chosen = settings.get();
        chosen.theme = theme;
        chosen.themeAccent = accent;
        assert(settings.update(chosen, error));
        AppSettings restarted(SettingsPath, LegacyPath);
        assert(restarted.load(error));
        assert(restarted.get() == chosen);
        const std::string id = theme == pipensx::AppTheme::System ? "auto" : pipensx::appThemeName(theme);
        const std::string field = "\"theme\":\"" + id + "\"";
        assert(companionSettingsJson(restarted.get()).find(field) != std::string::npos);
        AppSettingsData remote;
        assert(applyCompanionSettingsPatch(remote, "{" + field + "}", error));
        assert(remote.theme == theme);
        assert(applyCompanionSettingsPatch(remote,
            "{\"themeAccent\":\"" + std::string(accent) + "\"}", error));
        assert(remote.themeAccent == accent);
        assert(!applyCompanionSettingsPatch(remote, "{\"themeAccent\":\"invalid\"}", error));
        assert(remote.themeAccent == accent);
        assert(!applyCompanionSettingsPatch(remote, "{\"theme\":\"unknown\"}", error));
        assert(remote.theme == theme);
      }
    }
}

void testInvalidDisplaySettingsDoNotReplaceCurrentValues() {
    for (const std::string& fields : {
             "\"screen_on_minutes\":16", "\"screen_on_minutes\":-1",
             "\"screen_on_minutes\":4294967316", "\"screen_on_minutes\":\"20\"",
             "\"theme\":\"purple\"", "\"theme\":true",
             "\"theme_accent\":\"invalid\"", "\"theme_accent\":42",
             "\"blank_screen_during_transfers\":1",
             "\"sleep_after_downloads\":\"true\"",
             "\"keep_screen_on_during_transfers\":\"false\""}) {
        cleanup();
        { std::ofstream bad(SettingsPath); bad << "{\"version\":4," << fields << "}"; }
        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(!settings.load(error));
        assert(!error.empty());
    }
    cleanup();
    AppSettings settings(SettingsPath, LegacyPath);
    std::string error;
    assert(settings.load(error));
    const AppSettingsData before = settings.get();
    AppSettingsData invalid = before;
    invalid.screenOnMinutes = 16;
    assert(!settings.update(invalid, error));
    assert(settings.get() == before);
    invalid = before;
    invalid.theme = static_cast<pipensx::AppTheme>(99);
    assert(!settings.update(invalid, error));
    assert(settings.get() == before);
    invalid = before;
    invalid.themeAccent = "invalid";
    assert(!settings.update(invalid, error));
    assert(settings.get() == before);
    AppSettings reloaded(SettingsPath, LegacyPath);
    assert(reloaded.load(error));
    assert(reloaded.get() == before);
}

void testTransferScreenPolicy() {
    AppSettingsData values;
    const uint64_t day = 24ULL * 60 * 60000;
    assert(pipensx::shouldKeepTransferScreenOn(values, true, day));
    assert(!pipensx::shouldOpenScreenSaver(values, true, day));
    assert(!pipensx::shouldKeepTransferScreenOn(values, false, day));
    assert(!pipensx::shouldOpenScreenSaver(values, false, 5 * 60000 - 1));
    assert(pipensx::shouldOpenScreenSaver(values, false, 5 * 60000));
    values.blankScreenDuringTransfers = true;
    assert(!pipensx::shouldKeepTransferScreenOn(values, true, 0));
    assert(!pipensx::shouldOpenScreenSaver(values, true, day));
    // The download button must not alter normal idle behavior after completion.
    assert(pipensx::shouldOpenScreenSaver(values, false, day));
    values.screenSaverEnabled = false;
    assert(!pipensx::shouldOpenScreenSaver(values, false, day));

    pipensx::TransferScreenTimer timer;
    assert(!timer.update(true, false, false, 100));
    assert(!timer.update(true, true, true, 200)); // click turns it on
    assert(!timer.update(true, true, true, 220)); // held activation button
    assert(!timer.update(true, true, false, 250));
    assert(!timer.update(true, true, false, 3199));
    assert(timer.update(true, true, false, 3200));
    assert(!timer.update(true, true, true, 4000)); // wake
    assert(!timer.update(true, true, true, 5000)); // keep holding
    assert(!timer.update(true, true, false, 11999));
    assert(timer.update(true, true, false, 12000));
    assert(!timer.update(false, true, false, 12001)); // pause/finish
    assert(!timer.update(false, true, false, day));
    assert(!timer.update(true, true, false, day + 1)); // new work
    assert(!timer.update(true, true, false, day + 7000));
    assert(timer.update(true, true, false, day + 7001));
    assert(!timer.update(true, false, false, day + 7002));
    pipensx::TransferScreenTimer restarted;
    assert(!restarted.update(true, true, false, 100));
    assert(!restarted.update(true, true, false, 7099));
    assert(restarted.update(true, true, false, 7100));
    assert(!restarted.update(true, true, false, 10)); // clock moved backwards

    pipensx::WakeInputGuard wake;
    wake.begin(100);
    assert(wake.update(true, 2000));
    assert(wake.update(false, 2299));
    assert(wake.update(true, 2300)); // another wake input extends quarantine
    assert(wake.update(false, 2599));
    assert(!wake.update(false, 2600));
    assert(!wake.blocking());
}

void testQueueSleepPolicy() {
    using pipensx::DownloadPowerTask;
    using S = pipensx::DownloadStatus;
    pipensx::QueueSleepPolicy policy;
    assert(!policy.update({{"old", S::Completed}}, true, false));
    assert(!policy.update({}, true, false));
    std::vector<DownloadPowerTask> tasks{{"a", S::Downloading}, {"b", S::Queued}};
    assert(!policy.update(tasks, true, true));
    tasks[0].status = S::Completed;
    tasks[1].status = S::Installing;
    assert(!policy.update(tasks, true, true));
    tasks[1].status = S::Committing;
    assert(!policy.update(tasks, true, true));
    tasks[1].status = S::Installed;
    assert(!policy.update(tasks, true, true)); // deploy/benchmark still running
    assert(policy.update(tasks, true, false));
    assert(!policy.update(tasks, true, false)); // no sleep loop after wake

    tasks = {{"a", S::Downloading}};
    assert(!policy.update(tasks, true, true));
    tasks[0].status = S::Paused;
    assert(!policy.update(tasks, true, false));
    tasks[0].status = S::Error;
    assert(!policy.update(tasks, true, false));
    tasks[0].status = S::Downloading;
    assert(!policy.update(tasks, true, true));
    tasks[0].status = S::Completed;
    assert(policy.update(tasks, true, false));

    tasks = {{"removed", S::Downloading}, {"old", S::Completed}};
    assert(!policy.update(tasks, true, true));
    tasks.erase(tasks.begin());
    assert(!policy.update(tasks, true, false)); // deleting is not finishing
    tasks = {{"a", S::Downloading}};
    assert(!policy.update(tasks, false, true));
    tasks[0].status = S::Completed;
    assert(!policy.update(tasks, false, false)); // default keeps seeding
    assert(!policy.update(tasks, true, false)); // enabling on an idle queue
    assert(policy.update({{"tiny", S::Completed}}, true, false));
    assert(!policy.update({{"tiny", S::Completed}}, true, false));
}

void testSlowSkipHoursAndTracker() {
    cleanup();
    {
        AppSettings settings(SettingsPath, LegacyPath);
        assert(settings.get().slowSkipHours == 0);
        auto values = settings.get();
        values.slowSkipHours = 6;
        std::string error;
        assert(settings.update(values, error));
        AppSettings restored(SettingsPath, LegacyPath);
        assert(restored.load(error));
        assert(restored.get().slowSkipHours == 6);
    }
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":5,"slow_skip_hours":5})";
    }
    {
        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(!settings.load(error));
        assert(!error.empty());
    }
    pipensx::SlowProgressTracker tracker;
    const uint64_t hourMs = 3600ULL * 1000ULL;
    assert(!tracker.update(0, 1000, 0));
    assert(!tracker.update(0, 1000 + 24 * hourMs, 0));
    assert(!tracker.update(100, 1000, 2));
    assert(!tracker.update(100, 1000 + hourMs, 2));
    // Progress resets timer.
    assert(!tracker.update(101, 1000 + 2 * hourMs - 1, 2));
    assert(!tracker.update(101, 1000 + 3 * hourMs, 2));
    assert(tracker.update(101, 1000 + 4 * hourMs, 2));
    // Explicit reset (e.g. verifying/paused) clears elapsed window.
    tracker.reset(101, 1000 + 5 * hourMs);
    assert(!tracker.update(101, 1000 + 5 * hourMs, 2));
    assert(!tracker.update(101, 1000 + 6 * hourMs, 2));
    assert(tracker.update(101, 1000 + 7 * hourMs, 2));
}

void testLowBatteryPausePolicy() {
    cleanup();
    {
        AppSettings settings(SettingsPath, LegacyPath);
        assert(settings.get().lowBatteryPausePercent == 0);
        auto values = settings.get();
        values.lowBatteryPausePercent = 15;
        std::string error;
        assert(settings.update(values, error));
        AppSettings restored(SettingsPath, LegacyPath);
        assert(restored.load(error));
        assert(restored.get().lowBatteryPausePercent == 15);
    }
    cleanup();
    {
        std::ofstream output(SettingsPath);
        output << R"({"version":5,"low_battery_pause_percent":12})";
    }
    {
        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(!settings.load(error));
        assert(!error.empty());
    }
    pipensx::BatteryPausePolicy policy;
    assert(!policy.update(0, 5, false, true));       // disabled
    assert(!policy.update(15, 5, true, true));       // charging
    assert(!policy.update(15, 16, false, true));     // above threshold
    assert(!policy.update(15, 15, false, false));    // no active transfers
    assert(policy.update(15, 15, false, true));      // triggers once
    assert(!policy.update(15, 15, false, true));     // disarmed (hysteresis)
    assert(!policy.update(15, 19, false, true));     // below threshold + 5
    assert(!policy.update(15, 20, false, true));     // re-arms at +5%
    assert(policy.update(15, 14, false, true));      // triggers again
    assert(!policy.update(15, 14, true, false));     // charger re-arms
    assert(policy.update(15, 14, false, true));      // unplugging below threshold triggers

    cleanup();
    {
        AppSettings settings(SettingsPath, LegacyPath);
        assert(!settings.get().completionSoundEnabled);
        auto values = settings.get();
        values.completionSoundEnabled = true;
        std::string error;
        assert(settings.update(values, error));
        AppSettings restored(SettingsPath, LegacyPath);
        assert(restored.load(error));
        assert(restored.get().completionSoundEnabled);
    }
}

int main() {
    cleanup();
    {
        AppSettings settings(SettingsPath, LegacyPath);
        assert(settings.get().liveSeedingEnabled && !settings.get().seedingNoticeAcknowledged);
        assert(settings.get().preferMse);
        auto values = settings.get();
        values.liveSeedingEnabled = false;
        values.preferMse = false;
        values.seedingNoticeAcknowledged = true;
        std::string error;
        assert(settings.update(values, error));
        AppSettings restored(SettingsPath, LegacyPath);
        assert(restored.load(error));
        assert(!restored.get().liveSeedingEnabled && restored.get().seedingNoticeAcknowledged);
        assert(!restored.get().preferMse);
    }
    cleanup();
    testDisplaySettingsMigrationAndRestart();
    testCustomThemesSurviveRestartAndCompanion();
    testInvalidDisplaySettingsDoNotReplaceCurrentValues();
    testTransferScreenPolicy();
    testQueueSleepPolicy();
    testCompanionSettingsPatchWhitelist();
    testMissingFileUsesSafeDefaults();
    testUpdatePersistsEveryPublicSetting();
    testOldSettingsJsonDefaultsRefreshTimes();
    testInvalidFileFailsClosedToDefaults();
    testUnknownLanguageIsRejected();
    testLegacyTelemetryFlagMigratesOnce();
    testInvalidWebPinIsCleared();
    testUpdateEmptyPinRegenerates();
    testMaxActiveDownloadsClamped();
    testVersionOneResetsActiveDownloads();
    testFutureVersionIsRejected();
    testLegacyDebridKeysTolerated();
    testAlldebridProviderPersists();
    testPreV3FileKeepsTorrentingOn();
    testVersionThreeHonoursTorrentingOff();
    testProxyUrlValidation();
    testInvalidProxyUrlIsCleared();
    testInvalidCatalogSourceUrlIsCleared();
    testCatalogSourceUrlValidation();
    testCatalogLanguageSelection();
    testProxySettingUsesThreadSafeStore();
    testDailyRefreshDue();
    testIsLocalToday();
    testSlowSkipHoursAndTracker();
    testLowBatteryPausePolicy();
    {
        // v5 -> v6 hard migration: clears legacy username/password/token from
        // memory and rewrites the file on disk without them, preserves
        // ultraNxEnabled, and sets ultraNxLegacyMigrationNotice.
        cleanup();
        std::ofstream out(SettingsPath, std::ios::binary | std::ios::trunc);
        out << R"({
            "version": 5,
            "ultranx_enabled": true,
            "catalog_ultranx_only": true,
            "ultranx_preference": "ultranx",
            "ultranx_username": "alice",
            "ultranx_password": "secret",
            "ultranx_access_token": "old.jwt.token"
        })";
        out.close();

        AppSettings settings(SettingsPath, LegacyPath);
        std::string error;
        assert(settings.load(error));
        const AppSettingsData& v = settings.get();
        assert(v.ultraNxEnabled);
        assert(v.catalogUltraNxOnly);
        assert(v.ultraNxPreference == pipensx::UltraNxSourcePreference::PreferUltraNx);
        assert(v.ultraNxDeviceToken.empty());
        assert(v.ultraNxDeviceSn.empty());
        assert(v.ultraNxLegacyMigrationNotice);
        assert(!v.hasUltraNxAuth());

        std::ifstream migratedIn(SettingsPath, std::ios::binary);
        std::string migratedText((std::istreambuf_iterator<char>(migratedIn)),
                                 std::istreambuf_iterator<char>());
        assert(migratedText.find("\"version\": 6") != std::string::npos);
        assert(migratedText.find("ultranx_username") == std::string::npos);
        assert(migratedText.find("ultranx_password") == std::string::npos);
        assert(migratedText.find("ultranx_access_token") == std::string::npos);
        assert(migratedText.find("old.jwt.token") == std::string::npos);

        // Companion JSON never exposes deviceToken and rejects legacy fields.
        AppSettingsData paired;
        paired.ultraNxEnabled = true;
        paired.ultraNxDeviceToken = "secret-dev-token";
        paired.ultraNxDeviceSn = "APP-1234567890AB";
        const std::string cjson = companionSettingsJson(paired);
        assert(cjson.find("secret-dev-token") == std::string::npos);
        assert(cjson.find("ultraNxDeviceToken") == std::string::npos);
        assert(cjson.find("\"ultraNxConfigured\":true") != std::string::npos);
        assert(cjson.find("\"ultraNxDeviceSn\":\"APP-1234567890AB\"") != std::string::npos);
        assert(!applyCompanionSettingsPatch(paired, "{\"ultraNxUsername\":\"bob\"}", error));
        assert(!applyCompanionSettingsPatch(paired, "{\"ultraNxPassword\":\"pw\"}", error));
    }
    cleanup();
    cleanup();
    {
        AppSettings settings(SettingsPath, LegacyPath);
        assert(settings.get().lastCollectionsRefreshWallSec == 0);
        auto values = settings.get();
        values.lastCollectionsRefreshWallSec = 1700000123;
        std::string error;
        assert(settings.update(values, error));
        AppSettings restored(SettingsPath, LegacyPath);
        assert(restored.load(error));
        assert(restored.get().lastCollectionsRefreshWallSec == 1700000123);
    }
    std::puts("app settings tests passed");
    return 0;
}
