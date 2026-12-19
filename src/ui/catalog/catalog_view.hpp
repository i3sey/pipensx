#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <ctime>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <borealis.hpp>
#include "ui/common/smooth_recycler.hpp"

#include "app/app_settings.hpp"
#include "app/catalog_presentation.hpp"
#include "app/catalog_refresh.hpp"
#include "app/catalog_service.hpp"
#include "app/switch_deploy.hpp"
#include "app/download_manager.hpp"
#include "app/favorites_service.hpp"
#include "app/identity_service.hpp"
#include "app/user_collections_service.hpp"
#include "app/game_metadata_service.hpp"
#include "app/install_space.hpp"
#include "app/installed_title_service.hpp"
#include "ui/catalog/catalog_grid.hpp"
#include "ui/catalog/catalog_helpers.hpp"
#include "ui/catalog/collections_sheet.hpp"
#include "ui/catalog/collections_tab.hpp"
#include "ui/catalog/catalog_randomizer.hpp"
#include "ui/debrid_ui.hpp"
#include "ui/i18n.hpp"
#include "ui/common/message_cells.hpp"
#include "ui/common/catalog_controls.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/detail/game_detail.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

class CatalogView;

class CatalogDataSource : public brls::RecyclerDataSource {
public:
    explicit CatalogDataSource(CatalogView* owner,
                               DownloadManager* manager = nullptr,
                               AppSettings* settings = nullptr)
        : owner_(owner), manager_(manager), settings_(settings) {}

    void setEntries(std::shared_ptr<CatalogBrowseResult> result,
                    GameMetadataService* metadata) {
        result_ = result ? std::move(result)
                         : std::make_shared<CatalogBrowseResult>();
        metadata_ = metadata;
    }
    void setLoading(bool loading) { loading_ = loading; }
    bool isLoading() const { return loading_; }
    GridCardInfo cardInfo(int index) const { return makeInfo(index); }
    void setMessage(const std::string& message) { message_ = message; }
    const CatalogEntry* entryAt(int row) const {
        if (!result_ || row < 0 ||
            static_cast<size_t>(row) >= result_->indices.size())
            return nullptr;
        const int index = result_->indices[static_cast<size_t>(row)];
        if (index < 0 ||
            static_cast<size_t>(index) >= result_->catalog->size())
            return nullptr;
        return &(*result_->catalog)[static_cast<size_t>(index)];
    }
    size_t entryCount() const { return result_ ? result_->indices.size() : 0; }
    bool selectableAt(int row) const {
        return result_ && row >= 0 &&
               static_cast<size_t>(row) < result_->selectable.size() &&
               result_->selectable[static_cast<size_t>(row)] != 0;
    }

    // Recycler row layout: [top inset][grid rows of cards].
    int headerRowCount() const { return 1; }
    int rowForEntry(int index) const {
        return headerRowCount() + index / grid::kColumns;
    }
    int columnForEntry(int index) const { return index % grid::kColumns; }

    int numberOfRows(brls::RecyclerFrame*, int) override {
        if (!result_ || result_->indices.empty())
            return loading_ ? 3 : 2;
        const int gridRows =
            (static_cast<int>(result_->indices.size()) + grid::kColumns - 1) /
            grid::kColumns;
        return headerRowCount() + gridRows;
    }
    float heightForRow(brls::RecyclerFrame*, brls::IndexPath index) override {
        if (index.row == 0)
            return grid::kTopInsetHeight;
        if (!result_ || result_->indices.empty())
            return loading_ ? grid::kRowHeight : 100;
        return grid::kRowHeight;
    }
    brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                    brls::IndexPath index) override;
    void repaintCell(brls::RecyclerCell* cell);
    void didSelectRowAt(brls::RecyclerFrame*, brls::IndexPath index) override;

private:
    GridCardInfo makeInfo(int index) const {
        const size_t row = static_cast<size_t>(index);
        const CatalogEntry* entry = entryAt(index);
        GridCardInfo info;
        info.entryIndex = index;
        info.infoHash = entry ? entry->infoHash : std::string();
        info.title = row < result_->titles.size() && !result_->titles[row].empty()
            ? result_->titles[row]
            : (entry ? entry->title : std::string());
        std::string badge =
            row < result_->badges.size() ? result_->badges[row] : std::string();
        if (badge == tr("pipensx/catalog/badge_installed") ||
            badge == tr("pipensx/ultranx/badge")) {
            badge.clear();
        }
        if (badge.empty() && entry && manager_ && settings_ &&
            debridModeActive(settings_) && !entry->infoHash.empty()) {
            if (auto pending = manager_->pendingDebrid().find(
                    settings_->get().debridProvider, entry->infoHash)) {
                const char* providerName =
                    debridProviderName(pending->provider);
                badge = pending->ready
                    ? tr("pipensx/debrid/card_cached_ready", providerName)
                    : tr("pipensx/debrid/card_caching_pct", providerName,
                         percentOf(static_cast<float>(pending->progress)));
            }
        }
        info.subIsBadge = !badge.empty();
        if (row < result_->diffChips.size()) info.diffChips = result_->diffChips[row];
        const uint64_t size = entry ? entry->size : 0;
        info.sub = info.subIsBadge
            ? badge
            : size ? formatBytes(size)
                   : tr("pipensx/catalog/unknown_size");
        if (entry && (entry->hasPeerCount || entry->peerCount > 0))
            info.peers = std::to_string(entry->peerCount) + " ↑";
        if (entry && !entry->posterUrl.empty()) {
            info.iconUrl = entry->posterUrl;
            info.iconPreserveAspect = true;
        } else {
            info.iconUrl = row < result_->iconUrls.size()
                ? result_->iconUrls[row] : std::string();
            info.iconPreserveAspect = row < result_->iconPreserveAspect.size() &&
                                      result_->iconPreserveAspect[row] != 0;
        }
        info.selectionMode = false;
        info.selected = row < result_->selected.size() && result_->selected[row] != 0;
        info.selectable = row < result_->selectable.size() && result_->selectable[row] != 0;
        info.favorite = row < result_->favorite.size() && result_->favorite[row] != 0;
        info.installed = row < result_->installed.size() && result_->installed[row] != 0;
        info.ultraNx = settings_ && settings_->get().ultraNxEnabled &&
                       !settings_->get().catalogUltraNxOnly &&
                       row < result_->ultraNx.size() && result_->ultraNx[row] != 0;
        return info;
    }

    // UI_PLAN F6: warm the memory cache for a grid row about to scroll in,
    // so its covers paint in their first frame instead of re-decoding.
    void prefetchGridRow(int row) const {
        if (!metadata_ || row < headerRowCount())
            return;
        const int start = (row - headerRowCount()) * grid::kColumns;
        const int end = std::min(start + grid::kColumns,
                                 static_cast<int>(result_->iconUrls.size()));
        for (int i = start; i < end; ++i) {
            const CatalogEntry* entry = entryAt(i);
            const std::string url = (entry && !entry->posterUrl.empty())
                ? entry->posterUrl
                : (static_cast<size_t>(i) < result_->iconUrls.size()
                       ? result_->iconUrls[static_cast<size_t>(i)]
                       : std::string());
            if (!url.empty())
                metadata_->prefetchImage(url, grid::kCoverDecodeDim);
        }
    }

    CatalogView* owner_;
    DownloadManager* manager_ = nullptr;
    AppSettings* settings_ = nullptr;
    std::shared_ptr<CatalogBrowseResult> result_ =
        std::make_shared<CatalogBrowseResult>();
    GameMetadataService* metadata_ = nullptr;
    std::string message_;
    bool loading_ = true;
};
class CatalogView : public brls::Box {
public:
    CatalogView(DownloadManager* manager, CatalogService* catalog,
                GameMetadataService* metadata,
                InstalledTitleService* installed, AppSettings* settings,
                 std::function<void()> openDownloads,
                 FavoritesService* favorites = nullptr,
                 SwitchDeployService* deploy = nullptr,
                CatalogSection section = CatalogSection::Games,
                std::function<void()> openGames = {},
                std::function<void()> onSourcesRefreshed = {},
                AutorunService* autorun = nullptr,
                PortUninstallService* portUninstall = nullptr,
                UltraNxIndexService* ultraNxIndex = nullptr,
                IdentityService* identity = nullptr,
                UserCollectionsService* userCollections = nullptr)
        : brls::Box(brls::Axis::COLUMN), manager_(manager), catalog_(catalog),
          metadata_(metadata), installed_(installed), settings_(settings),
          favorites_(favorites), deploy_(deploy), autorun_(autorun),
          portUninstall_(portUninstall), ultraNxIndex_(ultraNxIndex),
          identity_(identity), userCollections_(userCollections),
          openDownloads_(std::move(openDownloads)),
          openGames_(std::move(openGames)),
          onSourcesRefreshed_(std::move(onSourcesRefreshed)), section_(section),
          freshnessBadge_(new CatalogFreshnessBadge()),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        recycler_ = new SmoothRecyclerFrame();
        recycler_->setGrow(1);
        recycler_->setPadding(6, 28, 6, 28);
        recycler_->estimatedRowHeight = grid::kRowHeight;
        recycler_->registerCell("TopInset", [] { return new TopInsetCell(); });
        recycler_->registerCell("GridRow", [column = focusColumn_] {
            return new GridRowCell(column);
        });
        recycler_->registerCell("Message",
            [] { return new TextMessageCell(); });
        recycler_->registerCell("Skeleton",
            [] { return new SkeletonGridRowCell(); });
        dataSource_ = new CatalogDataSource(this, manager_, settings_);
        recycler_->setDataSource(dataSource_);

        header_ = new brls::Box(brls::Axis::ROW);
        header_->setHeight(44);
        header_->setShrink(0.0f);
        header_->setMarginTop(6);
        header_->setMarginBottom(10);
        header_->setMarginLeft(28);
        header_->setMarginRight(28);
        header_->setAlignItems(brls::AlignItems::CENTER);
        sortButton_ = makeChip(tr("pipensx/catalog/sort_latest"),
                               [this] { openSortSheet(); });
        sortButton_->setMarginLeft(0);
        header_->addView(sortButton_);
        auto* split = new brls::Box();
        split->setWidth(1);
        split->setHeight(22);
        split->setFocusable(false);
        split->setBackgroundColor(theme::meterBorder());
        split->setMarginLeft(10);
        split->setMarginRight(10);
        split->setShrink(0.0f);
        header_->addView(split);
        auto* filters = new brls::Box(brls::Axis::ROW);
        filters->setAlignItems(brls::AlignItems::CENTER);
        filters->setPadding(4, 4, 4, 4);
        filters->setCornerRadius(theme::isCustom() ? theme::kRadiusLarge : 10);
        filters->setBackgroundColor(theme::panel());
        filters->setShrink(0.0f);
        filterFavorites_ = makeChip(tr("pipensx/catalog/filter_favorites"),
                                    [this] {
            favoritesOnly_ = !favoritesOnly_;
            rebuildEntries();
        });
        filterFavorites_->setMarginLeft(0);
        filterFits_ = makeChip(tr("pipensx/catalog/filter_fits"), [this] {
            fitsOnly_ = !fitsOnly_;
            rebuildEntries();
            if (fitsOnly_)
                scheduleStorageRefresh();
        });
        filterPlayers_ = makeChip(tr("pipensx/catalog/filter_players"),
                                  [this] { openPlayerFilterMenu(); });
        filterGenres_ = makeChip(tr("pipensx/catalog/filter_genres"),
                                 [this] { openFilterSheet(); });
        filterUltraNx_ = makeChip(tr("pipensx/ultranx/filter_chip"), [this] {
            ultraNxOnly_ = !ultraNxOnly_;
            rebuildEntries();
        });
        filters->addView(filterFavorites_);
        filters->addView(filterFits_);
        filters->addView(filterPlayers_);
        filters->addView(filterGenres_);
        filters->addView(filterUltraNx_);
        header_->addView(filters);
        if (!favorites_)
            filterFavorites_->setVisibility(brls::Visibility::GONE);
        updateUltraNxChipVisibility();
        updatePlayerChipVisibility();
        auto* headerSpacer = new brls::Box();
        headerSpacer->setGrow(1.0f);
        headerSpacer->setShrink(1.0f);
        header_->addView(headerSpacer);
        freshnessBadge_->setMarginLeft(8);
        header_->addView(freshnessBadge_);
        count_ = new brls::Label();
        count_->setFontSize(theme::kFontCaption);
        count_->setTextColor(theme::textTertiary());
        count_->setMarginLeft(8);
        count_->setShrink(0.0f);
        header_->addView(count_);
        clearSearch_ = makeChip(tr("pipensx/catalog/filter_reset"), [this] {
            resetFilters();
        });
        clearSearch_->setMarginLeft(8);
        header_->addView(clearSearch_);
        randomButton_ = makeChip(tr("pipensx/catalog/random_action"), [this] {
            pickRandomEntry();
        });
        randomButton_->setMarginLeft(8);
        header_->addView(randomButton_);
        searchField_ = new SearchIconButton();
        searchField_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        searchField_->setWidth(44);
        searchField_->setHeight(44);
        searchField_->setShrink(0.0f);
        searchField_->setMarginLeft(8);
        searchField_->setText("");
        searchField_->registerAction("", brls::BUTTON_A, [this](brls::View*) {
            openSearchKeyboard();
            return true;
        }, /*hidden=*/true);
        searchField_->addGestureRecognizer(
            new brls::TapGestureRecognizer(searchField_));
        header_->addView(searchField_);

        addView(header_);

        autorunBanner_ = new brls::Box(brls::Axis::ROW);
        autorunBanner_->setAlignItems(brls::AlignItems::CENTER);
        autorunBanner_->setPadding(10, 16, 10, 16);
        autorunBanner_->setMarginTop(0);
        autorunBanner_->setMarginBottom(8);
        autorunBanner_->setMarginLeft(28);
        autorunBanner_->setMarginRight(28);
        autorunBanner_->setCornerRadius(12);
        autorunBanner_->setBackgroundColor(theme::panel());

        autorunBannerLabel_ = new brls::Label();
        autorunBannerLabel_->setFontSize(theme::kFontSmall);
        autorunBannerLabel_->setTextColor(theme::warning());
        autorunBannerLabel_->setSingleLine(false);
        autorunBannerLabel_->setGrow(1.0f);
        autorunBannerLabel_->setText(tr("pipensx/autorun/banner_not_installed"));
        autorunBanner_->addView(autorunBannerLabel_);

        autorunInstallButton_ = new InstallButton();
        autorunInstallButton_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        autorunInstallButton_->setHeight(40);
        autorunInstallButton_->setMarginLeft(16);
        autorunInstallButton_->setShrink(0.0f);
        autorunInstallButton_->setText(tr("pipensx/autorun/install_runtime"));
        autorunInstallButton_->registerClickAction([this](brls::View*) {
            startRuntimeInstallation();
            return true;
        });
        autorunBanner_->addView(autorunInstallButton_);
        autorunBanner_->setVisibility(brls::Visibility::GONE);
        addView(autorunBanner_);

        collectionBanner_ = new brls::Box(brls::Axis::ROW);
        collectionBanner_->setAlignItems(brls::AlignItems::CENTER);
        collectionBanner_->setPadding(8, 16, 8, 16);
        collectionBanner_->setMarginTop(0);
        collectionBanner_->setMarginBottom(8);
        collectionBanner_->setMarginLeft(28);
        collectionBanner_->setMarginRight(28);
        collectionBanner_->setCornerRadius(12);
        collectionBanner_->setBackgroundColor(theme::panel());

        collectionBannerLabel_ = new brls::Label();
        collectionBannerLabel_->setFontSize(theme::kFontSmall);
        collectionBannerLabel_->setTextColor(theme::accent());
        collectionBannerLabel_->setSingleLine(true);
        collectionBannerLabel_->setGrow(1.0f);
        collectionBanner_->addView(collectionBannerLabel_);

        collectionActionBtn_ = makeChip(
            tr("pipensx/collections/banner_actions"),
            [this] { openActiveCollectionActions(); });
        collectionActionBtn_->setMarginLeft(12);
        collectionBanner_->addView(collectionActionBtn_);

        collectionClearBtn_ = makeChip(
            tr("pipensx/collections/banner_clear"),
            [this] { clearUserCollectionFilter(); });
        collectionClearBtn_->setMarginLeft(8);
        collectionBanner_->addView(collectionClearBtn_);

        collectionBanner_->setVisibility(brls::Visibility::GONE);
        addView(collectionBanner_);

        recyclerHost_ = recyclerHost(recycler_);
        addView(recyclerHost_);
        if (catalogRefreshInFlight()) {
            // Startup holds the shared refresh lease while publishing the
            // cached/bundled snapshots. Remember that this view is following
            // that work so its first timer tick after publication can start
            // the network refresh when the catalogue is due.
            followedExternalRefresh_ = true;
            setRefreshInFlight(true);
        }
        rebuildEntries();
        updateFreshnessLabel();

        // X hotkey: toggle the "fits on SD" filter. Same predicate as the
        // header chip, so the button and the chip never disagree.
        registerAction(tr("pipensx/catalog/filter_fits"), brls::BUTTON_X,
                       [this](brls::View*) {
            fitsOnly_ = !fitsOnly_;
            rebuildEntries();
            if (fitsOnly_)
                scheduleStorageRefresh();
            return true;
        }, /*hidden=*/false);
        registerRefreshAction();
        registerAction(tr("pipensx/catalog/random_action"), brls::BUTTON_RSB,
                       [this](brls::View*) {
            pickRandomEntry();
            return true;
        });
        if (favorites_) {
            registerAction(tr("pipensx/catalog/action_favorite"),
                           brls::BUTTON_RT, [this](brls::View*) {
                toggleFocusedFavorite();
                return true;
            });
        }
        observedSettingsGeneration_ = settings_ ? settings_->generation() : 0;
        observedUltraNxEnabled_ =
            settings_ ? settings_->get().ultraNxEnabled : false;
        observedCatalogUltraNxOnly_ =
            settings_ ? settings_->get().catalogUltraNxOnly : false;
        observedPendingDebridGeneration_ =
            manager_ ? manager_->pendingDebrid().generation() : 0;
        timer_.setCallback([this] { refreshLiveState(); });
        refreshCatalogIfDue();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        updateAutorunBanner(true);
        syncPendingDebridChanges();
        timer_.start(1000);
        if (deferredBrowse_ && !activityStackHasOverlay()) {
            auto ready = std::move(deferredBrowse_);
            const bool preserve = deferredPreserveViewport_;
            const uint64_t instGen = deferredInstalledGen_;
            deferredPreserveViewport_ = false;
            applyBrowseResult(std::move(ready), preserve, instGen);
        }
        syncSettingsAndUltraNx();
    }

    void willDisappear(bool resetState) override {
        timer_.stop();
        brls::Box::willDisappear(resetState);
    }

    ~CatalogView() override {
        alive_->store(false);
        browseGenerationSignal_->fetch_add(1, std::memory_order_relaxed);
        if (refreshCancellation_)
            refreshCancellation_->store(true, std::memory_order_relaxed);
        timer_.stop();
        freshnessBadge_->setBusy(false);
    }

    // Golden behavior seams: stable identity survives recycling, and tests
    // can trigger the same rebuild path as live refreshes.
    std::string focusedInfoHashForTest() const {
        brls::View* focus = brls::Application::getCurrentFocus();
        bool ownsFocus = false;
        for (brls::View* view = focus; view; view = view->getParent()) {
            if (view == this) {
                ownsFocus = true;
                break;
            }
        }
        if (!ownsFocus)
            return {};
        if (auto* card = dynamic_cast<GameCard*>(focus))
            return card->infoHash();
        return {};
    }

    void rebuildEntriesForTest() { rebuildEntries(); }

    // Startup just published the cached/bundled snapshot. Show it immediately
    // and start a network refresh only if that snapshot is not from today.
    void onSourcesPublished() {
        if (followedExternalRefresh_) {
            followedExternalRefresh_ = false;
            if (!catalogRefreshInFlight())
                setRefreshInFlight(false);
        }
        refreshCatalogIfDue();
        rebuildEntries(true);
    }

    void openSearchKeyboard() {
        brls::Application::getImeManager()->openForText(
            [this](std::string text) {
                query_ = std::move(text);
                rebuildEntries();
            },
            tr("pipensx/catalog/search_placeholder"), "", 256, query_,
            brls::KEYBOARD_DISABLE_NONE);
    }

    void pickRandomEntry() {
        const size_t count = dataSource_ ? dataSource_->entryCount() : 0;
        if (count == 0) {
            brls::Application::notify(tr("pipensx/catalog/random_empty"));
            return;
        }
        const auto pickedOpt = pickRandomCatalogIndex(count, lastRandomRow_);
        if (!pickedOpt)
            return;
        const size_t row = *pickedOpt;
        lastRandomRow_ = row;
        const CatalogEntry* entry = dataSource_->entryAt(static_cast<int>(row));
        if (!entry)
            return;
        std::string details;
        if (entry->size > 0)
            details = formatBytes(entry->size);
        if (!entry->year.empty()) {
            if (!details.empty())
                details += " · ";
            details += entry->year;
        }
        if (entry->metacritic && *entry->metacritic > 0.0) {
            if (!details.empty())
                details += " · ";
            details += "MC " + std::to_string(static_cast<int>(*entry->metacritic));
        }
        auto alive = alive_;
        showRandomPickDialog(
            entry->title, details,
            [this, alive, row] {
                if (!alive->load())
                    return;
                onEntrySelected(static_cast<int>(row));
            },
            [this, alive] {
                if (!alive->load())
                    return;
                pickRandomEntry();
            },
            count > 1);
    }

    void onEntrySelected(int row) {
        const CatalogEntry* picked = dataSource_->entryAt(row);
        if (!picked)
            return;
        CatalogEntry entry = *picked;
        auto it = catalogFailures_.find(lowerAscii(entry.infoHash));
        std::string lastFailure =
            it != catalogFailures_.end() ? it->second : std::string();
        auto onFailure = [this](const std::string& hashLower,
                                const std::string& failure) {
            if (failure.empty())
                catalogFailures_.erase(hashLower);
            else
                catalogFailures_[hashLower] = failure;
        };
        // The detail page also fires this from its destructor. Defer the
        // comparison until the pop has completed; an unchanged close is then
        // a no-op, while a real state change only rebinds the affected row.
        const std::string changedHash = lowerAscii(entry.infoHash);
        auto onChange = [this, alive = alive_, changedHash] {
            brls::sync([this, alive, changedHash] {
                if (alive->load())
                    syncEntryState(changedHash);
            });
        };
        // O12: remember which card opened the page. On the way back the
        // borealis focus stack may point at a recycled cell (live rebuilds
        // while the page is open reload the recycler with the focus away in
        // the detail activity, resetting the scroll), so the catalog re-seats
        // scroll + focus itself when the page closes.
        returnFocusHash_ = picked->infoHash;
        returnFocusShelf_ = -1;
        brls::View* focus = brls::Application::getCurrentFocus();
        if (auto* card = dynamic_cast<GameCard*>(focus)) {
            if (card->entryIndex() == row)
                returnFocusShelf_ = card->shelfRow();
        }
        auto onClose = [this, alive = alive_] {
            if (alive->load())
                onDetailClosed();
        };
        brls::Application::pushActivity(new GameDetailActivity(
            std::move(entry), std::move(lastFailure), manager_, metadata_,
            installed_, settings_,
            std::move(onFailure), std::move(onChange), std::move(onClose),
            favorites_, deploy_, false,
            section_ == CatalogSection::Ports,
            autorun_, portUninstall_, false, ultraNxIndex_,
            userCollections_, identity_));
    }

private:
    enum class SortMode { Latest, Popular, Alphabetical, Largest, Metacritic, RussianFirst };

    static std::string lowerAscii(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        return value;
    }

    static std::string upperAscii(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::toupper(c));
                       });
        return value;
    }

    EmptyStateView* ensureEmptyState() {
        if (emptyState_)
            return emptyState_;
        emptyState_ = new EmptyStateView();
        addView(emptyState_);
        return emptyState_;
    }

    // ZR on the grid: star/unstar whatever card the focus is on. Resolved the
    // same way rebuildEntries() resolves focus — the hero banner is a card too.
    void toggleFocusedFavorite() {
        if (!favorites_)
            return;
        brls::View* focus = brls::Application::getCurrentFocus();
        std::string hash;
        if (auto* card = dynamic_cast<GameCard*>(focus))
            hash = card->infoHash();
        if (hash.empty())
            return;

        const CatalogEntry* entry = nullptr;
        for (size_t i = 0; i < dataSource_->entryCount(); ++i) {
            const CatalogEntry* candidate =
                dataSource_->entryAt(static_cast<int>(i));
            if (candidate && candidate->infoHash == hash) {
                entry = candidate;
                break;
            }
        }
        if (!entry)
            return;
        const GameMetadata* meta =
            metadata_ ? metadata_->findByInfoHash(entry->infoHash) : nullptr;
        CatalogPresentation presentation =
            resolveCatalogPresentation(*entry, meta, catalogTextPreference(),
                                       brls::Application::getLocale());

        std::string error;
        favorites_->toggle(hash, presentation.title, error);
        if (!error.empty()) {
            brls::Application::notify(
                tr("pipensx/catalog/favorites_failed", error));
            return;
        }
        const std::string hashLower = lowerAscii(hash);
        favoriteHashes_.insert(hashLower);
        if (!favorites_->contains(hash))
            favoriteHashes_.erase(hashLower);
        if (favoritesOnly_)
            rebuildEntries(true);
        else if (publishedBrowse_)
            repaintRows(patchCatalogFavorite(
                *publishedBrowse_, hashLower,
                favoriteHashes_.count(hashLower) != 0));
    }

    struct BrowseJob {
        CatalogBrowseRequest request;
        bool preserveViewport = false;
        uint64_t installedGeneration = 0;
    };

    void rebuildEntries(bool preserveViewport = false) {
        updateHeader();
        BrowseJob job;
        job.preserveViewport = preserveViewport;
        const CatalogBrowseGenerationQueue::Ticket ticket =
            browseQueue_.request();
        job.request.generation = ticket.generation;
        browseGenerationSignal_->store(ticket.generation,
                                       std::memory_order_relaxed);
        job.request.catalog = catalog_->sharedEntries();
        job.request.metadata = metadata_ ? metadata_->sharedIndex() : nullptr;
        job.request.previous = publishedBrowse_;
        job.request.section = section_;
        job.request.sort = static_cast<CatalogSortMode>(sort_);
        job.request.sortReversed = sortReversed_;
        job.request.query = query_;
        job.request.collection = collection_;
        if (!userCollectionKey_.empty() && userCollections_) {
            ensureCollectionsLoadedLazy(userCollections_, userCollectionsLoaded_);
            auto ids = userCollections_->resolveTitleIds(userCollectionKey_);
            if (ids) {
                job.request.titleIdsFilterActive = true;
                job.request.titleIdsFilter.insert(ids->begin(), ids->end());
            } else {
                userCollectionKey_.clear();
                userCollectionTitle_.clear();
            }
            observedUserCollectionsGeneration_ = userCollections_->generation();
        } else {
            observedUserCollectionsGeneration_ =
                userCollections_ ? userCollections_->generation() : 0;
        }
        job.request.favoritesOnly = favoritesOnly_ && favorites_;
        job.request.fitsOnly = fitsOnly_;
        const bool settingsUltraNxEnabled =
            settings_ && settings_->get().ultraNxEnabled;
        const bool settingsUltraNxOnly =
            settings_ && settings_->get().catalogUltraNxOnly;
        observedUltraNxEnabled_ = settingsUltraNxEnabled;
        observedCatalogUltraNxOnly_ = settingsUltraNxOnly;
        if (settingsUltraNxEnabled && ultraNxIndex_ &&
            ultraNxIndex_->count() == 0 && section_ == CatalogSection::Games &&
            !ultraNxLoadInFlight_) {
            ultraNxLoadInFlight_ = true;
            auto alive = alive_;
            UltraNxIndexService* index = ultraNxIndex_;
            brls::async([this, alive, index] {
                std::string loadErr;
                const bool loaded = index->load(loadErr) && index->count() > 0;
                brls::sync([this, alive, loaded] {
                    if (!alive->load())
                        return;
                    ultraNxLoadInFlight_ = false;
                    if (loaded)
                        rebuildEntries(true);
                });
            });
        }
        const bool unxActive = settingsUltraNxEnabled &&
                               ultraNxIndex_ && ultraNxIndex_->count() > 0 &&
                               section_ == CatalogSection::Games;
        job.request.ultraNxOnly =
            (section_ == CatalogSection::Games && settingsUltraNxOnly) ||
            (unxActive && ultraNxOnly_);
        if (unxActive) {
            job.request.ultraNxTitleIds = ultraNxIndex_->titleIds();
            job.request.ultraNxBadge = settingsUltraNxOnly
                ? std::string() : tr("pipensx/ultranx/badge");
            observedUltraNxGeneration_ = ultraNxIndex_->generation();
        } else {
            observedUltraNxGeneration_ =
                ultraNxIndex_ ? ultraNxIndex_->generation() : 0;
        }
        job.request.playerFilter = playerFilter_;
        job.request.languageFilter = languageFilter_;
        job.request.genreFilters = genreFilters_;
        job.request.selectedHashes = selectedHashes_;
        job.request.freeBytes = storage_.freeBytes;
        job.request.freeSpaceAvailable = storage_.available;
        job.request.installedBadge = tr("pipensx/catalog/badge_installed");
        job.request.diffUpdateLabel = tr("pipensx/catalog/diff_update");
        job.request.diffTextLabel = tr("pipensx/catalog/diff_text");
        job.request.diffVoiceLabel = tr("pipensx/catalog/diff_voice");
        if (installed_) {
            job.installedGeneration = installed_->generation();
            job.request.installedTitleIds = installed_->titleIds();
        }
        favoriteHashes_.clear();
        if (favorites_) {
            for (const FavoriteEntry& favorite : favorites_->items())
                favoriteHashes_.insert(lowerAscii(favorite.infoHash));
            job.request.favoriteHashes = favoriteHashes_;
            observedFavoritesGeneration_ = favorites_->generation();
        }
        const auto tasks = manager_->snapshotUi();
        std::unordered_map<std::string, DownloadStatus> nextTaskStatuses;
        nextTaskStatuses.reserve(tasks.size());
        for (const DownloadTask& task : tasks) {
            const std::string hash = lowerAscii(task.id);
            nextTaskStatuses[hash] = task.status;
            job.request.taskBadges[hash] = badgeForStatus(task.status, task.mode);
            const auto before = taskStatuses_.find(hash);
            if (liveStateInitialized_ && installed_ &&
                task.status == DownloadStatus::Installed &&
                (before == taskStatuses_.end() ||
                 before->second != DownloadStatus::Installed))
                pendingInstalledHashes_.insert(hash);
        }
        taskStatuses_ = std::move(nextTaskStatuses);
        liveStateInitialized_ = true;
        if (!pendingInstalledHashes_.empty())
            refreshInstalledAsync();
        observedCatalog_ = job.request.catalog;
        observedMetadataGeneration_ =
            job.request.metadata ? job.request.metadata->generation : 0;
        deferredBrowse_.reset();
        if (!ticket.startNow) {
            pendingBrowse_ = std::make_unique<BrowseJob>(std::move(job));
            return;
        }
        startBrowseJob(std::move(job));
    }

    void startBrowseJob(BrowseJob job) {
        auto alive = alive_;
        auto generationSignal = browseGenerationSignal_;
        const uint64_t generation = job.request.generation;
        brls::async([this, alive, generationSignal, generation,
                     job = std::move(job)]() mutable {
            auto result = std::make_shared<CatalogBrowseResult>();
            const bool completed = buildCatalogBrowse(
                job.request, *result, [generationSignal, generation] {
                    return generationSignal->load(std::memory_order_relaxed) !=
                           generation;
                });
            brls::sync([this, alive, generation, completed,
                        preserveViewport = job.preserveViewport,
                        installedGen = job.installedGeneration,
                        result = std::move(result)]() mutable {
                if (!alive->load())
                    return;
                const bool startPending = browseQueue_.complete(generation);
                if (completed && browseQueue_.isCurrent(generation)) {
                    if (activityStackHasOverlay() && !viewOwnsFocus()) {
                        deferredBrowse_ = std::move(result);
                        deferredPreserveViewport_ = preserveViewport;
                        deferredInstalledGen_ = installedGen;
                    } else {
                        applyBrowseResult(std::move(result), preserveViewport,
                                          installedGen);
                    }
                }
                if (startPending && pendingBrowse_) {
                    BrowseJob next = std::move(*pendingBrowse_);
                    pendingBrowse_.reset();
                    startBrowseJob(std::move(next));
                }
            });
        });
    }

    bool viewOwnsFocus() const {
        for (brls::View* view = brls::Application::getCurrentFocus(); view;
             view = view->getParent()) {
            if (view == this)
                return true;
        }
        return false;
    }

    void applyBrowseResult(std::shared_ptr<CatalogBrowseResult> result,
                           bool preserveViewport,
                           uint64_t builtInstalledGeneration = 0) {
        if (!result || !browseQueue_.isCurrent(result->generation))
            return;
        brls::View* focus = brls::Application::getCurrentFocus();
        bool ownsFocus = false;
        bool focusInRecycler = false;
        for (brls::View* view = focus; view; view = view->getParent()) {
            focusInRecycler = focusInRecycler || view == recycler_;
            if (view == this) {
                ownsFocus = true;
                break;
            }
        }
        std::string focusHash;
        int focusShelf = -1;
        int focusEntryIndex = -1;
        if (focusInRecycler) {
            if (auto* card = dynamic_cast<GameCard*>(focus)) {
                focusHash = card->infoHash();
                focusShelf = card->shelfRow();
                focusEntryIndex = card->entryIndex();
            }
        }
        const float previousOffset = recycler_->getContentOffsetY();
        const bool structureChanged = result->structureChanged;
        const size_t count = result->count;
        const bool hasRegularEntries = result->hasRegularEntries;
        // A task/favorite can change while this full browse is being built.
        // Reconcile the finished presentation with the small live-state maps;
        // this is part of applying an already-full rebuild, never the timer's
        // per-task path.
        for (size_t row = 0; row < result->structureHashes.size(); ++row) {
            if (row < result->baseBadges.size() && row < result->badges.size())
                result->badges[row] = result->baseBadges[row];
            if (row < result->selectable.size())
                result->selectable[row] = 1;
            if (row < result->favorite.size())
                result->favorite[row] = favoriteHashes_.count(
                    result->structureHashes[row]) ? 1 : 0;
        }
        for (const auto& task : taskStatuses_)
            patchCatalogTaskBadge(*result, task.first, true,
                                  badgeForStatus(task.second));
        if (installed_ &&
            installed_->generation() != builtInstalledGeneration) {
            const auto installedIds = installed_->titleIds();
            const std::string installedBadge =
                tr("pipensx/catalog/badge_installed");
            for (const auto& rows : result->rowsByInfoHash)
                patchCatalogInstalledBadge(
                    *result, rows.first, installedIds, installedBadge);
        }
        selectedHashes_ = result->selectedHashes;
        std::vector<std::pair<std::string, std::string>> sortedGenres;
        sortedGenres.reserve(result->genres.size());
        for (const std::string& g : result->genres)
            sortedGenres.emplace_back(
                catalogFoldForSearch(ui::catalogGenreLabel(g)), g);
        std::sort(sortedGenres.begin(), sortedGenres.end(),
                  [](const auto& a, const auto& b) {
                      return a.first < b.first;
                  });
        genreSheetGenres_.clear();
        genreSheetGenres_.reserve(sortedGenres.size());
        for (auto& pair : sortedGenres)
            genreSheetGenres_.push_back(std::move(pair.second));
        publishedBrowse_ = result;
        dataSource_->setEntries(result, metadata_);
        const bool catalogEmpty = result->catalog->empty();
        const bool filteredEmpty = !catalogEmpty && filtersDirty();
        const bool empty = count == 0;
        // Cache is still loading (startup holds the refresh lease). Show
        // skeleton placeholder cards instead of an empty screen or error message.
        const bool waitingForCatalog =
            empty && catalogEmpty &&
            (refreshInFlight_ || catalogRefreshInFlight());
        dataSource_->setLoading(waitingForCatalog);
        dataSource_->setMessage(filteredEmpty
            ? tr("pipensx/catalog/filtered_empty_title")
            : tr("pipensx/catalog/empty_inline"));
        if (structureChanged) {
            recycler_->reloadData();
            if (!ownsFocus && !preserveViewport)
                recycler_->setContentOffsetY(0, false);
        } else {
            for (auto* cell : visibleCells<brls::RecyclerCell>(recycler_))
                dataSource_->repaintCell(cell);
        }
        if (empty && !waitingForCatalog) {
            if (filteredEmpty) {
                ensureEmptyState()->setContent(
                    tr("pipensx/catalog/filtered_empty_title"),
                    tr("pipensx/catalog/filtered_empty_body"),
                    tr("pipensx/catalog/filtered_empty_action"),
                    [this] { resetFilters(); });
            } else if (section_ == CatalogSection::Ports && openGames_ &&
                       hasRegularEntries) {
                ensureEmptyState()->setContent(
                    tr("pipensx/catalog/empty_ports_title"),
                    tr("pipensx/catalog/empty_ports_body"),
                    tr("pipensx/catalog/empty_ports_action"),
                    [this] { openGames_(); });
            } else {
                ensureEmptyState()->setContent(
                    tr("pipensx/catalog/empty_title"),
                    tr("pipensx/catalog/empty_body"),
                    tr("pipensx/catalog/empty_action"),
                    [this] { refreshCatalog(); });
            }
        }
        if (empty && !waitingForCatalog)
            ensureEmptyState()->setVisibility(brls::Visibility::VISIBLE);
        else if (emptyState_)
            emptyState_->setVisibility(brls::Visibility::GONE);
        recyclerHost_->setVisibility((empty && !waitingForCatalog)
                                         ? brls::Visibility::GONE
                                         : brls::Visibility::VISIBLE);
        if (focusInRecycler && structureChanged)
            restoreFocus(focusHash, focusShelf);
        if (preserveViewport && structureChanged) {
            float restoredOffset = previousOffset;
            if (focusEntryIndex >= 0 && !focusHash.empty()) {
                auto row = result->rowByInfoHash.find(lowerAscii(focusHash));
                if (row != result->rowByInfoHash.end()) {
                    const int oldRow = focusEntryIndex / grid::kColumns;
                    const int newRow = static_cast<int>(row->second) /
                                       grid::kColumns;
                    restoredOffset +=
                        static_cast<float>(newRow - oldRow) * grid::kRowHeight;
                }
            }
            recycler_->setContentOffsetY(restoredOffset, false);
        }

        if (applyingCatalog_ && result->catalog == catalog_->sharedEntries()) {
            applyingCatalog_ = false;
            setRefreshInFlight(refreshInFlight_);
        }
        countText_ = query_.empty()
            ? tr("pipensx/catalog/count_releases", withThousands(count))
            : tr("pipensx/catalog/count_matches", withThousands(count));
        updateHeader();
    }

    // Sync the O2 header with the current state: search field mirrors the
    // query, the active sort/filter chip is highlighted, counter shows the
    // visible entry count.
    void updateHeader() {
        // The magnifier lights up (primary style, white icon) while a query
        // is active; the Clear chip is the visible reminder + escape hatch.
        searchField_->setIconColor(query_.empty() ? theme::textPrimary()
                                                  : theme::onAccent());
        styleChip(searchField_, !query_.empty());
        const bool dirty = filtersDirty();
        if (!dirty && brls::Application::getCurrentFocus() == clearSearch_)
            brls::Application::giveFocus(searchField_);
        clearSearch_->setVisibility(
            dirty ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        const bool descending = naturalDescending(sort_) != sortReversed_;
        sortButton_->setText(sortLabel(sort_) + (descending ? " ↓" : " ↑"));
        styleChip(sortButton_, true);
        styleChip(filterFavorites_, favoritesOnly_);
        styleChip(filterFits_, fitsOnly_);
        filterPlayers_->setText(playerFilter_ == PlayerFilter::Any
            ? tr("pipensx/catalog/filter_players")
            : ui::playerFilterLabel(playerFilter_));
        styleChip(filterPlayers_, playerFilter_ != PlayerFilter::Any);
        filterGenres_->setText(genreFilterLabel());
        styleChip(filterGenres_, !genreFilters_.empty() || !collection_.empty() ||
                                     !userCollectionKey_.empty() ||
                                     languageFilter_ != LanguageFilter::Any);
        updateCollectionBanner();
        updateUltraNxChipVisibility();
        if (filterUltraNx_)
            styleChip(filterUltraNx_, ultraNxOnly_);
        count_->setText(countText_);
        updateFreshnessLabel();
    }

    // Header freshness badge, left of the release count. Bundled dumps do
    // not count: only a successful network refresh stamps
    // lastCatalogRefreshWallSec. Green = refreshed today, red = never / not
    // today, orange = in flight. The Kind decision lives in
    // resolveCatalogFreshness (unit-tested); this only renders it.
    void updateFreshnessLabel() {
        // Metadata-only fetches must not paint the catalogue as "updating":
        // artwork can be due every boot (monotonic stamp) while today's
        // catalogue should stay green and usable.
        const bool catalogRefreshing =
            applyingCatalog_ || fetchingCatalog_ ||
            (followedExternalRefresh_ &&
             (refreshInFlight_ || catalogRefreshInFlight()));
        freshnessBadge_->update(catalogRefreshing, false, settings_, catalog_);
    }

    static void styleChip(brls::Button* chip, bool active) {
        chip->setStyle(active ? &brls::BUTTONSTYLE_PRIMARY
                              : &brls::BUTTONSTYLE_DEFAULT);
    }

    brls::Button* makeChip(const std::string& text,
                           std::function<void()> onClick) {
        return catalogChip(text, std::move(onClick));
    }

    // Picking the sort that is already active flips its direction — a second
    // press on Size is how you ask for smallest-first. Moving to another sort
    // always starts from that sort's natural order rather than carrying the
    // flip across, which would silently re-order a list the user did not ask
    // to reverse.
    void setSort(SortMode mode) {
        if (sort_ == mode) {
            sortReversed_ = !sortReversed_;
        } else {
            sort_ = mode;
            sortReversed_ = false;
        }
        rebuildEntries();
    }

    std::string sortLabel(SortMode mode) const {
        switch (mode) {
            case SortMode::Popular: return tr("pipensx/catalog/sort_popular");
            case SortMode::Alphabetical: return tr("pipensx/catalog/sort_alpha");
            case SortMode::Metacritic: return tr("pipensx/catalog/sort_metacritic");
            case SortMode::Largest: return tr("pipensx/catalog/sort_size");
            case SortMode::RussianFirst: return tr("pipensx/catalog/sort_ru_first");
            case SortMode::Latest:
            default: return tr("pipensx/catalog/sort_latest");
        }
    }

    bool filtersDirty() const {
        return !query_.empty() || favoritesOnly_ || fitsOnly_ ||
               ultraNxOnly_ || playerFilter_ != PlayerFilter::Any ||
               languageFilter_ != LanguageFilter::Any ||
               !genreFilters_.empty() || !collection_.empty() ||
               !userCollectionKey_.empty();
    }

    void resetFilters() {
        query_.clear();
        favoritesOnly_ = false;
        fitsOnly_ = false;
        ultraNxOnly_ = false;
        playerFilter_ = PlayerFilter::Any;
        languageFilter_ = LanguageFilter::Any;
        genreFilters_.clear();
        collection_.clear();
        userCollectionKey_.clear();
        userCollectionTitle_.clear();
        rebuildEntries();
    }

    void updateUltraNxChipVisibility() {
        if (!filterUltraNx_)
            return;
        const bool show = section_ == CatalogSection::Games && settings_ &&
                          settings_->get().ultraNxEnabled &&
                          !settings_->get().catalogUltraNxOnly &&
                          ultraNxIndex_ && ultraNxIndex_->count() > 0;
        if (!show) {
            ultraNxOnly_ = false;
            if (viewContains(filterUltraNx_, brls::Application::getCurrentFocus()))
                brls::Application::giveFocus(filterGenres_ ? filterGenres_
                                                           : sortButton_);
        }
        filterUltraNx_->setVisibility(show ? brls::Visibility::VISIBLE
                                           : brls::Visibility::GONE);
    }

    void openSortSheet() {
        const std::vector<SortMode> modes = {
            SortMode::Latest, SortMode::Popular, SortMode::Alphabetical,
            SortMode::Largest, SortMode::Metacritic, SortMode::RussianFirst};
        std::vector<std::string> labels;
        int selected = 0;
        for (size_t i = 0; i < modes.size(); ++i) {
            labels.push_back(sortLabel(modes[i]));
            if (sort_ == modes[i])
                selected = static_cast<int>(i);
        }
        auto* dropdown = new brls::Dropdown(
            tr("pipensx/catalog/sort_title"), labels, [](int) {}, selected,
            [this, modes](int index) {
                if (index < 0 || index >= static_cast<int>(modes.size()))
                    return;
                setSort(modes[static_cast<size_t>(index)]);
            });
        brls::Application::pushActivity(new brls::Activity(dropdown));
    }

    void openFilterSheet() {
        const std::string langItem =
            languageFilter_ == LanguageFilter::Any
                ? tr("pipensx/catalog/filter_language")
                : tr("pipensx/catalog/filter_language") + ": " +
                      ui::languageFilterChipLabel(languageFilter_);
        std::vector<std::string> labels = {tr("pipensx/catalog/filter_genres"),
                                           tr("pipensx/catalog/collections_title"),
                                           langItem};
        auto* menu = new brls::Dropdown(tr("pipensx/catalog/filter_title"), labels,
            [](int) {}, 0, [this](int index) {
                if (index == 0) openGenreSheet();
                else if (index == 1) openCollectionSheet();
                else if (index == 2) openLanguageFilterMenu();
            });
        brls::Application::pushActivity(new brls::Activity(menu));
    }

    void openLanguageFilterMenu() {
        const std::vector<LanguageFilter> choices = {
            LanguageFilter::Any,
            LanguageFilter::RussianAny,
            LanguageFilter::RussianText,
            LanguageFilter::RussianVoice,
        };
        std::vector<std::string> labels;
        labels.reserve(choices.size());
        int selected = 0;
        for (size_t i = 0; i < choices.size(); ++i) {
            labels.push_back(ui::languageFilterLabel(choices[i]));
            if (choices[i] == languageFilter_)
                selected = static_cast<int>(i);
        }
        auto* dropdown = new brls::Dropdown(
            tr("pipensx/catalog/lang_title"), labels, [](int) {}, selected,
            [this, choices](int index) {
                if (index < 0 || index >= static_cast<int>(choices.size()))
                    return;
                setLanguageFilter(choices[static_cast<size_t>(index)]);
            });
        brls::Application::pushActivity(new brls::Activity(dropdown));
    }

    void setLanguageFilter(LanguageFilter filter) {
        if (languageFilter_ == filter)
            return;
        languageFilter_ = filter;
        rebuildEntries();
    }

    const std::vector<std::string>& availableCollections() {
        const uint64_t gen = catalog_ ? catalog_->generation() : 0;
        if (cachedCollectionsValid_ && cachedCollectionsGen_ == gen)
            return cachedAvailableCollections_;
        cachedAvailableCollections_.clear();
        cachedCollectionsGen_ = gen;
        cachedCollectionsValid_ = true;
        if (!catalog_)
            return cachedAvailableCollections_;
        const auto& allNames = catalogCollectionNames();
        if (allNames.empty())
            return cachedAvailableCollections_;
        std::unordered_set<std::string> remaining(allNames.begin(),
                                                  allNames.end());
        std::unordered_set<std::string> found;
        found.reserve(allNames.size());
        for (const auto& entry : catalog_->entries()) {
            for (const auto& col : entry.collections) {
                if (remaining.erase(col) > 0)
                    found.insert(col);
            }
            if (remaining.empty())
                break;
        }
        cachedAvailableCollections_.reserve(found.size());
        for (const auto& name : allNames) {
            if (found.count(name) != 0)
                cachedAvailableCollections_.push_back(name);
        }
        return cachedAvailableCollections_;
    }

    CollectionUiContext buildCollectionUiContext() const {
        CollectionUiContext ctx;
        ctx.manager = manager_;
        ctx.catalog = catalog_;
        ctx.metadata = metadata_;
        ctx.installed = installed_;
        ctx.settings = settings_;
        ctx.favorites = favorites_;
        ctx.deploy = deploy_;
        ctx.autorun = autorun_;
        ctx.portUninstall = portUninstall_;
        ctx.ultraNxIndex = ultraNxIndex_;
        ctx.identity = identity_;
        ctx.userCollections = userCollections_;
        return ctx;
    }

    void openCollectionDetailActivity(bool isCommunity, const std::string& id) {
        if (!userCollections_)
            return;
        auto alive = alive_;
        brls::Application::pushActivity(new CollectionDetailActivity(
            buildCollectionUiContext(), isCommunity, id, [this, alive] {
                if (!alive->load())
                    return;
                updateCollectionBanner();
                rebuildEntries();
            }));
    }

    void openCollectionsManager() {
        if (!userCollections_)
            return;
        auto alive = alive_;
        brls::Application::pushActivity(new CollectionsManagerActivity(
            identity_, userCollections_, favorites_, catalog_, settings_,
            [this, alive](const std::string& key, const std::string& title) {
                if (!alive->load())
                    return;
                applyUserCollectionFilter(key, title);
            }));
    }

    void applyUserCollectionFilter(const std::string& key,
                                   const std::string& title = {}) {
        collection_.clear();
        userCollectionKey_ = key;
        userCollectionTitle_ = title;
        rebuildEntries();
    }

    void clearUserCollectionFilter() {
        if (collectionBanner_ &&
            viewContains(collectionBanner_, brls::Application::getCurrentFocus())) {
            brls::Application::giveFocus(searchField_ ? static_cast<brls::View*>(searchField_)
                                                      : static_cast<brls::View*>(sortButton_));
        }
        userCollectionKey_.clear();
        userCollectionTitle_.clear();
        rebuildEntries();
    }

    void updateCollectionBanner() {
        if (!collectionBanner_ || !collectionBannerLabel_)
            return;
        if (userCollectionKey_.empty() || !userCollections_) {
            if (viewContains(collectionBanner_, brls::Application::getCurrentFocus())) {
                brls::Application::giveFocus(searchField_ ? static_cast<brls::View*>(searchField_)
                                                          : static_cast<brls::View*>(sortButton_));
            }
            setVisibilityIfChanged(collectionBanner_, brls::Visibility::GONE);
            return;
        }
        const std::string rawId = stripCollectionKeyPrefix(userCollectionKey_);
        std::string text;
        if (isCommunityCollectionKey(userCollectionKey_)) {
            if (auto col = userCollections_->findCommunity(rawId)) {
                userCollectionTitle_ = col->title;
                const bool liked = userCollections_->isLiked(col->id);
                text = col->title + " — " + col->author +
                       " · ♥ " + std::to_string(col->likes) +
                       (liked ? " ★" : "") +
                       " (" + std::to_string(col->titleIds.size()) + ")";
            } else {
                text = userCollectionTitle_.empty() ? rawId : userCollectionTitle_;
            }
        } else {
            if (auto col = userCollections_->findLocal(rawId)) {
                userCollectionTitle_ = col->title;
                text = std::string("★ ") + col->title +
                       " (" + std::to_string(col->titleIds.size()) + ")";
                if (col->published)
                    text += " · " + tr("pipensx/collections/badge_published");
            } else {
                text = userCollectionTitle_.empty() ? rawId : userCollectionTitle_;
            }
        }
        setTextIfChanged(collectionBannerLabel_, text);
        setVisibilityIfChanged(collectionBanner_, brls::Visibility::VISIBLE);
    }

    void openActiveCollectionActions() {
        if (!userCollections_ || userCollectionKey_.empty())
            return;
        const std::string rawId = stripCollectionKeyPrefix(userCollectionKey_);
        const bool isComm = isCommunityCollectionKey(userCollectionKey_);
        if (isComm) {
            auto colOpt = userCollections_->findCommunity(rawId);
            if (!colOpt)
                return;
            const CommunityCollection col = *colOpt;
            const bool liked = userCollections_->isLiked(col.id);
            std::vector<std::string> labels = {
                tr("pipensx/collections/action_open_detail"),
                tr(liked ? "pipensx/collections/action_unlike"
                         : "pipensx/collections/action_like"),
                tr("pipensx/collections/action_save_local"),
                tr("pipensx/collections/action_share_qr"),
                tr("pipensx/collections/manage_action"),
            };
            auto* menu = new brls::Dropdown(
                col.title + " — " + col.author, labels, [](int) {}, 0,
                [this, alive = alive_, col, liked](int index) {
                    if (!alive->load() || !userCollections_)
                        return;
                    if (index == 0) {
                        openCollectionDetailActivity(true, col.id);
                    } else if (index == 1) {
                        if (collectionBannerBusy_)
                            return;
                        collectionBannerBusy_ = true;
                        const std::string proxy = settings_ ? settings_->get().proxyUrl : std::string();
                        UserCollectionsService* cols = userCollections_;
                        const std::string id = col.id;
                        const bool nextLike = !liked;
                        brls::async([this, alive, cols, id, nextLike, proxy] {
                            std::string err;
                            const bool ok = cols->setCommunityLike(id, nextLike, proxy, err);
                            brls::sync([this, alive, ok, nextLike, err] {
                                if (!alive->load())
                                    return;
                                collectionBannerBusy_ = false;
                                brls::Application::notify(
                                    ok ? tr(nextLike ? "pipensx/collections/liked"
                                                     : "pipensx/collections/unliked")
                                       : tr("pipensx/collections/action_failed",
                                            formatCollectionError(err)));
                                updateCollectionBanner();
                            });
                        });
                    } else if (index == 2) {
                        std::string err;
                        auto created = userCollections_->copyCommunityToLocal(col.id, err);
                        brls::Application::notify(
                            created ? tr("pipensx/collections/saved_local", created->title)
                                    : tr("pipensx/collections/action_failed",
                                         formatCollectionError(err)));
                    } else if (index == 3) {
                        showCollectionQrDialog(
                            col.title, userCollections_->buildShareUrl(col.id),
                            tr("pipensx/collections/share_hint_remote", col.id));
                    } else if (index == 4) {
                        openCollectionsManager();
                    }
                });
            brls::Application::pushActivity(new brls::Activity(menu));
            return;
        }

        auto colOpt = userCollections_->findLocal(rawId);
        if (!colOpt)
            return;
        const UserCollection col = *colOpt;
        std::vector<std::string> labels = {
            tr("pipensx/collections/action_open_detail"),
            tr(col.published ? "pipensx/collections/action_update_remote"
                             : "pipensx/collections/action_publish"),
            tr("pipensx/collections/action_share_qr"),
            tr("pipensx/collections/manage_action"),
        };
        auto* menu = new brls::Dropdown(
            col.title, labels, [](int) {}, 0,
            [this, alive = alive_, col](int index) {
                if (!alive->load() || !userCollections_)
                    return;
                if (index == 0) {
                    openCollectionDetailActivity(false, col.id);
                } else if (index == 1) {
                    if (collectionBannerBusy_)
                        return;
                    collectionBannerBusy_ = true;
                    const std::string proxy = settings_ ? settings_->get().proxyUrl : std::string();
                    UserCollectionsService* cols = userCollections_;
                    const std::string id = col.id;
                    brls::async([this, alive, cols, id, proxy] {
                        std::string err;
                        const bool ok = cols->publishCollection(id, proxy, err);
                        brls::sync([this, alive, ok, err] {
                            if (!alive->load())
                                return;
                            collectionBannerBusy_ = false;
                            brls::Application::notify(
                                ok ? tr("pipensx/collections/published_ok")
                                   : tr("pipensx/collections/action_failed",
                                        formatCollectionError(err)));
                            updateCollectionBanner();
                        });
                    });
                } else if (index == 2) {
                    showCollectionQrDialog(
                        col.title, userCollections_->buildShareUrl(col.id),
                        tr(col.published ? "pipensx/collections/share_hint_remote"
                                         : "pipensx/collections/share_hint_local",
                           col.id));
                } else if (index == 3) {
                    openCollectionsManager();
                }
            });
        brls::Application::pushActivity(new brls::Activity(menu));
    }

    void openCollectionSheet() {
        ensureCollectionsLoadedLazy(userCollections_, userCollectionsLoaded_);

        std::vector<std::string> names = {""};
        std::vector<std::string> labels = {tr("pipensx/catalog/collections_all")};
        int selected = 0;

        if (userCollections_) {
            names.push_back("__manage__");
            labels.push_back(tr("pipensx/collections/manage_action"));

            for (const auto& col : userCollections_->listLocal()) {
                const std::string key = collectionFilterKeyUser(col.id);
                if (userCollectionKey_ == key)
                    selected = static_cast<int>(names.size());
                names.push_back(key);
                labels.push_back(
                    std::string("★ ") + col.title +
                    " (" + std::to_string(col.titleIds.size()) + ")");
            }

            for (const auto& col : userCollections_->listCommunity()) {
                const std::string key = collectionFilterKeyCommunity(col.id);
                if (userCollectionKey_ == key)
                    selected = static_cast<int>(names.size());
                names.push_back(key);
                labels.push_back(
                    std::string("♥ ") + std::to_string(col.likes) +
                    " · " + col.title + " — " + col.author);
            }
        }

        for (const auto& name : availableCollections()) {
            if (userCollectionKey_.empty() && names.size() > 0 && name == collection_)
                selected = static_cast<int>(names.size());
            names.push_back(name);
            const std::string key = "pipensx/catalog/collection_" + name;
            labels.push_back(tr(key.c_str()));
        }
        if (names.size() == 1) {
            brls::Application::notify(tr("pipensx/catalog/collections_empty"));
            return;
        }
        auto* menu = new brls::Dropdown(tr("pipensx/catalog/collections_title"), labels,
            [](int) {}, selected, [this, alive = alive_, names](int index) {
                if (!alive->load() || index < 0 ||
                    static_cast<size_t>(index) >= names.size())
                    return;
                const std::string& choice = names[static_cast<size_t>(index)];
                if (choice == "__manage__") {
                    openCollectionsManager();
                } else if (isUserCollectionKey(choice) ||
                           isCommunityCollectionKey(choice)) {
                    applyUserCollectionFilter(choice);
                } else {
                    userCollectionKey_.clear();
                    userCollectionTitle_.clear();
                    collection_ = choice;
                    rebuildEntries();
                }
            });
        brls::Application::pushActivity(new brls::Activity(menu));
    }

    std::string genreFilterLabel() const {
        const bool hasCol = !collection_.empty() || !userCollectionKey_.empty();
        const int activeKinds =
            (!genreFilters_.empty() ? 1 : 0) + (hasCol ? 1 : 0) +
            (languageFilter_ != LanguageFilter::Any ? 1 : 0);
        if (activeKinds == 0)
            return tr("pipensx/catalog/filter_title");
        if (activeKinds > 1)
            return tr("pipensx/catalog/filter_title") + " · " +
                   std::to_string(activeKinds);
        if (languageFilter_ != LanguageFilter::Any)
            return ui::languageFilterChipLabel(languageFilter_);
        if (hasCol) return tr("pipensx/catalog/collections_title");
        if (genreFilters_.size() == 1)
            return ui::catalogGenreLabel(*genreFilters_.begin());
        return tr("pipensx/catalog/filter_genres") + " · " +
               std::to_string(genreFilters_.size());
    }

    // Virtualized genre rows: the catalog holds ~2k distinct genre combos
    // and instantiating a cell per genre overflows the 128KB deko3d command
    // buffer mid-frame (atmosphere User Break in renderFlush). RadioCell is
    // display-only (no self-toggle, no event subscriptions), so recycled
    // cells are safe to rebind; A-presses arrive via didSelectRowAt.
    class GenreSheetDataSource : public brls::RecyclerDataSource {
    public:
        explicit GenreSheetDataSource(CatalogView* owner) : owner_(owner) {}

        int numberOfRows(brls::RecyclerFrame*, int) override {
            return static_cast<int>(owner_->genreSheetGenres_.size()) + 1;
        }

        brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                       brls::IndexPath index) override {
            auto* cell = static_cast<brls::RadioCell*>(
                recycler->dequeueReusableCell("GenreRow"));
            bindRow(cell, index.row);
            return cell;
        }

        void didSelectRowAt(brls::RecyclerFrame*,
                            brls::IndexPath index) override {
            owner_->toggleGenreRow(index.row);
        }

        void repaintCell(brls::RecyclerCell* cell) {
            if (!cell)
                return;
            bindRow(static_cast<brls::RadioCell*>(cell),
                    cell->getIndexPath().row);
        }

    private:
        void bindRow(brls::RadioCell* cell, int row) {
            if (row <= 0) {
                cell->title->setText(tr("pipensx/catalog/genres_all"));
                cell->setSelected(owner_->genreFilters_.empty());
                return;
            }
            const size_t i = static_cast<size_t>(row) - 1;
            if (i >= owner_->genreSheetGenres_.size())
                return;
            const std::string& name = owner_->genreSheetGenres_[i];
            cell->title->setText(ui::catalogGenreLabel(name));
            cell->setSelected(owner_->genreFilters_.count(name) != 0);
        }

        CatalogView* owner_;
    };

    void toggleGenreRow(int row) {
        if (!genreSheet_)
            return;
        if (row <= 0) {
            genreFilters_.clear();
        } else {
            const size_t i = static_cast<size_t>(row) - 1;
            if (i >= genreSheetGenres_.size())
                return;
            const std::string name = genreSheetGenres_[i];
            if (genreFilters_.count(name))
                genreFilters_.erase(name);
            else
                genreFilters_.insert(name);
        }
        rebuildEntries();
        syncGenreSheet();
    }

    // In-place rebind: reloadData() would recycle the focused row out from
    // under the d-pad, so only the visible checkmarks are repainted.
    void syncGenreSheet() {
        if (!genreRecycler_ || !genreDataSource_)
            return;
        for (auto* cell : visibleCells<brls::RadioCell>(genreRecycler_))
            genreDataSource_->repaintCell(cell);
    }

    void closeGenreSheet() {
        if (!genreSheet_)
            return;
        removeView(genreSheet_);
        genreSheet_ = nullptr;
        genreRecycler_ = nullptr;
        // Owned by the recycler (setDataSource(..., true)): removeView freed
        // both, so deleting here would be a double free.
        genreDataSource_ = nullptr;
        genreSheetGenres_.clear();
        if (filterGenres_)
            brls::Application::giveFocus(filterGenres_);
    }

    void openGenreSheet() {
        if (genreSheet_)
            return;
        if (publishedBrowse_) {
            genreSheetGenres_ = publishedBrowse_->genres;
            std::sort(genreSheetGenres_.begin(), genreSheetGenres_.end(),
                      [](const std::string& a, const std::string& b) {
                          return catalogFoldForSearch(ui::catalogGenreLabel(a)) <
                                 catalogFoldForSearch(ui::catalogGenreLabel(b));
                      });
        }
        genreSheet_ = new brls::Box();
        genreSheet_->setPositionType(brls::PositionType::ABSOLUTE);
        genreSheet_->setPositionTop(0);
        genreSheet_->setPositionLeft(0);
        genreSheet_->setWidthPercentage(100);
        genreSheet_->setHeightPercentage(100);
        genreSheet_->setAlignItems(brls::AlignItems::CENTER);
        genreSheet_->setJustifyContent(brls::JustifyContent::CENTER);
        genreSheet_->registerAction(tr("pipensx/common/close"), brls::BUTTON_B,
            [this](brls::View*) {
                closeGenreSheet();
                return true;
            });

        auto* backdrop = new brls::Box();
        backdrop->setPositionType(brls::PositionType::ABSOLUTE);
        backdrop->setPositionTop(0);
        backdrop->setPositionLeft(0);
        backdrop->setWidthPercentage(100);
        backdrop->setHeightPercentage(100);
        backdrop->setBackgroundColor(theme::overlay());
        backdrop->setFocusable(false);
        backdrop->addGestureRecognizer(new brls::TapGestureRecognizer(
            [this](brls::TapGestureStatus status, brls::Sound*) {
                if (status.state == brls::GestureState::END)
                    closeGenreSheet();
            }));
        genreSheet_->addView(backdrop);

        auto* panel = new brls::Box(brls::Axis::COLUMN);
        panel->setWidth(680);
        panel->setHeight(560);
        panel->setBackgroundColor(theme::panel());
        panel->setCornerRadius(theme::kRadiusLarge);
        panel->setPadding(16, 16, 16, 16);
        auto* title = new brls::Label();
        title->setText(tr("pipensx/catalog/genres_title"));
        title->setFontSize(theme::kFontBody);
        title->setMarginBottom(12);
        panel->addView(title);
        auto* recycler = new SmoothRecyclerFrame();
        recycler->setGrow(1);
        recycler->estimatedRowHeight =
            brls::Application::getStyle()["brls/dropdown/listItemHeight"];
        recycler->registerCell("GenreRow",
                               [] { return new brls::RadioCell(); });
        genreDataSource_ = new GenreSheetDataSource(this);
        // Explicit single ownership: the recycler deletes the source on
        // teardown (this matches CatalogDataSource above).
        recycler->setDataSource(genreDataSource_, true);
        panel->addView(recycler);
        genreRecycler_ = recycler;
        genreSheet_->addView(panel);
        addView(genreSheet_);
        genreRecycler_->reloadData();
        genreRecycler_->selectRowAt(brls::IndexPath(0, 0), false);
        brls::Application::giveFocus(genreRecycler_);
    }

    bool playerFilterUsable() const {
        return section_ == CatalogSection::Games && metadata_ &&
               metadata_->hasPlayerData();
    }

    // Which way each sort runs when it has not been flipped: newest, most
    // seeded and largest first, but A before Z.
    static bool naturalDescending(SortMode mode) {
        return mode != SortMode::Alphabetical;
    }

    // Reverse the sorted vector instead of flipping four comparators, so the
    // sort branches stay the single description of what each sort means. Ties
    // reverse along with everything else, which is what "reversed" should look
    // like anyway.
    template <typename T>
    void applySortDirection(std::vector<T>& order) const {
        if (sortReversed_)
            std::reverse(order.begin(), order.end());
    }

    // The menu lists Any plus every mode the loaded index actually has data
    // for, so it grows on its own as metadata releases add modes — no new app
    // build needed. Local co-op is also offered when the index only carries
    // titledb player counts (the fallback in catalogEntryMatchesPlayerFilter).
    std::vector<PlayerFilter> playerFilterChoices() const {
        std::vector<PlayerFilter> choices = {PlayerFilter::Any};
        if (!metadata_)
            return choices;
        const uint8_t available = metadata_->availablePlayerModes();
        for (const ui::PlayerModeOption& option : ui::playerModeOptions()) {
            const bool byCount = option.filter == PlayerFilter::LocalCoop &&
                metadata_->hasPlayerData();
            if ((available & option.bit) || byCount)
                choices.push_back(option.filter);
        }
        return choices;
    }

    void updatePlayerChipVisibility() {
        if (!filterPlayers_)
            return;
        const bool usable = section_ == CatalogSection::Games && metadata_ &&
                            metadata_->hasPlayerData();
        if (!usable &&
            viewContains(filterPlayers_, brls::Application::getCurrentFocus())) {
            brls::Application::giveFocus(filterGenres_ ? filterGenres_
                                                       : sortButton_);
        }
        filterPlayers_->setVisibility(usable ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
        if (!usable && playerFilter_ != PlayerFilter::Any) {
            playerFilter_ = PlayerFilter::Any;
            rebuildEntries();
        }
    }

    void openPlayerFilterMenu() {
        const std::vector<PlayerFilter> choices = playerFilterChoices();
        std::vector<std::string> labels;
        labels.reserve(choices.size());
        int selected = 0;
        for (size_t i = 0; i < choices.size(); ++i) {
            labels.push_back(ui::playerFilterLabel(choices[i]));
            if (choices[i] == playerFilter_)
                selected = static_cast<int>(i);
        }
        // Apply on dismiss, not select: didSelectRowAt fires while the
        // dropdown is still on the activity stack, and rebuildEntries()
        // refuses to recycle cells under an overlay (focusStack UAF).
        auto* dropdown = new brls::Dropdown(
            tr("pipensx/catalog/players_title"), labels, [](int) {}, selected,
            [this, choices](int index) {
                if (index < 0 || index >= static_cast<int>(choices.size()))
                    return;
                setPlayerFilter(choices[static_cast<size_t>(index)]);
            });
        brls::Application::pushActivity(new brls::Activity(dropdown));
    }

    void setPlayerFilter(PlayerFilter filter) {
        if (playerFilter_ == filter)
            return;
        playerFilter_ = filter;
        rebuildEntries();
    }

    // Re-focus the card that was focused before reloadData recycled all
    // cells: same shelf if the focus lived on a shelf, otherwise the grid
    // card with the same info-hash (or the closest fallback). selectRowAt()
    // scrolls the row in and marks it as the content box's last-focused
    // child, so giving focus to the recycler lands on the row's
    // getDefaultFocus(), which honors focusColumn_.
    void restoreFocus(const std::string& hash, int) {
        if (dataSource_->entryCount() == 0) {
            brls::Application::giveFocus(ensureEmptyState());
            return;
        }
        int index = 0;
        if (publishedBrowse_) {
            auto row = publishedBrowse_->rowByInfoHash.find(lowerAscii(hash));
            if (row != publishedBrowse_->rowByInfoHash.end())
                index = static_cast<int>(row->second);
        }
        *focusColumn_ = dataSource_->columnForEntry(index);
        recycler_->selectRowAt(
            brls::IndexPath(0, dataSource_->rowForEntry(index)), false);
        brls::Application::giveFocus(recycler_);
    }

    // O12: the game page closed (B). Re-seat scroll + focus on the card that
    // opened it — even if live rebuilds recycled the cells or reset the
    // scroll while the page was on top. Deferred to the frame after the pop
    // (GameDetailActivity destructor -> brls::sync), so this runs after
    // popActivity() handed the focus to whatever the focus stack still held.
    void onDetailClosed() {
        if (returnFocusHash_.empty())
            return;
        const std::string hash = returnFocusHash_;
        const int shelfRow = returnFocusShelf_;
        returnFocusHash_.clear();
        returnFocusShelf_ = -1;

        // If popActivity() already restored focus onto the opening card on a
        // live recycler cell, keep the user's existing scroll position intact.
        brls::View* current = brls::Application::getCurrentFocus();
        if (auto* card = dynamic_cast<GameCard*>(current)) {
            if (lowerAscii(card->infoHash()) == lowerAscii(hash)) {
                for (auto* cell : visibleCells<brls::RecyclerCell>(recycler_)) {
                    if (auto* rowCell = dynamic_cast<GridRowCell*>(cell)) {
                        for (auto* child : rowCell->getChildren()) {
                            if (child == card)
                                return;
                        }
                    }
                }
            }
        }

        restoreFocus(hash, shelfRow);
    }

    // This view remains usable while refreshing, except that Y becomes Stop
    // for the request it owns. A view merely observing another owner's global
    // refresh keeps its normal Search action.
    void registerRefreshAction(bool updateHints = false) {
        const bool canCancel = static_cast<bool>(refreshCancellation_);
        registerAction(canCancel ? tr("pipensx/common/stop")
                                 : tr("pipensx/common/search"),
                       brls::BUTTON_Y, [this](brls::View*) {
            if (refreshCancellation_) {
                refreshCancellation_->store(true, std::memory_order_relaxed);
                freshnessBadge_->setStage(tr("pipensx/homebrew/cancelling"));
            } else {
                openSearchKeyboard();
            }
            return true;
        }, /*hidden=*/false);
        if (updateHints)
            brls::Application::getGlobalHintsUpdateEvent()->fire();
    }

    void setRefreshInFlight(bool inFlight) {
        refreshInFlight_ = inFlight;
        freshnessBadge_->setBusy(
            applyingCatalog_ || (inFlight && (fetchingCatalog_ || followedExternalRefresh_)));
        updateFreshnessLabel();
    }

    void repaintRows(const std::vector<size_t>& rows) {
        if (rows.empty())
            return;
        std::unordered_set<int> recyclerRows;
        recyclerRows.reserve(rows.size());
        for (size_t row : rows)
            recyclerRows.insert(dataSource_->rowForEntry(
                static_cast<int>(row)));
        for (auto* cell : visibleCells<brls::RecyclerCell>(recycler_)) {
            if (recyclerRows.count(cell->getIndexPath().row) != 0)
                dataSource_->repaintCell(cell);
        }
    }

    void patchTaskState(const std::string& hash,
                        const std::optional<DownloadStatus>& status) {
        const std::string normalized = lowerAscii(hash);
        if (status)
            taskStatuses_[normalized] = *status;
        else
            taskStatuses_.erase(normalized);
        if (!publishedBrowse_)
            return;
        const std::string badge = status ? badgeForStatus(*status)
                                         : std::string();
        repaintRows(patchCatalogTaskBadge(
            *publishedBrowse_, normalized, status.has_value(), badge));
        if (status)
            selectedHashes_.erase(normalized);
    }

    void patchFavoriteState(const std::string& hash, bool favorite) {
        const std::string normalized = lowerAscii(hash);
        if (favorite)
            favoriteHashes_.insert(normalized);
        else
            favoriteHashes_.erase(normalized);
        if (favoritesOnly_) {
            rebuildEntries(true);
            return;
        }
        if (publishedBrowse_)
            repaintRows(patchCatalogFavorite(
                *publishedBrowse_, normalized, favorite));
    }

    // Detail callbacks are deliberately allowed to be redundant. Closing a
    // page always calls this, but no UI work is scheduled unless the task or
    // favorite for that exact hash really changed.
    void syncEntryState(const std::string& hash) {
        const std::string normalized = lowerAscii(hash);
        const auto task = manager_->snapshotUi(normalized);
        const auto oldTask = taskStatuses_.find(normalized);
        if (task) {
            if (oldTask == taskStatuses_.end() ||
                oldTask->second != task->status)
                patchTaskState(normalized, task->status);
        } else if (oldTask != taskStatuses_.end()) {
            patchTaskState(normalized, std::nullopt);
        }
        if (favorites_) {
            const bool favorite = favorites_->contains(normalized);
            if ((favoriteHashes_.count(normalized) != 0) != favorite)
                patchFavoriteState(normalized, favorite);
        }
    }

    void syncFavoriteChanges() {
        if (!favorites_ ||
            favorites_->generation() == observedFavoritesGeneration_)
            return;
        observedFavoritesGeneration_ = favorites_->generation();
        std::unordered_set<std::string> next;
        for (const FavoriteEntry& favorite : favorites_->items())
            next.insert(lowerAscii(favorite.infoHash));
        if (next == favoriteHashes_)
            return;
        if (favoritesOnly_) {
            favoriteHashes_ = std::move(next);
            rebuildEntries(true);
            return;
        }
        std::vector<std::pair<std::string, bool>> changes;
        changes.reserve(next.size() + favoriteHashes_.size());
        for (const std::string& hash : favoriteHashes_)
            if (next.count(hash) == 0)
                changes.emplace_back(hash, false);
        for (const std::string& hash : next)
            if (favoriteHashes_.count(hash) == 0)
                changes.emplace_back(hash, true);
        for (const auto& change : changes)
            patchFavoriteState(change.first, change.second);
    }

    void refreshLiveState() {
        if (fitsOnly_)
            scheduleStorageRefresh();
        if (deferredBrowse_ && !activityStackHasOverlay()) {
            auto ready = std::move(deferredBrowse_);
            const bool preserve = deferredPreserveViewport_;
            const uint64_t instGen = deferredInstalledGen_;
            deferredPreserveViewport_ = false;
            applyBrowseResult(std::move(ready), preserve, instGen);
        }
        const bool inFlight = catalogRefreshInFlight();
        if (inFlight && !refreshInFlight_)
            setRefreshInFlight(true);
        else if (!inFlight && refreshInFlight_) {
            setRefreshInFlight(false);
            if (followedExternalRefresh_) {
                followedExternalRefresh_ = false;
                refreshCatalogIfDue();
            }
        }
        if (catalog_ && catalog_->sharedEntries() != observedCatalog_) {
            rebuildEntries(true);
            return;
        }
        if (metadata_ &&
            metadata_->generation() != observedMetadataGeneration_) {
            rebuildEntries(true);
            return;
        }
        if (syncSettingsAndUltraNx())
            return;
        if (userCollections_ && !userCollectionKey_.empty() &&
            userCollections_->generation() != observedUserCollectionsGeneration_) {
            rebuildEntries(true);
            return;
        }
        syncFavoriteChanges();
        syncPendingDebridChanges();
        const auto tasks = manager_->snapshotUi();
        std::unordered_map<std::string, DownloadStatus> nextTasks;
        nextTasks.reserve(tasks.size());
        std::unordered_set<std::string> installedTransitions;
        for (const DownloadTask& task : tasks) {
            const std::string hash = lowerAscii(task.id);
            nextTasks[hash] = task.status;
            const auto before = taskStatuses_.find(hash);
            if (task.status == DownloadStatus::Installed &&
                (before == taskStatuses_.end() ||
                 before->second != DownloadStatus::Installed))
                installedTransitions.insert(hash);
        }
        std::vector<std::string> removed;
        removed.reserve(taskStatuses_.size());
        for (const auto& previous : taskStatuses_)
            if (nextTasks.count(previous.first) == 0)
                removed.push_back(previous.first);
        for (const std::string& hash : removed)
            patchTaskState(hash, std::nullopt);
        for (const auto& task : nextTasks) {
            const auto before = taskStatuses_.find(task.first);
            if (before == taskStatuses_.end() || before->second != task.second)
                patchTaskState(task.first, task.second);
        }
        if (!installedTransitions.empty() && installed_) {
            pendingInstalledHashes_.insert(installedTransitions.begin(),
                                           installedTransitions.end());
            refreshInstalledAsync();
        }
    }

    void scheduleStorageRefresh() {
        if (!fitsOnly_)
            return;
        const uint64_t now = now_ms();
        if (storageRefreshInFlight_ ||
            (lastStorageRefreshMs_ &&
             now - lastStorageRefreshMs_ < kStorageRefreshIntervalMs))
            return;
        storageRefreshInFlight_ = true;
        lastStorageRefreshMs_ = now;
        auto alive = alive_;
        const std::string root = manager_->rootPath();
        brls::async([this, alive, root] {
            const uint64_t startedUs =
                telemetry_enabled() ? now_us() : 0;
            const StorageSpaceSnapshot storage =
                pipensx::queryStorageSpace(root);
            if (startedUs) {
                telemetry_log(
                    "ui", "catalog", "event=storage duration_us=%llu",
                    static_cast<unsigned long long>(now_us() - startedUs));
            }
            brls::sync([this, alive, storage] {
                if (!alive->load())
                    return;
                storageRefreshInFlight_ = false;
                const bool filterInputChanged =
                    storage_.available != storage.available ||
                    storage_.freeBytes != storage.freeBytes;
                storage_ = storage;
                if (fitsOnly_ && filterInputChanged)
                    rebuildEntries();
            });
        });
    }

    void refreshInstalledAsync() {
        if (installedRefreshInFlight_)
            return;
        installedRefreshInFlight_ = true;
        std::unordered_set<std::string> hashes;
        hashes.swap(pendingInstalledHashes_);
        auto alive = alive_;
        InstalledTitleService* installed = installed_;
        brls::async([this, alive, installed, hashes = std::move(hashes)] {
            std::string error;
            bool ok = installed->refresh(error);
            const auto installedIds = ok ? installed->titleIds()
                                         : std::unordered_set<std::string>();
            brls::sync([this, alive, ok, error, hashes,
                        installedIds = std::move(installedIds)] {
                if (!alive->load())
                    return;
                installedRefreshInFlight_ = false;
                if (!ok)
                    diagnostic_error("installed", "auto_refresh", "error=%s",
                                     error.c_str());
                if (ok && publishedBrowse_) {
                    for (const std::string& hash : hashes)
                        repaintRows(patchCatalogInstalledBadge(
                            *publishedBrowse_, hash, installedIds,
                            tr("pipensx/catalog/badge_installed")));
                }
                if (!pendingInstalledHashes_.empty())
                    refreshInstalledAsync();
            });
        });
    }

    static std::string withThousands(size_t value) {
        std::string digits = std::to_string(value);
        int insertAt = static_cast<int>(digits.size()) - 3;
        while (insertAt > 0) {
            digits.insert(static_cast<size_t>(insertAt), ",");
            insertAt -= 3;
        }
        return digits;
    }

    static std::string badgeForStatus(
        DownloadStatus status,
        TransferMode mode = TransferMode::StreamInstall) {
        switch (status) {
            case DownloadStatus::Queued:
                return tr("pipensx/detail/status_queued");
            case DownloadStatus::Fetching:
                return tr("pipensx/downloads/status_fetching");
            case DownloadStatus::Checking:
            case DownloadStatus::Downloading:
            case DownloadStatus::Verifying:
                return tr("pipensx/downloads/status_downloading");
            case DownloadStatus::Paused:
                return tr("pipensx/downloads/status_paused");
            case DownloadStatus::Installing:
            case DownloadStatus::Committing:
                return tr("pipensx/downloads/status_installing");
            case DownloadStatus::Completed:
                if (mode == TransferMode::DownloadOnly ||
                    mode == TransferMode::PortInstall)
                    return tr("pipensx/detail/status_saved_to_sd");
                return tr("pipensx/downloads/status_completed");
            case DownloadStatus::Installed:
                return tr("pipensx/downloads/status_installed");
            case DownloadStatus::Error:
                return tr("pipensx/downloads/status_error");
            case DownloadStatus::Removing:
                return tr("pipensx/downloads/status_removing");
        }
        return "";
    }

    void refreshCatalog() {
        refreshSources(true, false, true);
    }

    void refreshCatalogIfDue() {
        // Bundled dumps do not count. Auto-refresh when this console has never
        // pulled the catalogue, or the last pull was not today. A cached
        // snapshot from today still skips the fetch if the wall stamp is missing.
        const bool catalogEmpty = !catalog_ || catalog_->entries().empty();
        const uint64_t wallSec =
            settings_ ? settings_->get().lastCatalogRefreshWallSec : 0;
        const int64_t snapshot = catalog_ ? catalog_->snapshotEpochSec() : 0;
        const bool cached = catalog_ && catalog_->snapshotFromCache() &&
                            !catalogEmpty;
        const bool catalogDue = catalogEmpty || catalogAutoRefreshDue(
            wallSec, snapshot, cached,
            wallSec != 0 && isLocalToday(static_cast<int64_t>(wallSec)),
            snapshot > 0 && isLocalToday(snapshot));
        refreshSources(catalogDue, false, false);
    }

    void notifyRefreshResult(bool fetchCatalog, bool fetchMetadata,
                             bool catalogOk, bool metadataOk,
                             const std::string& catalogError,
                             const std::string& metadataError) {
        const std::string catalogMsg = formatCatalogRefreshError(catalogError);
        const std::string metadataMsg =
            formatCatalogRefreshError(metadataError);
        if (fetchCatalog && fetchMetadata) {
            if (catalogOk && metadataOk) {
                brls::Application::notify(
                    tr("pipensx/catalog/updated_both",
                       catalog_->entries().size()));
            } else if (catalogOk) {
                brls::Application::notify(
                    tr("pipensx/catalog/updated_catalog_artwork_failed",
                       metadataMsg));
            } else if (metadataOk) {
                brls::Application::notify(
                    tr("pipensx/catalog/updated_artwork_catalog_failed",
                       catalogMsg));
            } else {
                brls::Application::notify(
                    tr("pipensx/catalog/updated_both_failed", catalogMsg,
                       metadataMsg));
            }
        } else if (fetchCatalog) {
            brls::Application::notify(catalogOk
                ? tr("pipensx/catalog/updated_catalog",
                     catalog_->entries().size())
                : catalogMsg);
        } else if (fetchMetadata) {
            brls::Application::notify(metadataOk
                ? tr("pipensx/catalog/updated_artwork", metadata_->size())
                : metadataMsg);
        }
    }

    void refreshSources(bool fetchCatalog, bool fetchMetadata, bool notify) {
        fetchMetadata = fetchMetadata && metadata_;
        if (!fetchCatalog && !fetchMetadata)
            return;
        if (refreshInFlight_)
            return;
        if (!tryBeginCatalogRefresh()) {
            // Another tab/settings already owns the fetch. Follow it so the
            // badge stays orange instead of flipping to red "never/stale".
            followedExternalRefresh_ = true;
            setRefreshInFlight(true);
            return;
        }
        refreshCancellation_ = std::make_shared<std::atomic<bool>>(false);
        registerRefreshAction(true);
        fetchingCatalog_ = fetchCatalog;
        setRefreshInFlight(true);
        if (fetchCatalog)
            freshnessBadge_->setStage(tr("pipensx/catalog/freshness_updating"));
        const std::string updating = fetchCatalog && fetchMetadata
            ? tr("pipensx/catalog/updating_both")
            : fetchCatalog ? tr("pipensx/catalog/updating_catalog")
                           : tr("pipensx/catalog/updating_artwork");
        if (notify)
            brls::Application::notify(updating);
        auto alive = alive_;
        CatalogService* catalog = catalog_;
        GameMetadataService* metadata = metadata_;
        const std::string catalogSourceUrl =
            effectiveCatalogSourceUrl(settings_->get().catalogSourceUrl,
                                      settings_->get().language,
                                      brls::Application::getLocale());
        AppSettings* settings = settings_;
        auto cancelled = refreshCancellation_;
        uint64_t startedMs = now_ms();
        brls::async([this, alive, catalog, metadata, settings, startedMs,
                     fetchCatalog, fetchMetadata, notify, catalogSourceUrl,
                     cancelled] {
            auto batch = std::make_shared<CatalogRefreshBatch>();
            std::thread metadataFetch;
            if (fetchMetadata) {
                metadataFetch = std::thread([&] {
                    batch->metadataOk = metadata->fetchLatest(
                        batch->metadata, batch->metadataError,
                        cancelled.get());
                });
            }
            if (fetchCatalog) {
                auto lastProgressPct = std::make_shared<int>(-1);
                auto lastProgressMs = std::make_shared<uint64_t>(0);
                auto progressCb = [this, alive, cancelled, lastProgressPct,
                                   lastProgressMs](float p) {
                    const int pct =
                        std::clamp(static_cast<int>(p * 100.0f), 0, 100);
                    const uint64_t now = now_ms();
                    const bool finished = p >= 1.0f;
                    if (!finished && pct == *lastProgressPct)
                        return;
                    if (!finished && *lastProgressMs != 0 &&
                        now - *lastProgressMs < 100)
                        return;
                    *lastProgressPct = pct;
                    *lastProgressMs = now;
                    brls::sync([this, alive, cancelled, p] {
                        if (!alive->load() || refreshCancellation_ != cancelled ||
                            cancelled->load(std::memory_order_relaxed))
                            return;
                        freshnessBadge_->setStage(tr(p >= 1.0f
                            ? "pipensx/catalog/refresh_preparing"
                            : "pipensx/catalog/refresh_downloading"), p);
                    });
                };
                batch->catalogOk = catalog->fetchLatest(
                    batch->catalog, batch->catalogError, catalogSourceUrl,
                    cancelled.get(), progressCb);
            }
            if (metadataFetch.joinable()) {
                if (fetchCatalog) {
                    brls::sync([this, alive, cancelled] {
                        if (alive->load() && refreshCancellation_ == cancelled &&
                            !cancelled->load(std::memory_order_relaxed))
                            freshnessBadge_->setStage(tr("pipensx/catalog/updating_artwork"));
                    });
                }
                metadataFetch.join();
            }
            if (fetchCatalog) {
                telemetry_log("catalog", "-",
                              "event=refresh ok=%d duration_ms=%llu entries=%zu",
                              batch->catalogOk ? 1 : 0,
                              (unsigned long long)(now_ms() - startedMs),
                              batch->catalog.entries.size());
            }
            if (fetchMetadata) {
                telemetry_log("metadata", "-",
                              "event=refresh ok=%d duration_ms=%llu entries=%zu",
                              batch->metadataOk ? 1 : 0,
                              (unsigned long long)(now_ms() - startedMs),
                              batch->metadata.preparedIndex
                                  ? batch->metadata.preparedIndex->items.size()
                                  : batch->metadata.items.size());
            }
            brls::sync([this, alive, batch, fetchCatalog,
                        fetchMetadata, notify, catalogSourceUrl, catalog,
                        metadata, settings, cancelled]() mutable {
                batch->cancelled =
                    cancelled->load(std::memory_order_relaxed);
                const bool wasCancelled = batch->cancelled;
                const bool catalogOk = batch->catalogOk;
                const bool metadataOk = batch->metadataOk;
                const std::string catalogError = batch->catalogError;
                const std::string metadataError = batch->metadataError;
                CatalogRefreshAdoption adoption;
                if (metadata) {
                    adoption = adoptCatalogRefresh(
                        *catalog, *metadata, std::move(*batch), catalogSourceUrl);
                } else if (catalogOk && !wasCancelled) {
                    adoption.retiredCatalog = catalog->adopt(
                        std::move(batch->catalog), catalogSourceUrl);
                }
                // Keep ownership through the rest of this UI turn (where
                // views exchange their shared snapshots), then destroy the
                // displaced indexes, entries and raw buffers on a worker.
                auto retired = std::make_shared<CatalogRefreshAdoption>(
                    std::move(adoption));
                brls::sync([retired, batch] {
                    brls::async([retired, batch] {});
                });
                std::string stampError;
                if (!wasCancelled && !recordCatalogRefreshSuccess(
                        settings, fetchCatalog && catalogOk,
                        fetchMetadata && metadataOk, stampError) &&
                    !stampError.empty()) {
                    diagnostic_error("settings", "refresh_time", "error=%s",
                                     stampError.c_str());
                }
                endCatalogRefresh();
                if (!alive->load())
                    return;
                if (refreshCancellation_ == cancelled) {
                    refreshCancellation_.reset();
                    registerRefreshAction(true);
                }
                fetchingCatalog_ = false;
                if (fetchCatalog && catalogOk && !wasCancelled) {
                    applyingCatalog_ = true;
                    freshnessBadge_->setStage(tr("pipensx/catalog/refresh_applying"));
                }
                setRefreshInFlight(false);
                if (wasCancelled)
                    return;
                if (fetchCatalog && !catalogOk) {
                    diagnostic_error("catalog", "refresh", "error=%s",
                                     catalogError.c_str());
                }
                if (fetchMetadata && !metadataOk) {
                    diagnostic_error("metadata", "refresh", "error=%s",
                                     metadataError.c_str());
                }
                // A metadata release can be the first one to carry player
                // data, so the chip appears (or its menu grows) right here,
                // without a new app build.
                if (metadataOk)
                    updatePlayerChipVisibility();
                if (catalogOk || metadataOk)
                    rebuildEntries(true);
                else
                    updateFreshnessLabel();
                observedSettingsGeneration_ =
                    settings_ ? settings_->generation() : 0;
                if (fetchCatalog && catalogOk)
                    updateFreshnessLabel();
                if (metadataOk && onSourcesRefreshed_)
                    onSourcesRefreshed_();
                if (notify)
                    notifyRefreshResult(fetchCatalog, fetchMetadata, catalogOk,
                                        metadataOk, catalogError,
                                        metadataError);
            });
        });
    }

    bool isAutorunRuntimeInstalled() const {
        if (autorun_)
            return autorun_->isInstalled();
        return isAutorunInstalled("sdmc:");
    }

    void updateAutorunBanner(bool recheck = false) {
        if (!autorunBanner_)
            return;
        if (section_ == CatalogSection::AutoRun &&
            (recheck || !autorunRuntimeChecked_)) {
            autorunRuntimeInstalled_ = isAutorunRuntimeInstalled();
            autorunRuntimeChecked_ = true;
        }
        if (section_ == CatalogSection::AutoRun &&
            (runtimeInstallInFlight_->load() || !autorunRuntimeInstalled_)) {
            setVisibilityIfChanged(autorunBanner_, brls::Visibility::VISIBLE);
        } else {
            if (autorunInstallButton_ &&
                brls::Application::getCurrentFocus() == autorunInstallButton_) {
                brls::Application::giveFocus(searchField_);
            }
            setVisibilityIfChanged(autorunBanner_, brls::Visibility::GONE);
        }
    }

    void startRuntimeInstallation() {
        if (runtimeInstallInFlight_->exchange(true))
            return;
        updateAutorunBanner(false);
        if (autorunInstallButton_) {
            autorunInstallButton_->setState(brls::ButtonState::DISABLED);
            autorunInstallButton_->setAlpha(1.0f);
            autorunInstallButton_->setProgress(0.0f);
            autorunInstallButton_->setText(tr("pipensx/autorun/runtime_checking"));
            autorunBannerLabel_->setText(tr("pipensx/autorun/runtime_checking"));
        }
        auto alive = alive_;
        auto inFlight = runtimeInstallInFlight_;
        AutorunService* autorun = autorun_;
        brls::async([this, alive, inFlight, autorun]() {
            struct ProgressThrottle {
                bool hasLast = false;
                bool lastExtracting = false;
                uint64_t lastSyncMs = 0;
                std::string lastText;
            };
            auto throttle = std::make_shared<ProgressThrottle>();
            auto progress = [this, alive, throttle](bool extracting, uint64_t current, uint64_t total) {
                const uint64_t now = now_ms();
                const bool phaseChanged =
                    !throttle->hasLast || throttle->lastExtracting != extracting;
                const bool finished = total > 0 && current >= total;
                if (!phaseChanged && !finished &&
                    (now - throttle->lastSyncMs < 100))
                    return;
                const float fill = total ? std::min(1.0f, float(current) / total) : 0.0f;
                const auto text = extracting
                    ? tr("pipensx/autorun/runtime_extracting", current / (1024 * 1024))
                    : (total ? tr("pipensx/autorun/runtime_downloading", int(fill * 100))
                             : tr("pipensx/autorun/runtime_downloading_bytes", current / (1024 * 1024)));
                if (!phaseChanged && text == throttle->lastText)
                    return;
                throttle->hasLast = true;
                throttle->lastExtracting = extracting;
                throttle->lastSyncMs = now;
                throttle->lastText = text;
                brls::sync([this, alive, fill, text] {
                    if (!alive->load()) return;
                    setTextIfChanged(autorunInstallButton_, text);
                    autorunInstallButton_->setProgress(fill);
                    setTextIfChanged(autorunBannerLabel_, text);
                });
            };
            std::string error;
            bool ok = false;
            if (autorun) {
                AutorunUpdateCheck check = autorun->checkForUpdates();
                if (check.ok && !check.release.archiveUrl.empty()) {
                    ok = autorun->downloadAndInstallRuntime(check.release, error, false,
                        [progress](uint64_t current, uint64_t total) { progress(true, current, total); },
                        [progress](uint64_t current, uint64_t total) { progress(false, current, total); });
                } else if (!check.error.empty()) {
                    error = check.error;
                } else {
                    error = "AutoRun runtime download is unavailable.";
                }
            } else {
                error = "AutoRun service is unavailable.";
            }
            brls::sync([this, alive, inFlight, ok, error]() {
                inFlight->store(false);
                if (!alive->load())
                    return;
                if (autorunInstallButton_) {
                    autorunInstallButton_->setState(brls::ButtonState::ENABLED);
                    autorunInstallButton_->setAlpha(1.0f);
                    autorunInstallButton_->setProgress(-1.0f);
                    autorunInstallButton_->setText(tr("pipensx/autorun/install_runtime"));
                }
                autorunBannerLabel_->setText(ok
                    ? tr("pipensx/autorun/runtime_installed")
                    : tr("pipensx/autorun/runtime_install_failed", error));
                updateAutorunBanner(true);
                if (ok) {
                    brls::Application::notify(tr("pipensx/autorun/runtime_installed"));
                } else {
                    brls::Application::notify(
                        tr("pipensx/autorun/runtime_install_failed", error));
                }
            });
        });
    }

    DownloadManager* manager_;
    CatalogService* catalog_;
    GameMetadataService* metadata_;
    InstalledTitleService* installed_;
    AppSettings* settings_;
    FavoritesService* favorites_;
    SwitchDeployService* deploy_;
    AutorunService* autorun_ = nullptr;
    PortUninstallService* portUninstall_ = nullptr;
    UltraNxIndexService* ultraNxIndex_ = nullptr;
    IdentityService* identity_ = nullptr;
    UserCollectionsService* userCollections_ = nullptr;
    std::function<void()> openDownloads_;
    std::function<void()> openGames_;
    std::function<void()> onSourcesRefreshed_;
    CatalogSection section_ = CatalogSection::Games;
    brls::RecyclerFrame* recycler_;
    brls::Box* recyclerHost_ = nullptr;
    CatalogDataSource* dataSource_;
    brls::Box* header_ = nullptr;
    CatalogFreshnessBadge* freshnessBadge_ = nullptr;
    SearchIconButton* searchField_ = nullptr;
    brls::Box* autorunBanner_ = nullptr;
    brls::Label* autorunBannerLabel_ = nullptr;
    InstallButton* autorunInstallButton_ = nullptr;
    brls::Box* collectionBanner_ = nullptr;
    brls::Label* collectionBannerLabel_ = nullptr;
    brls::Button* collectionActionBtn_ = nullptr;
    brls::Button* collectionClearBtn_ = nullptr;
    std::shared_ptr<std::atomic<bool>> runtimeInstallInFlight_ =
        std::make_shared<std::atomic<bool>>(false);
    brls::Button* clearSearch_ = nullptr;
    brls::Button* sortButton_ = nullptr;
    brls::Button* filterFavorites_ = nullptr;
    brls::Button* filterFits_ = nullptr;
    brls::Button* filterPlayers_ = nullptr;
    brls::Button* filterGenres_ = nullptr;
    brls::Button* filterUltraNx_ = nullptr;
    brls::Label* count_ = nullptr;
    brls::Box* genreSheet_ = nullptr;
    brls::RecyclerFrame* genreRecycler_ = nullptr;
    GenreSheetDataSource* genreDataSource_ = nullptr;
    std::vector<std::string> genreSheetGenres_;
    EmptyStateView* emptyState_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
    // Non-null only while this view owns the global refresh lease. The token
    // outlives the view in the worker capture and gates fetch, parse and adopt.
    std::shared_ptr<std::atomic<bool>> refreshCancellation_;
    std::shared_ptr<int> focusColumn_ = std::make_shared<int>(0);
    // O12: where to put the focus back when the game page closes.
    std::string returnFocusHash_;
    int returnFocusShelf_ = -1;
    std::unordered_map<std::string, std::string> catalogFailures_;
    std::unordered_set<std::string> selectedHashes_;
    std::string query_;
    std::string countText_;
    std::string collection_;
    std::string userCollectionKey_;
    std::string userCollectionTitle_;
    bool userCollectionsLoaded_ = false;
    bool collectionBannerBusy_ = false;
    uint64_t observedUserCollectionsGeneration_ = 0;
    SortMode sort_ = SortMode::Popular;
    // Flips the active sort's natural direction (see naturalDescending).
    // Session-only, like the view filters: a relaunch comes back to the
    // catalog's own idea of order.
    bool sortReversed_ = false;
    // This state gates only refreshSources(); the published catalogue snapshot
    // remains fully interactive while its replacement is fetched.
    bool refreshInFlight_ = false;
    bool followedExternalRefresh_ = false;
    bool fetchingCatalog_ = false;
    bool applyingCatalog_ = false;
    CatalogBrowseGenerationQueue browseQueue_;
    std::shared_ptr<std::atomic<uint64_t>> browseGenerationSignal_ =
        std::make_shared<std::atomic<uint64_t>>(0);
    std::unique_ptr<BrowseJob> pendingBrowse_;
    std::shared_ptr<CatalogBrowseResult> deferredBrowse_;
    bool deferredPreserveViewport_ = false;
    uint64_t deferredInstalledGen_ = 0;
    std::shared_ptr<CatalogBrowseResult> publishedBrowse_;
    // Session-only view filters: deliberately not persisted, so a relaunch
    // always comes back to the full catalog.
    bool favoritesOnly_ = false;
    bool fitsOnly_ = false;
    bool ultraNxOnly_ = false;
    uint64_t observedUltraNxGeneration_ = 0;
    PlayerFilter playerFilter_ = PlayerFilter::Any;
    LanguageFilter languageFilter_ = LanguageFilter::Any;
    std::unordered_set<std::string> genreFilters_;
    uint64_t cachedCollectionsGen_ = 0;
    bool cachedCollectionsValid_ = false;
    std::vector<std::string> cachedAvailableCollections_;
    void syncPendingDebridChanges() {
        if (!manager_ || !dataSource_ || !recycler_)
            return;
        const uint64_t gen = manager_->pendingDebrid().generation();
        if (gen == observedPendingDebridGeneration_)
            return;
        observedPendingDebridGeneration_ = gen;
        for (auto* cell : visibleCells<brls::RecyclerCell>(recycler_))
            dataSource_->repaintCell(cell);
    }

    bool syncSettingsAndUltraNx() {
        bool needRebuild = false;
        bool needRepaint = false;
        if (ultraNxIndex_ &&
            ultraNxIndex_->generation() != observedUltraNxGeneration_) {
            needRebuild = true;
            needRepaint = true;
        }
        if (settings_ &&
            settings_->generation() != observedSettingsGeneration_) {
            observedSettingsGeneration_ = settings_->generation();
            const AppSettingsData vals = settings_->get();
            if (vals.ultraNxEnabled != observedUltraNxEnabled_ ||
                vals.catalogUltraNxOnly != observedCatalogUltraNxOnly_) {
                observedUltraNxEnabled_ = vals.ultraNxEnabled;
                observedCatalogUltraNxOnly_ = vals.catalogUltraNxOnly;
                needRebuild = true;
            }
            needRepaint = true;
        }
        if (needRepaint) {
            updateHeader();
            if (dataSource_ && recycler_) {
                for (auto* cell : visibleCells<brls::RecyclerCell>(recycler_))
                    dataSource_->repaintCell(cell);
            }
        }
        if (needRebuild) {
            rebuildEntries(true);
            return true;
        }
        return false;
    }

    brls::RepeatingTimer timer_;
    uint64_t observedSettingsGeneration_ = 0;
    bool observedUltraNxEnabled_ = false;
    bool observedCatalogUltraNxOnly_ = false;
    bool ultraNxLoadInFlight_ = false;
    uint64_t observedPendingDebridGeneration_ = 0;
    std::shared_ptr<const std::vector<CatalogEntry>> observedCatalog_;
    uint64_t observedMetadataGeneration_ = 0;
    uint64_t observedFavoritesGeneration_ = 0;
    std::unordered_map<std::string, DownloadStatus> taskStatuses_;
    std::unordered_set<std::string> favoriteHashes_;
    std::unordered_set<std::string> pendingInstalledHashes_;
    bool installedRefreshInFlight_ = false;
    bool liveStateInitialized_ = false;
    static constexpr uint64_t kStorageRefreshIntervalMs = 2000;
    StorageSpaceSnapshot storage_;
    uint64_t lastStorageRefreshMs_ = 0;
    bool storageRefreshInFlight_ = false;
    bool autorunRuntimeChecked_ = false;
    bool autorunRuntimeInstalled_ = false;
    brls::Button* randomButton_ = nullptr;
    std::optional<size_t> lastRandomRow_;
};

}  // namespace pipensx::ui
