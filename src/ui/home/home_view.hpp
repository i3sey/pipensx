#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/catalog_presentation.hpp"
#include "app/catalog_service.hpp"
#include "app/download_manager.hpp"
#include "app/favorites_service.hpp"
#include "app/game_metadata_service.hpp"
#include "app/installed_title_service.hpp"
#include "app/switch_deploy.hpp"
#include "ui/catalog/catalog_helpers.hpp"
#include "ui/common/async_image.hpp"
#include "ui/common/message_cells.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/detail/game_detail.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

inline std::string homeBlurb(const std::string& value) {
    constexpr size_t kMax = 420;
    if (value.size() <= kMax)
        return value;
    size_t cut = value.rfind(' ', kMax);
    if (cut == std::string::npos || cut < kMax / 2)
        cut = kMax;
    while (cut > 0 &&
           (static_cast<unsigned char>(value[cut]) & 0xC0) == 0x80)
        --cut;
    return value.substr(0, cut) + "...";
}

class HomeBanner : public brls::Box {
public:
    using Activate = std::function<void()>;

    HomeBanner() : brls::Box(brls::Axis::ROW) {
        setFocusable(true);
        setGrow(1.0f);
        setCornerRadius(theme::kRadiusLarge);
        setClipsToBounds(true);
        setBackgroundColor(theme::surface());

        art_ = new brls::Box();
        art_->setGrow(1.65f);
        art_->setMinWidth(0);
        art_->setClipsToBounds(true);
        art_->setAlignItems(brls::AlignItems::CENTER);
        art_->setJustifyContent(brls::JustifyContent::CENTER);
        placeholder_ = new brls::Label();
        placeholder_->setFontSize(theme::kFontTitle);
        placeholder_->setTextColor(theme::textSecondary());
        art_->addView(placeholder_);
        image_ = new AsyncRgbaImage();
        image_->setPositionType(brls::PositionType::ABSOLUTE);
        image_->setPositionTop(0);
        image_->setPositionLeft(0);
        image_->setWidthPercentage(100);
        image_->setHeightPercentage(100);
        image_->setScalingType(brls::ImageScalingType::FILL);
        art_->addView(image_);
        addView(art_);

        auto* copy = new brls::Box(brls::Axis::COLUMN);
        copy->setWidth(400);
        copy->setShrink(0.0f);
        copy->setBackgroundColor(theme::panel());
        copy->setPadding(3 * theme::kSpacingUnit, 3 * theme::kSpacingUnit,
                         3 * theme::kSpacingUnit, 3 * theme::kSpacingUnit);
        kicker_ = new brls::Label();
        kicker_->setFontSize(theme::kFontCaption);
        kicker_->setTextColor(theme::accent());
        title_ = new brls::Label();
        title_->setSingleLine(true);
        title_->setAutoAnimate(false);
        title_->setFontSize(theme::kFontHeading);
        title_->setMarginTop(6);
        meta_ = new brls::Label();
        meta_->setSingleLine(true);
        meta_->setAutoAnimate(false);
        meta_->setFontSize(theme::kFontCaption);
        meta_->setTextColor(theme::textSecondary());
        meta_->setMarginTop(6);
        description_ = new brls::Label();
        description_->setFontSize(theme::kFontSmall);
        description_->setTextColor(theme::textSecondary());
        description_->setMarginTop(12);
        description_->setGrow(1.0f);
        copy->addView(kicker_);
        copy->addView(title_);
        copy->addView(meta_);
        copy->addView(description_);
        addView(copy);

        registerAction("", brls::BUTTON_A,
                       [this](brls::View*) {
                           if (onActivate_)
                               onActivate_();
                           return true;
                       },
                       /*hidden=*/true);
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
    }

    void setSlot(const CatalogEntry& entry, const GameMetadata* meta,
                 const std::string& kicker, GameMetadataService* service,
                 Activate onActivate) {
        infoHash_ = entry.infoHash;
        onActivate_ = std::move(onActivate);
        CatalogPresentation presentation =
            resolveCatalogPresentation(entry, meta, catalogTextPreference(),
                                       brls::Application::getLocale());
        setTextIfChanged(kicker_, kicker);
        setTextIfChanged(title_, presentation.title);
        std::string metaLine = presentation.genre;
        if (entry.size) {
            if (!metaLine.empty())
                metaLine += " · ";
            metaLine += formatBytes(entry.size);
        }
        setTextIfChanged(meta_, metaLine);
        setTextIfChanged(description_, homeBlurb(presentation.description));
        setTextIfChanged(placeholder_, placeholderLetter(presentation.title));
        const std::string url = catalogFeaturedImageUrl(entry, meta);
        setArtworkUrl(image_, service, url, currentUrl_, imageState_,
                      GameMetadataService::kImageDimFull,
                      GameMetadataService::ImagePriority::Current);
    }

    void setLoadingPlaceholder(const std::string& kicker,
                               const std::string& titleText,
                               const std::string& metaText,
                               const std::string& bodyText) {
        infoHash_.clear();
        onActivate_ = nullptr;
        currentUrl_.clear();
        ++imageState_->generation;
        imageState_->pending = false;
        image_->resetArtwork();
        setTextIfChanged(kicker_, kicker);
        setTextIfChanged(title_, titleText);
        setTextIfChanged(meta_, metaText);
        setTextIfChanged(description_, bodyText);
        setTextIfChanged(placeholder_, "···");
    }

    void releaseArtwork() {
        currentUrl_.clear();
        ++imageState_->generation;
        imageState_->pending = false;
        if (image_)
            image_->resetArtwork();
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        title_->setAnimated(true);
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        title_->setAnimated(false);
    }

    const std::string& infoHash() const { return infoHash_; }

private:
    brls::Box* art_ = nullptr;
    brls::Label* placeholder_ = nullptr;
    AsyncRgbaImage* image_ = nullptr;
    brls::Label* kicker_ = nullptr;
    brls::Label* title_ = nullptr;
    brls::Label* meta_ = nullptr;
    brls::Label* description_ = nullptr;
    std::string currentUrl_;
    std::shared_ptr<ImageRequestState> imageState_ =
        std::make_shared<ImageRequestState>();
    std::string infoHash_;
    Activate onActivate_;
};

class HomeView : public brls::Box {
public:
    HomeView(DownloadManager* manager, CatalogService* catalog,
             GameMetadataService* metadata, InstalledTitleService* installed,
             AppSettings* settings, FavoritesService* favorites,
             SwitchDeployService* deploy, std::function<void()> openSearch)
        : brls::Box(brls::Axis::COLUMN), manager_(manager), catalog_(catalog),
          metadata_(metadata), installed_(installed), settings_(settings),
          favorites_(favorites), deploy_(deploy),
          openSearch_(std::move(openSearch)) {
        setGrow(1);
        setPadding(10, 20, 8, 20);

        hero_ = new HomeBanner();
        hero_->registerAction("", brls::BUTTON_LEFT,
                              [this](brls::View*) {
                                  bumpHero(-1);
                                  return true;
                              },
                              /*hidden=*/true, /*allowRepeating=*/true);
        hero_->registerAction("", brls::BUTTON_RIGHT,
                              [this](brls::View*) {
                                  bumpHero(1);
                                  return true;
                              },
                              /*hidden=*/true, /*allowRepeating=*/true);
        addView(hero_);

        dots_ = new brls::Box(brls::Axis::ROW);
        dots_->setFocusable(false);
        dots_->setHeight(18);
        dots_->setShrink(0.0f);
        dots_->setAlignItems(brls::AlignItems::CENTER);
        dots_->setJustifyContent(brls::JustifyContent::CENTER);
        dots_->setMarginTop(6);
        addView(dots_);

        registerAction(tr("pipensx/common/search"), brls::BUTTON_Y,
                       [this](brls::View*) {
                           if (openSearch_)
                               openSearch_();
                           return true;
                       });
        if (favorites_) {
            registerAction(tr("pipensx/catalog/action_favorite"),
                           brls::BUTTON_RT, [this](brls::View*) {
                toggleFocusedFavorite();
                return true;
            });
        }

        rebuild();
        timer_.setCallback([this] { onTick(); });
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        visible_ = true;
        rebuild();
        if (autoplay_)
            timer_.start(kHeroMs);
    }

    void willDisappear(bool resetState) override {
        visible_ = false;
        timer_.stop();
        if (hero_)
            hero_->releaseArtwork();
        brls::Box::willDisappear(resetState);
    }

    void freezeHero() {
        autoplay_ = false;
        timer_.stop();
    }

    ~HomeView() override {
        alive_->store(false);
        timer_.stop();
    }

    // Initial catalogue loading is asynchronous. Publish its first prepared
    // snapshot immediately instead of waiting for the carousel timer.
    void refreshData() { rebuild(); }

private:
    static constexpr int kHeroMs = 5000;
    static constexpr size_t kMaxSlots = 6;

    struct Slot {
        CatalogEntry entry;
        enum class Kicker { Popular, New, Ports, AutoRun } kicker;
    };

    std::string kickerText(Slot::Kicker kicker) const {
        switch (kicker) {
        case Slot::Kicker::Popular:
            return tr("pipensx/catalog/shelf_popular");
        case Slot::Kicker::New:
            return tr("pipensx/catalog/shelf_new");
        case Slot::Kicker::Ports:
            return tr("pipensx/nav/ports");
        case Slot::Kicker::AutoRun:
            return tr("pipensx/nav/autorun");
        }
        return {};
    }

    void rebuild() {
        const uint64_t catalogGeneration =
            catalog_ ? catalog_->generation() : 0;
        const uint64_t metadataGeneration =
            metadata_ ? metadata_->generation() : 0;
        if (selectionCached_ &&
            catalogGeneration == selectionCatalogGeneration_ &&
            metadataGeneration == selectionMetadataGeneration_) {
            presentSelection();
            return;
        }

        if (!catalog_) {
            slots_.clear();
            rebuildInFlight_ = false;
            selectionCached_ = true;
            selectionCatalogGeneration_ = catalogGeneration;
            selectionMetadataGeneration_ = metadataGeneration;
            presentSelection();
            return;
        }

        if (rebuildInFlight_ &&
            catalogGeneration == inFlightCatalogGeneration_ &&
            metadataGeneration == inFlightMetadataGeneration_) {
            return;
        }

        const uint64_t seq = ++rebuildSeq_;
        rebuildInFlight_ = true;
        inFlightCatalogGeneration_ = catalogGeneration;
        inFlightMetadataGeneration_ = metadataGeneration;
        if (slots_.empty())
            presentSelection();

        auto alive = alive_;
        auto snapshot = catalog_->sharedEntries();
        auto metaIndex = metadata_ ? metadata_->sharedIndex() : nullptr;
        brls::async([this, alive, seq, catalogGeneration, metadataGeneration,
                     snapshot = std::move(snapshot),
                     metaIndex = std::move(metaIndex)] {
            std::vector<Slot> computed;
            const std::vector<CatalogEntry>& all = *snapshot;
            std::vector<int> games;
            std::vector<int> ports;
            std::vector<int> autoruns;
            games.reserve(all.size());
            ports.reserve(all.size());
            autoruns.reserve(all.size());
            for (size_t i = 0; i < all.size(); ++i) {
                const CatalogEntry& entry = all[i];
                if (entry.isHiddenByDefault())
                    continue;
                const GameMetadata* meta =
                    metaIndex ? metaIndex->findByInfoHash(entry.infoHash)
                              : nullptr;
                if (entry.isAutorun())
                    autoruns.push_back(static_cast<int>(i));
                else if (catalogEntryIsGame(entry, meta))
                    games.push_back(static_cast<int>(i));
                else
                    ports.push_back(static_cast<int>(i));
            }
            std::unordered_set<std::string> used;
            auto pushSlot = [&](int snapshotIndex, Slot::Kicker kicker,
                                bool requireArt) {
                if (computed.size() >= kMaxSlots)
                    return;
                const CatalogEntry& entry =
                    all[static_cast<size_t>(snapshotIndex)];
                const GameMetadata* meta =
                    metaIndex ? metaIndex->findByInfoHash(entry.infoHash)
                              : nullptr;
                if (requireArt && catalogFeaturedImageUrl(entry, meta).empty())
                    return;
                std::string key = !entry.titleId.empty()
                    ? std::string("t:") + entry.titleId
                    : (meta && !meta->titleId.empty()
                           ? std::string("t:") + meta->titleId
                           : std::string("h:") + catalogLower(entry.infoHash));
                if (!used.insert(key).second)
                    return;
                computed.push_back({entry, kicker});
            };
            auto fill = [&](const std::vector<int>& visible, bool popular,
                            Slot::Kicker kicker, size_t want,
                            bool requireArt) {
                if (computed.size() >= kMaxSlots)
                    return;
                const size_t before = computed.size();

                // A heap exposes the next best entry without ordering the
                // unused tail. Building it is O(n); only candidates actually
                // inspected for the six hero slots pay O(log n) extraction.
                std::vector<int> candidates = visible;
                const bool hasPeers = popular && std::any_of(
                    visible.begin(), visible.end(), [&](int index) {
                        return all[static_cast<size_t>(index)].peerCount > 0;
                    });
                auto better = [&](int left, int right) {
                    const CatalogEntry& l = all[static_cast<size_t>(left)];
                    const CatalogEntry& r = all[static_cast<size_t>(right)];
                    if (popular && hasPeers && l.peerCount != r.peerCount)
                        return l.peerCount > r.peerCount;
                    if (l.publishedAt != r.publishedAt)
                        return l.publishedAt > r.publishedAt;
                    if (l.topicId != r.topicId)
                        return l.topicId > r.topicId;
                    if (popular && !hasPeers && l.size != r.size)
                        return l.size > r.size;
                    return left < right;
                };
                auto lessPreferred = [&](int left, int right) {
                    return better(right, left);
                };
                std::make_heap(candidates.begin(), candidates.end(),
                               lessPreferred);
                while (!candidates.empty() && computed.size() < kMaxSlots &&
                       computed.size() - before < want) {
                    std::pop_heap(candidates.begin(), candidates.end(),
                                  lessPreferred);
                    const int snapshotIndex = candidates.back();
                    candidates.pop_back();
                    pushSlot(snapshotIndex, kicker, requireArt);
                }
            };
            fill(games, true, Slot::Kicker::Popular, 2, true);
            fill(games, false, Slot::Kicker::New, 2, true);
            if (!isEshopAppletMode()) {
                fill(ports, true, Slot::Kicker::Ports, 1, true);
                fill(autoruns, false, Slot::Kicker::AutoRun, 1, true);
                fill(ports, false, Slot::Kicker::Ports, 1, true);
            }
            fill(games, true, Slot::Kicker::Popular, kMaxSlots, false);
            fill(games, false, Slot::Kicker::New, kMaxSlots, false);
            if (!isEshopAppletMode()) {
                fill(autoruns, false, Slot::Kicker::AutoRun, kMaxSlots, false);
                fill(ports, true, Slot::Kicker::Ports, kMaxSlots, false);
                fill(ports, false, Slot::Kicker::Ports, kMaxSlots, false);
            }

            brls::sync([this, alive, seq, catalogGeneration, metadataGeneration,
                        computed = std::move(computed)]() mutable {
                if (!alive->load() || seq != rebuildSeq_)
                    return;
                rebuildInFlight_ = false;
                slots_ = std::move(computed);
                selectionCached_ = true;
                selectionCatalogGeneration_ = catalogGeneration;
                selectionMetadataGeneration_ = metadataGeneration;
                presentSelection();
            });
        });
    }

    void presentSelection() {
        if (heroIndex_ >= static_cast<int>(slots_.size()))
            heroIndex_ = 0;
        const bool empty = slots_.empty();
        const bool waitingForCatalog =
            empty && (rebuildInFlight_ ||
                      ((!catalog_ || catalog_->entries().empty()) &&
                       catalogRefreshInFlight()));
        if (waitingForCatalog) {
            hero_->setLoadingPlaceholder(
                tr("pipensx/catalog/featured"),
                tr("pipensx/catalog/freshness_updating"),
                tr("pipensx/catalog/refresh_preparing"),
                tr("pipensx/catalog/empty_body"));
            hero_->setVisibility(brls::Visibility::VISIBLE);
            dots_->setVisibility(brls::Visibility::GONE);
            if (emptyState_)
                emptyState_->setVisibility(brls::Visibility::GONE);
            return;
        }
        paint();
        hero_->setVisibility(empty ? brls::Visibility::GONE
                                   : brls::Visibility::VISIBLE);
        dots_->setVisibility(empty ? brls::Visibility::GONE
                                   : brls::Visibility::VISIBLE);
        if (empty) {
            if (!emptyState_) {
                emptyState_ = new EmptyStateView();
                addView(emptyState_);
            }
            emptyState_->setContent(
                tr("pipensx/catalog/empty_title"),
                tr("pipensx/catalog/empty_body"), "", nullptr);
            emptyState_->setVisibility(brls::Visibility::VISIBLE);
        } else if (emptyState_) {
            emptyState_->setVisibility(brls::Visibility::GONE);
        }
    }

    void paint() {
        if (slots_.empty())
            return;
        const Slot& slot = slots_[static_cast<size_t>(heroIndex_)];
        const GameMetadata* meta =
            metadata_ ? metadata_->findByInfoHash(slot.entry.infoHash)
                      : nullptr;
        const std::string hash = slot.entry.infoHash;
        hero_->setSlot(slot.entry, meta, kickerText(slot.kicker), metadata_,
                       [this, hash] { openDetail(hash); });
        rebuildDots();
    }

    void rebuildDots() {
        const int n = static_cast<int>(slots_.size());
        while (static_cast<int>(dotViews_.size()) < n) {
            auto* dot = new brls::Box();
            dot->setFocusable(false);
            dot->setWidth(8);
            dot->setHeight(8);
            dot->setCornerRadius(4);
            dot->setMarginLeft(4);
            dot->setMarginRight(4);
            dots_->addView(dot);
            dotViews_.push_back(dot);
        }
        for (size_t i = 0; i < dotViews_.size(); ++i) {
            const bool on = static_cast<int>(i) == heroIndex_;
            dotViews_[i]->setWidth(on ? 18.0f : 8.0f);
            dotViews_[i]->setBackgroundColor(
                on ? theme::textPrimary() : theme::textTertiary());
            dotViews_[i]->setVisibility(
                static_cast<int>(i) < n ? brls::Visibility::VISIBLE
                                        : brls::Visibility::GONE);
        }
    }

    void bumpHero(int delta) {
        if (slots_.size() < 2)
            return;
        const int n = static_cast<int>(slots_.size());
        heroIndex_ = (heroIndex_ + delta % n + n) % n;
        paint();
    }

    void onTick() {
        if (!visible_ || !autoplay_ || slots_.size() < 2)
            return;
        if (brls::Application::getCurrentFocus() == hero_)
            return;
        bumpHero(1);
    }

    void openDetail(const std::string& hash) {
        const CatalogEntry* picked = nullptr;
        for (const Slot& slot : slots_) {
            if (slot.entry.infoHash == hash) {
                picked = &slot.entry;
                break;
            }
        }
        if (!picked)
            return;
        CatalogEntry entry = *picked;
        const GameMetadata* meta =
            metadata_ ? metadata_->findByInfoHash(entry.infoHash) : nullptr;
        const bool port = catalogEntryIsPort(entry, meta);
        auto alive = alive_;
        auto onRebuild = [this, alive] {
            if (!alive->load())
                return;
            rebuild();
        };
        brls::Application::pushActivity(new GameDetailActivity(
            std::move(entry), "", manager_, metadata_, installed_, settings_,
            [](const std::string&, const std::string&) {},
            onRebuild, onRebuild, favorites_, deploy_,
            false, port));
    }

    void toggleFocusedFavorite() {
        if (!favorites_)
            return;
        auto* banner =
            dynamic_cast<HomeBanner*>(brls::Application::getCurrentFocus());
        if (!banner || banner->infoHash().empty())
            return;
        const Slot* slot = nullptr;
        for (const Slot& candidate : slots_) {
            if (candidate.entry.infoHash == banner->infoHash()) {
                slot = &candidate;
                break;
            }
        }
        if (!slot)
            return;
        const GameMetadata* meta =
            metadata_ ? metadata_->findByInfoHash(slot->entry.infoHash)
                      : nullptr;
        CatalogPresentation presentation = resolveCatalogPresentation(
            slot->entry, meta, catalogTextPreference(), brls::Application::getLocale());
        std::string error;
        favorites_->toggle(slot->entry.infoHash, presentation.title, error);
        if (!error.empty())
            brls::Application::notify(
                tr("pipensx/catalog/favorites_failed", error));
    }

    DownloadManager* manager_;
    CatalogService* catalog_;
    GameMetadataService* metadata_;
    InstalledTitleService* installed_;
    AppSettings* settings_;
    FavoritesService* favorites_;
    SwitchDeployService* deploy_;
    std::function<void()> openSearch_;
    HomeBanner* hero_ = nullptr;
    brls::Box* dots_ = nullptr;
    std::vector<brls::Box*> dotViews_;
    EmptyStateView* emptyState_ = nullptr;
    std::vector<Slot> slots_;
    uint64_t selectionCatalogGeneration_ = 0;
    uint64_t selectionMetadataGeneration_ = 0;
    uint64_t inFlightCatalogGeneration_ = 0;
    uint64_t inFlightMetadataGeneration_ = 0;
    uint64_t rebuildSeq_ = 0;
    bool selectionCached_ = false;
    bool rebuildInFlight_ = false;
    int heroIndex_ = 0;
    bool visible_ = false;
    bool autoplay_ = true;
    brls::RepeatingTimer timer_;
    std::shared_ptr<std::atomic<bool>> alive_ =
        std::make_shared<std::atomic<bool>>(true);
};

}  // namespace pipensx::ui
