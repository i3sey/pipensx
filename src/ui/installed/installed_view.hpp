#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

#include <borealis.hpp>
#include "ui/common/smooth_recycler.hpp"

#include "app/app_settings.hpp"
#include "app/archive_service.hpp"
#include "app/catalog_batch_installer.hpp"
#include "app/catalog_service.hpp"
#include "app/download_manager.hpp"
#include "app/favorites_service.hpp"
#include "app/game_metadata_service.hpp"
#include "app/game_update_install.hpp"
#include "app/game_update_service.hpp"
#include "app/installed_title_service.hpp"
#include "app/native_install_service.hpp"
#include "app/switch_deploy.hpp"
#include "ui/catalog/catalog_helpers.hpp"
#include "ui/common/async_image.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/common/install_preflight_ui.hpp"
#include "ui/detail/game_detail.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

extern "C" {
#include "core/util.h"
}

namespace pipensx::ui {

class InstalledCell : public brls::RecyclerCell {
public:
    using PrimaryAction = std::function<void(InstalledTitle)>;
    using SelectionChanged = std::function<void(const InstalledTitle&)>;
    void setSelectionChanged(SelectionChanged callback) {
        onSelectionChanged_ = std::move(callback);
    }

    InstalledCell() {
        setFocusable(true);
        setAxis(brls::Axis::ROW);
        setAlignItems(brls::AlignItems::CENTER);
        setPadding(12, 16, 12, 16);
        setHeight(92);

        mark_ = new brls::Box();
        mark_->setWidth(4);
        mark_->setHeight(48);
        mark_->setCornerRadius(2);
        mark_->setBackgroundColor(theme::textPrimary());
        mark_->setMarginRight(12);
        mark_->setVisibility(brls::Visibility::GONE);
        addView(mark_);

        image_ = new AsyncRgbaImage();
        image_->setWidth(68);
        image_->setHeight(68);
        image_->setCornerRadius(theme::kRadiusSmall);
        image_->setMarginRight(16);
        image_->setScalingType(brls::ImageScalingType::FILL);
        addView(image_);

        auto* labels = new brls::Box(brls::Axis::COLUMN);
        labels->setGrow(1);
        labels->setShrink(1);
        title_ = new brls::Label();
        title_->setSingleLine(true);
        title_->setAutoAnimate(false);
        title_->setFontSize(21);
        subtitle_ = new brls::Label();
        subtitle_->setSingleLine(true);
        subtitle_->setAutoAnimate(false);
        subtitle_->setFontSize(15);
        subtitle_->setMarginTop(6);
        subtitle_->setTextColor(theme::textSecondary());
        labels->addView(title_);
        labels->addView(subtitle_);
        addView(labels);

        modsBadge_ = new brls::Box(brls::Axis::ROW);
        modsBadge_->setPadding(6, 10, 6, 10);
        modsBadge_->setCornerRadius(theme::kRadiusSmall);
        modsBadge_->setBackgroundColor(theme::sidebarActive());
        modsBadge_->setMarginLeft(12);
        modsBadge_->setShrink(0);
        auto* mods = new brls::Label();
        mods->setText(tr("pipensx/installed/mods_suffix"));
        mods->setFontSize(theme::kFontSmall);
        mods->setTextColor(theme::textPrimary());
        modsBadge_->addView(mods);
        addView(modsBadge_);

        // Keep update availability readable in both console themes.
        chip_ = new brls::Label();
        chip_->setSingleLine(true);
        chip_->setAutoAnimate(false);
        chip_->setFontSize(theme::kFontSmall);
        chip_->setMarginLeft(12);
        chip_->setShrink(0.0f);
        addView(chip_);

        registerClickAction([this](brls::View*) {
            if (onSelectionChanged_)
                onSelectionChanged_(storedTitle_);
            if (!titleId_.empty() && onPrimaryAction_)
                onPrimaryAction_(storedTitle_);
            return true;
        });
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
        updateActionHint(brls::BUTTON_A, tr("pipensx/installed/actions"));
    }

    void setTitle(const InstalledTitle& title,
                  GameMetadataService* metadata) {
        storedTitle_ = title;
        title_->setText(title.name);
        titleId_ = title.titleId;
        publisher_ = title.publisher;
        version_ = title.version;
        displayVersion_ = title.displayVersion;
        modsBadge_->setVisibility(title.hasLayeredFsMods
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        updateSubtitle();
        setArtworkUrl(image_, metadata, title.iconPath, currentIconPath_,
                      imageState_, GameMetadataService::kImageDimIcon);
    }

    void setResult(const GameUpdateResult* result, bool ignored,
                   PrimaryAction onPrimaryAction,
                   std::string foundDisplayVersion = {}) {
        onPrimaryAction_ = std::move(onPrimaryAction);
        ignored_ = ignored;
        const GameUpdateState state =
            result ? result->state : GameUpdateState::NotChecked;
        currentState_ = state;
        currentFoundVersion_ = result ? result->foundVersion : std::string();
        currentFoundDisplayVersion_ = std::move(foundDisplayVersion);
        updateSubtitle();
        const bool available =
            !storedTitle_.isArchived && !ignored &&
            state == GameUpdateState::UpdateAvailable;
        if (storedTitle_.isArchived) {
            updateActionHint(brls::BUTTON_A, tr("pipensx/installed/restore_action"));
            mark_->setVisibility(brls::Visibility::GONE);
            chip_->setText(tr("pipensx/installed/archived_chip"));
            chip_->setTextColor(theme::textSecondary());
            chip_->setVisibility(brls::Visibility::VISIBLE);
            return;
        }
        updateActionHint(brls::BUTTON_A,
                         available ? tr("pipensx/installed/update_action")
                                   : tr("pipensx/installed/actions"));
        mark_->setVisibility(available ? brls::Visibility::VISIBLE
                                       : brls::Visibility::GONE);
        if (ignored) {
            chip_->setText(tr("pipensx/installed/update_chip_ignored"));
            chip_->setTextColor(theme::textSecondary());
            chip_->setVisibility(brls::Visibility::VISIBLE);
            return;
        }
        switch (state) {
        case GameUpdateState::UpdateAvailable:
            chip_->setText(tr("pipensx/installed/update_chip_available"));
            chip_->setTextColor(theme::textPrimary());
            chip_->setVisibility(brls::Visibility::VISIBLE);
            break;
        case GameUpdateState::CheckError:
            chip_->setText(tr("pipensx/installed/update_chip_error"));
            chip_->setTextColor(theme::textPrimary());
            chip_->setVisibility(brls::Visibility::VISIBLE);
            break;
        case GameUpdateState::UpToDate:
        case GameUpdateState::SourceUnknown:
        case GameUpdateState::NotChecked:
        case GameUpdateState::Checking:
        default:
            chip_->setText("");
            chip_->setVisibility(brls::Visibility::GONE);
            break;
        }
    }

    void onFocusGained() override {
        brls::RecyclerCell::onFocusGained();
        title_->setAnimated(true);
        if (onSelectionChanged_)
            onSelectionChanged_(storedTitle_);
    }

    void onFocusLost() override {
        brls::RecyclerCell::onFocusLost();
        title_->setAnimated(false);
    }

private:
    void updateSubtitle() {
        std::string subtitle;
        if (!publisher_.empty())
            subtitle = publisher_ + " · ";
        const std::string installedVersion =
            !displayVersion_.empty()
                ? displayVersion_
                : formatInstalledVersionLabel(version_, displayVersion_);
        if (storedTitle_.isArchived) {
            subtitle += tr("pipensx/installed/archived_chip");
        } else if (!installedVersion.empty()) {
            subtitle += installedVersion;
            const std::string nextVer =
                !currentFoundDisplayVersion_.empty()
                    ? currentFoundDisplayVersion_
                    : formatTitleVersion(currentFoundVersion_);
            if (!ignored_ &&
                currentState_ == GameUpdateState::UpdateAvailable &&
                !nextVer.empty())
                subtitle += " → " + nextVer;
        }
        subtitle_->setText(subtitle);
    }

    brls::Box* modsBadge_ = nullptr;
    brls::Box* mark_ = nullptr;
    AsyncRgbaImage* image_ = nullptr;
    brls::Label* title_ = nullptr;
    brls::Label* subtitle_ = nullptr;
    brls::Label* chip_ = nullptr;
    InstalledTitle storedTitle_;
    std::string currentIconPath_;
    std::shared_ptr<ImageRequestState> imageState_ =
        std::make_shared<ImageRequestState>();
    std::string titleId_;
    std::string publisher_;
    std::string version_;
    std::string displayVersion_;
    std::string currentFoundVersion_;
    std::string currentFoundDisplayVersion_;
    GameUpdateState currentState_ = GameUpdateState::NotChecked;
    bool ignored_ = false;
    PrimaryAction onPrimaryAction_;
    SelectionChanged onSelectionChanged_;
};

class InstalledDataSource : public brls::RecyclerDataSource {
public:
    explicit InstalledDataSource(GameMetadataService* metadata,
                                 CatalogService* catalog = nullptr)
        : metadata_(metadata), catalog_(catalog) {}

    void setTitles(std::vector<InstalledTitle> titles) {
        updates_.clear();
        rest_.clear();
        for (InstalledTitle& title : titles) {
            if (isUpdateAvailable(title.titleId))
                updates_.push_back(std::move(title));
            else
                rest_.push_back(std::move(title));
        }
    }

    void setResults(const GameUpdateResults* results) { results_ = results; }
    void setUpdates(GameUpdateService* service) { updateService_ = service; }
    void setPrimaryAction(InstalledCell::PrimaryAction onPrimaryAction) {
        onPrimaryAction_ = std::move(onPrimaryAction);
    }

    void setSelectionChanged(InstalledCell::SelectionChanged callback) {
        onSelectionChanged_ = std::move(callback);
    }

    void setLoading(bool loading) { loading_ = loading; }
    bool isLoading() const { return loading_; }

    const std::vector<InstalledTitle>& updateTitles() const { return updates_; }
    size_t titleCount() const { return updates_.size() + rest_.size(); }

    std::string titleIdAt(brls::IndexPath index) const {
        if (index.section >= sectionCount() || index.row < 0)
            return {};
        const auto& titles = sectionTitles(static_cast<int>(index.section));
        return static_cast<size_t>(index.row) < titles.size()
            ? titles[static_cast<size_t>(index.row)].titleId
            : std::string{};
    }

    bool indexForTitle(const std::string& titleId,
                       brls::IndexPath& result) const {
        if (!titleId.empty()) {
            for (size_t section = 0; section < sectionCount(); ++section) {
                const auto& titles =
                    sectionTitles(static_cast<int>(section));
                for (size_t row = 0; row < titles.size(); ++row)
                    if (titles[row].titleId == titleId) {
                        result = brls::IndexPath(section, row);
                        return true;
                    }
            }
        }
        return false;
    }

    brls::IndexPath fallbackIndex(brls::IndexPath preferred) const {
        if (titleCount() == 0)
            return brls::IndexPath(0, 0);
        const size_t section =
            std::min(preferred.section, sectionCount() - 1);
        const auto& titles = sectionTitles(static_cast<int>(section));
        const int row = std::clamp(
            preferred.row, 0, static_cast<int>(titles.size()) - 1);
        return brls::IndexPath(section, row);
    }

    int numberOfSections(brls::RecyclerFrame*) override {
        return static_cast<int>(sectionCount());
    }

    int numberOfRows(brls::RecyclerFrame*, int section) override {
        if (titleCount() == 0 && loading_)
            return 5;
        return static_cast<int>(sectionTitles(section).size());
    }

    std::string titleForHeader(brls::RecyclerFrame*, int section) override {
        if (!updates_.empty() && !rest_.empty())
            return section == 0 ? tr("pipensx/nav/updates")
                                : tr("pipensx/installed/section_other");
        if (!updates_.empty() && section == 0)
            return tr("pipensx/nav/updates");
        return "";
    }

    float heightForHeader(brls::RecyclerFrame* recycler, int section) override {
        return titleForHeader(recycler, section).empty() ? 0.0f : 44.0f;
    }

    brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                    brls::IndexPath index) override {
        if (titleCount() == 0 && loading_)
            return recycler->dequeueReusableCell("Skeleton");
        const std::vector<InstalledTitle>& titles = sectionTitles(index.section);
        const InstalledTitle& title = titles[static_cast<size_t>(index.row)];
        auto* cell = static_cast<InstalledCell*>(
            recycler->dequeueReusableCell("Installed"));
        cell->setSelectionChanged(onSelectionChanged_);
        cell->setTitle(title, metadata_);
        const GameUpdateResult* result = nullptr;
        if (results_) {
            auto it = results_->find(title.titleId);
            if (it != results_->end())
                result = &it->second;
        }
        std::string foundDisplayVer;
        if (result && result->state == GameUpdateState::UpdateAvailable &&
            catalog_ && !result->foundVersion.empty()) {
            if (const CatalogEntry* ce = findCatalogUpdateVersion(
                    catalog_->entries(), title.titleId, result->foundVersion)) {
                const std::string v = cleanCatalogDisplayVersion(ce->version);
                if (!v.empty())
                    foundDisplayVer = v;
            }
        }
        cell->setResult(result,
                        updateService_ && updateService_->isIgnored(title.titleId),
                        onPrimaryAction_, std::move(foundDisplayVer));
        return cell;
    }

    static std::string cleanCatalogDisplayVersion(const std::string& raw) {
        std::string s = raw;
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
            s.erase(s.begin());
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
            s.pop_back();
        if (s.empty() || catalogLower(s) == "unknown")
            return {};
        if (!s.empty() && (s.front() == 'v' || s.front() == 'V') &&
            s.size() > 1 && std::isdigit(static_cast<unsigned char>(s[1])))
            s.erase(s.begin());
        if (s.find('.') == std::string::npos || s.size() > 24)
            return {};
        return s;
    }

private:
    size_t sectionCount() const {
        return !updates_.empty() && !rest_.empty() ? 2 : 1;
    }

    bool isUpdateAvailable(const std::string& titleId) const {
        if (updateService_ && updateService_->isIgnored(titleId))
            return false;
        if (!results_)
            return false;
        auto it = results_->find(titleId);
        return it != results_->end() &&
               it->second.state == GameUpdateState::UpdateAvailable;
    }

    const std::vector<InstalledTitle>& sectionTitles(int section) const {
        if (!updates_.empty() && !rest_.empty())
            return section == 0 ? updates_ : rest_;
        return updates_.empty() ? rest_ : updates_;
    }

    GameMetadataService* metadata_;
    CatalogService* catalog_ = nullptr;
    GameUpdateService* updateService_ = nullptr;
    std::vector<InstalledTitle> updates_;
    std::vector<InstalledTitle> rest_;
    const GameUpdateResults* results_ = nullptr;
    InstalledCell::PrimaryAction onPrimaryAction_;
    InstalledCell::SelectionChanged onSelectionChanged_;
    bool loading_ = false;
};

inline void setAncestorActionHidden(brls::View* start,
                                    brls::ControllerButton button,
                                    bool hidden) {
    for (brls::View* view = start; view; view = view->getParent()) {
        for (const auto& action : view->getActions()) {
            if (action->getType() != brls::ACTION_GAMEPAD)
                continue;
            if (!(*action == button))
                continue;
            if (action->isHidden() == hidden)
                return;
            view->registerAction(action->getHintText(), button,
                                 action->getActionListener(), hidden);
            return;
        }
    }
}

class InstalledView : public brls::Box {
public:
    using RestoreStartedCallback = std::function<void(const std::string& titleId)>;

    InstalledView(InstalledTitleService* installed, DownloadManager* manager,
                  GameMetadataService* metadata, AppSettings* settings,
                  CatalogService* catalog, GameUpdateService* updates,
                  bool checkOnEntry = true,
                  FavoritesService* favorites = nullptr,
                  SwitchDeployService* deploy = nullptr,
                  PortUninstallService* portUninstall = nullptr,
                  bool portsOnly = false,
                  ArchiveService* archive = nullptr,
                  RestoreStartedCallback onRestoreStarted = {},
                  UltraNxIndexService* ultraNxIndex = nullptr)
        : brls::Box(brls::Axis::COLUMN), installed_(installed),
          manager_(manager), metadata_(metadata), settings_(settings),
          catalog_(catalog), updates_(updates), favorites_(favorites),
          deploy_(deploy), portUninstall_(portUninstall), archive_(archive),
          ultraNxIndex_(ultraNxIndex),
          onRestoreStarted_(std::move(onRestoreStarted)),
          checkOnEntry_(checkOnEntry), portsOnly_(portsOnly),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        auto* toolbar = new brls::Box(brls::Axis::ROW);
        toolbar->setPadding(12, 32, 12, 32);
        toolbar->setAlignItems(brls::AlignItems::CENTER);
        status_ = new brls::Label();
        status_->setSingleLine(true);
        status_->setVerticalAlign(brls::VerticalAlign::CENTER);
        status_->setMarginBottom(0);
        status_->setFontSize(theme::kFontSmall);
        status_->setTextColor(theme::textSecondary());
        status_->setGrow(1);
        status_->setShrink(1);
        toolbar->addView(status_);
        auto* refreshButton = new brls::Button();
        refreshButton->setText(tr("pipensx/installed/refresh_action"));
        refreshButton->setFontSize(theme::kFontSmall);
        refreshButton->setHeight(40);
        refreshButton->setMarginLeft(16);
        refreshButton->registerClickAction([this](brls::View*) {
            refresh();
            return true;
        });
        toolbar->addView(refreshButton);
        updatesButton_ = new brls::Button();
        updatesButton_->setText(tr("pipensx/updates/update_all"));
        updatesButton_->setFontSize(theme::kFontSmall);
        updatesButton_->setHeight(40);
        updatesButton_->setMarginLeft(16);
        updatesButton_->setVisibility(brls::Visibility::GONE);
        updatesButton_->registerClickAction([this](brls::View*) {
            queueAllUpdates();
            return true;
        });
        toolbar->addView(updatesButton_);
        addView(toolbar);

        auto* body = new brls::Box(brls::Axis::ROW);
        body->setGrow(1);
        body->setPadding(0, 32, 16, 32);
        recycler_ = new SmoothRecyclerFrame();
        recycler_->setGrow(1);
        recycler_->setPadding(4, 24, 28, 4);
        recycler_->estimatedRowHeight = 92;
        recycler_->registerCell("Installed", [] { return new InstalledCell(); });
        recycler_->registerCell("Skeleton", [] { return new SkeletonListRowCell(); });
        dataSource_ = new InstalledDataSource(metadata, catalog);
        recycler_->setDataSource(dataSource_);
        recyclerHost_ = recyclerHost(recycler_);
        recyclerHost_->setShrink(1);
        body->addView(recyclerHost_);

        addView(body);
        dataSource_->setSelectionChanged([this](const InstalledTitle& title) {
            selectTitle(title);
        });

        resultsSnapshot_ = updates_->results();
        dataSource_->setResults(&resultsSnapshot_);
        dataSource_->setUpdates(updates_);
        dataSource_->setPrimaryAction([this](InstalledTitle title) {
            if (title.isArchived) {
                startRestore(title);
                return;
            }
            const bool ignored = updates_->isIgnored(title.titleId);
            auto it = resultsSnapshot_.find(title.titleId);
            if (!ignored && it != resultsSnapshot_.end() &&
                it->second.state == GameUpdateState::UpdateAvailable) {
                installUpdate(title.titleId, it->second.foundVersion);
            } else {
                openRowMenu(title);
            }
        });
        reload();
        observedUpdateGeneration_ = updates_->generation();
        updatePollTimer_.setCallback([this] { pollUpdateResults(); });
        // Catalog/settings metadata refresh is the scheduled check. A silent
        // pass here only runs when those results no longer match the installed
        // set or the index. Golden pins fixture states with checkOnEntry=false.
        if (checkOnEntry_ && !installed_->titles().empty() &&
            updates_->stale(installed_->generation(),
                            settings_->get().lastMetadataRefreshMs))
            checkAllTitles();

        // F4: "Update all" (X) queues every non-ignored update in one
        // action — the bulk entry the single-row Install complements.
        registerAction(tr("pipensx/updates/update_all"), brls::BUTTON_X,
                       [this](brls::View*) {
                           queueAllUpdates();
                           return true;
                       });
        setAncestorActionHidden(this, brls::BUTTON_X, true);
        registerAction(tr("pipensx/installed/actions"), brls::BUTTON_Y,
                       [this](brls::View*) {
            if (!selectedTitle_.titleId.empty())
                openRowMenu(selectedTitle_);
            return true;
        });
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        const size_t updateCount =
            dataSource_ ? dataSource_->updateTitles().size() : 0;
        setAncestorActionHidden(this, brls::BUTTON_X, updateCount == 0);
        updatePollTimer_.start(1000);
        pollUpdateResults();
    }

    void willDisappear(bool resetState) override {
        updatePollTimer_.stop();
        brls::Box::willDisappear(resetState);
    }

    void setOnUpdateCount(std::function<void(size_t)> callback) {
        onUpdateCount_ = std::move(callback);
        if (onUpdateCount_)
            onUpdateCount_(dataSource_->updateTitles().size());
    }

    ~InstalledView() override {
        updatePollTimer_.stop();
        alive_->store(false);
    }

private:
    void selectTitle(const InstalledTitle& title) {
        selectedTitle_ = title;
    }

    void openRowMenu(InstalledTitle title) {
        std::vector<std::string> labels;
        auto actions = std::make_shared<std::vector<std::function<void()>>>();
        auto add = [&](const std::string& label, std::function<void()> action) {
            labels.push_back(label);
            actions->push_back(std::move(action));
        };
        if (title.isArchived) {
            add(tr("pipensx/installed/restore_action"), [this, title] {
                startRestore(title);
            });
            add(tr("pipensx/installed/open_in_catalog"), [this, title] {
                openInCatalog(title.titleId, {}, title.name);
            });
            add(tr("pipensx/installed/remove_stub_action"), [this, title] {
                confirmRemoveArchivedStub(title);
            });
        } else {
            const bool ignored = updates_->isIgnored(title.titleId);
            auto result = resultsSnapshot_.find(title.titleId);
            if (!ignored && result != resultsSnapshot_.end() &&
                result->second.state == GameUpdateState::UpdateAvailable) {
                add(tr("pipensx/installed/update_action"),
                    [this, title, version = result->second.foundVersion] {
                        installUpdate(title.titleId, version);
                    });
            }
            add(tr("pipensx/installed/open_in_catalog"), [this, title] {
                openInCatalog(title.titleId, title.version, title.name);
            });
            if (settings_ && settings_->get().ultraNxEnabled && ultraNxIndex_) {
                if (auto unx = ultraNxIndex_->find(title.titleId);
                    unx && !unx->mods.empty()) {
                    add(tr("pipensx/ultranx/mods_button", unx->mods.size()),
                        [this, title, game = *unx] {
                            if (!settings_->get().hasUltraNxAuth()) {
                                brls::Application::notify(
                                    tr("pipensx/ultranx/sign_in_required"));
                                return;
                            }
                            brls::Application::pushActivity(
                                new UltraNxFilePickerActivity(
                                    title.titleId, title.name, game, manager_,
                                    [this, alive = alive_] {
                                        if (alive->load())
                                            reload();
                                    },
                                    /*gameInstalled=*/true,
                                    UltraNxPickerMode::ModsOnly));
                        });
                }
            }
            if (title.hasLayeredFsMods) {
                add(tr("pipensx/installed/mods_info_action"), [] {
                    auto* dialog = new brls::Dialog(
                        tr("pipensx/installed/mods_info"));
                    dialog->addButton(tr("pipensx/common/ok"), [] {});
                    dialog->open();
                });
            }
            add(tr(ignored ? "pipensx/installed/unignore_updates"
                           : "pipensx/installed/ignore_updates"), [this, title] {
                selectedTitle_ = title;
                toggleIgnoreSelectedTitle();
            });
            if (!portsOnly_ && archive_) {
                add(tr("pipensx/installed/archive_action"), [this, title] {
                    if (isEshopAppletMode()) {
                        showFullAppOnlyDialog();
                        return;
                    }
                    beginArchiveInspection(title);
                });
            }
            add(tr("pipensx/installed/uninstall_action"), [this, title] {
                confirmUninstall(title);
            });
        }
        auto alive = alive_;
        auto* menu = new brls::Dropdown(title.name, labels,
            [actions, alive](int index) {
                if (index < 0 || static_cast<size_t>(index) >= actions->size())
                    return;
                // Dropdown dismissal restores the row before another activity
                // or a library refresh can replace it.
                brls::sync([action = (*actions)[index], alive] {
                    if (alive->load())
                        action();
                });
            });
        brls::Application::pushActivity(new brls::Activity(menu));
    }

    EmptyStateView* ensureEmptyState() {
        if (emptyState_)
            return emptyState_;
        emptyState_ = new EmptyStateView();
            emptyState_->setContent(
                tr("pipensx/installed/empty_title"),
                tr("pipensx/installed/empty_body"),
                tr("pipensx/installed/refresh_action"),
                [this] { refresh(); });
        addView(emptyState_);
        return emptyState_;
    }

    bool hasActiveStreamInstall() const {
        for (const DownloadTask& task : manager_->snapshotUi()) {
            if (task.mode != TransferMode::StreamInstall)
                continue;
            if (task.status == DownloadStatus::Queued ||
                task.status == DownloadStatus::Checking ||
                task.status == DownloadStatus::Fetching ||
                task.status == DownloadStatus::Downloading ||
                task.status == DownloadStatus::Installing ||
                task.status == DownloadStatus::Committing ||
                task.status == DownloadStatus::Verifying)
                return true;
        }
        return false;
    }

    // The main loop re-checks game updates (and refreshes the installed
    // scan) when an install task reaches Installed. That check runs outside
    // this view, so watch the service generation and re-render when it
    // changes — this is what drops an installed update out of the Updates
    // section without a manual refresh.
    void pollUpdateResults() {
        if (!checkAllInFlight_ &&
            updates_->generation() != observedUpdateGeneration_) {
            observedUpdateGeneration_ = updates_->generation();
            resultsSnapshot_ = updates_->results();
            reload();
            return;
        }
        if (pendingReload_ && !activityStackHasOverlay())
            flushPendingReload();
    }

    // Offload update check and its SD JSON persistence off the UI thread.
    void checkAllTitles() {
        if (!updates_ || !installed_ || !settings_)
            return;
        if (checkAllInFlight_) {
            checkAllPending_ = true;
            return;
        }
        checkAllInFlight_ = true;
        if (status_)
            status_->setText(tr("pipensx/settings/checking"));
        std::vector<InstalledTitle> titles = installed_->titles();
        const uint64_t instGen = installed_->generation();
        const uint64_t metaMs = settings_->get().lastMetadataRefreshMs;
        auto alive = alive_;
        GameUpdateService* updates = updates_;
        brls::async([this, alive, updates, titles = std::move(titles), instGen,
                     metaMs] {
            std::string saveError;
            updates->checkAll(titles, instGen, metaMs, saveError);
            brls::sync([this, alive, saveError = std::move(saveError)] {
                if (!alive->load())
                    return;
                checkAllInFlight_ = false;
                if (!saveError.empty())
                    diagnostic_error("game_updates", "save", "error=%s",
                                     saveError.c_str());
                resultsSnapshot_ = updates_->results();
                observedUpdateGeneration_ = updates_->generation();
                if (checkAllPending_) {
                    checkAllPending_ = false;
                    checkAllTitles();
                    return;
                }
                reload();
            });
        });
    }

    void toggleIgnoreSelectedTitle() {
        if (selectedTitle_.titleId.empty() || !updates_ || checkAllInFlight_)
            return;
        const bool ignored = updates_->isIgnored(selectedTitle_.titleId);
        std::string saveError;
        updates_->setIgnored(selectedTitle_.titleId, !ignored, saveError);
        if (!saveError.empty())
            diagnostic_error("game_updates", "save", "error=%s",
                             saveError.c_str());
        reload();
    }

    static std::string normalizeName(const std::string& s) {
        std::string res;
        res.reserve(s.size());
        for (char c : s) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (std::isalnum(uc)) {
                res.push_back(static_cast<char>(std::tolower(uc)));
            } else if (res.empty() || res.back() != ' ') {
                res.push_back(' ');
            }
        }
        while (!res.empty() && res.back() == ' ')
            res.pop_back();
        return res;
    }

    static bool isModOrPortRelease(const std::string& title) {
        std::string lower;
        lower.reserve(title.size());
        for (char c : title)
            lower.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(c))));

        const size_t bracket = lower.find('[');
        const std::string titlePart =
            bracket != std::string::npos ? lower.substr(0, bracket) : lower;

        if (titlePart.find("ctgp") != std::string::npos ||
            titlePart.find(" мод") != std::string::npos ||
            titlePart.find("mod") != std::string::npos ||
            titlePart.find("порт") != std::string::npos ||
            titlePart.find("port") != std::string::npos ||
            titlePart.find("hack") != std::string::npos ||
            titlePart.find("хак") != std::string::npos ||
            titlePart.find("хоумбрю") != std::string::npos ||
            titlePart.find("homebrew") != std::string::npos)
            return true;
        return false;
    }

    const CatalogEntry* catalogEntryForTitle(
        const std::string& titleId,
        const std::string& foundVersion = {},
        const std::string& installedVersion = {},
        const std::string& installedName = {}) const {
        if (!catalog_)
            return nullptr;
        const std::string requestedVersion = foundVersion.empty() ? installedVersion : foundVersion;
        if (const CatalogEntry* match = findCatalogUpdateVersion(
                catalog_->entries(), titleId, requestedVersion))
            return match;
        std::vector<const GameMetadata*> entries;
        if (metadata_)
            metadata_->findByTitleId(titleId, entries);

        // B3: the update check names the wanted version — open the bundle
        // carrying it, not the newest-published one (usually the base
        // game), so "install update" does not download the whole game.
        if (!foundVersion.empty() && metadata_) {
            if (const GameMetadata* match =
                    GameMetadataService::preferVersionMatch(entries,
                                                           foundVersion)) {
                if (const CatalogEntry* direct =
                        catalog_->findByInfoHash(match->infoHash)) {
                    const std::string catalogVersion = catalogUpdateVersion(*direct, titleId);
                    const bool hasTitles = direct->hasTitlesField || !direct->titles.empty();
                    const bool containsTitle = std::any_of(
                        direct->titles.begin(), direct->titles.end(),
                        [&](const CatalogTitle& title) {
                            return catalogLower(title.titleId) == catalogLower(titleId);
                        });
                    if ((!hasTitles || containsTitle) &&
                        (catalogVersion.empty() || catalogVersion == foundVersion))
                        return direct;
                }
            }
        }

        // When navigating to the catalog for an installed title, prefer
        // a release bundle that matches the installed version.
        if (foundVersion.empty() && !installedVersion.empty() &&
            installedVersion != "0" && metadata_) {
            if (const GameMetadata* match =
                    GameMetadataService::preferVersionMatch(entries,
                                                           installedVersion)) {
                if (const CatalogEntry* direct =
                        catalog_->findByInfoHash(match->infoHash))
                    return direct;
            }
        }

        if (!foundVersion.empty())
            return nullptr;

        const std::string normInstalled = normalizeName(installedName);
        const CatalogEntry* best = nullptr;
        int64_t bestScore = std::numeric_limits<int64_t>::min();

        auto evaluateCandidate = [&](const CatalogEntry* candidate,
                                     const GameMetadata* meta) {
            if (!candidate)
                return;
            int64_t score = 0;

            // Heavily penalize standalone mod / port / fan releases when matching
            // a base game title ID.
            if (isModOrPortRelease(candidate->title))
                score -= 10000000000LL;

            if (!normInstalled.empty()) {
                const std::string normCand = normalizeName(candidate->title);
                if (normCand.find(normInstalled) != std::string::npos)
                    score += 5000000000LL;
                if (meta) {
                    const std::string normMeta = normalizeName(meta->name);
                    if (normMeta.find(normInstalled) != std::string::npos)
                        score += 2000000000LL;
                }
            }

            score += candidate->publishedAt;

            if (!best || score > bestScore) {
                best = candidate;
                bestScore = score;
            }
        };

        for (const GameMetadata* meta : entries) {
            if (!meta)
                continue;
            evaluateCandidate(catalog_->findByInfoHash(meta->infoHash), meta);
        }
        // Metadata-backed titles use the O(1) info-hash index above. Keep the
        // direct title-id fallback for older/custom catalogues without metadata.
        const std::string want = catalogLower(titleId);
        for (const CatalogEntry& entry : catalog_->entries()) {
            const auto match = std::find_if(entry.titles.begin(), entry.titles.end(),
                [&](const CatalogTitle& title) { return catalogLower(title.titleId) == want; });
            if (match == entry.titles.end() && catalogLower(entry.titleId) != want)
                continue;
            const std::string& wantedVersion = foundVersion.empty() ? installedVersion : foundVersion;
            if (match != entry.titles.end() && !wantedVersion.empty() &&
                match->updateVersion == wantedVersion)
                return &entry;
            evaluateCandidate(&entry, nullptr);
        }
        return best;
    }

    void openCatalogPage(const std::string& titleId, bool autoInstall,
                         const std::string& foundVersion = {},
                         const std::string& installedVersion = {},
                         const std::string& installedName = {}) {
        const CatalogEntry* catalogEntry =
            catalogEntryForTitle(titleId, foundVersion, installedVersion,
                                 installedName);
        if (!catalogEntry) {
            brls::Application::notify(
                tr("pipensx/installed/update_no_bundle"));
            return;
        }
        CatalogEntry entry = *catalogEntry;
        if (!titleId.empty())
            entry.titleId = titleId;
        brls::Application::pushActivity(new GameDetailActivity(
            std::move(entry), "", manager_, metadata_, installed_, settings_,
            [](const std::string&, const std::string&) {},
            [this, alive = alive_] {
                brls::sync([this, alive] {
                    if (alive->load())
                        reload();
                });
            },
            nullptr, favorites_, deploy_, autoInstall, portsOnly_, nullptr,
            portUninstall_, true, ultraNxIndex_));
    }

    void openInCatalog(const std::string& titleId,
                       const std::string& installedVersion = {},
                       const std::string& installedName = {}) {
        openCatalogPage(titleId, false, {}, installedVersion, installedName);
    }

    void installUpdate(const std::string& titleId,
                       const std::string& foundVersion = {}) {
        if (refreshing_ || uninstallInFlight_)
            return;
        if (updates_->isIgnored(titleId))
            return;
        // B6: state what is installed before replacing it. The row subtitle
        // already carries the installed version (+ display_version) and the
        // mods badge, and the detail page repeats them in its facts table;
        // here, a title with LayeredFS mods opens the detail page for
        // manual review (no one-tap) with a toast naming the mods folder,
        // so a BOTW/Broforce-style stale-mod break stops being silent.
        // Plain titles keep the catalog one-tap flow the installed-bundles
        // behaviour check pins.
        bool needReview = false;
        if (installed_) {
            for (const InstalledTitle& candidate : installed_->titles()) {
                if (candidate.titleId == titleId) {
                    const UpdatePreflight pre = describeUpdatePreflight(
                        candidate, foundVersion, true);
                    needReview = pre.warnMods();
                    break;
                }
            }
        }
        if (needReview)
            brls::Application::notify(
                tr("pipensx/installed/update_preflight_mods", titleId));
        const CatalogEntry* catalogBundle =
            catalogEntryForTitle(titleId, foundVersion);
        const bool unxEligible =
            !needReview && settings_ && settings_->get().ultraNxEnabled &&
            ultraNxIndex_ && ultraNxIndex_->find(titleId) &&
            ultraNxIndex_->find(titleId)->hasUpdate &&
            !ultraNxIndex_->find(titleId)->updateVersionDecimal().empty();
        const auto vals = settings_ ? settings_->get() : AppSettingsData{};
        const bool unxAuthed = vals.hasUltraNxAuth();

        InstallSourceContext ctx;
        ctx.settings = vals;
        if (!nativeHosAvailable()) ctx.settings.nativeBackgroundInstall = false;
        ctx.eshopMode = isEshopAppletMode();
        ctx.forcePicker = needReview;
        ctx.hasTitleId = !titleId.empty();
        ctx.isAutorun = false;
        ctx.hasCatalogTorrent = catalogBundle != nullptr;
        ctx.ultraNxAvailableForTitle = unxEligible;
        ctx.ultraNxAuthenticated = unxAuthed;

        const InstallSourcePlan plan = planInstallSources(ctx);
        auto promptSignIn = [this, alive = alive_] {
            auto* dlg = new brls::Dialog(tr("pipensx/ultranx/sign_in_prompt_body"));
            dlg->addButton(tr("pipensx/common/cancel"), [] {});
            dlg->addButton(tr("pipensx/ultranx/sign_in_button"), [this, alive] {
                if (!alive->load() || !settings_)
                    return;
                brls::Application::pushActivity(new UltraNxAccountActivity(
                    settings_, manager_, ultraNxIndex_,
                    [this, alive] {
                        if (alive->load())
                            reload();
                    },
                    /*closeOnSignIn=*/true));
            });
            dlg->open();
        };
        if (plan.options.empty()) {
            switch (plan.emptyReason()) {
                case InstallSourceEmptyReason::NeedsUltraNxSignIn:
                    promptSignIn();
                    break;
                case InstallSourceEmptyReason::NeedsTorrServerUrl: {
                    auto* dlg = new brls::Dialog(
                        tr("pipensx/eshop/torrserver_missing_body"));
                    dlg->addButton(tr("pipensx/common/ok"), [] {});
                    dlg->open();
                    break;
                }
                case InstallSourceEmptyReason::NoEshopSource: {
                    auto* dlg = new brls::Dialog(
                        tr("pipensx/eshop/no_source_body"));
                    dlg->addButton(tr("pipensx/common/ok"), [] {});
                    dlg->open();
                    break;
                }
                case InstallSourceEmptyReason::None:
                    brls::Application::notify(
                        tr("pipensx/installed/update_no_bundle"));
                    break;
            }
            return;
        }

        const uint32_t notedHos = catalogBundle
            ? parseRequiredHosFromNote(catalogBundle->performance)
            : 0;
        const std::optional<UltraNxGameFiles> unxGame =
            unxEligible ? ultraNxIndex_->find(titleId) : std::nullopt;
        const std::optional<CatalogEntry> bundleCopy =
            catalogBundle ? std::optional<CatalogEntry>(*catalogBundle)
                          : std::nullopt;
        auto alive = alive_;

        auto runAction = [this, alive, titleId, foundVersion, needReview,
                          notedHos, unxGame, bundleCopy](
                             InstallSourceAction action) {
            const bool isEshopBg =
                action == InstallSourceAction::NativeEshopUltraNx ||
                action == InstallSourceAction::NativeEshopTorrServer;
            checkHosCompatibilityAndProceed(
                notedHos, /*ncaKeyGeneration=*/0, isEshopBg,
                [this, alive, action, titleId, foundVersion, needReview,
                 unxGame, bundleCopy] {
                    if (!alive->load())
                        return;
                    switch (action) {
                        case InstallSourceAction::NativeEshopUltraNx:
                            if (unxGame)
                                startNativeUltraNxUpdate(titleId, *unxGame);
                            break;
                        case InstallSourceAction::NativeEshopTorrServer:
                            if (bundleCopy)
                                startNativeBackgroundUpdate(
                                    titleId, foundVersion, *bundleCopy);
                            break;
                        case InstallSourceAction::InAppUltraNx:
                            if (unxGame)
                                enqueueUltraNxUpdateForTitle(titleId, *unxGame);
                            break;
                        case InstallSourceAction::InAppPrimary:
                            openCatalogPage(titleId, /*autoInstall=*/!needReview,
                                            foundVersion);
                            break;
                    }
                });
        };

        if (plan.options.size() == 1) {
            const auto& single = plan.options.front();
            if (single.requiresSignIn) {
                promptSignIn();
                return;
            }
            runAction(single.action);
            return;
        }

        std::string chooserSub;
        std::string catalogDispVer;
        if (catalogBundle)
            catalogDispVer = InstalledDataSource::cleanCatalogDisplayVersion(
                catalogBundle->version);
        if (installed_) {
            for (const InstalledTitle& candidate : installed_->titles()) {
                if (candidate.titleId == titleId) {
                    chooserSub = candidate.name;
                    const std::string curVer =
                        !candidate.displayVersion.empty()
                            ? candidate.displayVersion
                            : formatInstalledVersionLabel(
                                  candidate.version, candidate.displayVersion);
                    const std::string nextVer =
                        !catalogDispVer.empty()
                            ? catalogDispVer
                            : formatTitleVersion(foundVersion);
                    if (!curVer.empty() && !nextVer.empty())
                        chooserSub += "  ·  " + curVer + " → " + nextVer;
                    break;
                }
            }
        }
        if (unxGame && unxGame->updateSize > 0) {
            if (!chooserSub.empty())
                chooserSub += "  ·  ";
            chooserSub += formatBytes(unxGame->updateSize);
        }

        const bool showDeliveryMode = !ctx.eshopMode && plan.hasEshopOption();
        showInstallSourceChooser(
            tr("pipensx/ultranx/update_source_title"),
            chooserSub,
            plan,
            showDeliveryMode,
            [runAction = std::move(runAction),
             promptSignIn = std::move(promptSignIn)](
                const InstallSourceOption& chosen) {
                if (chosen.requiresSignIn) {
                    promptSignIn();
                    return;
                }
                runAction(chosen.action);
            });
    }

    void enqueueUltraNxUpdateForTitle(const std::string& titleId,
                                      const UltraNxGameFiles& game) {
        std::string titleName = titleId;
        if (installed_) {
            for (const InstalledTitle& candidate : installed_->titles()) {
                if (candidate.titleId == titleId && !candidate.name.empty()) {
                    titleName = candidate.name;
                    break;
                }
            }
        }
        const std::vector<DebridFile> files =
            buildUltraNxFiles(game, titleName);
        std::vector<uint8_t> actions(
            files.size(), static_cast<uint8_t>(FileAction::Skip));
        bool foundUpdateFile = false;
        for (size_t i = 0; i < files.size(); ++i) {
            if (files[i].id == "update") {
                actions[i] = static_cast<uint8_t>(FileAction::Install);
                foundUpdateFile = true;
                break;
            }
        }
        if (!foundUpdateFile) {
            brls::Application::notify(tr("pipensx/ultranx/no_files"));
            return;
        }
        std::string err;
        if (!enqueueUltraNxDownload(manager_, titleId, titleName, game, actions,
                                    TransferMode::StreamInstall, err)) {
            brls::Application::notify(err);
            return;
        }
        brls::Application::notify(tr("pipensx/ultranx/queued", titleName));
        reload();
    }

    void startNativeUltraNxUpdate(const std::string& titleId,
                                  const UltraNxGameFiles& game,
                                  bool ignoreHosWarning = false) {
        if (!settings_ || nativeUpdateInFlight_)
            return;
        nativeUpdateInFlight_ = true;
        const AppSettingsData vals = settings_->get();
        NativeUltraNxHandoffRequest req;
        req.creds.deviceToken = vals.ultraNxDeviceToken;
        req.creds.deviceSn = vals.ultraNxDeviceSn;
        req.game = game;
        req.baseTitleId = titleId;
        req.updateOnly = true;
        req.installLocation = vals.installLocation;
        req.ignoreHosWarning = ignoreHosWarning;
        auto alive = alive_;
        AppSettings* settingsPtr = settings_;
        DownloadManager* managerPtr = manager_;
        req.onAuthInvalid = [alive, settingsPtr, managerPtr] {
            brls::sync([alive, settingsPtr, managerPtr] {
                if (settingsPtr) {
                    AppSettingsData d = settingsPtr->get();
                    if (!d.ultraNxDeviceToken.empty() ||
                        !d.ultraNxDeviceSn.empty()) {
                        d.ultraNxDeviceToken.clear();
                        d.ultraNxDeviceSn.clear();
                        std::string saveErr;
                        settingsPtr->update(d, saveErr);
                    }
                }
                if (managerPtr)
                    managerPtr->setUltraNxCredentials("", "");
                brls::Application::notify(
                    tr("pipensx/ultranx/auth_invalid_toast"));
            });
        };

        if (status_)
            status_->setText(tr("pipensx/native_install/stage_fetching"));
        brls::Application::notify(
            tr("pipensx/native_install/stage_fetching"));

        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        brls::async([this, alive, cancelled, req = std::move(req)]() mutable {
            NativeInstallService svc;
            auto onStage = [this, alive](NativeHandoffStage stage) {
                std::string text;
                switch (stage) {
                    case NativeHandoffStage::SubmittingTorrent:
                        text = tr("pipensx/native_install/stage_submitting");
                        break;
                    case NativeHandoffStage::FetchingFiles:
                        text = tr("pipensx/native_install/stage_fetching");
                        break;
                    case NativeHandoffStage::PreparingMetadata:
                        text = tr("pipensx/native_install/stage_preparing");
                        break;
                    case NativeHandoffStage::StartingSystemDownload:
                        text = tr("pipensx/native_install/stage_starting");
                        break;
                }
                brls::sync([this, alive, text = std::move(text)] {
                    if (alive->load() && status_)
                        status_->setText(text);
                });
            };
            NativeHandoffResult res =
                svc.handoffUltraNx(req, *cancelled, onStage);
            const std::string retryTid = req.baseTitleId;
            const UltraNxGameFiles retryGame = req.game;
            brls::sync([this, alive, retryTid, retryGame,
                        res = std::move(res)]() mutable {
                if (!alive->load())
                    return;
                nativeUpdateInFlight_ = false;
                if (res.ok) {
                    const std::string msg =
                        tr("pipensx/native_install/handoff_update_started");
                    if (status_)
                        status_->setText(msg);
                    showNativeHandoffStartedDialog(true);
                } else if (res.windowTooLarge) {
                    if (status_)
                        status_->setText("");
                    offerForegroundInstall([this, alive, retryTid, retryGame] {
                        if (alive->load()) enqueueUltraNxUpdateForTitle(retryTid, retryGame);
                    });
                } else {
                    const std::string err = res.error.empty()
                        ? tr("pipensx/native_install/handoff_failed")
                        : res.error;
                    if (status_)
                        status_->setText(err);
                    if (!handleNativeHandoffHosResult(
                            res, [this, alive, retryTid, retryGame] {
                                if (alive->load())
                                    startNativeUltraNxUpdate(
                                        retryTid, retryGame,
                                        /*ignoreHosWarning=*/true);
                            })) {
                        brls::Application::notify(err);
                    }
                }
            });
        });
    }

    void startNativeBackgroundUpdate(const std::string& titleId,
                                     const std::string& foundVersion,
                                     const CatalogEntry& entry,
                                     bool ignoreHosWarning = false) {
        if (!settings_ || nativeUpdateInFlight_)
            return;
        nativeUpdateInFlight_ = true;
        const AppSettingsData vals = settings_->get();
        NativeHandoffRequest req;
        req.torrserverUrl = vals.torrserverUrl;
        req.magnetUri = entry.magnetUri;
        req.infoHash = entry.infoHash;
        req.baseTitleId = titleId;
        req.updateOnly = true;
        req.targetPatchVersion = foundVersion;
        req.installLocation = vals.installLocation;
        req.ignoreHosWarning = ignoreHosWarning;

        if (status_)
            status_->setText(tr("pipensx/native_install/stage_submitting"));
        brls::Application::notify(
            tr("pipensx/native_install/stage_submitting"));

        auto alive = alive_;
        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        brls::async([this, alive, cancelled, titleId, foundVersion, entry,
                     req = std::move(req)] {
            NativeInstallService svc;
            auto onStage = [this, alive](NativeHandoffStage stage) {
                std::string text;
                switch (stage) {
                    case NativeHandoffStage::SubmittingTorrent:
                        text = tr("pipensx/native_install/stage_submitting");
                        break;
                    case NativeHandoffStage::FetchingFiles:
                        text = tr("pipensx/native_install/stage_fetching");
                        break;
                    case NativeHandoffStage::PreparingMetadata:
                        text = tr("pipensx/native_install/stage_preparing");
                        break;
                    case NativeHandoffStage::StartingSystemDownload:
                        text = tr("pipensx/native_install/stage_starting");
                        break;
                }
                brls::sync([this, alive, text = std::move(text)] {
                    if (alive->load() && status_)
                        status_->setText(text);
                });
            };
            NativeHandoffResult res = svc.handoff(req, *cancelled, onStage);
            brls::sync([this, alive, titleId, foundVersion, entry,
                        res = std::move(res)]() mutable {
                if (!alive->load())
                    return;
                nativeUpdateInFlight_ = false;
                if (res.ok) {
                    const std::string msg =
                        tr("pipensx/native_install/handoff_update_started");
                    if (status_)
                        status_->setText(msg);
                    showNativeHandoffStartedDialog(true);
                } else if (res.windowTooLarge) {
                    if (status_)
                        status_->setText("");
                    offerForegroundInstall([this, alive, titleId, foundVersion] {
                        if (alive->load()) openCatalogPage(titleId, true, foundVersion);
                    });
                } else {
                    const std::string err = res.error.empty()
                        ? tr("pipensx/native_install/handoff_failed")
                        : res.error;
                    if (status_)
                        status_->setText(err);
                    if (!handleNativeHandoffHosResult(
                            res, [this, alive, titleId, foundVersion, entry] {
                                if (alive->load())
                                    startNativeBackgroundUpdate(
                                        titleId, foundVersion, entry,
                                        /*ignoreHosWarning=*/true);
                            })) {
                        brls::Application::notify(err);
                    }
                }
            });
        });
    }

    // F4 "Update all" (X): one action queues every non-ignored update in
    // the Updates section. Targets are installed titles by construction, so
    // the bulk path can only add a missing patch or DLC on top of an
    // installed base — it never queues an update for a title without its
    // base (F7) and never re-downloads an installed base. Titles whose
    // update package cannot be identified are reported, not guessed.
    void queueAllUpdates() {
        if (isEshopAppletMode()) {
            showFullAppOnlyDialog();
            return;
        }
        if (refreshing_ || uninstallInFlight_ || updateAllInFlight_)
            return;
        std::vector<UpdateQueueTarget> targets;
        size_t missing = 0;
        size_t queuedUltraNx = 0;
        const AppSettingsData vals =
            settings_ ? settings_->get() : AppSettingsData{};
        const bool unxAuthed = vals.ultraNxEnabled && vals.hasUltraNxAuth();

        for (const InstalledTitle& title : dataSource_->updateTitles()) {
            if (updates_->isIgnored(title.titleId))
                continue;
            std::string foundVersion;
            const auto it = resultsSnapshot_.find(title.titleId);
            if (it != resultsSnapshot_.end())
                foundVersion = it->second.foundVersion;
            const CatalogEntry* entry =
                catalogEntryForTitle(title.titleId, foundVersion);
            std::optional<UltraNxGameFiles> unx;
            bool unxEligible = false;
            if (vals.ultraNxEnabled && ultraNxIndex_) {
                unx = ultraNxIndex_->find(title.titleId);
                unxEligible = unx.has_value() && unx->hasUpdate &&
                              !unx->updateVersionDecimal().empty();
            }

            InstallSourceContext ctx;
            ctx.settings = vals;
            ctx.eshopMode = false;
            // Bulk update runs in-app so all updates queue sequentially.
            ctx.forcePicker = true;
            ctx.hasTitleId = !title.titleId.empty();
            ctx.isAutorun = false;
            ctx.hasCatalogTorrent = entry != nullptr;
            ctx.ultraNxAvailableForTitle = unxEligible;
            ctx.ultraNxAuthenticated = unxAuthed;

            const InstallSourcePlan plan = planInstallSources(ctx);
            if (plan.options.empty()) {
                ++missing;
                continue;
            }
            const int pickIdx = plan.defaultOptionIndex();
            const InstallSourceOption& chosen =
                plan.options[static_cast<size_t>(pickIdx)];
            if (chosen.requiresSignIn) {
                ++missing;
                continue;
            }
            if (chosen.action == InstallSourceAction::InAppUltraNx && unx) {
                const std::vector<DebridFile> files =
                    buildUltraNxFiles(*unx, title.name);
                std::vector<uint8_t> actions(
                    files.size(), static_cast<uint8_t>(FileAction::Skip));
                bool foundPatch = false;
                for (size_t i = 0; i < files.size(); ++i) {
                    if (files[i].id == "update") {
                        actions[i] =
                            static_cast<uint8_t>(FileAction::Install);
                        foundPatch = true;
                        break;
                    }
                }
                std::string unxErr;
                if (foundPatch &&
                    enqueueUltraNxDownload(manager_, title.titleId,
                                           title.name, *unx, actions,
                                           TransferMode::StreamInstall,
                                           unxErr)) {
                    ++queuedUltraNx;
                    continue;
                }
                if (!entry || vals.catalogUltraNxOnly) {
                    ++missing;
                    continue;
                }
            }
            if (!entry) {
                ++missing;
                continue;
            }
            UpdateQueueTarget target;
            target.entry = *entry;
            if (!title.titleId.empty())
                target.entry.titleId = title.titleId;
            target.oneTap.titleInstalled = true;
            target.oneTap.installedVersion = title.version;
            target.oneTap.latestVersion = foundVersion;
            target.oneTap.titleId = title.titleId;
            if (installed_)
                target.oneTap.installedDlcIds = installed_->dlcTitleIds();
            targets.push_back(std::move(target));
        }
        if (queuedUltraNx > 0 && targets.empty()) {
            brls::Application::notify(
                tr("pipensx/updates/update_all_started", queuedUltraNx));
            if (missing > 0)
                brls::Application::notify(
                    tr("pipensx/installed/update_no_bundle"));
            reload();
            return;
        }
        if (targets.empty()) {
            brls::Application::notify(tr(missing > 0
                                             ? "pipensx/installed/update_no_bundle"
                                             : "pipensx/updates/update_all_empty"));
            return;
        }
        if (missing > 0)
            brls::Application::notify(
                tr("pipensx/installed/update_no_bundle"));
        updateAllInFlight_ = true;
        brls::Application::notify(
            tr("pipensx/updates/update_all_started",
               targets.size() + queuedUltraNx));
        status_->setText(tr("pipensx/updates/update_all_started",
                            targets.size() + queuedUltraNx));

        const bool debrid = settings_ && debridModeActive(settings_);
        DebridProviderKind providerKind = DebridProviderKind::TorBox;
        std::shared_ptr<DebridProvider> provider;
        if (debrid) {
            const AppSettingsData values = settings_->get();
            providerKind = values.debridProvider;
            provider.reset(makeDebridProvider(providerKind,
                                              activeDebridKey(values))
                               .release());
            if (!provider) {
                updateAllInFlight_ = false;
                brls::Application::notify(
                    std::string(addSourceProviderName(providerKind)) +
                    " is not available.");
                return;
            }
        }

        auto alive = alive_;
        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        auto installer = std::make_shared<CatalogBatchInstaller>(
            manager_->rootPath(),
            [](const CatalogEntry& entry, const std::string& path,
               std::atomic<bool>& cancelFlag,
               const MagnetResolver::ProgressCallback& progress,
               std::vector<uint8_t>& initialPeers, std::string& error) {
                MagnetResolver instance;
                return instance.resolveToFile(
                    entry.magnetUri, path, cancelFlag, progress, error,
                    &initialPeers,
                    entry.infoDict.empty() ? nullptr : &entry.infoDict);
            });
        DownloadManager* manager = manager_;
        brls::async([this, alive, cancelled, installer, manager,
                     targets = std::move(targets), debrid, providerKind,
                     provider]() mutable {
            auto progress = [this, alive](const BatchPrepareProgress& step) {
                brls::sync([this, alive, step] {
                    if (!alive->load())
                        return;
                    status_->setText(tr("pipensx/updates/update_all_progress",
                                        step.index, step.total));
                });
            };
            BatchPreparation prepared =
                debrid
                    ? installer->prepareUpdatesViaDebrid(
                        targets, *provider, *cancelled, progress, {},
                        manager->keepUncachedDebrid())
                    : installer->prepareUpdates(targets, *cancelled,
                                                progress);
            BatchEnqueueResult result =
                debrid
                    ? installer->enqueueUpdates(prepared, *manager,
                                                providerKind, provider.get())
                    : installer->enqueueUpdates(prepared, *manager);
            brls::sync([this, alive, result = std::move(result)]() mutable {
                if (!alive->load())
                    return;
                updateAllInFlight_ = false;
                for (const BatchItemFailure& failure : result.failures)
                    brls::Application::notify(failure.error);
                reload();
            });
        });
    }

    void confirmUninstall(InstalledTitle title) {
        if (refreshing_ || uninstallInFlight_ || uninstallPlanInFlight_ ||
            archiveInFlight_ || archiveInspectInFlight_)
            return;
        if (hasActiveStreamInstall()) {
            brls::Application::notify(tr("pipensx/installed/busy"));
            return;
        }
        if (!portUninstall_) {
            openPlainUninstallDialog(std::move(title));
            return;
        }
        uninstallPlanInFlight_ = true;
        if (status_)
            status_->setText(tr("pipensx/settings/checking"));
        std::vector<std::string> hashes = collectPortUninstallHashes(title);
        auto alive = alive_;
        PortUninstallService* portUninstall = portUninstall_;
        brls::async([this, alive, portUninstall, title = std::move(title),
                     hashes = std::move(hashes)]() mutable {
            PortUninstallPlan portPlan;
            const bool hasPortPlan =
                portUninstall->plan(title.titleId, hashes, portPlan);
            brls::sync([this, alive, hasPortPlan, title = std::move(title),
                        portPlan = std::move(portPlan)]() mutable {
                if (!alive->load())
                    return;
                uninstallPlanInFlight_ = false;
                refreshStatusText();
                if (hasPortPlan) {
                    // Removing a port means deleting deployed files, so a copy
                    // or extraction running against /switch would race the
                    // deletion.
                    if (deploy_ && deploy_->snapshot().active()) {
                        brls::Application::notify(tr("pipensx/installed/busy"));
                        return;
                    }
                    openPortUninstallDialog(std::move(title),
                                            std::move(portPlan));
                    return;
                }
                openPlainUninstallDialog(std::move(title));
            });
        });
    }

    void openPlainUninstallDialog(InstalledTitle title) {
        auto alive = alive_;
        auto* dialog = new brls::Dialog(
            tr("pipensx/installed/uninstall_confirm", title.name));
        dialog->addButton(tr("pipensx/installed/uninstall_action"),
                          [this, alive, title = std::move(title)] {
            if (alive->load())
                beginUninstall(title);
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    std::vector<std::string> collectPortUninstallHashes(
        const InstalledTitle& title) const {
        std::vector<std::string> hashes;
        if (metadata_) {
            std::vector<const GameMetadata*> entries;
            metadata_->findByTitleId(title.titleId, entries);
            for (const GameMetadata* meta : entries)
                if (meta && !meta->infoHash.empty())
                    hashes.push_back(meta->infoHash);
        }
        return hashes;
    }

    // One confirmation dialog with the full breakdown: the ncm shortcut, the
    // deployed files (or, for a v1 receipt whose archive is gone, the folder
    // that will be removed entirely) and the download task with its data.
    void openPortUninstallDialog(InstalledTitle title,
                                 PortUninstallPlan plan) {
        auto* box = new brls::Box(brls::Axis::COLUMN);
        box->setPadding(
            brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
            brls::Application::getStyle()["brls/dialog/paddingLeftRight"],
            brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
            brls::Application::getStyle()["brls/dialog/paddingLeftRight"]);
        auto addLine = [box](const std::string& text, bool primary) {
            auto* label = new brls::Label();
            label->setFontSize(primary
                ? brls::Application::getStyle()["brls/dialog/fontSize"]
                : theme::kFontSmall);
            label->setHorizontalAlign(brls::HorizontalAlign::CENTER);
            label->setSingleLine(false);
            if (!primary) {
                label->setTextColor(theme::textSecondary());
                label->setMarginTop(14);
            }
            label->setText(text);
            box->addView(label);
        };
        addLine(tr("pipensx/installed/uninstall_port_confirm", title.name), true);
        if (!plan.switchFiles.empty())
            addLine(tr("pipensx/installed/uninstall_port_files",
                       plan.switchFiles.size(),
                       formatBytes(plan.switchBytes)),
                    false);
        if (!plan.sdRootFiles.empty())
            addLine(tr("pipensx/installed/uninstall_layered_files",
                       plan.sdRootFiles.size(),
                       formatBytes(plan.sdRootBytes)),
                    false);
        for (const std::string& folder : plan.wholeFolders)
            addLine(tr("pipensx/installed/uninstall_port_folder", folder),
                    false);
        if (plan.hasTask)
            addLine(tr("pipensx/installed/uninstall_port_task"), false);
        auto* dialog = new brls::Dialog(box);
        dialog->addButton(
            tr("pipensx/installed/uninstall_action"),
            [this, title = std::move(title), plan = std::move(plan)] {
                beginPortUninstall(title, plan);
            });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    void beginPortUninstall(const InstalledTitle& title,
                            const PortUninstallPlan& plan) {
        if (uninstallInFlight_)
            return;
        uninstallInFlight_ = true;
        status_->setText(
            tr("pipensx/installed/uninstall_port_working", title.name));
        auto alive = alive_;
        InstalledTitleService* installed = installed_;
        PortUninstallService* service = portUninstall_;
        const std::string titleId = title.titleId;
        const std::string titleName = title.name;
        brls::async([this, alive, installed, service, titleId, titleName,
                     plan] {
            PortUninstallReport report;
            const bool ok = service->uninstallPort(
                plan,
                [installed, titleId](std::string& error) {
                    std::string refreshError;
                    return installed->uninstall(titleId, error,
                                                refreshError);
                },
                report);
            brls::sync([this, alive, ok, report, titleName] {
                if (!alive->load())
                    return;
                uninstallInFlight_ = false;
                if (ok) {
                    brls::Application::notify(tr(
                        "pipensx/installed/uninstall_port_done", titleName));
                    checkAllTitles();
                    return;
                }
                const std::string error = report.error.empty()
                    ? tr("pipensx/installed/uninstall_port_failed")
                    : report.error;
                status_->setText(tr("pipensx/installed/uninstall_partial_short"));
                auto* dialog = new brls::Dialog(tr(
                    "pipensx/installed/uninstall_partial",
                    report.filesRemoved, report.filesFailed, error));
                dialog->addButton(tr("pipensx/common/ok"), [] {});
                dialog->open();
            });
        });
    }

    void startRestore(const InstalledTitle& title) {
        if (refreshing_ || uninstallInFlight_ || archiveInFlight_) {
            brls::Application::notify(tr("pipensx/installed/busy"));
            return;
        }
        if (onRestoreStarted_) {
            onRestoreStarted_(title.titleId);
            return;
        }
        openInCatalog(title.titleId, {}, title.name);
    }

    void beginArchiveInspection(InstalledTitle title) {
        if (!archive_ || refreshing_ || uninstallInFlight_ ||
            uninstallPlanInFlight_ || archiveInFlight_ ||
            archiveInspectInFlight_)
            return;
        archiveInspectInFlight_ = true;
        if (status_)
            status_->setText(tr("pipensx/settings/checking"));
        auto alive = alive_;
        ArchiveService* archive = archive_;
        brls::async([this, alive, archive, title = std::move(title)]() mutable {
            const ArchiveInspection insp =
                archive->inspectArchive(title.titleId);
            brls::sync([this, alive, title = std::move(title), insp]() mutable {
                if (!alive->load())
                    return;
                archiveInspectInFlight_ = false;
                refreshStatusText();
                if (insp.canArchive)
                    confirmArchive(std::move(title), insp);
                else
                    showArchiveUnavailable(title, insp);
            });
        });
    }

    void showArchiveUnavailable(const InstalledTitle& title,
                                const ArchiveInspection& insp) {
        std::string message;
        if (insp.blockReason == ArchiveBlockReason::HomebrewOrForwarder)
            message = tr("pipensx/installed/archive_port_blocked_body", title.name);
        else if (insp.blockReason == ArchiveBlockReason::ActiveInstallBusy)
            message = tr("pipensx/installed/busy");
        else
            message = tr("pipensx/installed/archive_no_source_body", title.name);
        auto* dialog = new brls::Dialog(message);
        dialog->addButton(tr("pipensx/common/ok"), [] {});
        dialog->open();
    }

    void confirmArchive(InstalledTitle title, const ArchiveInspection& insp) {
        if (refreshing_ || uninstallInFlight_ || archiveInFlight_)
            return;
        if (hasActiveStreamInstall()) {
            brls::Application::notify(tr("pipensx/installed/busy"));
            return;
        }
        char totalBuf[32] {};
        char freedBuf[32] {};
        fmt_bytes(totalBuf, sizeof(totalBuf), insp.installedBytes);
        fmt_bytes(freedBuf, sizeof(freedBuf), insp.estimatedFreedBytes);
        auto alive = alive_;
        auto* dialog = new brls::Dialog(tr(
            "pipensx/installed/archive_confirm_body",
            title.name, std::string(totalBuf), std::string(freedBuf)));
        dialog->addButton(tr("pipensx/installed/archive_action"),
                          [this, alive, title = std::move(title)] {
            if (alive->load())
                beginArchive(title);
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    void beginArchive(const InstalledTitle& title) {
        if (!archive_ || archiveInFlight_)
            return;
        archiveInFlight_ = true;
        status_->setText(tr("pipensx/installed/archiving", title.name));
        auto alive = alive_;
        ArchiveService* archive = archive_;
        const std::string titleId = title.titleId;
        const std::string name = title.name;
        brls::async([this, alive, archive, titleId, name] {
            ArchiveActionResult res;
            std::string error;
            const bool ok = archive->archiveTitle(titleId, res, error);
            brls::sync([this, alive, ok, res, error, name] {
                if (!alive->load())
                    return;
                archiveInFlight_ = false;
                if (!ok) {
                    status_->setText(error);
                    brls::Application::notify(error);
                    return;
                }
                char freedBuf[32] {};
                fmt_bytes(freedBuf, sizeof(freedBuf), res.freedBytes);
                brls::Application::notify(tr(
                    "pipensx/installed/archive_done", name, std::string(freedBuf)));
                checkAllTitles();
            });
        });
    }

    void confirmRemoveArchivedStub(InstalledTitle title) {
        if (refreshing_ || uninstallInFlight_ || archiveInFlight_)
            return;
        if (hasActiveStreamInstall()) {
            brls::Application::notify(tr("pipensx/installed/busy"));
            return;
        }
        auto* dialog = new brls::Dialog(
            tr("pipensx/installed/remove_stub_confirm", title.name));
        dialog->addButton(tr("pipensx/installed/remove_stub_action"),
                          [this, title = std::move(title)] {
            beginRemoveArchivedStub(title);
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    void beginRemoveArchivedStub(const InstalledTitle& title) {
        if (!archive_ || uninstallInFlight_)
            return;
        uninstallInFlight_ = true;
        status_->setText(tr("pipensx/installed/removing_stub", title.name));
        auto alive = alive_;
        ArchiveService* archive = archive_;
        const std::string titleId = title.titleId;
        brls::async([this, alive, archive, titleId] {
            std::string error;
            const bool ok = archive->removeArchivedStub(titleId, error);
            brls::sync([this, alive, ok, error] {
                if (!alive->load())
                    return;
                uninstallInFlight_ = false;
                if (!ok) {
                    status_->setText(error);
                    brls::Application::notify(error);
                    return;
                }
                brls::Application::notify(
                    tr("pipensx/installed/remove_stub_done"));
                checkAllTitles();
            });
        });
    }

    void beginUninstall(const InstalledTitle& title) {
        if (uninstallInFlight_)
            return;
        uninstallInFlight_ = true;
        status_->setText(tr("pipensx/installed/uninstalling", title.name));
        auto alive = alive_;
        InstalledTitleService* installed = installed_;
        const std::string titleId = title.titleId;
        brls::async([this, alive, installed, titleId] {
            std::string error;
            std::string refreshError;
            const bool ok = installed->uninstall(titleId, error, refreshError);
            brls::sync([this, alive, ok, error, refreshError] {
                if (!alive->load())
                    return;
                uninstallInFlight_ = false;
                if (!ok) {
                    status_->setText(error);
                    brls::Application::notify(error);
                    return;
                }
                brls::Application::notify(
                    tr("pipensx/installed/uninstall_done"));
                if (!refreshError.empty()) {
                    status_->setText(refreshError);
                    brls::Application::notify(refreshError);
                    return;
                }
                checkAllTitles();
            });
        });
    }

    void reloadRecycler(const std::string& focusedTitleId,
                        brls::IndexPath previousIndex, bool ownsFocus) {
        brls::IndexPath focusedIndex;
        if (!dataSource_->indexForTitle(focusedTitleId, focusedIndex))
            focusedIndex = dataSource_->fallbackIndex(previousIndex);
        recycler_->setDefaultCellFocus(focusedIndex);
        recycler_->reloadData();
        // reloadData re-renders the focused row, whose A hint may have
        // changed state with it; neither setResult nor updateActionHint fires
        // the hints event, so repaint the bar once here — not per cell on
        // every draw (focus changes repaint it themselves).
        brls::Application::getGlobalHintsUpdateEvent()->fire();
        const size_t count = dataSource_->titleCount();
        const bool empty = count == 0;
        selectedTitle_ = {};
        const auto selectedId = dataSource_->titleIdAt(focusedIndex);
        for (const auto& title : installed_->titles())
            if (title.titleId == selectedId) {
                selectTitle(title);
                break;
            }
        const bool showEmpty = empty && !dataSource_->isLoading();
        if (showEmpty)
            ensureEmptyState()->setVisibility(brls::Visibility::VISIBLE);
        else if (emptyState_)
            emptyState_->setVisibility(brls::Visibility::GONE);
        recyclerHost_->setVisibility(showEmpty ? brls::Visibility::GONE
                                               : brls::Visibility::VISIBLE);
        const size_t updateCount = dataSource_->updateTitles().size();
        if (updatesButton_) {
            updatesButton_->setVisibility(updateCount > 0
                ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
            if (updateCount > 0) {
                updatesButton_->setText(
                    tr("pipensx/updates/update_all") + " (" +
                    std::to_string(updateCount) + ")");
            }
        }
        setAncestorActionHidden(this, brls::BUTTON_X, updateCount == 0);
        refreshStatusText();
        if (onUpdateCount_)
            onUpdateCount_(allUpdateCount());
        if (ownsFocus) {
            if (showEmpty) {
                brls::Application::giveFocus(ensureEmptyState());
            } else {
                recycler_->selectRowAt(focusedIndex, false);
                brls::Application::giveFocus(recycler_);
            }
        }
    }

    void refreshStatusText() {
        if (!status_)
            return;
        if (refreshing_) {
            status_->setText(tr("pipensx/installed/refreshing"));
            return;
        }
        if (checkAllInFlight_ || uninstallPlanInFlight_ ||
            archiveInspectInFlight_ ||
            (portScanInFlight_ && portsOnly_ && !cachedPortIdsValid_)) {
            status_->setText(tr("pipensx/settings/checking"));
            return;
        }
        const size_t count = dataSource_ ? dataSource_->titleCount() : 0;
        const size_t updateCount =
            dataSource_ ? dataSource_->updateTitles().size() : 0;
        std::string text = tr("pipensx/installed/count", count);
        if (updateCount > 0)
            text += "   " + tr("pipensx/updates/count", updateCount);
        if (!checkAllInFlight_ &&
            updates_->stale(installed_->generation(),
                            settings_->get().lastMetadataRefreshMs))
            text += "   " + tr("pipensx/installed/update_stale");
        status_->setText(text);
    }

    size_t allUpdateCount() const {
        size_t count = 0;
        for (const auto& title : installed_->titles()) {
            if (title.isArchived || title.publisher == "pipensx Retro")
                continue;
            const auto found = resultsSnapshot_.find(title.titleId);
            if (!updates_->isIgnored(title.titleId) &&
                found != resultsSnapshot_.end() &&
                found->second.state == GameUpdateState::UpdateAvailable)
                ++count;
        }
        return count;
    }

    void ensurePortTitleIdsFresh() {
        const uint64_t gen = catalog_ ? catalog_->generation() : 0;
        const uint64_t instGen = installed_ ? installed_->generation() : 0;
        if (cachedPortIdsValid_ && cachedPortCatalogGen_ == gen &&
            cachedPortInstalledGen_ == instGen)
            return;
        if (portScanInFlight_) {
            portScanQueued_ = true;
            return;
        }
        portScanInFlight_ = true;
        if (!cachedPortIdsValid_ && portsOnly_ && dataSource_)
            dataSource_->setLoading(true);
        auto alive = alive_;
        auto catalogEntries = catalog_ ? catalog_->sharedEntries() : nullptr;
        PortUninstallService* portUninstall = portUninstall_;
        brls::async([this, alive, catalogEntries = std::move(catalogEntries),
                     portUninstall, gen, instGen] {
            std::unordered_set<std::string> ids;
            if (catalogEntries) {
                for (const auto& entry : *catalogEntries) {
                    if (!catalogEntryIsPort(entry, nullptr))
                        continue;
                    if (!entry.titleId.empty())
                        ids.insert(catalogLower(entry.titleId));
                    for (const auto& item : entry.titles) {
                        if (!item.titleId.empty())
                            ids.insert(catalogLower(item.titleId));
                    }
                }
            }
            if (portUninstall) {
                for (const auto& id : portUninstall->deployedTitleIds()) {
                    if (!id.empty())
                        ids.insert(catalogLower(id));
                }
            }
            brls::sync([this, alive, ids = std::move(ids), gen,
                        instGen]() mutable {
                if (!alive->load())
                    return;
                portScanInFlight_ = false;
                const bool changed =
                    !cachedPortIdsValid_ || cachedPortTitleIds_ != ids;
                cachedPortTitleIds_ = std::move(ids);
                cachedPortCatalogGen_ = gen;
                cachedPortInstalledGen_ = instGen;
                cachedPortIdsValid_ = true;
                if (dataSource_)
                    dataSource_->setLoading(false);
                const bool requeue = portScanQueued_;
                portScanQueued_ = false;
                if (changed || portsOnly_)
                    reload();
                if (requeue)
                    ensurePortTitleIdsFresh();
            });
        });
    }

    std::vector<InstalledTitle> sectionTitles() {
        ensurePortTitleIdsFresh();
        std::vector<InstalledTitle> titles;
        for (const auto& title : installed_->titles()) {
            if (title.publisher == "pipensx Retro")
                continue;
            const bool port = !title.isArchived &&
                cachedPortTitleIds_.count(catalogLower(title.titleId)) != 0;
            if (port == portsOnly_)
                titles.push_back(title);
        }
        return titles;
    }

    void flushPendingReload() {
        if (!pendingReload_ || activityStackHasOverlay())
            return;
        pendingReload_ = false;
        std::string focusedTitleId = std::move(pendingFocusedTitleId_);
        const brls::IndexPath focusedIndex = pendingFocusedIndex_;
        pendingFocusedTitleId_.clear();
        pendingFocusedIndex_ = brls::IndexPath(0, 0);
        dataSource_->setTitles(sectionTitles());
        reloadRecycler(focusedTitleId, focusedIndex,
                       viewContains(this,
                                    brls::Application::getCurrentFocus()));
    }

    void reload() {
        brls::View* focused = brls::Application::getCurrentFocus();
        const bool ownsFocus = viewContains(this, focused);
        std::string focusedTitleId = pendingReload_
            ? pendingFocusedTitleId_ : selectedTitle_.titleId;
        brls::IndexPath focusedIndex =
            pendingReload_ ? pendingFocusedIndex_ : brls::IndexPath(0, 0);
        if (!pendingReload_) {
            brls::View* rowFocus =
                ownsFocus ? focused : recycler_->getDefaultFocus();
            if (auto* cell = dynamic_cast<brls::RecyclerCell*>(rowFocus)) {
                focusedIndex = cell->getIndexPath();
                focusedTitleId =
                    dataSource_->titleIdAt(cell->getIndexPath());
            }
        }

        if (activityStackHasOverlay() && !ownsFocus) {
            pendingFocusedTitleId_ = std::move(focusedTitleId);
            pendingFocusedIndex_ = focusedIndex;
            pendingReload_ = true;
            return;
        }

        dataSource_->setTitles(sectionTitles());
        pendingReload_ = false;
        pendingFocusedTitleId_.clear();
        pendingFocusedIndex_ = brls::IndexPath(0, 0);
        reloadRecycler(focusedTitleId, focusedIndex,
                       ownsFocus && (viewContains(recyclerHost_, focused) ||
                                     (emptyState_ && viewContains(emptyState_, focused))));
    }

    void refresh() {
        if (refreshing_)
            return;
        if (hasActiveStreamInstall()) {
            brls::Application::notify(
                tr("pipensx/installed/busy"));
            return;
        }
        refreshing_ = true;
        status_->setText(tr("pipensx/installed/refreshing"));
        auto alive = alive_;
        InstalledTitleService* installed = installed_;
        brls::async([this, alive, installed] {
            std::string error;
            bool ok = installed->refresh(error);
            brls::sync([this, alive, ok, error] {
                if (!alive->load())
                    return;
                refreshing_ = false;
                if (!ok) {
                    status_->setText(error);
                    brls::Application::notify(error);
                    return;
                }
                // The refreshed library changes its generation; refresh the
                // update results too so the visible controls use this scan.
                checkAllTitles();
            });
        });
    }

    InstalledTitleService* installed_;
    DownloadManager* manager_;
    GameMetadataService* metadata_ = nullptr;
    AppSettings* settings_;
    CatalogService* catalog_ = nullptr;
    GameUpdateService* updates_ = nullptr;
    FavoritesService* favorites_ = nullptr;
    SwitchDeployService* deploy_ = nullptr;
    PortUninstallService* portUninstall_ = nullptr;
    ArchiveService* archive_ = nullptr;
    UltraNxIndexService* ultraNxIndex_ = nullptr;
    RestoreStartedCallback onRestoreStarted_;
    bool checkOnEntry_ = true;
    bool portsOnly_ = false;
    std::unordered_set<std::string> cachedPortTitleIds_;
    uint64_t cachedPortCatalogGen_ = 0;
    uint64_t cachedPortInstalledGen_ = 0;
    bool cachedPortIdsValid_ = false;
    bool portScanInFlight_ = false;
    bool portScanQueued_ = false;
    GameUpdateResults resultsSnapshot_;
    std::function<void(size_t)> onUpdateCount_;
    brls::Button* updatesButton_ = nullptr;
    InstalledTitle selectedTitle_;
    brls::Label* status_ = nullptr;
    EmptyStateView* emptyState_ = nullptr;
    brls::RecyclerFrame* recycler_ = nullptr;
    brls::Box* recyclerHost_ = nullptr;
    InstalledDataSource* dataSource_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
    bool refreshing_ = false;
    bool checkAllInFlight_ = false;
    bool checkAllPending_ = false;
    bool uninstallInFlight_ = false;
    bool uninstallPlanInFlight_ = false;
    bool archiveInFlight_ = false;
    bool archiveInspectInFlight_ = false;
    bool updateAllInFlight_ = false;
    bool nativeUpdateInFlight_ = false;
    bool pendingReload_ = false;
    std::string pendingFocusedTitleId_;
    brls::IndexPath pendingFocusedIndex_{0, 0};
    uint64_t observedUpdateGeneration_ = 0;
    brls::RepeatingTimer updatePollTimer_;
};

}  // namespace pipensx::ui
