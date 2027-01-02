#include "app/add_release.hpp"
#include "app/app_settings.hpp"
#include "app/archive_service.hpp"
#include "app/catalog_service.hpp"
#include "app/catalog_refresh.hpp"
#include "app/companion_settings.hpp"
#include "app/download_manager.hpp"
#include "app/eshop_override_service.hpp"
#include "app/identity_service.hpp"
#include "app/user_collections_service.hpp"
#include "app/game_metadata_service.hpp"
#include "app/game_update_install.hpp"
#include "app/game_update_service.hpp"
#include "app/ultranx_client.hpp"
#include "app/installed_title_service.hpp"
#include "app/magnet_resolver.hpp"
#include "app/nro_relocation.h"
#include "app/stream_ram_budget.hpp"
#include "app/storage_manager.hpp"
#include "app/switch_clock_sync.hpp"
#include "app/switch_deploy.hpp"
#include "app/task_files.hpp"
#include "install/system_cleanup.hpp"
#include "app/update_service.hpp"
#include "app/ui_thread_call.hpp"
#include "app/web_server.hpp"
#include "platform/switch_backlight.hpp"
#include "platform/switch_crashlog.h"
#include "install/package_stream.hpp"
#include "platform/switch_performance.hpp"
#include "platform/thread_affinity.hpp"
#include "platform/switch_runtime.h"

extern "C" {
#include "core/dht.h"
#include "core/util.h"
}

#include <borealis.hpp>
#include <borealis/extern/nlohmann/json.hpp>
#include <curl/curl.h>
#include <switch.h>
#include <switch-ipcext.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

#include "ui/catalog/catalog_view.hpp"
#include "ui/catalog/collections_tab.hpp"
#include "ui/homebrew/homebrew_view.hpp"
#include "ui/sysmodules/sysmodules_view.hpp"
#include "ui/retro/retro_view.hpp"
#include "ui/common/async_image.hpp"
#include "ui/common/burn_in_saver.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/common/web_qr.hpp"
#include "ui/first_run_view.hpp"
#include "ui/onboarding_view.hpp"
#include "ui/home/home_view.hpp"
#include "ui/i18n.hpp"
#include "ui/main_frame.hpp"
#include "ui/downloads/downloads_view.hpp"
#include "ui/downloads/native_downloads_view.hpp"
#include "ui/downloads/task_files_activity.hpp"
#include "ui/installed/installed_view.hpp"
#include "ui/installed/my_games_view.hpp"
#include "ui/pending_debrid_view.hpp"
#include "ui/settings/about_view.hpp"
#include "ui/settings/help_view.hpp"
#include "ui/settings/settings_view.hpp"
#include "ui/theme.hpp"
#include "app/display_policy.hpp"
#include "app/download_power_policy.hpp"
#include "app/autorun_service.hpp"
#include "ui/detail/autorun_post_install_dialog.hpp"

using pipensx::AppSettings;
using pipensx::ArchiveInspection;
using pipensx::ArchiveService;
using pipensx::AutorunService;
using pipensx::GameUpdateResult;
using pipensx::CatalogService;
using pipensx::CatalogSnapshot;
using pipensx::CatalogEntry;
using pipensx::GameMetadata;
using pipensx::GameMetadataIndexSnapshot;
using pipensx::DownloadManager;
using pipensx::SwitchDeployService;
using pipensx::PortUninstallService;
using pipensx::GameMetadataService;
using pipensx::MetadataSnapshot;
using pipensx::GameUpdateService;
using pipensx::InstalledTitleService;
using pipensx::FavoritesService;
using pipensx::IdentityService;
using pipensx::UserCollectionsService;
using pipensx::SwitchPerformanceController;
using pipensx::UpdateService;
using pipensx::WebServer;

using namespace pipensx::ui;

namespace {

constexpr auto kCompanionSettingsTimeout = std::chrono::seconds(5);

std::string shortenDialogFilename(const std::string& raw,
                                  std::size_t maxCodePoints = 48) {
    const std::size_t sep = raw.find_last_of("/\\");
    const std::string base =
        (sep == std::string::npos || sep + 1 >= raw.size())
            ? raw
            : raw.substr(sep + 1);
    std::vector<std::size_t> offsets;
    for (std::size_t i = 0; i < base.size(); ++i) {
        if ((static_cast<unsigned char>(base[i]) & 0xC0) != 0x80)
            offsets.push_back(i);
    }
    if (offsets.size() <= maxCodePoints || maxCodePoints < 10)
        return base;
    const std::size_t headChars = (maxCodePoints - 3) / 2;
    const std::size_t tailChars = maxCodePoints - 3 - headChars;
    const std::size_t headBytes = offsets[headChars];
    const std::size_t tailBytes = offsets[offsets.size() - tailChars];
    return base.substr(0, headBytes) + "..." + base.substr(tailBytes);
}

bool runOnUiThread(const std::function<void()>& fn) {
    return pipensx::dispatchUiCall(
        [](std::function<void()> callback) { brls::sync(std::move(callback)); },
        fn, kCompanionSettingsTimeout, &gUiShuttingDown);
}

constexpr const char* BundledCatalogPath =
    "romfs:/catalog/switch_games.json.zst";
constexpr const char* InstalledNroPath =
    "sdmc:/switch/pipensx/pipensx.nro";
constexpr const char* RelocationBackupPath =
    "sdmc:/switch/pipensx/pipensx.nro.relocation-backup";

// Watchdog ANR dumps name the deploy phase verbatim so a triage grep can
// tell "install/commit in flight" from "idle" without decoding an int.
const char* anrDeployPhaseName(int phase) {
    switch (static_cast<pipensx::SwitchDeployPhase>(phase)) {
        case pipensx::SwitchDeployPhase::Idle:               return "idle";
        case pipensx::SwitchDeployPhase::Preparing:          return "preparing";
        case pipensx::SwitchDeployPhase::Copying:            return "copying";
        case pipensx::SwitchDeployPhase::Extracting:         return "extracting";
        case pipensx::SwitchDeployPhase::InstallingPackages: return "installing_packages";
        case pipensx::SwitchDeployPhase::CommittingPackage:  return "committing_package";
        case pipensx::SwitchDeployPhase::Completed:          return "completed";
        case pipensx::SwitchDeployPhase::Failed:             return "failed";
        case pipensx::SwitchDeployPhase::Cancelled:          return "cancelled";
    }
    return "unknown";
}

// AppSettingsData::language -> the borealis locale to load. LOCALE_AUTO makes
// SwitchPlatform read the console's system language, so a Russian console gets
// a Russian UI with no user action; anything we do not ship a locale directory
// for falls back to en-US per key.
// Joins on scope exit so an exception between spawn and the explicit join
// unwinds cleanly instead of hitting std::terminate in ~thread().
struct ThreadJoiner {
    std::thread thread;
    ~ThreadJoiner() {
        if (thread.joinable())
            thread.join();
    }
};

// Keep heavy startup background workers off the UI thread's core (core 0)
// and below UI priority (0x2C) so Horizon OS does not starve rendering or
// input while catalog/metadata parsing and installed-title IPC run.
void configureStartupWorkerThread(int preferredCoreOrdinal, u32 priority) {
    pipensx::configureBackgroundThread(preferredCoreOrdinal, priority);
}

const std::string& borealisLocaleFor(const std::string& language) {
    if (language == "ru")
        return brls::LOCALE_RU;
    if (language == "en-US")
        return brls::LOCALE_EN_US;
    if (language == "pt-BR")
        return brls::LOCALE_PT_BR;
    if (language == "fr")
        return brls::LOCALE_FR;
    if (language == "es")
        return brls::LOCALE_ES;
    if (language == "zh-CN")
        return brls::LOCALE_ZH_CN;
    if (language == "it")
        return brls::LOCALE_IT;
    if (language == "ko")
        return brls::LOCALE_Ko;
    return brls::LOCALE_AUTO;
}

class MainActivity : public brls::Activity {
public:
    MainActivity(DownloadManager* manager, CatalogService* catalog,
                 GameMetadataService* metadata,
                 InstalledTitleService* installed, AppSettings* settings,
                 UpdateService* updater, FavoritesService* favorites,
                 WebServer* webServer, SwitchDeployService* deploy,
                 GameUpdateService* gameUpdates,
                 PortUninstallService* portUninstall,
                 AutorunService* autorun = nullptr,
                 ArchiveService* archive = nullptr,
                 InstalledView::RestoreStartedCallback onRestoreStarted = {},
                 pipensx::UltraNxIndexService* ultraNxIndex = nullptr,
                 IdentityService* identity = nullptr,
                 UserCollectionsService* userCollections = nullptr)
        : manager_(manager), catalog_(catalog), metadata_(metadata),
          installed_(installed), settings_(settings), updater_(updater),
          favorites_(favorites), webServer_(webServer),
          deploy_(deploy), gameUpdates_(gameUpdates),
          portUninstall_(portUninstall), autorun_(autorun),
          archive_(archive), ultraNxIndex_(ultraNxIndex),
          identity_(identity), userCollections_(userCollections),
          onRestoreStarted_(std::move(onRestoreStarted)) {
        auto* tabs = new pipensx::ui::MainFrame();
        using pipensx::ui::NavIconType;
        using pipensx::CatalogSection;
        tabs->addNavTab(tr("pipensx/nav/home"), NavIconType::Home,
                        [this, manager, catalog, metadata, installed, settings,
                         favorites, deploy, tabs] {
            return new pipensx::ui::HomeView(
                manager, catalog, metadata, installed, settings, favorites,
                deploy, [tabs] {
                    tabs->focusTab(NavIconType::Catalog);
                    if (auto* catalogView = dynamic_cast<pipensx::ui::CatalogView*>(
                            tabs->tabView(NavIconType::Catalog)))
                        catalogView->openSearchKeyboard();
                });
        });
        tabs->addNavTab(tr("pipensx/nav/games"), NavIconType::Catalog,
                        [this, manager, catalog, metadata, installed,
                         settings, favorites, deploy, portUninstall,
                         ultraNxIndex = ultraNxIndex_,
                         identity = identity_,
                         userCollections = userCollections_, tabs] {
            return new CatalogView(manager, catalog, metadata, installed,
                                   settings,
                                   [tabs] {
                                       tabs->focusTab(NavIconType::Downloads);
                                   },
                                   favorites, deploy, CatalogSection::Games, {},
                                   [this] { refreshUpdateBadge(); },
                                   nullptr, portUninstall, ultraNxIndex,
                                   identity, userCollections);
        });
        tabs->addNavTab(tr("pipensx/nav/collections"), NavIconType::Collections,
                        [manager, catalog, metadata, installed, settings,
                         favorites, deploy, autorun = autorun_, portUninstall,
                         ultraNxIndex = ultraNxIndex_,
                         identity = identity_,
                         userCollections = userCollections_] {
            CollectionUiContext ctx;
            ctx.manager = manager;
            ctx.catalog = catalog;
            ctx.metadata = metadata;
            ctx.installed = installed;
            ctx.settings = settings;
            ctx.favorites = favorites;
            ctx.deploy = deploy;
            ctx.autorun = autorun;
            ctx.portUninstall = portUninstall;
            ctx.ultraNxIndex = ultraNxIndex;
            ctx.identity = identity;
            ctx.userCollections = userCollections;
            return new pipensx::ui::CollectionsTabView(std::move(ctx));
        });
        tabs->addNavTab(tr("pipensx/nav/ports"), NavIconType::Ports,
                        [this, manager, catalog, metadata, installed,
                         settings, favorites, deploy, portUninstall,
                         identity = identity_,
                         userCollections = userCollections_, tabs] {
            return new CatalogView(manager, catalog, metadata, installed,
                                   settings,
                                   [tabs] {
                                       tabs->focusTab(NavIconType::Downloads);
                                   },
                                   favorites, deploy, CatalogSection::Ports,
                                   [tabs] {
                                       tabs->focusTab(NavIconType::Catalog);
                                   },
                                   [this] { refreshUpdateBadge(); },
                                   nullptr, portUninstall, nullptr,
                                   identity, userCollections);
        });
        tabs->addNavTab(tr("pipensx/nav/retro"), NavIconType::Retro,
                        [manager, settings, metadata] {
            return new pipensx::ui::RetroView(manager->rootPath(), "sdmc:", settings, metadata, manager);
        });
        tabs->addNavTab(tr("pipensx/nav/homebrew"), NavIconType::Homebrew,
                        [manager, settings, metadata] {
            return new pipensx::ui::HomebrewView(manager->rootPath(), "sdmc:", settings, metadata);
        });
        tabs->addNavTab(tr("pipensx/nav/sysmodules"), NavIconType::Sysmodules,
                        [manager, settings] {
            return new pipensx::ui::SysmodulesView(manager->rootPath(), "sdmc:", settings);
        });
        tabs->addNavTab(tr("pipensx/nav/autorun"), NavIconType::AutoRun,
                        [this, manager, catalog, metadata, installed,
                         settings, favorites, deploy, autorun = autorun_,
                         portUninstall, identity = identity_,
                         userCollections = userCollections_, tabs] {
            return new CatalogView(manager, catalog, metadata, installed,
                                   settings,
                                   [tabs] {
                                       tabs->focusTab(NavIconType::Downloads);
                                   },
                                   favorites, deploy, CatalogSection::AutoRun,
                                   [tabs] {
                                       tabs->focusTab(NavIconType::Catalog);
                                   },
                                   [this] { refreshUpdateBadge(); },
                                   autorun, portUninstall, nullptr,
                                   identity, userCollections);
        });
        tabs->addSeparator();
        tabs->addNavTab(tr("pipensx/nav/downloads"), NavIconType::Downloads,
                        [manager, metadata, settings, deploy, catalog]() -> brls::View* {
            if (isEshopAppletMode())
                return new pipensx::ui::NativeDownloadsView(settings, catalog, metadata);
            return new MainView(manager, metadata, settings, deploy, catalog);
        });
        tabs->addNavTab(tr("pipensx/nav/installed"), NavIconType::Installed,
                        [installed, manager, metadata, settings, catalog,
                         gameUpdates, tabs, favorites, deploy,
                         portUninstall = portUninstall_,
                         archive = archive_,
                         ultraNxIndex = ultraNxIndex_,
                         onRestoreStarted = onRestoreStarted_] {
            return new MyGamesView([=](size_t section) -> brls::View* {
                if (section == 2)
                    return new HomebrewView(
                        manager->rootPath(), "sdmc:", settings, metadata, true,
                        [tabs] {
                            tabs->focusTab(NavIconType::Settings);
                            if (auto* sv = dynamic_cast<SettingsView*>(
                                    tabs->tabView(NavIconType::Settings))) {
                                sv->selectSection(SettingsSection::System);
                            }
                        });
                if (section == 3)
                    return retroLibraryView(
                        std::make_shared<pipensx::RetroRomStore>(manager->rootPath(), "sdmc:"),
                        std::make_shared<pipensx::RetroEmulatorInstaller>("sdmc:"), manager,
                        metadata, settings);
                auto* view = new InstalledView(installed, manager, metadata,
                                               settings, catalog, gameUpdates,
                                               true, favorites, deploy,
                                               portUninstall, section == 1,
                                               archive, onRestoreStarted,
                                               ultraNxIndex);
                view->setOnUpdateCount([tabs](size_t count) {
                    tabs->setUpdateCountBadge(count);
                });
                return view;
            }, isEshopAppletMode());
        }, true);
        tabs->addNavTab(tr("pipensx/nav/settings"), NavIconType::Settings,
                        [this, settings, manager, catalog, metadata,
                         installed, updater, webServer,
                         ultraNxIndex = ultraNxIndex_, tabs] {
            return new SettingsView(settings, manager, catalog, metadata,
                                    installed, updater, webServer,
                                    [this] { refreshUpdateBadge(); },
                                    [tabs](bool show) {
                tabs->setNavTabVisible(NavIconType::Home, show);
            }, {}, ultraNxIndex,
                                    [tabs](bool ultraNxOnly) {
                const bool show = !isEshopAppletMode() && !ultraNxOnly;
                tabs->setNavTabVisible(NavIconType::Ports, show);
                tabs->setNavTabVisible(NavIconType::Retro, show);
            });
        });
        tabs->addNavTab(tr("pipensx/nav/help"), NavIconType::Help,
                        [manager, catalog, metadata, installed] {
            return new HelpView(manager, catalog, metadata, installed);
        });
        tabs->addNavTab(tr("pipensx/nav/about"), NavIconType::About,
                        [settings, manager, ultraNxIndex, tabs] {
            return new AboutView([settings, manager, ultraNxIndex, tabs] {
                pipensx::ui::OnboardingCallbacks cbs;
                cbs.onOpenNativeInstall = [tabs] {
                    if (tabs)
                        tabs->selectTabByName("sysmodules", true);
                };
                cbs.onSourceConfigured =
                    [settings, manager, ultraNxIndex, tabs](
                        pipensx::DebridProviderKind provider, bool torrenting,
                        bool /*betaOptIn*/) {
                        const auto vals = settings->get();
                        if (tabs) {
                            const bool show =
                                !isEshopAppletMode() && !vals.catalogUltraNxOnly;
                            tabs->setNavTabVisible(NavIconType::Ports, show);
                            tabs->setNavTabVisible(NavIconType::Retro, show);
                        }
                        const bool needUltraNxLogin =
                            vals.ultraNxEnabled && !vals.hasUltraNxAuth();
                        const bool needDebridLink =
                            !torrenting &&
                            provider != pipensx::DebridProviderKind::UltraNx;
                        if (needUltraNxLogin) {
                            brls::Application::pushActivity(
                                new pipensx::ui::UltraNxAccountActivity(
                                    settings, manager, ultraNxIndex, {},
                                    /*closeOnSignIn=*/true));
                        }
                        if (needDebridLink)
                            pipensx::ui::DebridLinkView::push(
                                settings, manager, provider);
                    };
                pipensx::ui::pushOnboarding(
                    settings, manager, ultraNxIndex,
                    pipensx::ui::OnboardingMode::WhatsNew, std::move(cbs));
            });
        });
        const bool eshopMode = isEshopAppletMode();
        const bool showPortsAndRetro =
            !eshopMode && !settings->get().catalogUltraNxOnly;
        tabs->setNavTabVisible(NavIconType::Home,
                               settings->get().showHomeTab);
        tabs->setNavTabVisible(NavIconType::Ports, showPortsAndRetro);
        tabs->setNavTabVisible(NavIconType::Retro, showPortsAndRetro);
        tabs->setNavTabVisible(NavIconType::AutoRun, false);
        if (eshopMode) {
            tabs->setNavTabVisible(NavIconType::Homebrew, false);
            tabs->setNavTabVisible(NavIconType::Sysmodules, false);
            tabs->setNavTabVisible(NavIconType::Help, false);
            tabs->setNavTabVisible(NavIconType::About, false);
            tabs->setEshopBadgeVisible(true);
        }
        tabs_ = tabs;
        if (eshopMode)
            refreshEshopBannerAsync();
        refreshUpdateBadge();
        frame_ = new brls::AppletFrame(tabs);
        frame_->setTitle(tr("pipensx/app/title"));
        tabs->attachStorageFooter(manager, frame_);
        frame_->setHeaderVisibility(brls::Visibility::GONE);
        frame_->registerAction("", brls::BUTTON_B,
                               [](brls::View*) { return false; },
                               /*hidden=*/true);
    }

    void refreshEshopBannerAsync() {
        if (!tabs_ || !settings_ || !isEshopAppletMode())
            return;
        const pipensx::AppSettingsData vals = settings_->get();
        const std::string tsUrl = vals.torrserverUrl;
        const bool unxReady = vals.ultraNxEnabled && vals.hasUltraNxAuth();
        auto alive = alive_;
        brls::async([this, alive, tsUrl, unxReady] {
            pipensx::NativeInstallService svc;
            const auto st = svc.inspectInstallStatus();
            pipensx::NativeSysmoduleLiveStatus live;
            std::string err;
            svc.probeLiveStatus(live, err);
            std::string banner;
            if (!st.exefsInstalled) {
                banner = tr("pipensx/eshop/banner_sysmodule_missing");
            } else if (!live.reachable) {
                banner = tr("pipensx/eshop/banner_sysmodule_stopped");
            } else if (tsUrl.empty() && !unxReady) {
                banner = tr("pipensx/eshop/banner_torrserver_missing");
            } else if (!tsUrl.empty() && !live.torrserverOk && !unxReady) {
                banner = tr("pipensx/eshop/banner_torrserver_offline");
            }
            brls::sync([this, alive, banner = std::move(banner)] {
                if (alive->load() && tabs_)
                    tabs_->setEshopBanner(banner);
            });
        });
    }

    // The installed scan runs off-thread so the first frame is not blocked.
    // Call again when that scan lands: titles() is empty in the constructor
    // and availableUpdateCount would otherwise keep the sidebar chip at 0
    // until the user opens the Installed tab (which constructs InstalledView).
    void refreshUpdateBadge() {
        if (!tabs_ || !gameUpdates_ || !installed_ || !settings_)
            return;
        const std::vector<pipensx::InstalledTitle> titles = installed_->titles();
        if (!titles.empty()) {
            std::string saveError;
            gameUpdates_->checkAll(titles, installed_->generation(),
                                   settings_->get().lastMetadataRefreshMs,
                                   saveError);
            if (!saveError.empty())
                diagnostic_error("game_updates", "save", "error=%s",
                                 saveError.c_str());
        }
        tabs_->setUpdateCountBadge(gameUpdates_->availableCount(titles));
    }

    void refreshLoadedData() {
        if (!tabs_)
            return;
        if (auto* home = dynamic_cast<pipensx::ui::HomeView*>(
                tabs_->tabView(pipensx::ui::NavIconType::Home)))
            home->refreshData();
        if (auto* games = dynamic_cast<pipensx::ui::CatalogView*>(
                tabs_->tabView(pipensx::ui::NavIconType::Catalog)))
            games->onSourcesPublished();
        if (auto* cols = dynamic_cast<pipensx::ui::CollectionsTabView*>(
                tabs_->tabView(pipensx::ui::NavIconType::Collections)))
            cols->refreshIfStale();
        if (auto* ports = dynamic_cast<pipensx::ui::CatalogView*>(
                tabs_->tabView(pipensx::ui::NavIconType::Ports)))
            ports->onSourcesPublished();
        if (auto* autorun = dynamic_cast<pipensx::ui::CatalogView*>(
                tabs_->tabView(pipensx::ui::NavIconType::AutoRun)))
            autorun->onSourcesPublished();
        refreshUpdateBadge();
    }

    // Called when a task reaches Installed: the installed scan and the
    // game-update results both go stale the moment the title version changes,
    ~MainActivity() override {
        alive_->store(false);
        if (installed_)
            installed_->requestCancel();
        if (installedRefreshThread_.joinable())
            installedRefreshThread_.join();
    }

    pipensx::ui::MainFrame* mainFrame() const { return tabs_; }

    // so refresh the scan off-thread and re-check the update results — this
    // is what drops an installed update from the Updates list and the
    // sidebar badge without the user touching anything.
    void refreshInstalledAndRecheck() {
        if (gUiShuttingDown.load(std::memory_order_relaxed) ||
            !gameUpdates_ || !installed_ || !settings_ ||
            installedRefreshInFlight_)
            return;
        if (installedRefreshThread_.joinable())
            installedRefreshThread_.join();
        installedRefreshInFlight_ = true;
        auto alive = alive_;
        InstalledTitleService* installed = installed_;
        installedRefreshThread_ = std::thread([this, alive, installed] {
            configureStartupWorkerThread(2, 0x3A);
            std::string error;
            const bool ok = installed->refresh(error);
            if (!alive->load())
                return;
            brls::sync([this, alive, ok, error] {
                if (!alive->load())
                    return;
                installedRefreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("installed", "post_install_refresh",
                                     "error=%s", error.c_str());
                    return;
                }
                refreshUpdateBadge();
            });
        });
    }

    void focusDownloadsTab() {
        if (tabs_)
            tabs_->focusTab(pipensx::ui::NavIconType::Downloads);
    }

    brls::View* createContentView() override {
        return frame_;
    }

    void onContentAvailable() override {
        pipensx::ui::setShellHintStyle(frame_);
        // Hidden hint: this action sits on the frame, so its label would ride
        // the bottom bar on every screen under MainActivity — and the catalog
        // already registers more hints than a 1280px bar holds in Russian.
        // Plus-to-exit is a console convention, and HOME works regardless.
        registerAction(tr("pipensx/app/exit"), brls::BUTTON_START,
            [this](brls::View*) {
                startupStage("quit requested by Plus");
                if (deploy_ && deploy_->snapshot().active()) {
                    auto* dialog = new brls::Dialog(
                        tr("pipensx/deploy/exit_question"));
                    dialog->addButton(tr("pipensx/common/cancel"), [] {});
                    dialog->addButton(tr("pipensx/deploy/cancel_and_exit"),
                                      [this] {
                        deploy_->cancel();
                        if (manager_ && manager_->hasActiveTransfer())
                            manager_->pauseAll();
                        brls::Application::quit();
                    });
                    dialog->open();
                    return true;
                }
                if (settings_ && settings_->get().warnOnActiveDownload &&
                    manager_ && manager_->hasActiveTransfer()) {
                    auto* dialog = new brls::Dialog(
                        tr("pipensx/app/exit_active_download_body"));
                    dialog->addButton(tr("pipensx/common/cancel"), [] {});
                    dialog->addButton(tr("pipensx/app/exit"), [this] {
                        if (manager_ && manager_->hasActiveTransfer())
                            manager_->pauseAll();
                        brls::Application::quit();
                    });
                    dialog->open();
                    return true;
                }
                if (manager_ && manager_->hasActiveTransfer())
                    manager_->pauseAll();
                brls::Application::quit();
                return true;
            }, /*hidden=*/true);
        // B on home: confirm exit when enabled, otherwise quit directly.
        // Only handle when MainActivity is the only activity (home), so B
        // inside a detail/file-picker still acts as back.
        registerAction("", brls::BUTTON_B,
            [this](brls::View*) {
                if (brls::Application::getActivitiesStack().size() != 1)
                    return false;
                if (deploy_ && deploy_->snapshot().active()) {
                    auto* dialog = new brls::Dialog(
                        tr("pipensx/deploy/exit_question"));
                    dialog->addButton(tr("pipensx/common/cancel"), [] {});
                    dialog->addButton(tr("pipensx/deploy/cancel_and_exit"),
                                      [this] {
                        deploy_->cancel();
                        if (manager_ && manager_->hasActiveTransfer())
                            manager_->pauseAll();
                        brls::Application::quit();
                    });
                    dialog->open();
                    return true;
                }
                if (!settings_ || !settings_->get().confirmExit) {
                    if (manager_ && manager_->hasActiveTransfer())
                        manager_->pauseAll();
                    brls::Application::quit();
                    return true;
                }
                const bool warnDownload =
                    settings_->get().warnOnActiveDownload && manager_ &&
                    manager_->hasActiveTransfer();
                auto* dialog = new brls::Dialog(tr(warnDownload
                        ? "pipensx/app/exit_active_download_body"
                        : "pipensx/app/exit_confirm_body"));
                dialog->addButton(tr("pipensx/common/cancel"), [] {});
                dialog->addButton(tr("pipensx/app/exit"), [this] {
                    if (manager_ && manager_->hasActiveTransfer())
                        manager_->pauseAll();
                    brls::Application::quit();
                });
                dialog->open();
                return true;
            }, /*hidden=*/true);
        // Live on every screen, hint hidden on the shell so the bar stays
        // Y Search + ZR Favourites. Single press opens Web QR; triple press
        // opens Bug Report QR codes (BUG-007).
        registerAction(isEshopAppletMode() ? "" : tr("pipensx/app/web_qr"),
            brls::BUTTON_BACK,
            [this](brls::View*) {
                const uint64_t now = now_ms();
                if (now >= lastMinusPressMs_ && (now - lastMinusPressMs_) <= 450) {
                    ++minusPressCount_;
                } else {
                    minusPressCount_ = 1;
                }
                lastMinusPressMs_ = now;
                const uint64_t seq = ++minusPressSeq_;
                if (minusPressCount_ >= 3) {
                    minusPressCount_ = 0;
                    brls::Application::pushActivity(new BugReportActivity(
                        manager_, catalog_, metadata_, installed_));
                    return true;
                }
                auto alive = alive_;
                brls::delay(450, [this, alive, seq] {
                    if (!alive->load() || minusPressSeq_ != seq)
                        return;
                    minusPressCount_ = 0;
                    if (isEshopAppletMode()) {
                        pipensx::ui::showFullAppOnlyDialog();
                        return;
                    }
                    const pipensx::AppSettingsData& values = settings_->get();
                    const std::string url = pipensx::ui::webCompanionUrl(
                        webServer_, values.webServerEnabled);
                    if (url.empty()) {
                        brls::Application::notify(
                            tr(values.webServerEnabled
                                   ? "pipensx/settings/web_address_none"
                                   : "pipensx/web/off"));
                        return;
                    }
                    pipensx::ui::showWebQrDialog(url, values.webServerPin);
                });
                return true;
            }, /*hidden=*/true);
    }

private:
    DownloadManager* manager_;
    CatalogService* catalog_;
    GameMetadataService* metadata_;
    InstalledTitleService* installed_;
    AppSettings* settings_;
    UpdateService* updater_;
    FavoritesService* favorites_;
    WebServer* webServer_;
    SwitchDeployService* deploy_;
    GameUpdateService* gameUpdates_;
    PortUninstallService* portUninstall_ = nullptr;
    AutorunService* autorun_ = nullptr;
    ArchiveService* archive_ = nullptr;
    pipensx::UltraNxIndexService* ultraNxIndex_ = nullptr;
    IdentityService* identity_ = nullptr;
    UserCollectionsService* userCollections_ = nullptr;
    InstalledView::RestoreStartedCallback onRestoreStarted_;
    pipensx::ui::MainFrame* tabs_ = nullptr;
    brls::AppletFrame* frame_;
    bool installedRefreshInFlight_ = false;
    std::shared_ptr<std::atomic<bool>> alive_ =
        std::make_shared<std::atomic<bool>>(true);
    std::thread installedRefreshThread_;
    uint64_t lastMinusPressMs_ = 0;
    uint64_t minusPressSeq_ = 0;
    int minusPressCount_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
    // A library applet must only terminate after qlaunch asks it to close.
    // Album applet launches stay blocked; only an explicit --eshop-mode launch
    // from our bundled eShop exefs.nsp enters the thin native-only mode.
    const bool applicationMode = isApplicationMode();
    const bool eshopFlag = pipensx::parseEshopModeFlag(argc, argv);
    if (!applicationMode && !eshopFlag) {
        showApplicationModeRequired();
        return 0;
    }
    const bool eshopMode = !applicationMode && eshopFlag;
    pipensx::ui::setEshopAppletMode(eshopMode);

    switch_crashlog_install();
    switch_crashlog_stage("creating application directories");
    mkdir("sdmc:/switch", 0755);
    mkdir("sdmc:/switch/pipensx", 0755);
    log_init(LogPath);
    pipensx_log_socket_config();

    char activeNroPath[FS_MAX_PATH] = {0};
    nro_canonical_path(argc > 0 ? argv[0] : nullptr, activeNroPath,
                       sizeof(activeNroPath));

    std::string startupRestoreTitleId;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i])
            continue;
        const std::string arg = argv[i];
        if (arg == "--restore-archive" && i + 1 < argc && argv[i + 1]) {
            startupRestoreTitleId =
                pipensx::normalizeArchiveTitleId(argv[++i]);
        } else if (arg.rfind("--restore-archive=", 0) == 0) {
            startupRestoreTitleId =
                pipensx::normalizeArchiveTitleId(arg.substr(18));
        }
    }

    char launchSource[FS_MAX_PATH] = {0};
    if (argc > 0 &&
        nro_relocation_source(argv[0], launchSource, sizeof(launchSource))) {
        const nro_relocation_paths_t paths{
            launchSource, InstalledNroPath, RelocationBackupPath};
        char error[256] = {0};
        // Borealis mounted the embedded RomFS from argv[0] in userAppInit().
        // Horizon refuses to rename that open file, so release it for the
        // short relocation transaction. Every path that continues this
        // process mounts it again before touching application resources.
        const Result unmount = romfsExit();
        if (R_FAILED(unmount)) {
            diagnostic_error("startup", "nro_relocation_unmount",
                             "result=0x%08x", unmount);
        } else if (!nro_relocation_apply(&paths, error, sizeof(error))) {
            diagnostic_error("startup", "nro_relocation", "error=%s", error);
            const Result remount = romfsInit();
            if (R_FAILED(remount))
                diagnostic_error("startup", "nro_relocation_remount",
                                 "result=0x%08x", remount);
        } else {
            Result commit = fsdevCommitDevice("sdmc");
            if (R_FAILED(commit)) {
                char rollbackError[256] = {0};
                const bool rolledBack = nro_relocation_rollback(
                    &paths, rollbackError, sizeof(rollbackError));
                const Result rollbackCommit = fsdevCommitDevice("sdmc");
                diagnostic_error(
                    "startup", "nro_relocation",
                    "commit_result=0x%08x rollback=%d "
                    "rollback_commit_result=0x%08x rollback_error=%s",
                    commit, rolledBack ? 1 : 0, rollbackCommit, rollbackError);
                const Result remount = romfsInit();
                if (R_FAILED(remount))
                    diagnostic_error("startup", "nro_relocation_remount",
                                     "result=0x%08x", remount);
            } else {
                bool restartReady = false;
                if (!envHasNextLoad()) {
                    diagnostic_error("startup", "nro_relocation_restart",
                                     "next-load unsupported");
                } else {
                    std::string arguments =
                        std::string("\"") + InstalledNroPath + "\"";
                    if (!startupRestoreTitleId.empty())
                        arguments += " --restore-archive " + startupRestoreTitleId;
                    const Result restart = envSetNextLoad(
                        InstalledNroPath, arguments.c_str());
                    if (R_SUCCEEDED(restart)) {
                        restartReady = true;
                    } else {
                        diagnostic_error("startup", "nro_relocation_restart",
                                         "result=0x%08x", restart);
                    }
                }
                if (restartReady) {
                    if (!nro_relocation_confirm(&paths, error, sizeof(error)))
                        diagnostic_error("startup", "nro_relocation_cleanup",
                                         "error=%s", error);
                    const Result cleanupCommit = fsdevCommitDevice("sdmc");
                    if (R_FAILED(cleanupCommit))
                        diagnostic_error("startup", "nro_relocation_cleanup",
                                         "commit_result=0x%08x",
                                         cleanupCommit);
                    log_msg("[startup] relocated NRO from %s to %s; "
                            "restarting\n", launchSource, InstalledNroPath);
                    log_close();
                    return 0;
                }

                char rollbackError[256] = {0};
                const bool rolledBack = nro_relocation_rollback(
                    &paths, rollbackError, sizeof(rollbackError));
                const Result rollbackCommit = fsdevCommitDevice("sdmc");
                if (!rolledBack || R_FAILED(rollbackCommit))
                    diagnostic_error(
                        "startup", "nro_relocation_restart_rollback",
                        "rollback=%d commit_result=0x%08x error=%s",
                        rolledBack ? 1 : 0, rollbackCommit, rollbackError);
                const Result remount = romfsInit();
                if (R_FAILED(remount))
                    diagnostic_error("startup", "nro_relocation_remount",
                                     "result=0x%08x", remount);
            }
        }
    }

    UpdateService launchUpdater(activeNroPath);
    const bool updatePendingConfirmation =
        launchUpdater.hasPendingConfirmation();
    // A verified download staged by a previous session that quit before the
    // helper finished the swap. Do NOT auto-chain to the helper here: an
    // unconditional envSetNextLoad + quit on every launch turns a single failed
    // helper load into a crash loop that bricks the app. It is surfaced as a
    // user-triggered "install now?" prompt once the UI is up (see below).
    const bool updatePendingFinish = launchUpdater.stagedReady();
    AppSettings settings(SettingsPath, TelemetryFlagPath);
    std::string settingsError;
    if (!settings.load(settingsError))
        diagnostic_error("settings", "startup", "error=%s",
                         settingsError.c_str());
    telemetry_set_enabled(settings.get().extendedTelemetry ? 1 : 0);
    // Before curl_global_init and before any service builds a handle: curl
    // reads the proxy from the environment when it sets up a transfer.
    pipensx::applyProxySetting(settings.get().proxyUrl);
    if (!settings.get().proxyUrl.empty())
        log_msg("[startup] proxy %s\n", settings.get().proxyUrl.c_str());
    log_msg("[telemetry] setting enabled=%d interval_ms=5000 build='%s %s'\n",
            telemetry_enabled(), __DATE__, __TIME__);
    startupStage("entered main");

    openBorealisLog();
    pipensx::logSwitchClockDiagnostics("startup");

    std::set_terminate([] {
        switch_crashlog_stage("uncaught C++ exception");
        // "std::terminate called" on its own names nothing. Rethrowing the
        // in-flight exception is the only way to get its type and message
        // into the log, and it is safe here: we _Exit either way.
        if (std::exception_ptr current = std::current_exception()) {
            try {
                std::rethrow_exception(current);
            } catch (const std::exception& e) {
                log_msg("[crash] std::terminate: %s: %s\n",
                        typeid(e).name(), e.what());
            } catch (...) {
                log_msg("[crash] std::terminate: non-std exception\n");
            }
        } else {
            log_msg("[crash] std::terminate called with no live exception\n");
        }
        log_flush();
        std::_Exit(134);
    });

    bool curlReady = false;
    bool ncmReady = false;
    bool nsReady = false;
    bool esReady = false;
    try {
        log_msg("[startup] eshop_mode=%d applet_type=%d operation_mode=%d\n",
                eshopMode ? 1 : 0, (int)appletGetAppletType(),
                (int)appletGetOperationMode());

        // Our own sockets pass MSG_NOSIGNAL, and every curl handle now sets
        // CURLOPT_NOSIGNAL — which also stops libcurl asking the system to
        // ignore SIGPIPE. Do it here instead, as main_pc.c already does.
        signal(SIGPIPE, SIG_IGN);

        if (!eshopMode) {
            startupStage("NCZ decode arena");
            const bool nczArenaOk = pipensx::install::reserveNczDecodeArena();
            log_msg("[startup] ncz_decode_arena ok=%d bytes=%zu\n",
                    nczArenaOk ? 1 : 0,
                    pipensx::install::nczDecodeArenaCapacity());
        } else {
            log_msg("[startup] skipping NCZ decode arena in eShop mode\n");
        }

        startupStage("curl_global_init");
        CURLcode curlResult = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (curlResult != CURLE_OK) {
            log_msg("[startup] curl_global_init failed: %d\n",
                    (int)curlResult);
            throw std::runtime_error("curl_global_init failed");
        }
        curlReady = true;

        startupStage("installer services");
        Result rc = ncmInitialize();
        if (R_FAILED(rc))
            throw std::runtime_error("ncmInitialize failed");
        ncmReady = true;
        rc = nsInitialize();
        if (R_FAILED(rc))
            throw std::runtime_error("nsInitialize failed");
        nsReady = true;
        if (!eshopMode) {
            rc = esInitialize();
            if (R_FAILED(rc))
                throw std::runtime_error("esInitialize failed");
            esReady = true;
        }

        startupStage("Borealis Application::init");
        // Must precede init(): the platform captures the locale in its
        // constructor and Application::init() loads translations exactly once,
        // which is why a language change only lands on the next launch.
        brls::Platform::APP_LOCALE_DEFAULT =
            borealisLocaleFor(settings.get().language);
        if (!brls::Application::init())
            throw std::runtime_error("Borealis Application::init failed");
        brls::Application::getExitEvent()->subscribe([] {
            gUiShuttingDown.store(true, std::memory_order_relaxed);
            pipensx::ui::cancelRetroBackgroundTasks();
        });
        {
            brls::Style style = brls::Application::getStyle();
            style.addMetric("brls/animations/highlight", 100.0f);
            style.addMetric("brls/animations/show", 140.0f);
        }
        pipensx::ui::theme::registerColors(settings.get().theme, settings.get().themeAccent);
        pipensx::ui::installSidebarStyle();

        startupStage("Borealis createWindow");
        brls::Application::createWindow("pipensx");
        // The Switch theme setter records GPU commands through videoContext,
        // which createWindow constructs. Apply the saved theme only after
        // that context exists, but before constructing themed views.
        startupStage("Borealis apply theme");
        if (settings.get().theme == pipensx::AppTheme::Dark ||
            settings.get().theme == pipensx::AppTheme::LiquidGlass ||
            settings.get().theme == pipensx::AppTheme::Terminal ||
            settings.get().theme == pipensx::AppTheme::MaterialYouDark)
            brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::DARK);
        else if (settings.get().theme == pipensx::AppTheme::Light ||
                 settings.get().theme == pipensx::AppTheme::MaterialYou ||
                 settings.get().theme == pipensx::AppTheme::TerminalLight ||
                 settings.get().theme == pipensx::AppTheme::LiquidGlassLight)
            brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::LIGHT);
        brls::Application::setGlobalQuit(false);

        startupStage("CatalogService construction");
        log_msg("[startup] image relay: relays-first + disk cache (rev4)\n");
        unlink("sdmc:/switch/pipensx/rutracker.cfg");
        unlink("sdmc:/switch/pipensx/rutracker_cookies.txt");
        CatalogService catalog("sdmc:/switch/pipensx", BundledCatalogPath);

        startupStage("GameMetadataService construction");
        GameMetadataService metadata("sdmc:/switch/pipensx");
        auto configureImageCache = [&](bool installActive) {
            const pipensx::StreamRamMemorySnapshot memory =
                pipensx::detectStreamRamMemorySnapshot();
            const uint64_t available = memory.heapDetected
                ? memory.heapAvailableBytes : 0;
            size_t budget =
                GameMetadataService::recommendedImageCacheBudget(
                    applicationMode, installActive, available);
            if (eshopMode) {
                constexpr size_t kEshopImageCacheCap = 8 * 1024 * 1024;
                budget = std::min(budget, kEshopImageCacheCap);
            }
            metadata.setImageCacheBudget(budget);
            log_msg("[metadata] image_cache_budget=%zu available=%llu "
                    "application=%d installing=%d\n",
                    budget, static_cast<unsigned long long>(available),
                    applicationMode ? 1 : 0, installActive ? 1 : 0);
        };
        configureImageCache(false);
        SwitchPerformanceController performance;
        performance.setStartupBoost(true);
        pipensx::UltraNxIndexService ultraNxIndex("sdmc:/switch/pipensx");
        const bool loadUltraNxOnStartup = settings.get().ultraNxEnabled;
        struct InitialDataLoad {
            CatalogSnapshot catalog;
            MetadataSnapshot metadata;
            std::string catalogError;
            std::string metadataError;
            bool catalogOk = false;
            bool metadataOk = false;
            std::atomic<bool> ready{false};
        };
        auto initialData = std::make_shared<InitialDataLoad>();
        // Parse cache/bundle off-thread so it overlaps DownloadManager and the
        // installed-title scan. Keep catalog, metadata, and UltraNX parsing
        // sequential so Switch RAM does not hold full JSON DOMs simultaneously.
        ThreadJoiner initialDataLoader{std::thread([&catalog, &metadata,
                                                    &ultraNxIndex,
                                                    loadUltraNxOnStartup,
                                                    initialData] {
            configureStartupWorkerThread(1, 0x34);
            initialData->catalogOk = catalog.prepareInitialSnapshot(
                initialData->catalog, initialData->catalogError);
            initialData->metadataOk = metadata.prepareInitialSnapshot(
                initialData->metadata, initialData->metadataError);
            if (loadUltraNxOnStartup) {
                std::string unxErr;
                ultraNxIndex.load(unxErr);
            }
            initialData->ready.store(true, std::memory_order_release);
        })};

        startupStage("FavoritesService construction");
        FavoritesService favorites("sdmc:/switch/pipensx");
        std::string favoritesError;
        if (!favorites.load(favoritesError))
            log_msg("[favorites] initial load skipped: %s\n",
                    favoritesError.c_str());

        startupStage("IdentityService & UserCollectionsService construction");
        IdentityService identityService("sdmc:/switch/pipensx");
        UserCollectionsService userCollectionsService(
            "sdmc:/switch/pipensx", &identityService);
        userCollectionsService.setPreferRuMirror(
            shouldPreferRuCollectionsMirror(
                settings.get(), brls::Application::getLocale()));

        // The installed-title scan does one full control-data IPC read (NACP +
        // up to 128 KB icon) per installed title — on a full console this was
        // the single largest startup cost, all before the first frame. The
        // service is internally locked and the UI already refreshes it via
        // brls::async, so run the initial scan on its own thread and let the
        // UI come up immediately; the list fills in when the scan lands.
        startupStage("InstalledTitleService refresh (async)");
        InstalledTitleService installed("sdmc:/switch/pipensx");
        brls::Application::getExitEvent()->subscribe([&installed] {
            installed.requestCancel();
        });
        std::atomic<bool> installedScanDone{false};
        ThreadJoiner installedScanner{std::thread([&installed,
                                                   &installedScanDone] {
            configureStartupWorkerThread(2, 0x3A);
            std::string installedError;
            if (!installed.refresh(installedError))
                diagnostic_error("installed", "startup", "error=%s",
                                 installedError.c_str());
            installedScanDone.store(true);
        })};

        startupStage("DownloadManager construction");
        dht_engine_set_cache_path("sdmc:/switch/pipensx/dht.cache");
        DownloadManager manager("sdmc:/switch/pipensx",
                                /*startWorker=*/!eshopMode);
        SwitchDeployService deploy(manager, "sdmc:/switch/pipensx",
                                   "sdmc:/switch");
        PortUninstallService portUninstall(manager, "sdmc:/switch/pipensx",
                                           "sdmc:/switch");
        AutorunService autorun("sdmc:");
        ArchiveService archive(
            "sdmc:/switch/pipensx", &installed, &manager, &catalog, &metadata,
            &settings,
            [&portUninstall](const std::string& tid) {
                pipensx::PortUninstallPlan plan;
                return portUninstall.plan(tid, {}, plan);
            },
            activeNroPath[0] ? std::string(activeNroPath)
                             : std::string(InstalledNroPath));
        manager.setInstallTarget(
            installTargetFor(settings.get().installLocation));
        manager.setNcaVerifyMode(
            ncaVerifyModeFor(settings.get().ncaVerification));
        struct NcaVerifyPromptGate {
            std::mutex mutex;
            std::condition_variable cv;
            bool shuttingDown = false;
            bool answered = false;
            bool allow = false;

            void cancelAll() {
                std::lock_guard<std::mutex> lock(mutex);
                shuttingDown = true;
                answered = true;
                allow = false;
                cv.notify_all();
            }
        };
        auto ncaVerifyGate = std::make_shared<NcaVerifyPromptGate>();
        manager.setNcaVerifyWarnCallback(
            [ncaVerifyGate](const pipensx::install::NcaVerifyFailure& failure) -> bool {
                std::unique_lock<std::mutex> lock(ncaVerifyGate->mutex);
                if (ncaVerifyGate->shuttingDown || gUiShuttingDown.load())
                    return false;
                ncaVerifyGate->answered = false;
                ncaVerifyGate->allow = false;
                const std::string pkg =
                    failure.packageName.empty()
                        ? tr("pipensx/common/unknown")
                        : shortenDialogFilename(failure.packageName, 48);
                const std::string nca =
                    failure.ncaName.empty()
                        ? tr("pipensx/common/unknown")
                        : shortenDialogFilename(failure.ncaName, 48);
                const std::string reason =
                    failure.kind == pipensx::install::NcaVerifyFailureKind::ContentHashMismatch
                        ? tr("pipensx/install/nca_warn_reason_hash")
                        : tr("pipensx/install/nca_warn_reason_sig");
                const std::string body =
                    tr("pipensx/install/nca_warn_body", pkg, nca, reason);
                brls::sync([ncaVerifyGate, body] {
                    if (gUiShuttingDown.load()) {
                        std::lock_guard<std::mutex> l(ncaVerifyGate->mutex);
                        ncaVerifyGate->answered = true;
                        ncaVerifyGate->allow = false;
                        ncaVerifyGate->cv.notify_all();
                        return;
                    }
                    auto* box = new brls::Box(brls::Axis::COLUMN);
                    box->setMaxWidth(640);
                    box->setAlignSelf(brls::AlignSelf::CENTER);
                    box->setPadding(
                        brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
                        brls::Application::getStyle()["brls/dialog/paddingLeftRight"],
                        brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
                        brls::Application::getStyle()["brls/dialog/paddingLeftRight"]);
                    auto* label = new brls::Label();
                    label->setFontSize(
                        brls::Application::getStyle()["brls/dialog/fontSize"]);
                    label->setHorizontalAlign(brls::HorizontalAlign::CENTER);
                    label->setSingleLine(false);
                    label->setText(body);
                    box->addView(label);
                    auto* dialog = new brls::Dialog(box);
                    dialog->setCancelable(false);
                    dialog->addButton(
                        tr("pipensx/install/nca_warn_cancel"),
                        [ncaVerifyGate] {
                            std::lock_guard<std::mutex> l(ncaVerifyGate->mutex);
                            ncaVerifyGate->answered = true;
                            ncaVerifyGate->allow = false;
                            ncaVerifyGate->cv.notify_all();
                        });
                    dialog->addButton(
                        tr("pipensx/install/nca_warn_continue"),
                        [ncaVerifyGate] {
                            std::lock_guard<std::mutex> l(ncaVerifyGate->mutex);
                            ncaVerifyGate->answered = true;
                            ncaVerifyGate->allow = true;
                            ncaVerifyGate->cv.notify_all();
                        });
                    dialog->open();
                });
                ncaVerifyGate->cv.wait(lock, [&] {
                    return ncaVerifyGate->answered || ncaVerifyGate->shuttingDown;
                });
                return !ncaVerifyGate->shuttingDown && ncaVerifyGate->allow;
            });
        auto hosCompatGate = std::make_shared<NcaVerifyPromptGate>();
        manager.setHosCompatWarnCallback(
            [hosCompatGate](const pipensx::install::HosCompatCheckInfo& info) -> bool {
                std::unique_lock<std::mutex> lock(hosCompatGate->mutex);
                if (hosCompatGate->shuttingDown || gUiShuttingDown.load())
                    return false;
                hosCompatGate->answered = false;
                hosCompatGate->allow = false;
                const std::string pkg =
                    info.packageName.empty()
                        ? tr("pipensx/common/unknown")
                        : shortenDialogFilename(info.packageName, 48);
                const std::string reqHos =
                    info.requiredHosText.empty()
                        ? tr("pipensx/common/unknown")
                        : info.requiredHosText;
                const std::string curHos =
                    info.consoleHosText.empty()
                        ? tr("pipensx/common/unknown")
                        : info.consoleHosText;
                const std::string body = tr(
                    "pipensx/hos/warn_in_app_pkg_body", pkg, reqHos, curHos);
                brls::sync([hosCompatGate, body] {
                    if (gUiShuttingDown.load()) {
                        std::lock_guard<std::mutex> l(hosCompatGate->mutex);
                        hosCompatGate->answered = true;
                        hosCompatGate->allow = false;
                        hosCompatGate->cv.notify_all();
                        return;
                    }
                    auto* box = new brls::Box(brls::Axis::COLUMN);
                    box->setMaxWidth(640);
                    box->setAlignSelf(brls::AlignSelf::CENTER);
                    box->setPadding(
                        brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
                        brls::Application::getStyle()["brls/dialog/paddingLeftRight"],
                        brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
                        brls::Application::getStyle()["brls/dialog/paddingLeftRight"]);
                    auto* label = new brls::Label();
                    label->setFontSize(
                        brls::Application::getStyle()["brls/dialog/fontSize"]);
                    label->setHorizontalAlign(brls::HorizontalAlign::CENTER);
                    label->setSingleLine(false);
                    label->setText(body);
                    box->addView(label);
                    auto* dialog = new brls::Dialog(box);
                    dialog->setCancelable(false);
                    dialog->addButton(
                        tr("pipensx/common/cancel"),
                        [hosCompatGate] {
                            std::lock_guard<std::mutex> l(hosCompatGate->mutex);
                            hosCompatGate->answered = true;
                            hosCompatGate->allow = false;
                            hosCompatGate->cv.notify_all();
                        });
                    dialog->addButton(
                        tr("pipensx/hos/continue_anyway"),
                        [hosCompatGate] {
                            std::lock_guard<std::mutex> l(hosCompatGate->mutex);
                            hosCompatGate->answered = true;
                            hosCompatGate->allow = true;
                            hosCompatGate->cv.notify_all();
                        });
                    dialog->open();
                });
                hosCompatGate->cv.wait(lock, [&] {
                    return hosCompatGate->answered || hosCompatGate->shuttingDown;
                });
                return !hosCompatGate->shuttingDown && hosCompatGate->allow;
            });
        manager.setMaxActiveDownloads(settings.get().maxActiveDownloads);
        manager.setTorboxApiKey(settings.get().torboxApiKey);
        manager.setTorrserverUrl(settings.get().torrserverUrl);
        manager.setRealdebridApiKey(settings.get().realdebridApiKey);
        manager.setAlldebridApiKey(settings.get().alldebridApiKey);
        manager.setDebridlinkApiKey(settings.get().debridlinkApiKey);
        manager.setPremiumizeApiKey(settings.get().premiumizeApiKey);
        manager.setUltraNxCredentials(
            settings.get().ultraNxDeviceToken, settings.get().ultraNxDeviceSn,
            [&settings] {
                brls::sync([&settings] {
                    pipensx::AppSettingsData v = settings.get();
                    if (!v.ultraNxDeviceToken.empty() ||
                        !v.ultraNxDeviceSn.empty()) {
                        v.ultraNxDeviceToken.clear();
                        v.ultraNxDeviceSn.clear();
                        std::string err;
                        settings.update(v, err);
                    }
                    brls::Application::notify(
                        tr("pipensx/ultranx/auth_invalid_toast"));
                });
            });
        manager.setActiveDebridProvider(settings.get().debridProvider);
        manager.setKeepUncachedDebrid(settings.get().keepUncachedDebrid);
        manager.setTorrentingEnabled(settings.get().torrentingEnabled);
        manager.setLiveSeedingEnabled(settings.get().liveSeedingEnabled);
        manager.setPreferMse(settings.get().preferMse);
        manager.setSlowSkipHours(settings.get().slowSkipHours);
        if (!eshopMode)
            pipensx::ui::refreshPendingDebridAsync(&settings, &manager);
        metadata.setImageNetwork(
            manager.hasActiveTransfer()
                ? GameMetadataService::ImageNetwork::Throttled
                : GameMetadataService::ImageNetwork::Full);

        UpdateService updater(activeNroPath);
        std::atomic<uint64_t> remoteUpdateQuitAtMs{0};

        startupStage("WebServer construction");
        WebServer webServer(manager, "romfs:/web", PIPENSX_VERSION);
        webServer.setPin(settings.get().webServerPin);
        webServer.setMaintenanceHandler([&manager, &metadata](const std::string& action,
                std::string& json, std::string& error) {
            std::vector<std::string> ids, paths;
            for (const auto& task : manager.snapshot()) {
                ids.push_back(task.id);
                paths.push_back(task.dataPath);
            }
            uint64_t recovered = 0;
            bool ok = true;
            if (action == "images") ok = metadata.clearImageCache(error);
            else if (action == "torrents") ok = pipensx::clearOrphanTorrents(manager.torrentRoot(), ids, error, recovered);
            else if (action == "downloads") ok = pipensx::clearOrphanDownloads(manager.downloadRoot(), paths, error, recovered);
            else if (action == "temporary") {
                if (manager.hasActiveTransfer()) { error = "A transfer is active."; return false; }
                ok = pipensx::clearTemporaryFiles(manager.rootPath(), error, recovered);
            } else if (action == "system" || action == "tickets") {
                if (!manager.beginSystemCleanup(error)) return false;
                pipensx::install::SystemCleanupSnapshot removed;
                try {
                    ok = pipensx::install::clearSystemInstallGarbage(manager.rootPath(), ids,
                        action == "tickets" ? pipensx::install::SystemCleanupOptions::unusedTicketsOnly()
                                            : pipensx::install::SystemCleanupOptions{}, removed, error);
                } catch (const std::exception& e) { error = e.what(); ok = false; }
                manager.endSystemCleanup();
            } else if (action != "scan") { error = "Unknown maintenance action."; return false; }
            if (!ok) return false;
            const auto storage = pipensx::scanStorageBreakdown(manager.rootPath());
            pipensx::install::SystemCleanupSnapshot system;
            std::string systemError;
            pipensx::install::scanSystemInstallGarbage(manager.rootPath(), ids, system, systemError);
            json = nlohmann::json({{"downloads", storage.downloadsBytes},
                {"images", storage.imageCacheBytes}, {"temporary", storage.temporaryBytes},
                {"torrents", pipensx::orphanTorrentBytes(manager.torrentRoot(), ids)},
                {"orphanDownloads", pipensx::orphanDownloadBytes(manager.downloadRoot(), paths)},
                {"systemBytes", system.knownRecoverableBytes()}, {"systemItems", system.installLeftoverItems()},
                {"tickets", system.unusedTicketCount}, {"systemAvailable", system.available},
                {"ticketsAvailable", system.ticketsAvailable}, {"systemError", systemError}}).dump();
            return true;
        });
        webServer.setUpdateContext(updater.targetPath(), envHasNextLoad(),
                                  [&updater] { updater.discardStaged(); });
        webServer.setFavoritesHandler([&favorites, &catalog](const std::string& hash,
                bool toggle, std::string& json, std::string& error) {
            bool ok = false;
            if (!runOnUiThread([&] {
                    if (toggle) {
                        const auto* entry = catalog.findByInfoHash(hash);
                        if (!entry && !favorites.contains(hash)) {
                            error = "game not found";
                            return;
                        }
                        favorites.toggle(hash, entry ? entry->title : "", error);
                        if (!error.empty()) return;
                    }
                    nlohmann::json items = nlohmann::json::array();
                    for (const auto& item : favorites.items()) items.push_back(item.infoHash);
                    json = nlohmann::json({{"hashes", items},
                        {"generation", favorites.generation()}}).dump();
                    ok = true;
                })) { error = "favorites timed out"; return false; }
            return ok;
        });
        webServer.setCollectionsServices(
            &identityService,
            &userCollectionsService,
            [&favorites, &catalog]() -> std::vector<std::string> {
                std::vector<std::string> ids;
                runOnUiThread([&] {
                    std::unordered_set<std::string> seen;
                    for (const auto& item : favorites.items()) {
                        const auto* entry = catalog.findByInfoHash(item.infoHash);
                        if (!entry)
                            continue;
                        auto pushId = [&](const std::string& raw) {
                            const std::string norm =
                                UserCollectionsService::normalizeTitleId(raw);
                            if (!norm.empty() && seen.insert(norm).second)
                                ids.push_back(norm);
                        };
                        pushId(entry->titleId);
                        for (const auto& t : entry->titles)
                            pushId(t.titleId);
                    }
                });
                return ids;
            },
            [&settings]() -> std::string {
                std::string proxy;
                runOnUiThread([&] { proxy = settings.get().proxyUrl; });
                return proxy;
            });
        webServer.setPortHandler([&deploy](const std::string& action, const std::string& taskId,
                                           const std::string& body, std::string& json, std::string& error) {
            return deploy.remotePortRequest(action, taskId, body, json, error);
        });
        webServer.setStreamSelection(settings.get().streamSelection);
        webServer.setSettingsHandlers(
            [&settings](std::string& json, std::string& error) {
                bool ok = false;
                if (!runOnUiThread([&] {
                        json = pipensx::companionSettingsJson(settings.get());
                        ok = true;
                    })) {
                    error = "timed out";
                    return false;
                }
                return ok;
            },
            [&settings, &manager, &webServer, &ultraNxIndex](
                const std::string& body, std::string& error,
                std::string& json) {
                bool ok = false;
                bool needUltraNxLoad = false;
                if (!runOnUiThread([&] {
                        pipensx::AppSettingsData next = settings.get();
                        if (!pipensx::applyCompanionSettingsPatch(next, body,
                                                                  error))
                            return;
                        if (!settings.update(next, error))
                            return;
                        pipensx::applyCompanionSettingsRuntime(settings.get(),
                                                               manager);
                        if (!settings.get().ultraNxEnabled) {
                            ultraNxIndex.clear();
                        } else if (ultraNxIndex.count() == 0) {
                            needUltraNxLoad = true;
                        }
                        webServer.setStreamSelection(
                            settings.get().streamSelection);
                        json = pipensx::companionSettingsJson(settings.get());
                        ok = true;
                    })) {
                    error = "timed out";
                    return false;
                }
                if (ok && needUltraNxLoad) {
                    std::string loadErr;
                    if (!ultraNxIndex.load(loadErr) ||
                        ultraNxIndex.needsRefresh()) {
                        runOnUiThread([&] {
                            pipensx::ui::refreshUltraNxIndexAsync(
                                &settings, &ultraNxIndex);
                        });
                    }
                }
                return ok;
            });
        webServer.setUltraNxHandlers(
            [&settings, &manager, &ultraNxIndex](
                const std::string& code, std::string& json, std::string& error) {
                pipensx::UltraNxClient client;
                pipensx::UltraNxPairResult result;
                if (!client.pair(code, result, error))
                    return false;
                bool ok = false;
                bool needRefresh = false;
                if (!runOnUiThread([&] {
                        pipensx::AppSettingsData next = settings.get();
                        next.ultraNxEnabled = true;
                        next.ultraNxDeviceToken = result.deviceToken;
                        next.ultraNxDeviceSn = result.sn;
                        next.ultraNxLegacyMigrationNotice = false;
                        if (!settings.update(next, error))
                            return;
                        manager.setUltraNxCredentials(result.deviceToken,
                                                      result.sn);
                        needRefresh = (ultraNxIndex.count() == 0);
                        json = pipensx::companionSettingsJson(settings.get());
                        ok = true;
                    })) {
                    error = "timed out";
                    return false;
                }
                if (ok && needRefresh) {
                    runOnUiThread([&] {
                        pipensx::ui::loadOrRefreshUltraNxIndexAsync(
                            &settings, &ultraNxIndex, /*refreshOnMiss=*/true);
                    });
                }
                return ok;
            },
            [&settings, &manager, &ultraNxIndex](std::string& json,
                                                 std::string& error) {
                bool ok = false;
                if (!runOnUiThread([&] {
                        pipensx::AppSettingsData next = settings.get();
                        next.ultraNxEnabled = false;
                        next.ultraNxDeviceToken.clear();
                        next.ultraNxDeviceSn.clear();
                        next.ultraNxLegacyMigrationNotice = false;
                        if (!settings.update(next, error))
                            return;
                        manager.setUltraNxCredentials("", "");
                        ultraNxIndex.clear();
                        json = pipensx::companionSettingsJson(settings.get());
                        ok = true;
                    })) {
                    error = "timed out";
                    return false;
                }
                return ok;
            });
        webServer.setCatalogUploader([&catalog, &settings](const std::string& body, std::string& error) {
            if (!pipensx::tryBeginCatalogRefresh()) {
                error = "A catalog refresh is already running.";
                return false;
            }
            struct RefreshGuard { ~RefreshGuard() { pipensx::endCatalogRefresh(); } } guard;
            pipensx::CatalogSnapshot snapshot;
            if (!catalog.importJson(body, snapshot, error)) return false;
            pipensx::RetiredCatalogSnapshot retired;
            if (!runOnUiThread([&] {
                    retired = catalog.adopt(std::move(snapshot));
                    pipensx::recordCatalogRefreshSuccess(&settings, true, false, error);
                })) {
                error = "catalog publication timed out";
                return false;
            }
            return error.empty();
        });
        webServer.setUpdateHandlers(
            [&updater](bool& stagedReady, uint64_t& stagedBytes,
                       std::string& error) {
                error.clear();
                stagedReady = updater.stagedReady();
                stagedBytes = 0;
                if (stagedReady) {
                    struct stat st {};
                    if (stat(updater.stagedPath().c_str(), &st) == 0 &&
                        st.st_size > 0)
                        stagedBytes = static_cast<uint64_t>(st.st_size);
                }
                return true;
            },
            [&updater](const std::string& nroBytes, std::string& error) {
                const bool ok = updater.stageUploadedNro(nroBytes, error);
                if (ok)
                    log_msg("[update] remote NRO staged bytes=%zu\n",
                            nroBytes.size());
                else
                    diagnostic_error("update", "remote_upload", "error=%s",
                                     error.c_str());
                return ok;
            },
            [&updater, &remoteUpdateQuitAtMs](std::string& error) {
                bool ready = false;
                if (!runOnUiThread([&] {
                        if (!updater.stagedReady()) {
                            error = "No verified uploaded update is ready.";
                            return;
                        }
#ifdef __SWITCH__
                        if (!envHasNextLoad()) {
                            error = "This launch method cannot restart into the updater.";
                            return;
                        }
                        const std::string helper = updater.helperPath();
                        const std::string arguments =
                            "\"" + helper + "\" --finish-update \"" +
                            updater.targetPath() + "\"";
                        const Result result = envSetNextLoad(helper.c_str(),
                                                             arguments.c_str());
                        if (R_FAILED(result)) {
                            char buffer[96];
                            std::snprintf(buffer, sizeof(buffer),
                                          "Unable to schedule updater (0x%08x).",
                                          result);
                            error = buffer;
                            return;
                        }
#endif
                        // Give the tiny HTTP response time to leave the socket
                        // before the normal shutdown closes the companion.
                        remoteUpdateQuitAtMs.store(now_ms() + 1500,
                            std::memory_order_relaxed);
                        ready = true;
                    })) {
                    error = "timed out";
                    return false;
                }
                return ready;
            });
        webServer.setOneTapContextLookup(
            [&installed, &metadata, &catalog](const std::string& infoHash,
                                              const std::string& titleId) {
                pipensx::OneTapContext context;
                context.titleId = titleId;
                auto sameId = [](std::string left, std::string right) {
                    for (char& c : left)
                        c = static_cast<char>(
                            std::toupper(static_cast<unsigned char>(c)));
                    for (char& c : right)
                        c = static_cast<char>(
                            std::toupper(static_cast<unsigned char>(c)));
                    return left == right;
                };
                if (!runOnUiThread([&] {
                        context.titleInstalled = installed.contains(titleId);
                        if (context.titleInstalled) {
                            for (const auto& title : installed.titles()) {
                                if (sameId(title.titleId, titleId)) {
                                    context.installedVersion = title.version;
                                    break;
                                }
                            }
                        }
                        context.installedDlcIds = installed.dlcTitleIds();
                        const auto* entry = catalog.findByInfoHash(infoHash);
                        if (entry && !entry->titles.empty()) {
                            for (const auto& title : entry->titles)
                                if (sameId(title.titleId, titleId)) {
                                    context.latestVersion = title.updateVersion;
                                    break;
                                }
                        } else if (const pipensx::GameMetadata* meta =
                                       metadata.findByInfoHash(infoHash, titleId)) {
                            context.latestVersion = meta->latestVersion;
                        }
                    })) {
                    log_msg("[web] install context timed out for %s\n",
                            infoHash.c_str());
                }
                return context;
            });
        webServer.updateCatalog(catalog.sharedEntries());
        // Every later adopt() (launch refresh, settings refresh, catalog tab)
        // lands on the UI thread, so this callback keeps the companion's
        // catalogue reference current from all of them.
        catalog.setOnAdopt(
            [&webServer](
                std::shared_ptr<const std::vector<pipensx::CatalogEntry>> e) {
                webServer.updateCatalog(std::move(e));
            });
        if (!eshopMode && settings.get().webServerEnabled)
            webServer.start();

        startupStage("GameUpdateService load");
        GameUpdateService gameUpdates(&metadata,
                                      "sdmc:/switch/pipensx/game-updates.json");
        gameUpdates.setCatalog(&catalog);
        gameUpdates.setUltraNxIndex(&ultraNxIndex);
        std::string gameUpdatesError;
        if (!gameUpdates.load(gameUpdatesError))
            diagnostic_error("game_updates", "load", "error=%s",
                             gameUpdatesError.c_str());
        webServer.setLibraryHandlers(
            [&installed, &metadata, &catalog, &gameUpdates, &portUninstall, &archive](
                std::string& json, std::string& error) {
                (void)error;
                const auto titles = installed.titles();
                const uint64_t generation = installed.generation();
                const auto catalogEntries = catalog.sharedEntries();
                const auto metaIndex = metadata.sharedIndex();
                const std::vector<GameUpdateResult> updateResults =
                    gameUpdates.inspectAll(titles, metaIndex.get(),
                                           catalogEntries.get());

                const auto archiveMap = archive.inspectLibrary(titles);

                std::unordered_set<uint64_t> installedAppIds;
                installedAppIds.reserve(titles.size());
                std::unordered_set<std::string> neededMetaHashes;
                std::vector<std::vector<const GameMetadata*>> metaMatches(titles.size());
                auto toLowerStr = [](std::string s) {
                    std::transform(s.begin(), s.end(), s.begin(),
                                   [](unsigned char c) {
                                       return static_cast<char>(std::tolower(c));
                                   });
                    return s;
                };
                for (size_t i = 0; i < titles.size(); ++i) {
                    const auto& title = titles[i];
                    if (title.publisher == "pipensx Retro" || title.isArchived)
                        continue;
                    if (title.applicationId != 0)
                        installedAppIds.insert(title.applicationId);
                    if (metaIndex) {
                        std::string upperId = title.titleId;
                        std::transform(upperId.begin(), upperId.end(),
                                       upperId.begin(),
                                       [](unsigned char c) {
                                           return static_cast<char>(std::toupper(c));
                                       });
                        const auto it = metaIndex->byTitleIdItems.find(upperId);
                        if (it != metaIndex->byTitleIdItems.end()) {
                            auto& dst = metaMatches[i];
                            dst.reserve(it->second.size());
                            for (size_t idx : it->second) {
                                const GameMetadata* m = &metaIndex->items[idx];
                                dst.push_back(m);
                                if (!m->infoHash.empty())
                                    neededMetaHashes.insert(toLowerStr(m->infoHash));
                            }
                        }
                    }
                }

                // Single pass over catalog entries, indexing only entries
                // relevant to the currently installed titles.
                std::unordered_map<std::string, const CatalogEntry*> catalogByHash;
                std::unordered_map<uint64_t, const CatalogEntry*> bestDirectByAppId;
                std::unordered_map<uint64_t, std::unordered_map<std::string, const CatalogEntry*>>
                    byAppIdAndVersion;
                if (catalogEntries && (!installedAppIds.empty() || !neededMetaHashes.empty())) {
                    catalogByHash.reserve(neededMetaHashes.size());
                    bestDirectByAppId.reserve(installedAppIds.size());
                    byAppIdAndVersion.reserve(installedAppIds.size());
                    for (const auto& entry : *catalogEntries) {
                        if (!entry.infoHash.empty() && !neededMetaHashes.empty()) {
                            std::string key = toLowerStr(entry.infoHash);
                            if (neededMetaHashes.count(key) != 0)
                                catalogByHash.emplace(std::move(key), &entry);
                        }
                        if (installedAppIds.empty())
                            continue;
                        uint64_t candidateId = 0;
                        if (InstalledTitleService::parseTitleId(entry.titleId, candidateId) &&
                            installedAppIds.count(candidateId) != 0) {
                            auto& slot = bestDirectByAppId[candidateId];
                            if (!slot || entry.publishedAt > slot->publishedAt)
                                slot = &entry;
                        }
                        for (const auto& item : entry.titles) {
                            if (InstalledTitleService::parseTitleId(item.titleId, candidateId) &&
                                installedAppIds.count(candidateId) != 0) {
                                auto& slot = bestDirectByAppId[candidateId];
                                if (!slot || entry.publishedAt > slot->publishedAt)
                                    slot = &entry;
                                if (!item.updateVersion.empty())
                                    byAppIdAndVersion[candidateId].emplace(
                                        item.updateVersion, &entry);
                            }
                        }
                    }
                }
                auto findCatalogByHash = [&](const std::string& infoHash)
                    -> const CatalogEntry* {
                    const auto it = catalogByHash.find(toLowerStr(infoHash));
                    return it == catalogByHash.end() ? nullptr : it->second;
                };

                nlohmann::json rows = nlohmann::json::array();
                for (size_t i = 0; i < titles.size(); ++i) {
                    const auto& title = titles[i];
                    if (title.publisher == "pipensx Retro")
                        continue;
                    const auto archIt = archiveMap.find(title.titleId);
                    const ArchiveInspection insp = archIt != archiveMap.end()
                        ? archIt->second : ArchiveInspection{};
                    const auto& result = updateResults[i];
                    const CatalogEntry* bundle = nullptr;
                    if (!title.isArchived && catalogEntries) {
                        const auto& matches = metaMatches[i];
                        if (!result.foundVersion.empty()) {
                            const auto appIt = byAppIdAndVersion.find(title.applicationId);
                            if (appIt != byAppIdAndVersion.end()) {
                                const auto verIt = appIt->second.find(result.foundVersion);
                                if (verIt != appIt->second.end())
                                    bundle = verIt->second;
                            }
                        }
                        if (!bundle) if (const auto* exact = GameMetadataService::preferVersionMatch(
                                matches, result.foundVersion))
                            bundle = findCatalogByHash(exact->infoHash);
                        if (!bundle) for (const auto* match : matches) {
                            if (!match) continue;
                            const auto* candidate = findCatalogByHash(match->infoHash);
                            if (candidate && (!bundle || candidate->publishedAt > bundle->publishedAt))
                                bundle = candidate;
                        }
                        // Same direct-id fallback as the native Installed view.
                        if (!bundle) {
                            const auto directIt = bestDirectByAppId.find(title.applicationId);
                            if (directIt != bestDirectByAppId.end())
                                bundle = directIt->second;
                        }
                    }
                    pipensx::PortUninstallPlan portPlan;
                    const bool isPort = !title.isArchived &&
                        portUninstall.plan(title.titleId, {}, portPlan);
                    rows.push_back({{"titleId", title.titleId}, {"name", title.name},
                        {"isPort", isPort},
                        {"isArchived", title.isArchived},
                        {"canArchive", insp.canArchive},
                        {"archiveBlockReason", pipensx::archiveBlockReasonCode(insp.blockReason)},
                        {"installedBytes", insp.installedBytes},
                        {"freedBytes", insp.estimatedFreedBytes},
                        {"deployedFiles", portPlan.switchFiles.size() + portPlan.sdRootFiles.size()},
                        {"deployedBytes", portPlan.switchBytes + portPlan.sdRootBytes},
                        {"wholeFolders", portPlan.wholeFolders},
                        {"hasDownloadData", portPlan.taskHasData},
                        {"publisher", title.publisher}, {"version", title.version},
                        {"displayVersion", title.displayVersion},
                        {"latestVersion", result.foundVersion},
                        {"updateState", title.isArchived ? std::string("not_checked")
                                                         : GameUpdateService::stateName(result.state)},
                        {"updateHash", bundle ? bundle->infoHash : std::string()},
                        {"hasLayeredFsMods", title.hasLayeredFsMods},
                        {"dlcCount", title.isArchived ? size_t{0}
                                                      : installed.dlcCountForBase(title.titleId)}});
                }
                json = nlohmann::json({{"titles", rows},
                    {"generation", generation}})
                           .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                return true;
            },
            [&installed, &manager, &portUninstall, &catalog, &settings, &archive](
                const std::string& action, const std::string& titleId, std::string& error) {
                if (action == "catalog-refresh") {
                    if (!pipensx::tryBeginCatalogRefresh()) {
                        error = "A catalog refresh is already running.";
                        return false;
                    }
                    std::string url;
                    if (!runOnUiThread([&] {
                            url = pipensx::effectiveCatalogSourceUrl(settings.get().catalogSourceUrl,
                                settings.get().language, brls::Application::getLocale());
                        })) {
                        pipensx::endCatalogRefresh();
                        error = "catalog refresh timed out";
                        return false;
                    }
                    pipensx::CatalogSnapshot snapshot;
                    const bool fetched = catalog.fetchLatest(snapshot, error, url);
                    bool adopted = false;
                    pipensx::RetiredCatalogSnapshot retired;
                    if (fetched) {
                        adopted = runOnUiThread([&] {
                            retired = catalog.adopt(std::move(snapshot), url);
                            pipensx::recordCatalogRefreshSuccess(&settings, true, false, error);
                        });
                        if (!adopted) error = "catalog publication timed out";
                    }
                    pipensx::endCatalogRefresh();
                    return fetched && adopted && error.empty();
                }
                if (action == "refresh") return installed.refresh(error);
                if (action == "archive") {
                    pipensx::ArchiveActionResult res;
                    return archive.archiveTitle(titleId, res, error);
                }
                if (action != "uninstall" || !installed.containsInstalledOrArchived(titleId)) {
                    error = "Installed game not found."; return false;
                }
                if (installed.isArchived(titleId))
                    return archive.removeArchivedStub(titleId, error);
                for (const auto& title : installed.titles()) {
                    if (title.titleId == titleId && title.publisher == "pipensx Retro") {
                        error = "Retro HOME shortcuts are managed in Retro Library.";
                        return false;
                    }
                }
                pipensx::PortUninstallPlan portPlan;
                if (portUninstall.plan(titleId, {}, portPlan)) {
                    pipensx::PortUninstallReport report;
                    const bool ok = portUninstall.uninstallPort(portPlan,
                        [&installed, &titleId](std::string& uninstallError) {
                            std::string refreshError;
                            return installed.uninstall(titleId, uninstallError, refreshError);
                        }, report);
                    error = report.error;
                    return ok;
                }
                if (!manager.beginSystemCleanup(error)) return false;
                std::string refreshError;
                const bool ok = installed.uninstall(titleId, error, refreshError);
                manager.endSystemCleanup();
                if (ok && !refreshError.empty()) error = refreshError;
                return ok && refreshError.empty();
            });
        webServer.setLibraryRestoreHandler(
            [&archive](const std::string& tid,
                       pipensx::RestoreStartResult& out,
                       std::string& err) {
                std::atomic<bool> cancelled{false};
                return archive.restoreTitle(tid, cancelled, out, err, false);
            });

        // Keep the catalogue tab from starting a redundant network refresh
        // against the intentionally empty startup snapshots. The lease is
        // released after the parsed cache has been adopted on the UI thread.
        const bool initialCatalogLease =
            pipensx::tryBeginCatalogRefresh();

        struct PendingArchiveRestore {
            std::string titleId;
            std::string taskId;
            bool prompted = false;
            bool refreshInFlight = false;
            bool launchDialogOpen = false;
            std::shared_ptr<std::atomic<bool>> cancelled;
        };
        PendingArchiveRestore pendingArchiveRestore;
        std::atomic<bool> uiAlive{true};
        struct ArchiveWorkerSlot {
            std::thread thread;
            std::shared_ptr<std::atomic<bool>> cancelled;
            std::shared_ptr<std::atomic<bool>> done;
        };
        std::vector<ArchiveWorkerSlot> archiveRestoreWorkers;
        struct ArchiveRestoreWorkersJoiner {
            std::atomic<bool>* uiAlive;
            PendingArchiveRestore* pending;
            std::vector<ArchiveWorkerSlot>* workers;
            void joinAll() {
                uiAlive->store(false);
                if (pending->cancelled)
                    pending->cancelled->store(true);
                for (auto& slot : *workers) {
                    if (slot.cancelled)
                        slot.cancelled->store(true);
                    if (slot.thread.joinable())
                        slot.thread.join();
                }
                workers->clear();
            }
            ~ArchiveRestoreWorkersJoiner() { joinAll(); }
        } archiveRestoreWorkersJoiner{&uiAlive, &pendingArchiveRestore,
                                      &archiveRestoreWorkers};
        auto reapFinishedArchiveWorkers = [&]() {
            auto it = archiveRestoreWorkers.begin();
            while (it != archiveRestoreWorkers.end()) {
                if (it->done && it->done->load()) {
                    if (it->thread.joinable())
                        it->thread.join();
                    it = archiveRestoreWorkers.erase(it);
                } else {
                    ++it;
                }
            }
        };

        startupStage("MainActivity construction");
        MainActivity* activity = nullptr;
        auto startUiArchiveRestore = [&](const std::string& rawTitleId) {
            const std::string normId = pipensx::normalizeArchiveTitleId(rawTitleId);
            if (normId.empty()) {
                brls::Application::notify(tr("pipensx/installed/restore_failed",
                                             std::string("Invalid title ID")));
                return;
            }
            if (pendingArchiveRestore.cancelled)
                pendingArchiveRestore.cancelled->store(true);
            reapFinishedArchiveWorkers();
            pendingArchiveRestore = PendingArchiveRestore{};
            pendingArchiveRestore.titleId = normId;
            pendingArchiveRestore.cancelled = std::make_shared<std::atomic<bool>>(false);
            if (activity)
                activity->focusDownloadsTab();
            brls::Application::notify(tr("pipensx/installed/restore_starting"));
            auto cancelFlag = pendingArchiveRestore.cancelled;
            auto doneFlag = std::make_shared<std::atomic<bool>>(false);
            ArchiveWorkerSlot slot;
            slot.cancelled = cancelFlag;
            slot.done = doneFlag;
            slot.thread = std::thread(
                [&archive, &pendingArchiveRestore, &uiAlive, normId, cancelFlag, doneFlag] {
                    pipensx::configureBackgroundThread(2, 0x38);
                    pipensx::RestoreStartResult res;
                    std::string err;
                    const bool ok = archive.restoreTitle(
                        normId, *cancelFlag, res, err, true);
                    doneFlag->store(true);
                    if (!uiAlive.load() || cancelFlag->load())
                        return;
                    brls::sync([&pendingArchiveRestore, &uiAlive, cancelFlag, ok, res, err] {
                        if (!uiAlive.load() || cancelFlag->load())
                            return;
                        if (!ok) {
                            pendingArchiveRestore.titleId.clear();
                            pendingArchiveRestore.taskId.clear();
                            auto* dialog = new brls::Dialog(tr(
                                "pipensx/installed/restore_failed", err));
                            dialog->addButton(tr("pipensx/common/ok"), [] {});
                            dialog->open();
                            return;
                        }
                        pendingArchiveRestore.taskId = res.taskId;
                    });
                });
            archiveRestoreWorkers.push_back(std::move(slot));
        };

        activity = new MainActivity(&manager, &catalog, &metadata,
                                    &installed, &settings, &updater,
                                    &favorites, &webServer,
                                    &deploy, &gameUpdates,
                                    &portUninstall, &autorun, &archive,
                                    startUiArchiveRestore, &ultraNxIndex,
                                    &identityService, &userCollectionsService);

        startupStage("push MainActivity");
        brls::Application::pushActivity(activity);
        auto makeOnboardingCallbacks = [&settings, &manager, &ultraNxIndex,
                                        &activity](bool chainDisclaimer) {
            pipensx::ui::OnboardingCallbacks cbs;
            cbs.onDismiss = [&settings, chainDisclaimer] {
                if (chainDisclaimer)
                    pipensx::ui::showCatalogDisclaimer(&settings, [] {});
            };
            cbs.onOpenNativeInstall = [&activity, &settings, chainDisclaimer] {
                auto openSysmods = [&activity] {
                    if (activity && activity->mainFrame())
                        activity->mainFrame()->selectTabByName("sysmodules",
                                                               true);
                };
                if (chainDisclaimer &&
                    !settings.get().catalogDisclaimerAcknowledged) {
                    pipensx::ui::showCatalogDisclaimer(&settings, openSysmods);
                } else {
                    openSysmods();
                }
            };
            cbs.onSourceConfigured =
                [&settings, &manager, &ultraNxIndex, &activity,
                 chainDisclaimer](pipensx::DebridProviderKind provider,
                                  bool torrenting, bool betaOptIn) {
                    auto postSource = [&settings, &manager, &ultraNxIndex,
                                       &activity, chainDisclaimer, provider,
                                       torrenting, betaOptIn] {
                        const auto vals = settings.get();
                        if (activity && activity->mainFrame()) {
                            const bool show =
                                !isEshopAppletMode() &&
                                !vals.catalogUltraNxOnly;
                            activity->mainFrame()->setNavTabVisible(
                                pipensx::ui::NavIconType::Ports, show);
                            activity->mainFrame()->setNavTabVisible(
                                pipensx::ui::NavIconType::Retro, show);
                        }
                        const bool needUltraNxLogin =
                            vals.ultraNxEnabled && !vals.hasUltraNxAuth();
                        const bool needDebridLink =
                            !torrenting &&
                            provider != pipensx::DebridProviderKind::UltraNx;
                        const bool offerNativeWizard =
                            pipensx::ui::nativeHosAvailable() &&
                            pipensx::shouldOfferPostSourceNativeWizard(
                                chainDisclaimer, betaOptIn,
                                vals.nativeBackgroundInstall,
                                vals.ultraNxEnabled, torrenting, provider);
                        auto promptNativeWizard =
                            [&settings, &manager, &ultraNxIndex, &activity] {
                                if (settings.get().nativeBackgroundInstall)
                                    return;
                                auto* dlg = new brls::Dialog(tr(
                                    "pipensx/onboarding/post_source_native_prompt"));
                                dlg->addButton(tr("pipensx/common/later"),
                                               [] {});
                                dlg->addButton(
                                    tr("pipensx/onboarding/post_source_native_confirm"),
                                    [&settings, &manager, &ultraNxIndex,
                                     &activity] {
                                        pipensx::ui::OnboardingCallbacks ncbs;
                                        ncbs.onOpenNativeInstall = [&activity] {
                                            if (activity &&
                                                activity->mainFrame())
                                                activity->mainFrame()
                                                    ->selectTabByName(
                                                        "sysmodules", true);
                                        };
                                        pipensx::ui::pushOnboarding(
                                            &settings, &manager, &ultraNxIndex,
                                            pipensx::ui::OnboardingMode::
                                                NativeWizardOnly,
                                            std::move(ncbs));
                                    });
                                dlg->open();
                            };
                        if (needUltraNxLogin) {
                            auto offered = std::make_shared<bool>(false);
                            brls::Application::pushActivity(
                                new pipensx::ui::UltraNxAccountActivity(
                                    &settings, &manager, &ultraNxIndex,
                                    [&settings, offerNativeWizard,
                                     promptNativeWizard, offered] {
                                        if (!offerNativeWizard || *offered)
                                            return;
                                        if (settings.get().hasUltraNxAuth()) {
                                            *offered = true;
                                            promptNativeWizard();
                                        }
                                    },
                                    /*closeOnSignIn=*/true));
                        }
                        if (needDebridLink)
                            pipensx::ui::DebridLinkView::push(
                                &settings, &manager, provider);
                        if (offerNativeWizard && !needUltraNxLogin &&
                            !needDebridLink) {
                            promptNativeWizard();
                        }
                    };
                    if (chainDisclaimer) {
                        pipensx::ui::showCatalogDisclaimer(&settings,
                                                           postSource);
                    } else {
                        postSource();
                    }
                };
            return cbs;
        };

#ifdef PIPENSX_ENABLE_TEST_API
        webServer.setTestUiHandlers(
            [&activity, &uiAlive](std::string& json, std::string& error) {
                if (!uiAlive.load() || gUiShuttingDown.load()) {
                    error = "UI shutting down";
                    return false;
                }
                bool ok = false;
                if (!runOnUiThread([&] {
                        if (!activity || !activity->mainFrame())
                            return;
                        const auto stack = brls::Application::getActivitiesStack();
                        brls::View* focused = brls::Application::getCurrentFocus();
                        nlohmann::json j;
                        j["activeTab"] = activity->mainFrame()->activeTabName();
                        j["visibleTabs"] = activity->mainFrame()->visibleTabNames();
                        j["activityStackDepth"] = stack.size();
                        j["modalOpen"] = stack.size() > 1;
                        j["focusedView"] = focused ? focused->describe() : "";
                        json = j.dump();
                        ok = true;
                    })) {
                    error = "UI state timed out";
                    return false;
                }
                return ok;
            },
            [&activity, &uiAlive](const std::string& tab, bool focusContent,
                                  bool popModals, std::string& error) {
                if (!uiAlive.load() || gUiShuttingDown.load()) {
                    error = "UI shutting down";
                    return false;
                }
                bool ok = false;
                std::string innerErr;
                if (!runOnUiThread([&] {
                        if (!activity || !activity->mainFrame()) {
                            innerErr = "main frame unavailable";
                            return;
                        }
                        if (popModals) {
                            while (brls::Application::getActivitiesStack().size() > 1)
                                brls::Application::popActivity(
                                    brls::TransitionAnimation::NONE);
                        }
                        if (!activity->mainFrame()->selectTabByName(
                                tab, focusContent)) {
                            innerErr = "unknown or hidden tab: " + tab;
                            return;
                        }
                        ok = true;
                    })) {
                    error = "UI navigation timed out";
                    return false;
                }
                if (!ok)
                    error = innerErr;
                return ok;
            },
            [&activity, &uiAlive, &settings, &manager, &ultraNxIndex,
             makeOnboardingCallbacks](const std::string& mode, int slide,
                                      bool popModals, bool resetFlag,
                                      std::string& error) {
                if (!uiAlive.load() || gUiShuttingDown.load()) {
                    error = "UI shutting down";
                    return false;
                }
                bool ok = false;
                std::string innerErr;
                if (!runOnUiThread([&] {
                        if (!activity || !activity->mainFrame()) {
                            innerErr = "main frame unavailable";
                            return;
                        }
                        if (popModals) {
                            while (brls::Application::getActivitiesStack().size() > 1)
                                brls::Application::popActivity(
                                    brls::TransitionAnimation::NONE);
                        }
                        if (resetFlag) {
                            pipensx::AppSettingsData vals = settings.get();
                            vals.onboardingVersionSeen = 0;
                            std::string saveErr;
                            settings.update(vals, saveErr);
                        }
                        pipensx::ui::OnboardingMode obMode =
                            pipensx::ui::OnboardingMode::WhatsNew;
                        if (mode == "first_run")
                            obMode = pipensx::ui::OnboardingMode::FirstRun;
                        else if (mode == "source_wizard")
                            obMode =
                                pipensx::ui::OnboardingMode::SourceWizardOnly;
                        else if (mode == "native_wizard")
                            obMode =
                                pipensx::ui::OnboardingMode::NativeWizardOnly;
                        pipensx::ui::pushOnboarding(
                            &settings, &manager, &ultraNxIndex, obMode,
                            makeOnboardingCallbacks(/*chainDisclaimer=*/false),
                            slide);
                        ok = true;
                    })) {
                    error = "UI onboarding trigger timed out";
                    return false;
                }
                if (!ok)
                    error = innerErr;
                return ok;
            });
#endif
        if (updatePendingFinish) {
            // Finish an update staged before a previous quit. User-triggered so
            // a helper that fails to load can never become an automatic loop.
            startupStage("pending update prompt");
            const std::string helper = launchUpdater.helperPath();
            const std::string targetPath = launchUpdater.targetPath();
            auto* dialog = new brls::Dialog(
                tr("pipensx/settings/update_pending_install"));
            dialog->addButton(tr("pipensx/settings/install_and_restart"),
                              [helper, targetPath] {
#ifdef __SWITCH__
                if (!envHasNextLoad()) {
                    brls::Application::notify(
                        tr("pipensx/settings/update_no_restart"));
                    return;
                }
                const std::string arguments =
                    "\"" + helper + "\" --finish-update \"" + targetPath + "\"";
                const Result result = envSetNextLoad(helper.c_str(),
                                                     arguments.c_str());
                if (R_FAILED(result)) {
                    brls::Application::notify(
                        tr("pipensx/settings/update_restart_failed"));
                    return;
                }
#endif
                brls::Application::quit();
            });
            dialog->addButton(tr("pipensx/common/later"), [] {});
            dialog->open();
        }
        // pipensx 2.0 onboarding + interactive source wizard:
        // - Fresh installs see the 2.0 intro followed directly by the guided
        //   source wizard (then catalog disclaimer and login/link views).
        // - Existing installs upgrading to 2.0 see the 4-slide 2.0 intro once
        //   (with CTAs to enter the app, open native background install setup,
        //   or reconfigure their download source).
        if (!settings.get().firstRunCompleted) {
            startupStage("onboarding 2.0 + first-run wizard");
            pipensx::ui::pushOnboarding(
                &settings, &manager, &ultraNxIndex,
                pipensx::ui::OnboardingMode::FirstRun,
                makeOnboardingCallbacks(/*chainDisclaimer=*/true));
        } else if (settings.get().onboardingVersionSeen <
                   pipensx::ui::kCurrentOnboardingVersion) {
            startupStage("onboarding 2.0 whats-new");
            pipensx::ui::pushOnboarding(
                &settings, &manager, &ultraNxIndex,
                pipensx::ui::OnboardingMode::WhatsNew,
                makeOnboardingCallbacks(/*chainDisclaimer=*/true));
        } else {
            startupStage("catalog disclaimer");
            pipensx::ui::showCatalogDisclaimer(&settings, [&settings, &manager,
                                                           &ultraNxIndex] {
                if (!settings.get().ultraNxLegacyMigrationNotice)
                    return;
                auto* dlg = new brls::Dialog(
                    tr("pipensx/ultranx/migration_notice_body"));
                dlg->addButton(tr("pipensx/common/later"), [&settings] {
                    pipensx::AppSettingsData v = settings.get();
                    v.ultraNxLegacyMigrationNotice = false;
                    std::string err;
                    settings.update(v, err);
                });
                dlg->addButton(
                    tr("pipensx/ultranx/sign_in_button"),
                    [&settings, &manager, &ultraNxIndex] {
                        pipensx::AppSettingsData v = settings.get();
                        v.ultraNxLegacyMigrationNotice = false;
                        std::string err;
                        settings.update(v, err);
                        brls::Application::pushActivity(
                            new pipensx::ui::UltraNxAccountActivity(
                                &settings, &manager, &ultraNxIndex, {},
                                /*closeOnSignIn=*/true));
                    });
                dlg->open();
            });
        }

        if (!updatePendingFinish && settings.get().checkForUpdatesOnLaunch) {
            updater.checkAsync([](pipensx::UpdateCheckResult result) {
                if (!result.ok || !result.updateAvailable)
                    return;
                brls::sync([version = std::move(result.release.version)] {
                    brls::Application::notify(
                        tr("pipensx/settings/update_available_launch", version));
                });
            });
        }

        startupStage("first main loop");
        bool firstFrame = true;
        uint64_t lastInputMs = now_ms();
        // Screen-off state (B5): the guard restores the panel on any exit
        // path — including an exception unwind — so the console can never be
        // left on a black panel that reads as a hung system. `backlightOff`
        // mirrors guard.isOff() on this thread; the watchdog below only ever
        // calls switchBacklightOn() directly (idempotent) and never touches
        // the guard, so there is no cross-thread state to race on.
        pipensx::SwitchBacklightGuard backlightGuard;
        bool backlightOff = false;
        struct PendingArchiveRefreshJoiner {
            std::atomic<bool>* uiAlive;
            std::thread thread;
            void join() {
                if (thread.joinable())
                    thread.join();
            }
            ~PendingArchiveRefreshJoiner() {
                uiAlive->store(false);
                join();
            }
        } pendingArchiveRefreshWorker{&uiAlive, {}};
        uint64_t saverShownMs = 0;
        bool screenOffAttempted = false;
        bool saverInputBlocked = false;
        pipensx::TransferScreenTimer transferScreenTimer;
        pipensx::WakeInputGuard wakeInputGuard;
        pipensx::QueueSleepPolicy queueSleepPolicy;
        pipensx::QueueSleepPolicy queueSoundPolicy;
        pipensx::BatteryPausePolicy batteryPausePolicy;
        uint64_t lastBatteryCheckMs = 0;
        bool queueSleepRequested = false;
        struct ResumeSignal {
            AppletHookCookie cookie{};
            bool resumed = false;
            ResumeSignal() {
                appletHook(&cookie, [](AppletHookType type, void* context) {
                    if (type == AppletHookType_OnResume)
                        static_cast<ResumeSignal*>(context)->resumed = true;
                }, this);
            }
            ~ResumeSignal() { appletUnhook(&cookie); }
        } resumeSignal;
        // Watchdog against hanging the system (B5): the UI thread pets
        // `uiHeartbeat` every frame; this thread logs a stall as a
        // [diagnostic] level=error ANR record (F2) — the last UI stage plus
        // install/deploy/torrent activity — and forces the panel back on so
        // a hang can never present as a dead black screen (cf. Max 05.09
        // "emunand won't boot"). It never pops activities or touches the
        // download queue — dismissal stays on the UI thread in the idle
        // block below.
        std::atomic<uint64_t> uiHeartbeat{now_ms()};
        std::atomic<bool> watchdogStop{false};
        std::mutex watchdogMutex;
        std::condition_variable watchdogCv;
        // ANR context (F2): the main loop republishes these lock-free every
        // 250 ms from state it already computes. The watchdog must not call
        // manager/deploy getters here — they take the same mutexes a stuck
        // UI thread (or a worker it joins on) may hold, and the dump would
        // hang on the very lock that caused the stall.
        std::atomic<bool> anrTransferActive{false};
        std::atomic<bool> anrInstallActive{false};
        std::atomic<int> anrDeployPhase{
            static_cast<int>(pipensx::SwitchDeployPhase::Idle)};
        std::thread watchdogThread([&] {
            pipensx::configureBackgroundThread(2, 0x3A);
            bool stallActive = false;
            uint64_t stallSinceMs = 0;
            uint64_t lastAnrLogMs = 0;
            while (!watchdogStop.load(std::memory_order_relaxed)) {
                {
                    std::unique_lock<std::mutex> lock(watchdogMutex);
                    watchdogCv.wait_for(lock, std::chrono::seconds(1), [&] {
                        return watchdogStop.load(std::memory_order_relaxed);
                    });
                }
                if (watchdogStop.load(std::memory_order_relaxed))
                    break;
                const uint64_t heartbeat =
                    uiHeartbeat.load(std::memory_order_relaxed);
                const uint64_t now = now_ms();
                if (now - heartbeat > 10000) {
                    if (!stallActive) {
                        stallActive = true;
                        // The stall began when the UI last petted the
                        // heartbeat; `now` would overstate by up to one
                        // watchdog poll.
                        stallSinceMs = heartbeat;
                        log_msg("[watchdog] main loop stall %llums, "
                                "forcing backlight on\n",
                                (unsigned long long)(now - heartbeat));
                        // Fail-safe only: a hung UI thread may have left the
                        // panel off. Idempotent — the UI thread's turnOn()
                        // afterwards is a harmless second call.
                        pipensx::switchBacklightOn();
                    }
                    // Re-log every 10 s while the UI stays stuck: a growing
                    // stall_ms separates a transient frame stall from a dead
                    // main loop, and repeated lines prove the watchdog is
                    // still alive. diagnostic_error also log_flush()es, so
                    // the record survives a hard power-off for the next QR
                    // report — where [diagnostic] is the primary triage
                    // signal (stage=anr, tag=main_loop).
                    if (lastAnrLogMs == 0 || now - lastAnrLogMs >= 10000) {
                        lastAnrLogMs = now;
                        diagnostic_error("anr", "main_loop",
                                         "event=ui_stall stall_ms=%llu "
                                         "stage=%s transfer_active=%d "
                                         "install_active=%d deploy_phase=%s",
                                         (unsigned long long)(now -
                                                              stallSinceMs),
                                         switch_crashlog_last_stage(),
                                         anrTransferActive.load(
                                             std::memory_order_relaxed)
                                             ? 1 : 0,
                                         anrInstallActive.load(
                                             std::memory_order_relaxed)
                                             ? 1 : 0,
                                         anrDeployPhaseName(anrDeployPhase.load(
                                             std::memory_order_relaxed)));
                    }
                } else {
                    if (stallActive) {
                        stallActive = false;
                        const uint64_t stallMs = heartbeat - stallSinceMs;
                        lastAnrLogMs = 0;
                        log_msg("[watchdog] main loop recovered after "
                                "%llums\n",
                                (unsigned long long)stallMs);
                        // Snapshots are kept in QR reports like errors, so
                        // the recovery is visible even when the stall lines
                        // were trimmed from the tail.
                        diagnostic_snapshot("anr", "main_loop",
                                            "event=ui_recovered stall_ms=%llu",
                                            (unsigned long long)stallMs);
                    }
                }
            }
        });
        struct WatchdogJoiner {
            std::atomic<bool>* stop;
            std::thread* thread;
            ~WatchdogJoiner() {
                stop->store(true, std::memory_order_relaxed);
                if (thread->joinable())
                    thread->join();
            }
        } watchdogJoiner{&watchdogStop, &watchdogThread};
        uint64_t lastDeployOfferPollMs = now_ms();
        pipensx::SwitchDeployPhase lastDeployPhase =
            pipensx::SwitchDeployPhase::Idle;
        bool deployOfferDialogOpen = false;
        bool seedingNoticeShown = false;
        // Download/install lifecycle notifications (#33): the main loop is the
        // only place that runs regardless of which screen is focused, so
        // terminal status transitions are surfaced here as toasts instead of
        // requiring the Downloads tab to stay open. The map only tracks tasks
        // observed after startup, so pre-existing rows never re-notify.
        std::unordered_map<std::string, pipensx::DownloadStatus> lastTaskStatus;
        bool taskStatusSeeded = false;
        uint64_t lastDownloadScanMs = now_ms();
        uint64_t lastPerfMs = 0;
        pipensx::SwitchDeploySnapshot deployState{};
        bool activeTransfer = false;
        bool managerActiveTransfer = false;
        bool previousTransferActive = false;
        bool imageInstallActive = false;
        bool updateBadgeApplied = false;
        bool initialDataPublished = false;
        std::shared_ptr<const GameMetadataIndexSnapshot> remoteMetadata;
        while (true) {
            if (!initialDataPublished &&
                initialData->ready.load(std::memory_order_acquire)) {
                startupStage("initial catalog/metadata adopt");
                if (initialDataLoader.thread.joinable())
                    initialDataLoader.thread.join();
                if (initialData->catalogOk) {
                    catalog.adopt(std::move(initialData->catalog));
                } else if (!initialData->catalogError.empty()) {
                    diagnostic_error("catalog", "startup_load", "error=%s",
                                     initialData->catalogError.c_str());
                }
                if (initialData->metadataOk) {
                    metadata.adopt(std::move(initialData->metadata));
                } else if (!initialData->metadataError.empty()) {
                    diagnostic_error("metadata", "startup_load", "error=%s",
                                     initialData->metadataError.c_str());
                }
                if (initialCatalogLease)
                    pipensx::endCatalogRefresh();
                initialDataPublished = true;
                startupStage("initial data published");
                activity->refreshLoadedData();
            }
            const auto publishedMetadata = metadata.sharedIndex();
            if (publishedMetadata != remoteMetadata) {
                remoteMetadata = publishedMetadata;
                webServer.updateMetadata(remoteMetadata);
            }
            const uint64_t nowPerf = now_ms();
            if (lastPerfMs == 0 || nowPerf - lastPerfMs >= 250) {
                lastPerfMs = nowPerf;
                deployState = deploy.snapshot();
                const bool managerActive = manager.hasActiveTransfer();
                managerActiveTransfer = managerActive;
                activeTransfer = managerActive ||
                                  webServer.benchmarkActive() ||
                                  deployState.active();
                if (activeTransfer && !previousTransferActive)
                    lastInputMs = nowPerf;
                previousTransferActive = activeTransfer;
                const bool installActive = manager.hasActiveInstallation() ||
                    webServer.benchmarkActive() ||
                    deployState.phase ==
                        pipensx::SwitchDeployPhase::InstallingPackages ||
                    deployState.phase ==
                        pipensx::SwitchDeployPhase::CommittingPackage;
                // ANR context for the watchdog (F2): republished from state
                // this poll already computed, lock-free, so the watchdog's
                // stall dump never blocks on a mutex the stuck UI thread may
                // hold.
                anrTransferActive.store(activeTransfer,
                                        std::memory_order_relaxed);
                anrInstallActive.store(installActive,
                                       std::memory_order_relaxed);
                anrDeployPhase.store(static_cast<int>(deployState.phase),
                                     std::memory_order_relaxed);
                if (installActive != imageInstallActive) {
                    imageInstallActive = installActive;
                    configureImageCache(installActive);
                }
                performance.setActive(activeTransfer);
                const auto powerSnap = manager.powerSnapshot();
                queueSleepRequested = queueSleepPolicy.update(
                    powerSnap, settings.get().sleepAfterDownloads,
                    activeTransfer);
                if (queueSoundPolicy.update(
                        powerSnap, settings.get().completionSoundEnabled,
                        activeTransfer)) {
                    brls::async([] { pipensx::switchPlayCompletionSound(); });
                }

                const uint32_t lowBatteryThreshold =
                    settings.get().lowBatteryPausePercent;
                if (lowBatteryThreshold == 0) {
                    batteryPausePolicy.update(0, 100, false, false);
                } else {
                    const uint64_t batteryNowMs = now_ms();
                    if (lastBatteryCheckMs == 0 ||
                        batteryNowMs < lastBatteryCheckMs ||
                        batteryNowMs - lastBatteryCheckMs >= 5000) {
                        lastBatteryCheckMs = batteryNowMs;
                        uint32_t batteryPercent = 100;
                        bool charging = true;
                        if (pipensx::switchReadBatteryStatus(batteryPercent,
                                                             charging) &&
                            batteryPausePolicy.update(lowBatteryThreshold,
                                                      batteryPercent, charging,
                                                      activeTransfer)) {
                            log_msg("[power] low battery (%u%% <= %u%%); "
                                    "pausing downloads\n",
                                    static_cast<unsigned>(batteryPercent),
                                    static_cast<unsigned>(lowBatteryThreshold));
                            manager.pauseAll();
                            brls::Application::notify(tr(
                                "pipensx/downloads/battery_auto_paused",
                                batteryPercent));
                        }
                    }
                }

                metadata.setImageNetwork(
                    activeTransfer
                        ? GameMetadataService::ImageNetwork::Throttled
                        : GameMetadataService::ImageNetwork::Full);
            }
            beginImageUploadFrame();
            if (!brls::Application::mainLoop())
                break;
            // Safety net: if a view hid or detached the focused control,
            // restore focus to the top activity's default focusable view.
            if (brls::Application::getCurrentFocus() == nullptr &&
                !pipensx::ui::burnInSaverIsTop()) {
                const auto& stack = brls::Application::getActivitiesStack();
                if (!stack.empty() && stack.back()) {
                    if (brls::View* fallback = stack.back()->getDefaultFocus())
                        brls::Application::giveFocus(fallback);
                }
            }
            const uint64_t remoteQuitAt =
                remoteUpdateQuitAtMs.load(std::memory_order_relaxed);
            if (remoteQuitAt != 0 && now_ms() >= remoteQuitAt) {
                remoteUpdateQuitAtMs.store(0, std::memory_order_relaxed);
                log_msg("[update] applying remotely uploaded NRO\n");
                brls::Application::quit();
            }
            if (!updateBadgeApplied && installedScanDone.load()) {
                updateBadgeApplied = true;
                activity->refreshUpdateBadge();
            }
            if (initialDataPublished && installedScanDone.load()) {
                performance.setStartupBoost(false);
            }
            if (deployState.phase != lastDeployPhase) {
                if (deployState.phase == pipensx::SwitchDeployPhase::Completed) {
                    brls::Application::notify(deployState.detail.empty()
                        ? tr("pipensx/deploy/completed")
                        : tr("pipensx/deploy/completed_warning",
                             deployState.detail));
                    // LayeredFS ports deploy to /atmosphere and frequently
                    // depend on overclocking. Warn once after a successful
                    // install; pipensx only detects sys-clk, it never applies
                    // clock changes on its own.
                    if (deployState.layeredFs) {
                        const char* overclockKey =
                            deployState.performanceProfileDetected
                                ? "pipensx/deploy/overclock_profile_found"
                                : deployState.performanceToolDetected
                                    ? "pipensx/deploy/overclock_profile_missing"
                                    : "pipensx/deploy/overclock_tool_missing";
                        auto* overclockDialog =
                            new brls::Dialog(tr(overclockKey));
                        overclockDialog->addButton(
                            tr("pipensx/common/ok"), [] {});
                        overclockDialog->open();
                    }
                    // The port now lives in /switch, so the downloaded
                    // files only waste SD space. Offer to delete them.
                    const auto deployed =
                        manager.snapshotUi(deployState.taskId);
                    if (deployed &&
                        std::find(deployed->fileSelection.begin(), deployed->fileSelection.end(),
                                  static_cast<uint8_t>(pipensx::FileAction::Download)) ==
                            deployed->fileSelection.end() &&
                        (deployed->status ==
                             pipensx::DownloadStatus::Completed ||
                         deployed->status ==
                             pipensx::DownloadStatus::Installed)) {
                        const std::string cleanupTaskId = deployState.taskId;
                        auto* cleanupDialog = new brls::Dialog(tr(
                            "pipensx/deploy/cleanup_question", deployed->name));
                        cleanupDialog->addButton(
                            tr("pipensx/downloads/remove_keep"), [] {});
                        cleanupDialog->addButton(
                            tr("pipensx/downloads/remove_delete"),
                            [&manager, cleanupTaskId] {
                                brls::async([&manager, cleanupTaskId] {
                                    std::string error;
                                    if (!manager.remove(cleanupTaskId, true,
                                                        error))
                                        brls::sync([error] {
                                            brls::Application::notify(error);
                                        });
                                });
                            });
                        cleanupDialog->open();
                    }
                }
                else if (deployState.phase ==
                         pipensx::SwitchDeployPhase::Failed)
                    brls::Application::notify(
                        tr("pipensx/deploy/failed") +
                        (deployState.detail.empty()
                             ? std::string() : " " + deployState.detail));
                else if (deployState.phase ==
                         pipensx::SwitchDeployPhase::Cancelled)
                    brls::Application::notify(tr("pipensx/deploy/cancelled"));
                lastDeployPhase = deployState.phase;
            }

            // Throttled scan of task statuses: notify once per terminal
            // transition (download complete, install complete, download failed).
            const uint64_t frameNowMs = now_ms();
            if (frameNowMs - lastDownloadScanMs >= 1000) {
                lastDownloadScanMs = frameNowMs;
                std::unordered_set<std::string> seen;
                for (const pipensx::DownloadTask& task : manager.snapshotUi()) {
                    if (!seedingNoticeShown && settings.get().firstRunCompleted &&
                        !settings.get().seedingNoticeAcknowledged &&
                        settings.get().liveSeedingEnabled &&
                        task.source == pipensx::TaskSource::Torrent &&
                        (task.status == pipensx::DownloadStatus::Downloading ||
                         task.status == pipensx::DownloadStatus::Installing || task.seeding)) {
                        seedingNoticeShown = true;
                        auto* notice = new brls::Dialog(tr("pipensx/seeding/notice"));
                        notice->addButton(tr("pipensx/seeding/acknowledge"), [&settings] {
                            auto values = settings.get();
                            values.seedingNoticeAcknowledged = true;
                            std::string error;
                            if (!settings.update(values, error))
                                brls::Application::notify(error);
                        });
                        notice->open();
                    }
                    seen.insert(task.id);
                    if (!taskStatusSeeded) {
                        lastTaskStatus[task.id] = task.status;
                        continue;
                    }
                    auto previous = lastTaskStatus.find(task.id);
                    pipensx::DownloadStatus prevStatus = pipensx::DownloadStatus::Downloading;
                    if (previous == lastTaskStatus.end()) {
                        lastTaskStatus[task.id] = task.status;
                        if (task.status != pipensx::DownloadStatus::Completed &&
                            task.status != pipensx::DownloadStatus::Installed &&
                            task.status != pipensx::DownloadStatus::Error)
                            continue;
                    } else {
                        prevStatus = previous->second;
                        if (prevStatus == task.status)
                            continue;
                        lastTaskStatus[task.id] = task.status;
                    }
                    if (task.status == pipensx::DownloadStatus::Completed) {
                        lastDeployOfferPollMs = 0;
                        if (pipensx::isRetroDownloadTask(manager.rootPath(), task.id)) {
                            pipensx::ui::autoPrepareCompletedRetroTask(&manager, &metadata, task.id);
                        } else if (task.mode == pipensx::TransferMode::DownloadOnly &&
                                   pipensx::taskHasPortOrArchiveFiles(manager.rootPath(), task)) {
                            pipensx::ui::openPortNoticeDialog();
                        } else {
                            brls::Application::notify(
                                tr("pipensx/notify/download_completed", task.name));
                        }
                    } else if (task.status == pipensx::DownloadStatus::Installed) {
                        brls::Application::notify(
                            tr("pipensx/notify/install_completed", task.name));
                        activity->refreshInstalledAndRecheck();
                    }
                    else if (task.status == pipensx::DownloadStatus::Error) {
                        const bool installFailed =
                            prevStatus == pipensx::DownloadStatus::Installing ||
                            prevStatus == pipensx::DownloadStatus::Committing ||
                            task.mode == pipensx::TransferMode::StreamInstall;
                        brls::Application::notify(tr(
                            installFailed ? "pipensx/notify/install_failed"
                                          : "pipensx/notify/download_failed",
                            task.name));
                    }
                }
                for (auto it = lastTaskStatus.begin();
                     it != lastTaskStatus.end();) {
                    if (seen.count(it->first) == 0)
                        it = lastTaskStatus.erase(it);
                    else
                        ++it;
                }
                if (!taskStatusSeeded) {
                    pipensx::ui::syncExistingRetroLibrary(&manager, &metadata);
                }
                taskStatusSeeded = true;
            }

            const uint64_t deployPollNowMs = now_ms();
            if (deployPollNowMs - lastDeployOfferPollMs >= 10000 &&
                !activeTransfer && !deployState.active() &&
                !deployOfferDialogOpen) {
                lastDeployOfferPollMs = deployPollNowMs;
                deploy.scheduleDeployOfferPoll();
            }
            if (!deployOfferDialogOpen) {
                auto offer = deploy.takePendingDeployOffer();
                if (offer) {
                    const std::string offerId = offer->taskId;
                    if (offer->autorunPostDeploy) {
                        deployOfferDialogOpen = true;
                        pipensx::AutorunProfile profile;
                        std::string profileError;
                        if (pipensx::loadAutorunProfile(manager.rootPath(), offerId, profile, profileError) &&
                            profile.coverUrl.empty()) {
                            if (const auto* entry = catalog.findByInfoHash(offerId)) {
                                profile.coverUrl = entry->posterUrl;
                                pipensx::saveAutorunProfile(manager.rootPath(), offerId, profile, profileError);
                            }
                        }
                        pipensx::ui::openAutorunPostInstallDialog(
                            offerId, manager, &autorun,
                            [&deploy, offerId, &deployOfferDialogOpen] {
                                deployOfferDialogOpen = false;
                                deploy.dismissDeployOffer(offerId);
                            });
                    } else {
                        auto inspection = std::move(offer->inspection);
                    if (offer->autoStart && inspection.canStart()) {
                        std::string startError;
                        if (deploy.start(offerId, startError, true, false, false, &inspection))
                            deploy.dismissDeployOffer(offerId);
                        else
                            brls::Application::notify(startError.empty()
                                ? tr("pipensx/deploy/failed")
                                : startError);
                    } else if (offer->autoStart) {
                        deploy.clearAutoCopy(offerId);
                        deploy.dismissDeployOffer(offerId);
                        if (pipensx::switchDeployOffersCopy(inspection.problem)) {
                            brls::Application::pushActivity(
                                new pipensx::ui::SwitchDeployPreviewActivity(
                                    std::move(inspection), &deploy),
                                brls::TransitionAnimation::NONE);
                        } else {
                            brls::Application::notify(
                                tr("pipensx/port_install/copy_skipped") +
                                (inspection.detail.empty() ? std::string() : " " + inspection.detail));
                        }
                    } else {
                    deployOfferDialogOpen = true;
                    const auto task = manager.snapshotUi(offerId);
                    const std::string name =
                        task ? task->name : offerId.substr(0, 8);
                    auto* dialog = new brls::Dialog(
                        tr("pipensx/deploy/offer_question", name));
                    dialog->addButton(
                        tr("pipensx/deploy/copy"),
                        [&deploy, offerId,
                         inspection = std::move(inspection),
                         &deployOfferDialogOpen]() mutable {
                            deployOfferDialogOpen = false;
                            deploy.dismissDeployOffer(offerId);
                            // Dialog is still alive until this callback
                            // returns. Re-home focus onto the root activity so
                            // pushActivity does not onFocusLost a view that is
                            // about to be deleted with the dialog.
                            const auto stack =
                                brls::Application::getActivitiesStack();
                            if (!stack.empty())
                                brls::Application::giveFocus(
                                    stack.back()->getContentView());
                            if (!inspection.canStart() &&
                                inspection.problem !=
                                    pipensx::SwitchDeployProblem::Conflict &&
                                inspection.problem !=
                                    pipensx::SwitchDeployProblem::NoSpace &&
                                inspection.problem !=
                                    pipensx::SwitchDeployProblem::NoRam) {
                                brls::Application::notify(
                                    inspection.detail.empty()
                                        ? tr("pipensx/deploy/failed")
                                        : inspection.detail);
                                return;
                            }
                            brls::Application::pushActivity(
                                new pipensx::ui::SwitchDeployPreviewActivity(
                                    std::move(inspection), &deploy),
                                brls::TransitionAnimation::NONE);
                        });
                    dialog->addButton(
                        tr("pipensx/common/later"),
                        [&deploy, offerId, &deployOfferDialogOpen] {
                            deployOfferDialogOpen = false;
                            deploy.dismissDeployOffer(offerId);
                        });
                    dialog->open();
                    }
                    }
                }
            }

            brls::ControllerState pad {};
            std::vector<brls::RawTouchState> touches;
            auto* input = brls::Application::getPlatform()->getInputManager();
            input->updateUnifiedControllerState(&pad);
            input->updateTouchStates(&touches);
            bool touched = false;
            for (const auto& touch : touches) {
                if (touch.pressed) { touched = true; break; }
            }
            const bool hasInput = pipensx::ui::controllerHasButtonDown(pad) || touched;
            bool saverOpen = pipensx::ui::burnInSaverIsTop();
            const uint64_t displayNowMs = now_ms();
            if (displayNowMs < lastInputMs) lastInputMs = displayNowMs;
            const bool transferDisplayActive = managerActiveTransfer ||
                                               deployState.active();
            const bool transferWantsDark = transferScreenTimer.update(
                transferDisplayActive, settings.get().blankScreenDuringTransfers,
                hasInput || resumeSignal.resumed || wakeInputGuard.blocking(),
                displayNowMs);
            const bool resumed = resumeSignal.resumed;
            resumeSignal.resumed = false;
            if (resumed)
                if (!eshopMode)
            pipensx::ui::refreshPendingDebridAsync(&settings, &manager);
            if (hasInput || resumed) lastInputMs = displayNowMs;
            if (saverOpen && ((hasInput && !wakeInputGuard.blocking()) || resumed)) {
                wakeInputGuard.begin(displayNowMs);
                backlightGuard.turnOn();
                backlightOff = backlightGuard.isOff();
                log_msg("[saver] wake: absorbing input until release\n");
            }
            const bool waking = wakeInputGuard.blocking();
            const bool stillBlocking = wakeInputGuard.update(hasInput, displayNowMs);
            const bool keepScreenOn = pipensx::shouldKeepTransferScreenOn(
                settings.get(), transferDisplayActive, displayNowMs - lastInputMs);
            if (keepScreenOn) performance.keepDisplayOn(displayNowMs);

            // Keep the cover in place through touch END and controller release.
            // Borealis input blocks alone do not intercept touch recognizers.
            if (saverOpen && !stillBlocking &&
                (waking || (transferDisplayActive && keepScreenOn) ||
                 (!transferDisplayActive && !settings.get().screenSaverEnabled &&
                  !backlightOff))) {
                backlightGuard.turnOn();
                backlightOff = backlightGuard.isOff();
                if (!backlightOff) {
                    brls::Application::popActivity(brls::TransitionAnimation::NONE);
                    saverOpen = false;
                    screenOffAttempted = false;
                    lastInputMs = displayNowMs;
                } else {
                    wakeInputGuard.begin(displayNowMs);
                }
            }
            if (!saverOpen && saverInputBlocked) {
                brls::Application::unblockInputs();
                saverInputBlocked = false;
                backlightGuard.turnOn();
                backlightOff = backlightGuard.isOff();
            }
            const bool idleWantsDark = pipensx::shouldOpenScreenSaver(
                settings.get(), transferDisplayActive, displayNowMs - lastInputMs);
            if (!saverOpen && !stillBlocking && (transferWantsDark || idleWantsDark)) {
                brls::Application::pushActivity(new pipensx::ui::BurnInSaverActivity(),
                                                brls::TransitionAnimation::NONE);
                brls::Application::blockInputs(true);
                saverInputBlocked = true;
                saverOpen = true;
                saverShownMs = displayNowMs;
                screenOffAttempted = false;
            }
            if (saverOpen && !stillBlocking && !waking && !backlightOff &&
                !screenOffAttempted &&
                (transferWantsDark || displayNowMs - saverShownMs >=
                                     pipensx::ui::kScreenOffWarnMs)) {
                screenOffAttempted = true;
                if (performance.ensureAwake() && backlightGuard.turnOff()) {
                    if (auto* saver = pipensx::ui::burnInSaverTop())
                        saver->setPanelOff(true);
                    backlightOff = true;
                    log_msg("[saver] screen off (transfers keep running)\n");
                } else {
                    log_msg("[saver] screen off failed; keeping warning\n");
                }
            }
            if (!pendingArchiveRestore.titleId.empty() &&
                !pendingArchiveRestore.taskId.empty() &&
                !pendingArchiveRestore.prompted &&
                !pendingArchiveRestore.refreshInFlight) {
                const auto taskOpt =
                    manager.snapshotUi(pendingArchiveRestore.taskId);
                if (!taskOpt ||
                    taskOpt->status == pipensx::DownloadStatus::Error ||
                    taskOpt->status == pipensx::DownloadStatus::Removing) {
                    pendingArchiveRestore.titleId.clear();
                    pendingArchiveRestore.taskId.clear();
                } else if (taskOpt->status ==
                           pipensx::DownloadStatus::Installed) {
                    pendingArchiveRestore.refreshInFlight = true;
                    const std::string targetTitleId = pendingArchiveRestore.titleId;
                    const std::string taskName = taskOpt->name;
                    pendingArchiveRefreshWorker.join();
                    pendingArchiveRefreshWorker.thread = std::thread(
                        [&installed, &pendingArchiveRestore, &uiAlive,
                         &settings, &backlightOff,
                         targetTitleId, taskName] {
                        pipensx::configureBackgroundThread(2, 0x3A);
                        std::string ignoreErr;
                        installed.refresh(ignoreErr);
                        if (!uiAlive.load())
                            return;
                        brls::sync([&installed, &pendingArchiveRestore, &uiAlive,
                                    &settings, &backlightOff,
                                    targetTitleId, taskName] {
                            if (!uiAlive.load())
                                return;
                            pendingArchiveRestore.refreshInFlight = false;
                            if (!installed.contains(targetTitleId))
                                return;
                            pendingArchiveRestore.prompted = true;
                            std::string displayName = taskName;
                            for (const auto& t : installed.titles()) {
                                if (t.titleId == targetTitleId && !t.name.empty()) {
                                    displayName = t.name;
                                    break;
                                }
                            }
                            if (settings.get().sleepAfterDownloads ||
                                pipensx::ui::burnInSaverIsTop() || backlightOff) {
                                pendingArchiveRestore.titleId.clear();
                                pendingArchiveRestore.taskId.clear();
                                return;
                            }
                            pendingArchiveRestore.launchDialogOpen = true;
                            auto* dialog = new brls::Dialog(tr(
                                "pipensx/installed/restore_ready_body",
                                displayName));
                            dialog->addButton(
                                tr("pipensx/installed/launch_game"),
                                [&pendingArchiveRestore, targetTitleId] {
                                    pendingArchiveRestore.launchDialogOpen = false;
                                    pendingArchiveRestore.titleId.clear();
                                    pendingArchiveRestore.taskId.clear();
                                    uint64_t appId = 0;
                                    if (InstalledTitleService::parseTitleId(
                                            targetTitleId, appId)) {
                                        const Result rc =
                                            appletRequestLaunchApplication(
                                                appId, nullptr);
                                        if (R_FAILED(rc)) {
                                            brls::Application::notify(tr(
                                                "pipensx/installed/launch_failed"));
                                        }
                                    }
                                });
                            dialog->addButton(
                                tr("pipensx/installed/stay_in_app"),
                                [&pendingArchiveRestore] {
                                    pendingArchiveRestore.launchDialogOpen = false;
                                    pendingArchiveRestore.titleId.clear();
                                    pendingArchiveRestore.taskId.clear();
                                });
                            dialog->open();
                        });
                    });
                }
            }

            if (queueSleepRequested) {
                queueSleepRequested = false;
                // Recheck after UI callbacks: a new task may have been added.
                if (settings.get().sleepAfterDownloads &&
                    !pendingArchiveRestore.launchDialogOpen &&
                    !manager.hasActiveTransfer() && !deploy.snapshot().active() &&
                    !webServer.benchmarkActive()) {
                    performance.setActive(false);
                    std::string saveError;
                    const bool saved = manager.save(saveError);
                    if (!saved)
                        diagnostic_error("power", "save_before_sleep", "error=%s",
                                         saveError.c_str());
                    const auto finalTasks = manager.powerSnapshot();
                    const bool queueDone = !finalTasks.empty() && std::all_of(
                        finalTasks.begin(), finalTasks.end(), [](const auto& task) {
                            return task.status == pipensx::DownloadStatus::Completed ||
                                   task.status == pipensx::DownloadStatus::Installed;
                        });
                    if (saved && (!queueDone || deploy.snapshot().active() ||
                                  webServer.benchmarkActive())) continue;
                    if (!saved || !pipensx::switchRequestSystemSleep()) {
                        brls::Application::notify(saved
                            ? tr("pipensx/settings/sleep_failed") : saveError);
                        if (saverOpen) wakeInputGuard.begin(displayNowMs);
                        backlightGuard.turnOn();
                        backlightOff = backlightGuard.isOff();
                    }
                }
            }
            uiHeartbeat.store(now_ms(), std::memory_order_relaxed);

            if (firstFrame) {
                startupStage("main loop running");
                deploy.scheduleDeployOfferPoll();
                if (!startupRestoreTitleId.empty() && !updatePendingFinish &&
                    settings.get().firstRunCompleted) {
                    startUiArchiveRestore(startupRestoreTitleId);
                }
                if (updatePendingConfirmation) {
                    std::string error;
                    if (!launchUpdater.confirmInstalled(error))
                        diagnostic_error("update", "confirm", "error=%s",
                                         error.c_str());
                    else {
                        log_msg("[update] installed update confirmed\n");
                        brls::Application::notify(
                            tr("pipensx/settings/updated_to", PIPENSX_VERSION));
                    }
                }
                firstFrame = false;
            }
        }

        startupStage("manager shutdown");
        uiAlive.store(false);
        gUiShuttingDown.store(true, std::memory_order_relaxed);
#ifdef PIPENSX_ENABLE_TEST_API
        webServer.setTestUiHandlers({}, {});
#endif
        ncaVerifyGate->cancelAll();
        hosCompatGate->cancelAll();
        installed.requestCancel();
        pendingArchiveRefreshWorker.join();
        archiveRestoreWorkersJoiner.joinAll();
        if (initialDataLoader.thread.joinable())
            initialDataLoader.thread.join();
        // Stop the watchdog first: nothing below pumps the heartbeat, and a
        // late stall log mid-teardown would only confuse a crash triage.
        {
            std::lock_guard<std::mutex> lock(watchdogMutex);
            watchdogStop.store(true, std::memory_order_relaxed);
        }
        watchdogCv.notify_all();
        if (watchdogThread.joinable())
            watchdogThread.join();
        // Visible again before teardown: quitting from behind a switched-off
        // panel looks exactly like a hang.
        if (backlightOff) {
            backlightGuard.turnOn();
            backlightOff = false;
        }
        // The startup title scan references `installed`, which lives on this
        // stack frame — join before anything here is torn down.
        if (installedScanner.thread.joinable())
            installedScanner.thread.join();
        // The web server goes first: its handlers call into deploy, updater,
        // and manager, so its threads must be joined before those services die.
        webServer.shutdown();
        deploy.shutdown();
        updater.shutdown();
        manager.shutdown();
        if (!dht_engine_shutdown())
            diagnostic_error("dht", "shutdown", "sessions remain after manager stop");
        if (saverInputBlocked) brls::Application::unblockInputs();
        performance.setActive(false);
    } catch (const std::exception& error) {
        log_msg("[crash] exception at stage '%s': %s\n",
                "see previous startup marker", error.what());
        log_flush();
    } catch (...) {
        log_msg("[crash] unknown exception\n");
        log_flush();
    }

    startupStage("app-owned teardown complete");
    startupStage("cleanup");
    if (esReady)
        esExit();
    if (nsReady)
        nsExit();
    if (ncmReady)
        ncmExit();
    if (curlReady)
        curl_global_cleanup();
    pipensx::install::releaseNczDecodeArena();
    // Borealis writes into the same handle log_close() owns; drop its pointer
    // before that handle goes away.
    brls::Logger::setLogOutput(nullptr);
    log_close();
    return 0;
}
