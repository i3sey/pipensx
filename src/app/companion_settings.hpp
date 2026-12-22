#pragma once

#include "app_settings.hpp"
#include "download_manager.hpp"

#include <string>

extern "C" {
#include "../core/util.h"
}

namespace pipensx {

// Whitelist JSON for the web companion Settings tab. Secrets are flags, not
// values. Used by GET /api/settings and as the PATCH response body.
std::string companionSettingsJson(const AppSettingsData& values);

// Provider id as it appears in companion JSON ("torbox", "torrserver",
// "realdebrid", "alldebrid"). Shared with the live state frame so the web
// sidebar and the settings whitelist never spell a provider differently.
const char* debridProviderJson(DebridProviderKind value);

// Partial update of the companion whitelist. Unknown keys fail. Empty string
// on torboxApiKey / realdebridApiKey / alldebridApiKey clears. Omitted keys
// are left alone.
bool applyCompanionSettingsPatch(AppSettingsData& values,
                                 const std::string& jsonBody,
                                 std::string& error);

// Runtime side effects SettingsView already applies after persist. Catalog
// URL/filter only live in AppSettings — refresh stays a console action.
inline void applyCompanionSettingsRuntime(const AppSettingsData& values,
                                          DownloadManager& manager) {
    manager.setMaxActiveDownloads(values.maxActiveDownloads);
    manager.setTorrentingEnabled(values.torrentingEnabled);
    manager.setLiveSeedingEnabled(values.liveSeedingEnabled);
    manager.setPreferMse(values.preferMse);
    manager.setSlowSkipHours(values.slowSkipHours);
    manager.setInstallTarget(values.installLocation ==
                                     InstallLocation::SystemMemory
                                 ? install::InstallStorageTarget::Nand
                                 : install::InstallStorageTarget::SdCard);
    manager.setNcaVerifyMode(
        values.ncaVerification == NcaVerificationMode::Off
            ? install::NcaVerifyMode::Off
            : (values.ncaVerification == NcaVerificationMode::Block
                   ? install::NcaVerifyMode::Block
                   : install::NcaVerifyMode::Warn));
    manager.setTorboxApiKey(values.torboxApiKey);
    manager.setTorrserverUrl(values.torrserverUrl);
    manager.setRealdebridApiKey(values.realdebridApiKey);
    manager.setAlldebridApiKey(values.alldebridApiKey);
    manager.setDebridlinkApiKey(values.debridlinkApiKey);
    manager.setPremiumizeApiKey(values.premiumizeApiKey);
    manager.setUltraNxCredentials(values.ultraNxUsername,
                                  values.ultraNxPassword,
                                  values.ultraNxAccessToken);
    manager.setActiveDebridProvider(values.debridProvider);
    manager.setKeepUncachedDebrid(values.keepUncachedDebrid);
    applyProxySetting(values.proxyUrl);
    telemetry_set_enabled(values.extendedTelemetry ? 1 : 0);
}

}  // namespace pipensx
