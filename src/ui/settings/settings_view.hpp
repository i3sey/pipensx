#pragma once

// Settings hub: a section rail on the left (General, Downloads, Source,
// Network, Catalog, Storage, System) and the selected section's panel on the
// right. Replaces the former long SettingsView list plus the Advanced,
// Storage Manager and Network Health sub-pages, whose logic now lives in the
// panels (settings_panels.hpp) — moved, not changed.
//
// B from a panel returns to this rail; a second B is consumed by MainFrame
// and lands on the Settings top tab.

#include <atomic>
#include <functional>
#include <memory>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/catalog_service.hpp"
#include "app/download_manager.hpp"
#include "app/game_metadata_service.hpp"
#include "app/installed_title_service.hpp"
#include "app/update_service.hpp"
#include "app/web_server.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/debrid_ui.hpp"
#include "ui/first_run_view.hpp"
#include "ui/i18n.hpp"
#include "ui/onboarding_view.hpp"
#include "ui/settings/settings_panels.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

class SettingsView : public brls::Box {
public:
    SettingsView(AppSettings* settings, DownloadManager* manager,
                 CatalogService* catalog, GameMetadataService* metadata,
                 InstalledTitleService* installed, UpdateService* updater = nullptr,
                 WebServer* webServer = nullptr,
                 std::function<void()> onMetadataRefreshed = {},
                 std::function<void(bool)> onShowHomeTab = {},
                 std::string ipAddress = {},
                 UltraNxIndexService* ultraNxIndex = nullptr,
                 std::function<void(bool)> onCatalogUltraNxOnlyChanged = {})
        : brls::Box(brls::Axis::ROW), settings_(settings), manager_(manager),
          catalog_(catalog), metadata_(metadata), installed_(installed),
          updater_(updater), webServer_(webServer),
          ultraNxIndex_(ultraNxIndex),
          onMetadataRefreshed_(std::move(onMetadataRefreshed)),
          onShowHomeTab_(std::move(onShowHomeTab)),
          onCatalogUltraNxOnlyChanged_(
              std::move(onCatalogUltraNxOnlyChanged)),
          ipAddress_(std::move(ipAddress)),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        setGrow(1);
        setAlignItems(brls::AlignItems::STRETCH);

        sidebar_ = new SettingsSidebar([this](SettingsSection section) {
            showSection(section);
        });
        addView(sidebar_);

        host_ = new brls::Box(brls::Axis::COLUMN);
        host_->setGrow(1);
        host_->registerAction(
            "", brls::BUTTON_B,
            [this](brls::View*) {
                if (brls::Application::getInputType() ==
                        brls::InputType::TOUCH ||
                    viewContains(sidebar_,
                                 brls::Application::getCurrentFocus()))
                    return false;
                brls::Application::giveFocus(sidebar_->item(activeSection_));
                return true;
            },
            /*hidden=*/true, /*allowRepeating=*/false, brls::SOUND_BACK);
        addView(host_);

        panels_[static_cast<size_t>(SettingsSection::General)] =
            new GeneralPanel(settings_, onShowHomeTab_);
        host_->addView(panels_[0]);
        sidebar_->setActive(SettingsSection::General);
    }

    ~SettingsView() override {
        alive_->store(false);
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        // The console may have joined/left Wi-Fi, and the first-run
        // chooser / provider link screens are stacked activities above this
        // tab — re-read persisted state whenever the tab comes back.
        applyValues();
    }

    // Switch to a section as if its rail item had been focused (used by the
    // PC tests to pin the non-default panels).
    void selectSection(SettingsSection section) {
        showSection(section);
        brls::Application::giveFocus(sidebar_->item(section));
    }

private:
    SettingsPanel* ensurePanel(SettingsSection section) {
        const size_t idx = static_cast<size_t>(section);
        if (panels_[idx])
            return panels_[idx];
        SettingsPanel* created = nullptr;
        switch (section) {
            case SettingsSection::General:
                created = new GeneralPanel(settings_, onShowHomeTab_);
                break;
            case SettingsSection::Downloads:
                created = new DownloadsPanel(settings_, manager_);
                break;
            case SettingsSection::Source:
                created = source_ = new SourcePanel(
                    settings_, manager_, [this] { openDownloadSource(); },
                    ultraNxIndex_, [this] { openNativeWizard(); });
                break;
            case SettingsSection::Network:
                created = new NetworkPanel(settings_, manager_, webServer_,
                                           ipAddress_);
                break;
            case SettingsSection::Catalog:
                created = new CatalogPanel(settings_, catalog_, metadata_,
                                           alive_, onMetadataRefreshed_,
                                           onCatalogUltraNxOnlyChanged_);
                break;
            case SettingsSection::Storage:
                created = new StoragePanel(manager_, metadata_, alive_);
                break;
            case SettingsSection::System:
                created = new SystemPanel(settings_, manager_, catalog_,
                                          metadata_, installed_, updater_,
                                          alive_, [this] { applyValues(); });
                break;
        }
        panels_[idx] = created;
        created->setVisibility(section == activeSection_
                                   ? brls::Visibility::VISIBLE
                                   : brls::Visibility::GONE);
        host_->addView(created);
        return created;
    }

    void showSection(SettingsSection section) {
        if (section == activeSection_)
            return;
        activeSection_ = section;
        sidebar_->setActive(section);
        ensurePanel(section);
        for (size_t i = 0; i < kSettingsSectionCount; ++i) {
            if (!panels_[i])
                continue;
            panels_[i]->setVisibility(
                i == static_cast<size_t>(section)
                    ? brls::Visibility::VISIBLE
                    : brls::Visibility::GONE);
        }
        panels_[static_cast<size_t>(section)]->onShown();
    }

    // Re-sync every panel's cells from persisted settings, and push the
    // settings that affect the engine down into the manager. Called after a
    // factory reset (System panel) and after a first-run chooser round-trip.
    void applyValues() {
        const AppSettingsData& values = settings_->get();
        for (size_t i = 0; i < kSettingsSectionCount; ++i) {
            if (panels_[i])
                panels_[i]->applyValues();
        }
        manager_->setTorrentingEnabled(values.torrentingEnabled);
        manager_->setLiveSeedingEnabled(values.liveSeedingEnabled);
        manager_->setPreferMse(values.preferMse);
        manager_->setSlowSkipHours(values.slowSkipHours);
        manager_->setTorboxApiKey(values.torboxApiKey);
        manager_->setTorrserverUrl(values.torrserverUrl);
        manager_->setRealdebridApiKey(values.realdebridApiKey);
        manager_->setAlldebridApiKey(values.alldebridApiKey);
        manager_->setDebridlinkApiKey(values.debridlinkApiKey);
        manager_->setPremiumizeApiKey(values.premiumizeApiKey);
        manager_->setActiveDebridProvider(values.debridProvider);
        manager_->setKeepUncachedDebrid(values.keepUncachedDebrid);
        if (source_)
            source_->refreshDetail();
        if (onCatalogUltraNxOnlyChanged_)
            onCatalogUltraNxOnlyChanged_(values.catalogUltraNxOnly);
    }

    // Opens the same chooser the app shows on first launch, then follows the
    // same post-choice step (the provider link screen) when the picked source
    // still has no key. B pops back to Settings without changing anything.
    void openDownloadSource() {
        if (isEshopAppletMode()) {
            showFullAppOnlyDialog();
            return;
        }
        auto alive = alive_;
        OnboardingCallbacks cbs;
        cbs.onDismiss = [this, alive] {
            if (alive->load())
                applyValues();
        };
        cbs.onSourceConfigured =
            [this, alive](DebridProviderKind provider, bool torrenting,
                          bool /*betaOptIn*/) {
                if (!alive->load())
                    return;
                applyValues();
                const auto vals = settings_->get();
                const bool needUltraNxLogin =
                    vals.ultraNxEnabled && vals.ultraNxAccessToken.empty() &&
                    ultraNxIndex_ != nullptr;
                const bool needDebridLink =
                    !torrenting &&
                    provider != DebridProviderKind::UltraNx &&
                    activeDebridKey(vals).empty();
                if (vals.ultraNxEnabled && ultraNxIndex_ &&
                    ultraNxIndex_->count() == 0) {
                    loadOrRefreshUltraNxIndexAsync(
                        settings_, ultraNxIndex_,
                        /*refreshOnMiss=*/!needUltraNxLogin, alive_,
                        [this, alive](bool, const std::string&) {
                            if (alive->load())
                                applyValues();
                        });
                }
                if (needUltraNxLogin) {
                    brls::Application::pushActivity(
                        new UltraNxAccountActivity(
                            settings_, manager_, ultraNxIndex_,
                            [this, alive] {
                                if (alive->load())
                                    applyValues();
                            },
                            /*closeOnSignIn=*/true));
                }
                if (needDebridLink)
                    DebridLinkView::push(settings_, manager_, provider);
            };
        pushOnboarding(settings_, manager_, ultraNxIndex_,
                       OnboardingMode::SourceWizardOnly, std::move(cbs));
    }

    void openNativeWizard() {
        if (isEshopAppletMode()) {
            showFullAppOnlyDialog();
            return;
        }
        auto alive = alive_;
        OnboardingCallbacks cbs;
        cbs.onDismiss = [this, alive] {
            if (alive->load()) {
                applyValues();
                if (source_)
                    source_->onShown();
            }
        };
        pushOnboarding(settings_, manager_, ultraNxIndex_,
                       OnboardingMode::NativeWizardOnly, std::move(cbs));
    }

    AppSettings* settings_;
    DownloadManager* manager_;
    CatalogService* catalog_ = nullptr;
    GameMetadataService* metadata_ = nullptr;
    InstalledTitleService* installed_ = nullptr;
    UpdateService* updater_ = nullptr;
    WebServer* webServer_ = nullptr;
    UltraNxIndexService* ultraNxIndex_ = nullptr;
    std::function<void()> onMetadataRefreshed_;
    std::function<void(bool)> onShowHomeTab_;
    std::function<void(bool)> onCatalogUltraNxOnlyChanged_;
    std::string ipAddress_;
    std::shared_ptr<std::atomic<bool>> alive_;
    SettingsSidebar* sidebar_ = nullptr;
    brls::Box* host_ = nullptr;
    SettingsPanel* panels_[kSettingsSectionCount] = {};
    SourcePanel* source_ = nullptr;
    SettingsSection activeSection_ = SettingsSection::General;
};

}  // namespace pipensx::ui
