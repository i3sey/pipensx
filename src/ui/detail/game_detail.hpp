#pragma once

#include <algorithm>
#include <chrono>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include <borealis.hpp>

#include "app/add_release.hpp"
#include "app/app_settings.hpp"
#include "app/catalog_presentation.hpp"
#include "app/game_update_service.hpp"
#include "app/game_update_install.hpp"
#include "ui/i18n.hpp"
#include "app/catalog_service.hpp"
#include "app/download_manager.hpp"
#include "app/favorites_service.hpp"
#include "app/identity_service.hpp"
#include "app/user_collections_service.hpp"
#include "app/game_update_install.hpp"
#include "app/game_metadata_service.hpp"
#include "app/install_space.hpp"
#include "app/installed_title_service.hpp"
#include "app/native_install_service.hpp"
#include "app/magnet_resolver.hpp"
#include "app/torrent_metainfo_fetch.hpp"
#include "app/switch_deploy.hpp"
#include "app/nx_file_types.hpp"
#include "app/port_selection.hpp"
#include "ui/catalog/catalog_helpers.hpp"
#include "ui/catalog/collections_sheet.hpp"
#include "ui/common/async_image.hpp"
#include "ui/common/busy_pulse.hpp"
#include "ui/common/storage_meter.hpp"
#include "ui/common/release_chips.hpp"
#include "ui/common/detail_frame.hpp"
#include "ui/common/description_text.hpp"
#include "ui/common/detail_fact_row.hpp"
#include "ui/common/detail_title.hpp"
#include "ui/common/install_preflight_ui.hpp"
#include "ui/common/qr_view.hpp"
#include "ui/common/stick_scrolling_frame.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/detail/port_install_dialog.hpp"
#include "ui/detail/screenshot_viewer.hpp"
#include "ui/detail/torrent_selection.hpp"
#include "ui/debrid_ui.hpp"
#include "ui/ultranx_ui.hpp"
#include "ui/downloads/details_activity.hpp"
#include "ui/pending_debrid_view.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

// ---------------------------------------------------------------------------
// Install/status button (O5)
// ---------------------------------------------------------------------------
// The primary action button doubles as a live status surface: while a download
// or install is running it keeps its vivid enabled look and dims the
// not-yet-finished remainder (eShop-style progress fill) instead of greying
// out. setProgress(<0) restores the plain button; >=1 leaves it fully filled.
class InstallButton : public brls::Button {
  public:
    void setProgress(float progress) {
        progress_ = progress < 0.0f ? -1.0f : std::min(1.0f, progress);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        // Scrim the pending remainder before the label so the text stays crisp.
        if (progress_ >= 0.0f && progress_ < 1.0f) {
            float radius   = getCornerRadius();
            float doneWidth = width * progress_;
            nvgSave(vg);
            nvgIntersectScissor(vg, x + doneWidth, y, width - doneWidth, height);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x, y, width, height, radius);
            nvgFillColor(vg, a(theme::panel()));
            nvgFill(vg);
            nvgRestore(vg);
        }
        brls::Button::draw(vg, x, y, width, height, style, ctx);
    }

  private:
    float progress_ = -1.0f;
};

// ---------------------------------------------------------------------------
// Full-screen game page (eShop-style detail + one-tap install)
// ---------------------------------------------------------------------------

inline bool copyMetainfoFile(const std::string& src, const std::string& dst) {
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open())
        return false;
    std::ofstream out(dst, std::ios::binary);
    if (!out.is_open())
        return false;
    out << in.rdbuf();
    return out.good();
}

class GameDetailActivity : public brls::Activity {
public:
    // hashLower + failure ("" clears) recorded back into the catalog; onChange
    // asks the catalog list to re-badge.
    using FailureCallback =
        std::function<void(const std::string&, const std::string&)>;
    using ChangeCallback = std::function<void()>;
    // O12: fired (deferred one frame) when the page is torn down after the
    // B-pop, so the catalog can re-seat scroll + focus on the opening card.
    using CloseCallback = std::function<void()>;

    GameDetailActivity(CatalogEntry entry, std::string lastFailure,
                       DownloadManager* manager, GameMetadataService* metadata,
                       InstalledTitleService* installed, AppSettings* settings,
                        FailureCallback onFailure, ChangeCallback onChange,
                        CloseCallback onClose = nullptr,
                        FavoritesService* favorites = nullptr,
                        SwitchDeployService* deploy = nullptr,
                        bool autoInstall = false,
                        bool portInstall = false,
                        AutorunService* autorun = nullptr,
                        PortUninstallService* portUninstall = nullptr,
                        bool allowUninstall = false,
                        UltraNxIndexService* ultraNxIndex = nullptr,
                        UserCollectionsService* userCollections = nullptr,
                        IdentityService* identity = nullptr)
        : entry_(std::move(entry)), lastFailure_(std::move(lastFailure)),
          manager_(manager), metadata_(metadata), installed_(installed),
          settings_(settings), favorites_(favorites),
          deploy_(deploy), autorun_(autorun), portUninstall_(portUninstall),
          ultraNxIndex_(ultraNxIndex),
          userCollections_(userCollections),
          identity_(identity),
          onFailure_(std::move(onFailure)), onChange_(std::move(onChange)),
          onClose_(std::move(onClose)),
          alive_(std::make_shared<std::atomic<bool>>(true)),
          cancelled_(std::make_shared<std::atomic<bool>>(false)),
          autoInstall_(autoInstall), allowUninstall_(allowUninstall) {
        // The catalog tab still passes portInstall. The Install action is
        // chosen after the file list resolves (cardOneTapUsesPortInstall).
        (void)portInstall;
        const GameMetadata* found =
            metadata_->findByInfoHash(entry_.infoHash, entry_.titleId);
        if (!found && entry_.isUltraNxSynthetic() && !entry_.titleId.empty())
            found = metadata_->findArtworkByTitleId(entry_.titleId);
        presentation_ = resolveCatalogPresentation(entry_, found,
            catalogTextPreference(), brls::Application::getLocale());
        titleId_ = presentation_.titleId;
        if (autoInstall_ && !entry_.titleId.empty())
            titleId_ = entry_.titleId;
        playersFact_ = playersFact(found);
        if (playersFact_.empty())
            playersFact_ = catalogPlayersFact(entry_);

        // F3: eShop-style two-column page. Left column is fixed (cover +
        // install button + size/status); the right column scrolls on its own.
        auto* content = new brls::Box(brls::Axis::ROW);
        content->setPadding(16, 40, 16, 40);
        buildLeftColumn(content);
        buildRightColumn(content);
        scheduleSizeMeterRefresh();

        frame_ = new DetailFrame(content);
        frame_->setTitle(detailPageTitle(presentation_.title));
    }

    ~GameDetailActivity() override {
        alive_->store(false);
        cancelled_->store(true);
        timer_.stop();
        stopBusyPulse(primary_);
        stopBusyPulse(statusLabel_);
        if (!gUiShuttingDown.load(std::memory_order_relaxed)) {
            if (onChange_)
                onChange_();  // refresh the row badge on the way back
            // O12: deferred a frame — the activity is mid-teardown here and
            // popActivity() has already unwound the focus stack, so the catalog
            // can safely take the focus back now.
            if (onClose_)
                brls::sync([onClose = std::move(onClose_)] { onClose(); });
        }
    }

    brls::View* createContentView() override { return frame_; }

    void willAppear(bool resetState) override {
        brls::Activity::willAppear(resetState);
        receiptCacheValid_ = false;
        timer_.start(500);
    }

    void willDisappear(bool resetState) override {
        timer_.stop();
        brls::Activity::willDisappear(resetState);
    }

    void onContentAvailable() override {
        if (!presentation_.topicUrl.empty()) {
            registerAction(tr("pipensx/detail/topic_action"), brls::BUTTON_BACK,
                           [this](brls::View*) {
                showTopicQr();
                return true;
            });
        }
        registerAction(tr("pipensx/common/cancel"), brls::BUTTON_Y,
                       [this](brls::View*) {
            if (busy_)
                cancelled_->store(true);
            return true;
        });
        frame_->setActionAvailable(brls::BUTTON_Y, false);
        // Same hotkey as the catalog grid, and the hint is what names the
        // square ★ button above — this page has room for it where the catalog
        // does not.
        if (favorites_) {
            registerAction(tr("pipensx/catalog/action_favorite"),
                           brls::BUTTON_RT, [this](brls::View*) {
                onFavorite();
                return true;
            });
        }
        if (userCollections_ && !primaryCatalogTitleId(entry_).empty()) {
            registerAction(tr("pipensx/collections/add_to_short"),
                           brls::BUTTON_LT, [this](brls::View*) {
                onAddToCollection();
                return true;
            }, /*hidden=*/true);
        }
        observedPendingGeneration_ =
            manager_ ? manager_->pendingDebrid().generation() : 0;
        lastTimerTickMs_ = now_ms();
        refreshButtons();
        refreshCollectionButton();
        if (!currentTask() && currentPendingDebrid().has_value())
            refreshPendingDebridStatus(false);
        timer_.setCallback([this] {
            const uint64_t nowMs = now_ms();
            const bool resumedFromBackground =
                lastTimerTickMs_ != 0 && nowMs > lastTimerTickMs_ &&
                (nowMs - lastTimerTickMs_) > 3000;
            lastTimerTickMs_ = nowMs;
            if (manager_) {
                const uint64_t gen = manager_->pendingDebrid().generation();
                if (gen != observedPendingGeneration_)
                    observedPendingGeneration_ = gen;
            }
            refreshButtons();
            if (!busy_ && !currentTask()) {
                if (auto pending = currentPendingDebrid()) {
                    if (resumedFromBackground) {
                        pendingPollTick_ = 0;
                        refreshPendingDebridStatus(false);
                    } else if (!pending->ready && ++pendingPollTick_ >= 10) {
                        pendingPollTick_ = 0;
                        refreshPendingDebridStatus(false);
                    }
                } else {
                    pendingPollTick_ = 0;
                }
            }
            // nsGetStorageSize is a real syscall — re-read it every ~2s, not on
            // every 500ms button tick. Same cadence as the sidebar footer.
            if (++storageTick_ >= 4) {
                storageTick_ = 0;
                scheduleSizeMeterRefresh();
            }
        });
        timer_.start(500);
        brls::Button* focus = primary_;
        if (focus)
            brls::Application::giveFocus(focus);
        if (autoInstall_) {
            autoInstall_ = false;
            // onContentAvailable runs inside pushActivity, before this page
            // joins the stack. A cached torrent can open a picker immediately.
            brls::sync([this, alive = alive_] {
                if (alive->load())
                    startInstall(false);
            });
        }
    }

private:
    static constexpr float kLeftColumnWidth = 260.0f;
    // Leave room for primary + action row + storage meter + status.
    static constexpr float kCoverHeight = 236.0f;

    // Left column: cover, full-width Install / Select files, size, status (F3).
    //
    // The column does not scroll, so its height is a hard budget: 720 minus the
    // AppletFrame header (88) and footer (73) minus this page's 24px top/bottom
    // padding leaves 511px. Everything below is sized to fit inside it with
    // room to spare — overflow here lands on top of the storage meter and the
    // bottom bar, because Yoga runs with web defaults and nothing clips it.
    void buildLeftColumn(brls::Box* content) {
        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidth(kLeftColumnWidth);
        left->setShrink(0);
        left->setMarginRight(32);
        // Backstop for the budget above: statusLabel_ carries torrent errors and
        // resolve progress, both of which can wrap to an unpredictable number of
        // lines. Same guarantee StorageMeter gives itself.
        left->setClipsToBounds(true);

        if (!presentation_.coverUrl.empty()) {
            // The plate doubles as the placeholder tile until the art arrives
            // (and stays visible as the letterbox behind a 16:9 banner), the
            // same way the catalog card's cover box works.
            auto* plate = new brls::Box();
            plate->setWidth(kLeftColumnWidth);
            plate->setHeight(kCoverHeight);
            plate->setShrink(0);
            plate->setCornerRadius(theme::kRadiusSmall);
            plate->setBackgroundColor(brls::TRANSPARENT);
            auto* cover = new AsyncRgbaImage();
            cover->setWidth(kLeftColumnWidth);
            cover->setHeight(kCoverHeight);
            cover->setPositionType(brls::PositionType::ABSOLUTE);
            cover->setPositionTop(0);
            cover->setPositionLeft(0);
            cover->setCornerRadius(theme::kRadiusSmall);
            cover->setScalingType(brls::ImageScalingType::FIT);
            // FIT letterboxes; with clip on, borealis fills the whole view
            // rect with the pattern and the margin samples clamped edge texels
            // (stretched bands). Clip off draws only the fitted image rect.
            cover->setClipsToBounds(false);
            loadImageInto(
                cover, metadata_, presentation_.coverUrl,
                GameMetadataService::kImageDimCard,
                GameMetadataService::ImagePriority::Current);
            plate->addView(cover);
            left->addView(plate);
        }

        primary_ = new InstallButton();
        primary_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        primary_->setFontSize(theme::kFontBody);
        primary_->setHeight(50);
        primary_->setShrink(0);
        primary_->setMarginTop(8);
        primary_->setText(tr("pipensx/common/install"));
        primary_->registerClickAction([this](brls::View*) {
            onPrimary();
            return true;
        });
        left->addView(primary_);

        // File selection and the wishlist toggle share one row: a fourth full-width
        // button does not fit the column budget, and a square star needs no
        // translation (Russian "В избранном" would not fit it anyway).
        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setMarginTop(6);
        actions->setHeight(42);
        actions->setShrink(0);

        secondary_ = new brls::Button();
        secondary_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        secondary_->setFontSize(theme::kFontSmall);
        secondary_->setGrow(1);
        secondary_->setHeight(42);
        secondary_->setPadding(0, 8, 0, 8);
        secondary_->setText(tr("pipensx/torrent/frame_title"));
        secondary_->registerClickAction([this](brls::View*) {
            onSecondary();
            return true;
        });
        actions->addView(secondary_);

        uninstallBtn_ = new brls::Button();
        uninstallBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        uninstallBtn_->setFontSize(theme::kFontSmall);
        uninstallBtn_->setHeight(42);
        uninstallBtn_->setPadding(0, 10, 0, 10);
        uninstallBtn_->setMarginLeft(6);
        uninstallBtn_->setShrink(0);
        uninstallBtn_->setText(tr("pipensx/installed/uninstall_action"));
        uninstallBtn_->setVisibility(brls::Visibility::GONE);
        uninstallBtn_->registerClickAction([this](brls::View*) {
            onUninstall();
            return true;
        });
        actions->addView(uninstallBtn_);

        // Wishlist toggle: the same star the catalog grid puts on the card,
        // reachable without hunting for the ZR hotkey.
        if (favorites_) {
            favorite_ = new brls::Button();
            favorite_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
            favorite_->setFontSize(theme::kFontHeading);
            favorite_->setWidth(52);
            favorite_->setHeight(42);
            favorite_->setPadding(0, 0, 0, 0);
            favorite_->setMarginLeft(6);
            favorite_->setText("★");
            favorite_->registerClickAction([this](brls::View*) {
                onFavorite();
                return true;
            });
            actions->addView(favorite_);
        }
        left->addView(actions);

        // BUG-090 / BUG-118: Adaptive horizontal row under Select files | ★
        // for Collections and notUltraNX Mods. When both are visible they split
        // 127 + 6 + 127 with compact labels; when only one is visible it spans
        // the full 260px; when neither is visible the entire row is GONE.
        secondaryActionsRow_ = new brls::Box(brls::Axis::ROW);
        secondaryActionsRow_->setWidth(kLeftColumnWidth);
        secondaryActionsRow_->setHeight(38);
        secondaryActionsRow_->setMarginTop(6);
        secondaryActionsRow_->setShrink(0.0f);

        if (userCollections_ && !primaryCatalogTitleId(entry_).empty()) {
            collectionBtn_ = new brls::Button();
            collectionBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
            collectionBtn_->setFontSize(theme::kFontSmall);
            collectionBtn_->setWidth(0);
            collectionBtn_->setMinWidth(0);
            collectionBtn_->setGrow(1.0f);
            collectionBtn_->setShrink(1.0f);
            collectionBtn_->setHeight(38);
            collectionBtn_->setPadding(0, 12, 0, 12);
            collectionBtn_->setText(tr("pipensx/collections/add_to_title"));
            collectionBtn_->registerClickAction([this](brls::View*) {
                onAddToCollection();
                return true;
            });
            secondaryActionsRow_->addView(collectionBtn_);
        }

        ultraNxModsBtn_ = new brls::Button();
        ultraNxModsBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        ultraNxModsBtn_->setFontSize(theme::kFontSmall);
        ultraNxModsBtn_->setWidth(0);
        ultraNxModsBtn_->setMinWidth(0);
        ultraNxModsBtn_->setGrow(1.0f);
        ultraNxModsBtn_->setShrink(1.0f);
        ultraNxModsBtn_->setHeight(38);
        ultraNxModsBtn_->setPadding(0, 6, 0, 6);
        ultraNxModsBtn_->setVisibility(brls::Visibility::GONE);
        ultraNxModsBtn_->registerClickAction([this](brls::View*) {
            onUltraNxMods();
            return true;
        });
        secondaryActionsRow_->addView(ultraNxModsBtn_);

        if (!collectionBtn_)
            secondaryActionsRow_->setVisibility(brls::Visibility::GONE);
        left->addView(secondaryActionsRow_);

        // The release size cannot predict the selected update or NSZ footprint.
        sizeMeter_ = new StorageMeter(true);
        sizeMeter_->setHeader(storageMeterHeader(
            settings_ ? installTargetFor(settings_->get().installLocation)
                      : manager_->installTarget()));
        sizeMeter_->setMarginTop(8);
        sizeMeter_->setShrink(0);
        left->addView(sizeMeter_);

        statusLabel_ = new brls::Label();
        statusLabel_->setFontSize(theme::kFontCaption);
        statusLabel_->setSingleLine(false);
        statusLabel_->setVerticalAlign(brls::VerticalAlign::TOP);
        statusLabel_->setShrink(0);
        statusLabel_->setTextColor(theme::accent());
        statusLabel_->setText("");
        // Keep long errors/mod warnings readable without compressing the meter.
        auto* statusScroll = new brls::ScrollingFrame();
        statusScroll->setScrollingBehavior(brls::ScrollingBehavior::NATURAL);
        statusScroll->setGrow(1);
        statusScroll->setMinHeight(36);
        statusScroll->setMarginTop(4);
        statusScroll->setContentView(statusLabel_);
        left->addView(statusScroll);

        content->addView(left);
    }

    // Right column (scrolls): fact table, screenshots, description. The game
    // title already lives in the AppletFrame header, so do not repeat it here.
    void buildRightColumn(brls::Box* content) {
        auto* right = new brls::Box(brls::Axis::COLUMN);
        right->setPadding(0, 32, 36, 0);

        buildFactsTable(right);

        const std::vector<std::string>& screenshots = presentation_.screenshots;
        if (!screenshots.empty()) {
            auto* shots = new brls::Label();
            shots->setFontSize(theme::kFontSmall);
            shots->setMarginTop(24);
            shots->setMarginBottom(4);
            shots->setTextColor(theme::textSecondary());
            shots->setText(tr("pipensx/detail/screenshots"));
            right->addView(shots);

            auto* rail = new brls::Box(brls::Axis::ROW);
            // Reserve room for the outer focus ring stroke (up to 5px in the
            // default theme) so HScrollingFrame's scissor does not clip the
            // top, left, or right edges of the highlight.
            rail->setPadding(6, 6, 6, 6);
            rail->setHeight(182);
            for (size_t i = 0; i < screenshots.size(); ++i) {
                auto* image = new AsyncRgbaImage();
                image->setWidth(300);
                image->setHeight(170);
                if (i + 1 < screenshots.size())
                    image->setMarginRight(12);
                image->setCornerRadius(theme::kRadiusSmall);
                image->setHighlightCornerRadius(theme::kRadiusSmall);
                image->setBackgroundColor(theme::surface());
                image->setFocusable(true);
                image->setScalingType(brls::ImageScalingType::FIT);
                image->setClipsToBounds(false);  // no letterbox edge bands
                // The rail is the only focusable thing in this column — the
                // fact table and the description are plain Labels. So the
                // upward walk finds nothing here, then hits content's ROW axis
                // (which ignores UP) and dies at the frame: the rail reads as a
                // dead end. Route UP to the primary action explicitly. DOWN is
                // left to the normal walk, which reaches "show more" when the
                // description has one; a dead end at a column's bottom is what
                // anyone expects anyway.
                image->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                primary_);
                if (i == 0)
                    firstScreenshot_ = image;
                // O6: A opens the fullscreen pager at this shot.
                image->registerClickAction(
                    [this, i](brls::View*) {
                        brls::Application::pushActivity(
                            new ScreenshotViewerActivity(
                                metadata_, presentation_.screenshots, i,
                                presentation_.title));
                        return true;
                    });
                constexpr size_t kVisibleScreenshotCount = 3;
                const auto shotPriority = i < kVisibleScreenshotCount
                    ? GameMetadataService::ImagePriority::Visible
                    : GameMetadataService::ImagePriority::Prefetch;
                loadImageInto(image, metadata_, screenshots[i],
                              GameMetadataService::kImageDimCard,
                              shotPriority);
                rail->addView(image);
            }
            auto* gallery = new brls::HScrollingFrame();
            gallery->setHeight(190);
            gallery->setContentView(rail);
            right->addView(gallery);
        }

        buildDescription(right);

        std::string warn;
        if (!lastFailure_.empty()) {
            warn = tr("pipensx/detail/last_attempt", lastFailure_);
        } else {
            std::string health = badgeForCatalogHealth(entry_);
            if (!health.empty() && health != tr("pipensx/health/fresh")) {
                warn = tr("pipensx/detail/catalog_health", health);
                if (!entry_.healthReason.empty())
                    warn = tr("pipensx/detail/catalog_health_reason", health,
                              entry_.healthReason);
            }
        }
        if (!warn.empty()) {
            auto* warning = new brls::Label();
            warning->setFontSize(theme::kFontCaption);
            warning->setMarginTop(16);
            warning->setTextColor(theme::warning());
            warning->setText(warn);
            right->addView(warning);
        }

        // Preserve source details only when they differ from the page title.
        if (entry_.title != detailPageTitle(presentation_.title)) {
            auto* release = new brls::Label();
            release->setFontSize(theme::kFontCaption);
            release->setMarginTop(16);
            release->setTextColor(theme::textTertiary());
            release->setSingleLine(false);
            release->setText(tr("pipensx/detail/release_line", entry_.title));
            right->addView(release);
        }

        auto* scroll = new StickScrollingFrame();
        scroll->setGrow(1);
        scroll->setShrink(1);
        scroll->setMinWidth(0);
        scroll->setContentView(right);
        content->addView(scroll);
        updateActionNavigationRoutes();
    }

    void showTopicQr() {
        auto* box = new brls::Box(brls::Axis::COLUMN);
        box->setAlignItems(brls::AlignItems::CENTER);
        box->setPadding(24, 24, 24, 24);
        auto* title = new brls::Label();
        title->setText(tr("pipensx/detail/topic_action"));
        title->setFontSize(theme::kFontHeading);
        title->setMarginBottom(16);
        box->addView(title);
        auto* qr = new QrCodeView(presentation_.topicUrl, true);
        qr->setWidth(288);
        qr->setHeight(288);
        qr->setShrink(0);
        box->addView(qr);
        auto* url = new brls::Label();
        url->setText(presentation_.topicUrl);
        url->setFontSize(theme::kFontSmall);
        url->setMarginTop(16);
        box->addView(url);
        auto* hint = new brls::Label();
        hint->setText(tr("pipensx/detail/topic_qr_hint"));
        hint->setFontSize(theme::kFontSmall);
        hint->setSingleLine(false);
        hint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        hint->setMarginTop(8);
        box->addView(hint);
        auto* dialog = new brls::Dialog(box);
        dialog->addButton(tr("pipensx/common/close"), [] {});
        dialog->open();
    }

    // S4: facts as label/value rows instead of one glued string.
    void buildFactsTable(brls::Box* right) {
        right->addView(new ReleaseChips(entry_, entry_.size,
                                       presentation_.imageFormat));
        // BUG-111: Place both the notUltraNX status pill and the active source
        // summary chip ("Methods: N" / "Method: ...") in the right column so
        // the fixed left column preserves its full 236px cover and keeps
        // statusScroll free for transient errors/update hints.
        sourceBadgesRow_ = new brls::Box(brls::Axis::ROW);
        sourceBadgesRow_->setFocusable(false);
        sourceBadgesRow_->setAlignItems(brls::AlignItems::CENTER);
        sourceBadgesRow_->setMarginTop(8);

        ultraNxPill_ = new brls::Box(brls::Axis::ROW);
        ultraNxPill_->setFocusable(false);
        ultraNxPill_->setPadding(4, 10, 4, 10);
        ultraNxPill_->setCornerRadius(theme::kRadiusSmall);
        ultraNxPill_->setBorderThickness(1.0f);
        ultraNxPill_->setMarginRight(8);
        ultraNxPillLabel_ = new brls::Label();
        ultraNxPillLabel_->setFontSize(theme::kFontCaption);
        ultraNxPillLabel_->setSingleLine(true);
        ultraNxPill_->addView(ultraNxPillLabel_);
        sourceBadgesRow_->addView(ultraNxPill_);

        sourceChip_ = new brls::Box(brls::Axis::ROW);
        sourceChip_->setFocusable(false);
        sourceChip_->setPadding(4, 10, 4, 10);
        sourceChip_->setCornerRadius(theme::kRadiusSmall);
        sourceChip_->setBackgroundColor(theme::surface());
        sourceChip_->setBorderColor(theme::track());
        sourceChip_->setBorderThickness(1.0f);
        sourceChipLabel_ = new brls::Label();
        sourceChipLabel_->setFontSize(theme::kFontCaption);
        sourceChipLabel_->setTextColor(theme::textSecondary());
        sourceChipLabel_->setSingleLine(true);
        sourceChip_->addView(sourceChipLabel_);
        sourceBadgesRow_->addView(sourceChip_);

        right->addView(sourceBadgesRow_);

        refreshSourceBadges();
        if (installed_ && installed_->contains(titleId_) &&
            hasModsForTitle() && !titleId_.empty()) {
            auto* modsBanner = new brls::Box(brls::Axis::ROW);
            modsBanner->setMarginTop(10);
            modsBanner->setPadding(10, 14, 10, 14);
            modsBanner->setCornerRadius(theme::kRadiusSmall);
            modsBanner->setBackgroundColor(theme::surface());
            auto* modsText = new brls::Label();
            modsText->setFontSize(theme::kFontCaption);
            modsText->setSingleLine(false);
            modsText->setTextColor(theme::warning());
            modsText->setText(
                tr("pipensx/detail/update_mods_warning", titleId_));
            modsBanner->addView(modsText);
            right->addView(modsBanner);
        }
        auto* table = new brls::Box(brls::Axis::COLUMN);
        table->setMarginTop(8);
        bool estApprox = false;
        const uint64_t estBytes = estimatedInstallBytes(estApprox);
        if (estBytes > 0) {
            addFactRow(table, tr("pipensx/detail/install_size"),
                       (estApprox ? "≈ " : "") + formatBytes(estBytes));
        }
        const bool isInstalled = installed_ && installed_->contains(titleId_);
        if (isInstalled) {
            addFactRow(table, tr("pipensx/detail/fact_install_state"),
                       tr("pipensx/detail/install_state_installed"));
            addFactRow(table, tr("pipensx/detail/fact_installed_version"),
                       installedVersionLabel());
            if (titleVersionIsNewer(latestVersionForEntry(),
                                    installedVersionForTitle())) {
                addFactRow(table, tr("pipensx/detail/fact_available_version"),
                           formatTitleVersion(latestVersionForEntry()));
            }
        }
        // B6: mods live outside ncm — name the folder so a stale mod stops
        // being a guess when an update breaks the launch.
        addFactRow(table, tr("pipensx/detail/fact_mods"), modsFact());
        addFactRow(table, tr("pipensx/detail/fact_publisher"),
                   presentation_.publisher);
        addFactRow(table, tr("pipensx/detail/fact_release"),
                   presentation_.releaseDate);
        if (entry_.metacritic) {
            char score[24];
            std::snprintf(score, sizeof(score), "%g / 100", *entry_.metacritic);
            addFactRow(table, "Metacritic", score);
        }
        addFactRow(table, tr("pipensx/detail/fact_genre"), presentation_.genre);
        if (!playersFact_.empty()) {
            addFactRow(table, tr("pipensx/detail/fact_players"), playersFact_);
        } else {
            addFactRow(table, tr("pipensx/detail/fact_multiplayer"),
                       presentation_.multiplayer);
        }
        const std::string langs = languagesFact();
        if (!langs.empty()) {
            addFactRow(table, tr("pipensx/detail/fact_languages"), langs);
        } else if (preferCatalogNativeText()) {
            addFactRow(table, tr("pipensx/detail/fact_interface_lang"),
                       entry_.interfaceLang);
            addFactRow(table, tr("pipensx/detail/fact_voice_lang"),
                       entry_.voiceLang);
        }
        addFactRow(table, tr("pipensx/detail/fact_version"),
                   presentation_.version);
        addFactRow(table, tr("pipensx/detail/fact_dlc"), dlcFact());
        if (entry_.isAutorun() && entry_.autorun) {
            const auto& ar = *entry_.autorun;
            addFactRow(table, tr("pipensx/autorun/fact_platform"),
                       tr("pipensx/autorun/fact_platform_val"));
            std::string statusText = autorunCompatibilityBadge(ar);
            if (!ar.status.empty())
                statusText += " (" + ar.status + ")";
            addFactRow(table, tr("pipensx/autorun/fact_status"), statusText);
            if (!ar.translator.empty())
                addFactRow(table, tr("pipensx/autorun/fact_translator"), ar.translator);
            if (!ar.renderer.empty())
                addFactRow(table, tr("pipensx/autorun/fact_renderer"), ar.renderer);
            if (!ar.overclock.empty())
                addFactRow(table, tr("pipensx/autorun/fact_overclock"), ar.overclock);
            if (!ar.executable.empty())
                addFactRow(table, tr("pipensx/autorun/fact_executable"), ar.executable);
            if (!ar.targetFolder.empty())
                addFactRow(table, tr("pipensx/autorun/fact_target_folder"), ar.targetFolder);
            if (!ar.notes.empty())
                addFactRow(table, tr("pipensx/autorun/fact_notes"), ar.notes);
        }
        right->addView(table);
    }

    std::string dlcFact() const {
        if (!installed_ || titleId_.empty() ||
            !installed_->contains(titleId_))
            return {};
        return tr("pipensx/detail/dlc_installed",
                  installed_->dlcCountForBase(titleId_));
    }

    // Structured language fact ("EN, RU", voice appended when it differs).
    // Empty for pre-v2 snapshots, so the row disappears.
    std::string languagesFact() const {
        const std::string interface =
            joinLanguageCodes(presentation_.languagesInterface);
        if (interface.empty())
            return {};
        const std::string voice =
            joinLanguageCodes(presentation_.languagesVoice);
        if (voice.empty() || voice == interface)
            return interface;
        return interface + " (" + tr("pipensx/detail/fact_voice_lang") +
               ": " + voice + ")";
    }

    // Package format fact ("NSZ"). Empty for pre-v2 snapshots.
    std::string packageFact() const {
        std::string out;
        for (char c : presentation_.packageType)
            out += static_cast<char>(
                (c >= 'a' && c <= 'z') ? c - ('a' - 'A') : c);
        return out;
    }

    void addFactRow(brls::Box* table, const std::string& name,
                    const std::string& value) {
        detailFactRow(table, name, catalogLower(value) == "unknown"
                         ? tr("pipensx/common/unknown") : value);
    }

    void buildDescription(brls::Box* right) {
        std::string text = presentation_.description;
        if (text.empty() && entry_.autorun && !entry_.autorun->notes.empty()) {
            text = entry_.autorun->notes;
        }
        text = compactDescription(text);
        if (text.empty()) {
            auto* missing = new brls::Label();
            missing->setFontSize(theme::kFontSmall);
            missing->setMarginTop(24);
            missing->setText(tr("pipensx/detail/no_description"));
            right->addView(missing);
            return;
        }
        auto* desc = new brls::Label();
        desc->setFontSize(theme::kFontSmall);
        desc->setSingleLine(false);
        desc->setMarginTop(24);
        const std::string preview = shortDescription(text);
        const bool truncated = preview != text;
        desc->setText(preview);
        right->addView(desc);
        if (truncated) {
            auto* more = new brls::Button();
            more->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
            more->setFontSize(theme::kFontSmall);
            more->setTextColor(theme::accent());
            more->setMarginTop(4);
            more->setText(tr("pipensx/detail/show_more"));
            more->registerClickAction([desc, more, right, preview,
                                       expanded = std::make_shared<bool>(false),
                                       text = std::move(text)](brls::View*) {
                *expanded = !*expanded;
                desc->setText(*expanded ? text : preview);
                more->setText(tr(*expanded ? "pipensx/detail/show_less"
                                          : "pipensx/detail/show_more"));
                brls::Application::giveFocus(more);
                if (!*expanded) {
                    if (auto* scroll = dynamic_cast<StickScrollingFrame*>(right->getParent()))
                        scroll->revealFocusAfterLayout();
                }
                return true;
            });
            descriptionMoreBtn_ = more;
            right->addView(more);
        }
    }

    uint64_t estimatedInstallBytes(bool& approximate) const {
        approximate = false;
        if (entry_.size == 0)
            return 0;
        const std::string fmt = catalogLower(presentation_.imageFormat);
        const std::string pkg = catalogLower(presentation_.packageType);
        const bool isNsz = fmt.find("nsz") != std::string::npos ||
                           pkg.find("nsz") != std::string::npos ||
                           fmt.find("xcz") != std::string::npos ||
                           pkg.find("xcz") != std::string::npos;
        if (isNsz) {
            approximate = true;
            // Parse explicit compression ratio like "~33%" from imageFormat if present.
            size_t pctPos = fmt.find('%');
            if (pctPos != std::string::npos && pctPos > 0) {
                size_t start = pctPos;
                while (start > 0 &&
                       std::isdigit(static_cast<unsigned char>(fmt[start - 1]))) {
                    --start;
                }
                if (start < pctPos) {
                    const int ratio = std::atoi(fmt.substr(start, pctPos - start).c_str());
                    if (ratio > 0 && ratio < 90) {
                        return static_cast<uint64_t>(
                            static_cast<double>(entry_.size) /
                            (1.0 - static_cast<double>(ratio) / 100.0));
                    }
                }
            }
            return entry_.size + entry_.size / 2;
        }
        return entry_.size;
    }

    // Find the managed task for this game, if any.
    const DownloadTask* currentTask() {
        cache_.clear();
        const std::string hash = catalogLower(entry_.infoHash);
        auto task = manager_->snapshotUi(hash);
        if (!task && !titleId_.empty())
            task = manager_->snapshotUi(ultraNxTaskId(titleId_));
        if (!task)
            return nullptr;
        cache_.push_back(std::move(*task));
        return &cache_.front();
    }

    static float deployFill(const SwitchDeploySnapshot& deploy) {
        if (!deploy.totalBytes)
            return 0.0f;
        return std::min(1.0f, static_cast<float>(deploy.bytesCopied) /
                                  static_cast<float>(deploy.totalBytes));
    }

    static std::string installButtonLabel(const DownloadTask& task) {
        switch (task.status) {
            case DownloadStatus::Queued:
                return tr("pipensx/detail/status_queued");
            case DownloadStatus::Fetching:
                return tr("pipensx/detail/status_fetching",
                          percentOf(static_cast<float>(task.fetchProgress)));
            case DownloadStatus::Checking:
            case DownloadStatus::Verifying: {
                const RecoveryAccount account = recoveryAccountOf(task);
                if (account.verifyingSaved || account.downloadedBytes > 0)
                    return tr("pipensx/downloads/axis_verifying");
                return tr("pipensx/downloads/status_checking");
            }
            case DownloadStatus::Downloading: {
                if (task.source == TaskSource::Torrent && task.peers == 0 &&
                    task.speedBytesPerSecond == 0)
                    return tr("pipensx/detail/finding_peers");
                return tr("pipensx/detail/status_downloading",
                          percentOf(progressOf(task)));
            }
            case DownloadStatus::Installing:
            case DownloadStatus::Committing: {
                const float pctFrac =
                    task.mode == TransferMode::StreamInstall
                        ? streamInstallProgressOf(task)
                        : installProgressOf(task);
                return tr("pipensx/detail/status_installing",
                          percentOf(pctFrac));
            }
            case DownloadStatus::Paused: {
                int pct = percentOf(progressOf(task));
                return pct > 0
                    ? tr("pipensx/detail/status_paused_percent", pct)
                    : tr("pipensx/detail/status_paused");
            }
            case DownloadStatus::Completed:
                if (task.mode == TransferMode::DownloadOnly ||
                    task.mode == TransferMode::PortInstall)
                    return tr("pipensx/detail/status_saved_to_sd");
                return tr("pipensx/detail/status_downloaded");
            case DownloadStatus::Installed:
                return tr("pipensx/detail/status_installed");
            case DownloadStatus::Error: {
                int pct = percentOf(progressOf(task));
                return pct > 0
                    ? tr("pipensx/detail/status_error_percent", pct)
                    : tr("pipensx/detail/status_error");
            }
            case DownloadStatus::Removing:
                return tr("pipensx/detail/status_removing");
        }
        return tr("pipensx/common/install");
    }

    // Fill fraction the status button paints while a task is live: install
    // phases track installed bytes, everything else tracks downloaded bytes.
    static float progressForButton(const DownloadTask& task) {
        switch (task.status) {
            case DownloadStatus::Fetching:
                return std::clamp(static_cast<float>(task.fetchProgress),
                                  0.0f, 1.0f);
            case DownloadStatus::Installing:
            case DownloadStatus::Committing:
                return streamInstallProgressOf(task);
            case DownloadStatus::Completed:
            case DownloadStatus::Installed:
                return 1.0f;
            case DownloadStatus::Queued:
                return 0.0f;
            default:
                return task.mode == TransferMode::StreamInstall
                           ? streamInstallProgressOf(task)
                           : progressOf(task);
        }
    }

    pipensx::install::InstallStorageTarget currentInstallTarget() const {
        return settings_
            ? installTargetFor(settings_->get().installLocation)
            : manager_->installTarget();
    }

    void scheduleSizeMeterRefresh() {
        if (!sizeMeter_)
            return;
        const auto target = currentInstallTarget();
        sizeMeter_->setHeader(storageMeterHeader(target));
        if (!storageMeterTargetValid_ || storageMeterTarget_ != target)
            sizeMeter_->setUnavailable();
        if (storageQueryInFlight_) {
            storageRefreshPending_ = true;
            return;
        }
        storageQueryInFlight_ = true;
        storageQueryTarget_ = target;
        const std::string root = manager_->rootPath();
        auto alive = alive_;
        brls::async([this, alive, target, root] {
            const uint64_t startedUs = telemetry_enabled() ? now_us() : 0;
            const pipensx::StorageSpaceSnapshot storage =
                pipensx::queryInstallStorageSpace(target, root);
            if (startedUs)
                telemetry_log(
                    "ui", "detail", "event=storage duration_us=%llu",
                    (unsigned long long)(now_us() - startedUs));
            brls::sync([this, alive, target, storage] {
                if (!alive->load())
                    return;
                storageQueryInFlight_ = false;
                if (storageQueryTarget_ == target &&
                    currentInstallTarget() == target) {
                    storageMeterTarget_ = target;
                    storageMeterTargetValid_ = true;
                    if (storage.available) {
                        bool approx = false;
                        const uint64_t estBytes = estimatedInstallBytes(approx);
                        if (estBytes > 0) {
                            sizeMeter_->setGameEstimate(
                                storage.totalBytes, storage.freeBytes,
                                estBytes, approx);
                        } else {
                            sizeMeter_->setGamePending(
                                storage.totalBytes, storage.freeBytes);
                        }
                    } else {
                        sizeMeter_->setUnavailable();
                    }
                } else {
                    storageRefreshPending_ = true;
                }
                if (storageRefreshPending_) {
                    storageRefreshPending_ = false;
                    scheduleSizeMeterRefresh();
                }
            });
        });
    }

    // Pulse Install + status while magnet/debrid resolve is in flight (#19).
    void setBusy(bool busy) {
        busy_ = busy;
        frame_->setActionAvailable(brls::BUTTON_Y, busy);
        if (busy) {
            startBusyPulse(primary_);
            startBusyPulse(statusLabel_);
        } else {
            stopBusyPulse(primary_);
            stopBusyPulse(statusLabel_);
        }
    }

    // Star/unstar this game. Any failure is a write error worth showing
    // verbatim.
    void onFavorite() {
        if (!favorites_)
            return;
        std::string error;
        favorites_->toggle(entry_.infoHash, presentation_.title, error);
        if (!error.empty()) {
            brls::Application::notify(
                tr("pipensx/catalog/favorites_failed", error));
            return;
        }
        refreshFavoriteButton();
        // The catalog patches this entry's star (or its active favorites
        // filter) on this notification.
        if (onChange_)
            onChange_();
    }

    void onAddToCollection() {
        if (!userCollections_)
            return;
        auto alive = alive_;
        openAddToCollectionSheet(
            entry_, presentation_.title, userCollections_, identity_,
            [this, alive] {
                if (!alive->load())
                    return;
                refreshCollectionButton();
                if (onChange_)
                    onChange_();
            });
    }

    void refreshCollectionButton() {
        if (!collectionBtn_ || !userCollections_)
            return;
        const std::string primaryId = primaryCatalogTitleId(entry_);
        if (primaryId.empty())
            return;
        const auto memberIds =
            userCollections_->collectionsContainingTitle(primaryId);
        const bool compact =
            ultraNxModsBtn_ &&
            ultraNxModsBtn_->getVisibility() == brls::Visibility::VISIBLE;
        if (memberIds.empty()) {
            setTextIfChanged(collectionBtn_,
                             tr(compact ? "pipensx/collections/add_to_short"
                                        : "pipensx/collections/add_to_title"));
            collectionBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        } else {
            const std::string label =
                compact
                    ? (tr("pipensx/collections/add_to_short") + " (" +
                       std::to_string(memberIds.size()) + ")")
                    : tr("pipensx/collections/in_collections_count",
                         memberIds.size());
            setTextIfChanged(collectionBtn_, label);
            collectionBtn_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        }
    }

    void refreshSecondaryActionRow() {
        if (!secondaryActionsRow_)
            return;
        const bool showCollection = collectionBtn_ != nullptr;
        const size_t modCount = ultraNxModCount();
        const bool showMods = ultraNxModsBtn_ != nullptr && modCount > 0;
        if (ultraNxModsBtn_) {
            if (showMods) {
                const std::string countStr =
                    modCount > 99 ? "99+" : std::to_string(modCount);
                setTextIfChanged(
                    ultraNxModsBtn_,
                    tr("pipensx/ultranx/mods_button_short", countStr));
                setVisibilityIfChanged(ultraNxModsBtn_,
                                       brls::Visibility::VISIBLE);
            } else {
                if (brls::Application::getCurrentFocus() == ultraNxModsBtn_) {
                    brls::View* fallback =
                        showCollection
                            ? static_cast<brls::View*>(collectionBtn_)
                            : static_cast<brls::View*>(primary_);
                    if (fallback)
                        brls::Application::giveFocus(fallback);
                }
                setVisibilityIfChanged(ultraNxModsBtn_,
                                       brls::Visibility::GONE);
            }
        }
        const int mode = (showCollection ? 1 : 0) | (showMods ? 2 : 0);
        if (mode != lastSecondaryRowMode_) {
            lastSecondaryRowMode_ = mode;
            setVisibilityIfChanged(secondaryActionsRow_,
                                   mode != 0 ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
            const bool both = showCollection && showMods;
            if (collectionBtn_)
                collectionBtn_->setPadding(0, both ? 6 : 12, 0, both ? 6 : 12);
            if (ultraNxModsBtn_) {
                ultraNxModsBtn_->setPadding(0, both ? 6 : 12, 0, both ? 6 : 12);
                ultraNxModsBtn_->setMarginLeft(both ? 6 : 0);
            }
            if (showCollection)
                refreshCollectionButton();
        }
        updateActionNavigationRoutes();
    }

    void updateActionNavigationRoutes() {
        if (!primary_ || !secondary_)
            return;
        const bool hasUninstall =
            uninstallBtn_ &&
            uninstallBtn_->getVisibility() == brls::Visibility::VISIBLE;
        const bool hasFavorite = favorite_ != nullptr;
        const bool hasCollection =
            collectionBtn_ &&
            collectionBtn_->getVisibility() == brls::Visibility::VISIBLE;
        const bool hasMods =
            ultraNxModsBtn_ &&
            ultraNxModsBtn_->getVisibility() == brls::Visibility::VISIBLE;
        brls::View* rightTarget =
            firstScreenshot_
                ? static_cast<brls::View*>(firstScreenshot_)
                : static_cast<brls::View*>(descriptionMoreBtn_);

        const int state = (hasUninstall ? 1 : 0) |
                          (hasFavorite ? 2 : 0) |
                          (hasCollection ? 4 : 0) |
                          (hasMods ? 8 : 0) |
                          (firstScreenshot_ ? 16 : 0) |
                          (descriptionMoreBtn_ ? 32 : 0);
        if (state == lastNavRouteState_)
            return;
        lastNavRouteState_ = state;

        primary_->setCustomNavigationRoute(brls::FocusDirection::DOWN,
                                           secondary_);
        primary_->setCustomNavigationRoute(
            brls::FocusDirection::RIGHT,
            rightTarget ? rightTarget : static_cast<brls::View*>(primary_));

        secondary_->setCustomNavigationRoute(
            brls::FocusDirection::DOWN,
            hasCollection
                ? static_cast<brls::View*>(collectionBtn_)
                : (hasMods ? static_cast<brls::View*>(ultraNxModsBtn_)
                           : static_cast<brls::View*>(secondary_)));

        if (favorite_) {
            favorite_->setCustomNavigationRoute(
                brls::FocusDirection::DOWN,
                hasMods
                    ? static_cast<brls::View*>(ultraNxModsBtn_)
                    : (hasCollection
                           ? static_cast<brls::View*>(collectionBtn_)
                           : static_cast<brls::View*>(favorite_)));
        }

        if (uninstallBtn_) {
            uninstallBtn_->setCustomNavigationRoute(
                brls::FocusDirection::DOWN,
                hasMods
                    ? static_cast<brls::View*>(ultraNxModsBtn_)
                    : (hasCollection
                           ? static_cast<brls::View*>(collectionBtn_)
                           : static_cast<brls::View*>(uninstallBtn_)));
        }

        if (collectionBtn_) {
            collectionBtn_->setCustomNavigationRoute(
                brls::FocusDirection::UP, secondary_);
            collectionBtn_->setCustomNavigationRoute(
                brls::FocusDirection::RIGHT,
                hasMods
                    ? static_cast<brls::View*>(ultraNxModsBtn_)
                    : (rightTarget
                           ? rightTarget
                           : static_cast<brls::View*>(collectionBtn_)));
        }

        if (ultraNxModsBtn_) {
            ultraNxModsBtn_->setCustomNavigationRoute(
                brls::FocusDirection::LEFT,
                hasCollection
                    ? static_cast<brls::View*>(collectionBtn_)
                    : static_cast<brls::View*>(ultraNxModsBtn_));
            ultraNxModsBtn_->setCustomNavigationRoute(
                brls::FocusDirection::UP,
                hasFavorite
                    ? static_cast<brls::View*>(favorite_)
                    : (hasUninstall
                           ? static_cast<brls::View*>(uninstallBtn_)
                           : static_cast<brls::View*>(secondary_)));
            ultraNxModsBtn_->setCustomNavigationRoute(
                brls::FocusDirection::RIGHT,
                rightTarget ? rightTarget
                            : static_cast<brls::View*>(ultraNxModsBtn_));
        }

        if (firstScreenshot_) {
            brls::View* leftTarget =
                hasMods
                    ? static_cast<brls::View*>(ultraNxModsBtn_)
                    : (hasCollection
                           ? static_cast<brls::View*>(collectionBtn_)
                           : (hasFavorite
                                  ? static_cast<brls::View*>(favorite_)
                                  : (hasUninstall
                                         ? static_cast<brls::View*>(uninstallBtn_)
                                         : static_cast<brls::View*>(secondary_))));
            firstScreenshot_->setCustomNavigationRoute(
                brls::FocusDirection::LEFT, leftTarget);
        }
    }

    // The glyph never changes \u2014 an outline star (U+2606) is not exercised by
    // any PC test baseline, so there is no evidence the console shared font
    // carries it. State rides on the fill instead, the same way the catalog
    // header's \u2605 filter chip reads as on/off.
    void refreshFavoriteButton() {
        if (!favorite_)
            return;
        const bool starred = favorites_ &&
                             favorites_->contains(entry_.infoHash);
        const int state = starred ? 1 : 0;
        if (lastFavoriteStarred_ == state)
            return;
        lastFavoriteStarred_ = state;
        favorite_->setStyle(starred ? &brls::BUTTONSTYLE_PRIMARY
                                    : &brls::BUTTONSTYLE_DEFAULT);
    }

    static void setButtonStateIfChanged(brls::Button* button,
                                        brls::ButtonState state,
                                        int& cached) {
        if (!button)
            return;
        const int next = state == brls::ButtonState::ENABLED ? 1 : 0;
        if (cached == next)
            return;
        cached = next;
        button->setState(state);
    }

    // Reflect live task state on the buttons. Skipped while resolving so the
    // inline progress text isn't clobbered.
    void refreshButtons() {
        refreshFavoriteButton();
        refreshSourceBadges();
        if (busy_)
            return;
        const DownloadTask* task = currentTask();
        const SwitchDeploySnapshot deployState =
            deploy_ ? deploy_->snapshot() : SwitchDeploySnapshot{};
        const bool deploying = task && deployState.active() &&
                               deployState.taskId == task->id;
        if (wasDeploying_ && !deploying)
            receiptCacheValid_ = false;
        wasDeploying_ = deploying;
        if (task) {
            if (uninstallBtn_ &&
                brls::Application::getCurrentFocus() == uninstallBtn_)
                brls::Application::giveFocus(primary_);
            setVisibilityIfChanged(uninstallBtn_, brls::Visibility::GONE);
            updateActionNavigationRoutes();
            operationMessage_.clear();
            // O5: the button is the status surface — it stays vivid (enabled)
            // and shows a progress fill instead of greying out. Paused/Error
            // become an actionable "Resume".
            bool actionable = !deploying &&
                              (task->status == DownloadStatus::Paused ||
                               task->status == DownloadStatus::Error);
            if (actionable) {
                setTextIfChanged(primary_, tr("pipensx/common/resume"));
                primary_->setProgress(-1.0f);
            } else if (deploying) {
                const float fill = deployFill(deployState);
                setTextIfChanged(
                    primary_,
                    tr("pipensx/detail/status_installing", percentOf(fill)));
                primary_->setProgress(fill);
            } else {
                setTextIfChanged(primary_, installButtonLabel(*task));
                primary_->setProgress(progressForButton(*task));
            }
            setButtonStateIfChanged(primary_, brls::ButtonState::ENABLED,
                                    lastPrimaryState_);
            setTextIfChanged(secondary_, tr("pipensx/torrent/frame_title"));
            setButtonStateIfChanged(
                secondary_,
                (deploying || task->status == DownloadStatus::Committing)
                    ? brls::ButtonState::DISABLED
                    : brls::ButtonState::ENABLED,
                lastSecondaryState_);
            // B6: an install/update failure used to leave only the raw
            // backend line; append the actionable hint (mods / firmware /
            // sigpatches) so a post-update "won't boot" names the fix.
            if (task->status == DownloadStatus::Error && !task->error.empty())
                setTextIfChanged(
                    statusLabel_,
                    withUpdateFailureHint(task->error,
                                          task->observedRequiredSystemVersion,
                                          task->observedKeyGeneration));
            else if (task->status == DownloadStatus::Completed &&
                     (task->mode == TransferMode::DownloadOnly ||
                      task->mode == TransferMode::PortInstall))
                setTextIfChanged(statusLabel_,
                                 tr("pipensx/downloads/status_completed_saved"));
        } else {
            if (auto pending = currentPendingDebrid()) {
                if (uninstallBtn_ &&
                    brls::Application::getCurrentFocus() == uninstallBtn_)
                    brls::Application::giveFocus(primary_);
                setVisibilityIfChanged(uninstallBtn_, brls::Visibility::GONE);
                updateActionNavigationRoutes();
                const char* providerName =
                    debridProviderName(pending->provider);
                if (pending->ready) {
                    setTextIfChanged(primary_,
                                     tr("pipensx/debrid/continue_cached"));
                    primary_->setProgress(-1.0f);
                    setTextIfChanged(
                        statusLabel_,
                        !operationMessage_.empty()
                            ? operationMessage_
                            : tr("pipensx/debrid/cached_ready_status",
                                 providerName));
                } else {
                    const float frac = std::clamp(
                        static_cast<float>(pending->progress), 0.0f, 1.0f);
                    const int pct = percentOf(frac);
                    setTextIfChanged(
                        primary_,
                        tr("pipensx/debrid/caching_button", pct));
                    primary_->setProgress(frac);
                    setTextIfChanged(
                        statusLabel_,
                        !operationMessage_.empty()
                            ? operationMessage_
                            : tr("pipensx/debrid/caching_status",
                                 providerName, pct));
                }
                setButtonStateIfChanged(primary_, brls::ButtonState::ENABLED,
                                        lastPrimaryState_);
                setTextIfChanged(secondary_, tr("pipensx/torrent/frame_title"));
                setButtonStateIfChanged(secondary_, brls::ButtonState::ENABLED,
                                        lastSecondaryState_);
                return;
            }
            ensureInstalledCache();
            const bool isArchived = cachedTitleArchived_;
            const bool isInstalled = cachedTitleInstalled_;
            const bool canRemove = canUninstallCurrent();
            const bool showRemove = canRemove && !busy_ && !uninstallInFlight_;
            if (uninstallBtn_) {
                if (!showRemove && brls::Application::getCurrentFocus() == uninstallBtn_)
                    brls::Application::giveFocus(primary_);
                setVisibilityIfChanged(uninstallBtn_,
                                       showRemove ? brls::Visibility::VISIBLE
                                                  : brls::Visibility::GONE);
                updateActionNavigationRoutes();
                setButtonStateIfChanged(
                    uninstallBtn_,
                    uninstallInFlight_ ? brls::ButtonState::DISABLED
                                       : brls::ButtonState::ENABLED,
                    lastUninstallState_);
            }
            setTextIfChanged(primary_, tr(isArchived
                ? "pipensx/installed/restore_action"
                : (isInstalled ? "pipensx/detail/install_extras"
                               : "pipensx/common/install")));
            primary_->setProgress(-1.0f);
            setButtonStateIfChanged(
                primary_,
                uninstallInFlight_ ? brls::ButtonState::DISABLED
                                   : brls::ButtonState::ENABLED,
                lastPrimaryState_);
            setTextIfChanged(secondary_, tr(showRemove ? "pipensx/torrent/files_short"
                                                       : "pipensx/torrent/frame_title"));
            setButtonStateIfChanged(
                secondary_,
                uninstallInFlight_ ? brls::ButtonState::DISABLED
                                   : brls::ButtonState::ENABLED,
                lastSecondaryState_);
            if (!operationMessage_.empty())
                setTextIfChanged(statusLabel_, operationMessage_);
            else if (isArchived)
                setTextIfChanged(statusLabel_,
                                 tr("pipensx/installed/archived_detail_hint"));
            else if (isInstalled) {
                const std::string latestXyz =
                    formatTitleVersion(latestVersionForEntry());
                if (!latestXyz.empty() &&
                    titleVersionIsNewer(latestVersionForEntry(),
                                        cachedInstalledVersion_))
                    setTextIfChanged(
                        statusLabel_,
                        tr("pipensx/detail/update_available_hint", latestXyz));
                else
                    setTextIfChanged(statusLabel_,
                                     tr("pipensx/detail/installed_hint"));
            } else {
                setTextIfChanged(statusLabel_, "");
            }
        }
    }

    void refreshSourceBadges() {
        if (!sourceBadgesRow_)
            return;
        const bool showUnx = ultraNxAvailable();
        if (ultraNxPill_ && ultraNxPillLabel_) {
            setVisibilityIfChanged(ultraNxPill_,
                                   showUnx ? brls::Visibility::VISIBLE
                                           : brls::Visibility::GONE);
            if (showUnx) {
                const bool authed = ultraNxAuthenticated();
                const NVGcolor col = authed ? theme::success() : theme::warning();
                ultraNxPill_->setBackgroundColor(
                    nvgRGBAf(col.r, col.g, col.b, 0.16f));
                ultraNxPill_->setBorderColor(
                    nvgRGBAf(col.r, col.g, col.b, 0.50f));
                ultraNxPillLabel_->setTextColor(col);
                const bool bgHome = authed && settings_ && nativeHosAvailable() &&
                                    settings_->get().nativeBackgroundInstall &&
                                    !entry_.isAutorun();
                setTextIfChanged(
                    ultraNxPillLabel_,
                    tr(authed
                           ? (bgHome
                                  ? "pipensx/detail/ultranx_pill_home"
                                  : "pipensx/detail/ultranx_pill_ready")
                           : "pipensx/detail/ultranx_pill_signin"));
            }
        }
        const std::string hint = activeSourceSummaryHint();
        const bool showChip = !hint.empty();
        if (sourceChip_ && sourceChipLabel_) {
            setVisibilityIfChanged(sourceChip_,
                                   showChip ? brls::Visibility::VISIBLE
                                            : brls::Visibility::GONE);
            if (showChip)
                setTextIfChanged(sourceChipLabel_, hint);
        }
        setVisibilityIfChanged(sourceBadgesRow_,
                               (showUnx || showChip)
                                   ? brls::Visibility::VISIBLE
                                   : brls::Visibility::GONE);
        refreshSecondaryActionRow();
    }

    std::string activeSourceSummaryHint() const {
        if (!settings_)
            return {};
        InstallSourceContext ctx;
        ctx.settings = settings_->get();
        if (!nativeHosAvailable()) ctx.settings.nativeBackgroundInstall = false;
        ctx.eshopMode = isEshopAppletMode();
        ctx.forcePicker = false;
        ctx.hasTitleId = !titleId_.empty();
        ctx.isAutorun = entry_.isAutorun();
        ctx.hasCatalogTorrent = !entry_.infoHash.empty() && !entry_.isUltraNxSynthetic();
        ctx.ultraNxAvailableForTitle = ultraNxAvailable();
        ctx.ultraNxAuthenticated = ultraNxAuthenticated();
        const InstallSourcePlan plan = planInstallSources(ctx);
        if (plan.options.empty()) {
            if (plan.needsUltraNxSignIn)
                return tr("pipensx/detail/source_hint_ultranx_signin");
            return {};
        }
        const bool showMode = !ctx.eshopMode && plan.hasEshopOption();
        if (plan.options.size() == 1) {
            return tr("pipensx/detail/source_hint_single",
                      formatInstallSourceOptionLabel(plan.options.front(),
                                                     showMode));
        }
        return tr("pipensx/detail/source_hint_multi", plan.options.size());
    }

    void onPrimary() {
        if (busy_)
            return;
        if (isEshopAppletMode()) {
            const GameMetadata* meta =
                metadata_ ? metadata_->findByInfoHash(entry_.infoHash, titleId_)
                          : nullptr;
            if (entry_.isAutorun() || !catalogEntryIsGame(entry_, meta) ||
                titleId_.empty()) {
                showFullAppOnlyDialog();
                return;
            }
            chooseSourceAndStart(/*forcePicker=*/false);
            return;
        }
        const DownloadTask* task = currentTask();
        if (task) {
            if (task->status == DownloadStatus::Paused ||
                task->status == DownloadStatus::Error)
                manager_->resume(task->id);
            else if (task->status == DownloadStatus::Completed &&
                     (task->mode == TransferMode::DownloadOnly ||
                      task->mode == TransferMode::PortInstall) &&
                     taskHasPortOrArchiveFiles(manager_->rootPath(), *task)) {
                const std::string taskId = task->id;
                openPortNoticeDialog([this, taskId] {
                    brls::Application::pushActivity(
                        new DetailsActivity(taskId, manager_, deploy_, settings_));
                });
            } else
                // O5: tapping the live status button opens the download details.
                brls::Application::pushActivity(
                    new DetailsActivity(task->id, manager_, deploy_, settings_));
            return;
        }
        if (entry_.isAutorun()) {
            const std::string sdRoot = autorun_ ? autorun_->sdRoot() : "sdmc:";
            if (!isAutorunInstalled(sdRoot)) {
                auto* dialog = new brls::Dialog(
                    tr("pipensx/autorun/runtime_required_desc"));
                dialog->addButton(tr("pipensx/autorun/install_runtime"), [this] {
                    setBusy(true);
                    cancelled_->store(false);
                    primary_->setText(tr("pipensx/autorun/runtime_checking"));
                    primary_->setProgress(0.0f);
                    setButtonStateIfChanged(primary_, brls::ButtonState::DISABLED,
                                            lastPrimaryState_);
                    setButtonStateIfChanged(secondary_, brls::ButtonState::DISABLED,
                                            lastSecondaryState_);
                    auto alive = alive_;
                    auto cancelled = cancelled_;
                    AutorunService* autorun = autorun_;
                    brls::async([this, alive, autorun, cancelled] {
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
                                : (total ? tr("pipensx/autorun/runtime_downloading", percentOf(fill))
                                         : tr("pipensx/autorun/runtime_downloading_bytes", current / (1024 * 1024)));
                            if (!phaseChanged && text == throttle->lastText)
                                return;
                            throttle->hasLast = true;
                            throttle->lastExtracting = extracting;
                            throttle->lastSyncMs = now;
                            throttle->lastText = text;
                            brls::sync([this, alive, fill, text] {
                                if (!alive->load()) return;
                                setTextIfChanged(primary_, text);
                                primary_->setProgress(fill);
                                setTextIfChanged(statusLabel_, text + tr("pipensx/detail/cancel_hint"));
                            });
                        };
                        std::string error;
                        bool ok = false;
                        if (autorun) {
                            AutorunUpdateCheck check = autorun->checkForUpdates();
                            if (check.ok && !check.release.archiveUrl.empty()) {
                                ok = autorun->downloadAndInstallRuntime(check.release, error, *cancelled,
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
                        brls::sync([this, alive, ok, error] {
                            if (!alive->load())
                                return;
                            setBusy(false);
                            refreshButtons();
                            if (ok) {
                                operationMessage_ = tr("pipensx/autorun/runtime_installed");
                                statusLabel_->setText(operationMessage_);
                                brls::Application::notify(tr("pipensx/autorun/runtime_installed"));
                            } else {
                                operationMessage_ = tr("pipensx/autorun/runtime_install_failed", error);
                                statusLabel_->setText(operationMessage_);
                                brls::Application::notify(operationMessage_);
                            }
                        });
                    });
                });
                dialog->addButton(tr("pipensx/common/cancel"), [] {});
                dialog->open();
                return;
            }
        }
        if (auto pending = currentPendingDebrid(); pending && !pending->ready) {
            refreshPendingDebridStatus(true);
            return;
        }
        // One-tap install: resolve, then queue silently (picker only on Select files).
        chooseSourceAndStart(false);
    }

    void onSecondary() {
        if (busy_)
            return;
        if (isEshopAppletMode()) {
            showFullAppOnlyDialog();
            return;
        }
        const DownloadTask* task = currentTask();
        const SwitchDeploySnapshot deployState =
            deploy_ ? deploy_->snapshot() : SwitchDeploySnapshot{};
        const bool deploying = task && deployState.active() &&
                               deployState.taskId == task->id;
        if (task && (deploying || task->status == DownloadStatus::Committing))
            return;
        // Select files: always open the per-file picker after resolve.
        chooseSourceAndStart(true);
    }

    bool ultraNxAvailable() const {
        return settings_ && settings_->get().ultraNxEnabled && ultraNxIndex_ &&
               !titleId_.empty() && ultraNxIndex_->hasTitle(titleId_);
    }

    bool ultraNxAuthenticated() const {
        return settings_ && settings_->get().hasUltraNxAuth();
    }

    size_t ultraNxModCount() const {
        if (!ultraNxAvailable() || !ultraNxIndex_)
            return 0;
        auto found = ultraNxIndex_->find(titleId_);
        return found ? found->mods.size() : 0;
    }

    bool nativeUltraNxBgAvailable() const {
        return settings_ && nativeHosAvailable() &&
               settings_->get().nativeBackgroundInstall &&
               ultraNxAvailable() && ultraNxAuthenticated() &&
               !entry_.isAutorun() && !titleId_.empty();
    }

    void onUltraNxMods() {
        if (busy_ || !ultraNxAvailable() || !ultraNxIndex_)
            return;
        if (!ultraNxAuthenticated()) {
            promptUltraNxSignIn();
            return;
        }
        auto found = ultraNxIndex_->find(titleId_);
        if (!found)
            return;
        ensureInstalledCache();
        const bool isInstalled = cachedTitleHasBase_ && !cachedTitleArchived_;
        const bool bgAvail = nativeUltraNxBgAvailable();
        auto alive = alive_;
        auto onQueued = [this, alive] {
            if (!alive->load())
                return;
            refreshButtons();
            if (onChange_)
                onChange_();
        };
        auto onStartBg = [this, alive] {
            if (alive->load())
                startNativeUltraNxInstall();
        };
        brls::Application::pushActivity(new UltraNxFilePickerActivity(
            titleId_, presentation_.title, *found, manager_,
            std::move(onQueued), isInstalled, UltraNxPickerMode::ModsOnly,
            bgAvail, std::move(onStartBg)));
    }

    void startNativeUltraNxInstall(bool ignoreHosWarning = false) {
        if (busy_ || !settings_ || !ultraNxIndex_)
            return;
        auto found = ultraNxIndex_->find(titleId_);
        if (!found)
            return;
        ensureInstalledCache();
        const bool updateOnly = cachedTitleHasBase_ && !cachedTitleArchived_;
        const AppSettingsData values = settings_->get();
        NativeUltraNxHandoffRequest req;
        req.creds.deviceToken = values.ultraNxDeviceToken;
        req.creds.deviceSn = values.ultraNxDeviceSn;
        req.game = *found;
        req.baseTitleId = titleId_;
        req.updateOnly = updateOnly;
        req.installLocation = values.installLocation;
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

        setBusy(true);
        operationMessage_.clear();
        cancelled_->store(false);
        setButtonStateIfChanged(primary_, brls::ButtonState::DISABLED,
                                lastPrimaryState_);
        setButtonStateIfChanged(secondary_, brls::ButtonState::DISABLED,
                                lastSecondaryState_);
        primary_->setText(tr("pipensx/native_install/button_preparing"));
        statusLabel_->setText(tr("pipensx/native_install/stage_fetching") +
                              tr("pipensx/detail/cancel_hint"));

        auto cancelled = cancelled_;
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
                    if (alive->load() && busy_) {
                        primary_->setText(
                            tr("pipensx/native_install/button_preparing"));
                        statusLabel_->setText(
                            text + tr("pipensx/detail/cancel_hint"));
                    }
                });
            };
            NativeHandoffResult res;
            try {
                res = svc.handoffUltraNx(req, *cancelled, onStage);
            } catch (const std::bad_alloc&) {
                res.ok = false;
                res.error = "Not enough memory in eShop mode. Try full pipensx.";
            } catch (const std::exception& e) {
                res.ok = false;
                res.error = e.what();
            }
            brls::sync([this, alive, res = std::move(res)]() mutable {
                if (!alive->load())
                    return;
                setBusy(false);
                if (res.ok) {
                    operationMessage_ = tr(
                        res.updateOnly
                            ? "pipensx/native_install/handoff_update_started"
                            : "pipensx/native_install/handoff_install_started");
                    refreshButtons();
                    showNativeHandoffStartedDialog(res.updateOnly);
                } else if (res.windowTooLarge) {
                    operationMessage_.clear();
                    refreshButtons();
                    offerForegroundInstall([this, alive] {
                        if (alive->load()) launchUltraNx(false);
                    });
                } else {
                    operationMessage_ = res.error.empty()
                        ? tr("pipensx/native_install/handoff_failed")
                        : res.error;
                    refreshButtons();
                    if (!handleNativeHandoffHosResult(res, [this, alive] {
                            if (alive->load())
                                startNativeUltraNxInstall(
                                    /*ignoreHosWarning=*/true);
                        })) {
                        brls::Application::notify(operationMessage_);
                    }
                }
            });
        });
    }

    void launchUltraNx(bool forcePicker) {
        if (!ultraNxIndex_)
            return;
        auto found = ultraNxIndex_->find(titleId_);
        if (!found)
            return;
        auto onQueued = [this, alive = alive_] {
            if (!alive->load())
                return;
            refreshButtons();
            if (onChange_)
                onChange_();
        };
        if (forcePicker) {
            if (!settings_ || !settings_->get().ultraNxEnabled) {
                brls::Application::notify(tr("pipensx/ultranx/sign_in_required"));
                return;
            }
            const AppSettingsData vals = settings_->get();
            if (!vals.hasUltraNxAuth()) {
                brls::Application::notify(tr("pipensx/ultranx/sign_in_required"));
                return;
            }
            ensureInstalledCache();
            const bool isInstalled = cachedTitleHasBase_ && !cachedTitleArchived_;
            const bool bgAvail = nativeUltraNxBgAvailable();
            auto alive = alive_;
            auto onStartBg = [this, alive] {
                if (alive->load())
                    startNativeUltraNxInstall();
            };
            brls::Application::pushActivity(new UltraNxFilePickerActivity(
                titleId_, presentation_.title, *found, manager_,
                std::move(onQueued), isInstalled, UltraNxPickerMode::AllFiles,
                bgAvail, std::move(onStartBg)));
        } else {
            enqueueUltraNxDefaultInstall(
                titleId_, presentation_.title, *found, manager_, settings_,
                std::move(onQueued));
        }
    }

    bool nativeBackgroundAvailable() const {
        return settings_ &&
               nativeHosAvailable() &&
               settings_->get().nativeBackgroundInstall &&
               !settings_->get().torrserverUrl.empty() &&
               !titleId_.empty() &&
               !entry_.isAutorun() &&
               !entry_.infoHash.empty() &&
               !entry_.isUltraNxSynthetic();
    }

    void startNativeBackgroundInstall(bool ignoreHosWarning = false) {
        if (busy_ || !settings_)
            return;
        ensureInstalledCache();
        const bool updateOnly = cachedTitleHasBase_ && !cachedTitleArchived_;
        const AppSettingsData values = settings_->get();
        NativeHandoffRequest req;
        req.torrserverUrl = values.torrserverUrl;
        req.magnetUri = entry_.magnetUri;
        req.infoHash = catalogLower(entry_.infoHash);
        req.baseTitleId = titleId_;
        req.updateOnly = updateOnly;
        req.targetPatchVersion = latestVersionForEntry();
        req.installLocation = values.installLocation;
        req.ignoreHosWarning = ignoreHosWarning;

        setBusy(true);
        operationMessage_.clear();
        cancelled_->store(false);
        setButtonStateIfChanged(primary_, brls::ButtonState::DISABLED,
                                lastPrimaryState_);
        setButtonStateIfChanged(secondary_, brls::ButtonState::DISABLED,
                                lastSecondaryState_);
        primary_->setText(tr("pipensx/native_install/button_preparing"));
        statusLabel_->setText(tr("pipensx/native_install/stage_submitting") +
                              tr("pipensx/detail/cancel_hint"));

        auto alive = alive_;
        auto cancelled = cancelled_;
        brls::async([this, alive, cancelled, req = std::move(req)] {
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
                    if (alive->load() && busy_) {
                        primary_->setText(
                            tr("pipensx/native_install/button_preparing"));
                        statusLabel_->setText(
                            text + tr("pipensx/detail/cancel_hint"));
                    }
                });
            };
            NativeHandoffResult res;
            try {
                res = svc.handoff(req, *cancelled, onStage);
            } catch (const std::bad_alloc&) {
                res.ok = false;
                res.error = "Not enough memory in eShop mode. Try full pipensx.";
            } catch (const std::exception& e) {
                res.ok = false;
                res.error = e.what();
            }
            brls::sync([this, alive, res = std::move(res)]() mutable {
                if (!alive->load())
                    return;
                setBusy(false);
                if (res.ok) {
                    operationMessage_ = tr(
                        res.updateOnly
                            ? "pipensx/native_install/handoff_update_started"
                            : "pipensx/native_install/handoff_install_started");
                    refreshButtons();
                    showNativeHandoffStartedDialog(res.updateOnly);
                } else if (res.windowTooLarge) {
                    operationMessage_.clear();
                    refreshButtons();
                    offerForegroundInstall([this, alive] {
                        if (alive->load()) startInstall(false);
                    });
                } else {
                    operationMessage_ = res.error.empty()
                        ? tr("pipensx/native_install/handoff_failed")
                        : res.error;
                    refreshButtons();
                    if (!handleNativeHandoffHosResult(res, [this, alive] {
                            if (alive->load())
                                startNativeBackgroundInstall(
                                    /*ignoreHosWarning=*/true);
                        })) {
                        brls::Application::notify(operationMessage_);
                    }
                }
            });
        });
    }

    void executeInstallSourceAction(InstallSourceAction action,
                                    bool forcePicker) {
        const uint32_t notedHos = parseRequiredHosFromNote(entry_.performance);
        const bool isEshopBg =
            action == InstallSourceAction::NativeEshopUltraNx ||
            action == InstallSourceAction::NativeEshopTorrServer;
        auto alive = alive_;
        checkHosCompatibilityAndProceed(
            notedHos, /*ncaKeyGeneration=*/0, isEshopBg,
            [this, alive, action, forcePicker] {
                if (!alive->load())
                    return;
                switch (action) {
                    case InstallSourceAction::NativeEshopUltraNx:
                        startNativeUltraNxInstall();
                        break;
                    case InstallSourceAction::NativeEshopTorrServer:
                        startNativeBackgroundInstall();
                        break;
                    case InstallSourceAction::InAppUltraNx:
                        launchUltraNx(forcePicker);
                        break;
                    case InstallSourceAction::InAppPrimary:
                        startInstall(forcePicker);
                        break;
                }
            });
    }

    void promptUltraNxSignIn() {
        auto alive = alive_;
        auto* dlg = new brls::Dialog(tr("pipensx/ultranx/sign_in_prompt_body"));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/ultranx/sign_in_button"), [this, alive] {
            if (!alive->load() || !settings_)
                return;
            brls::Application::pushActivity(new UltraNxAccountActivity(
                settings_, manager_, ultraNxIndex_,
                [this, alive] {
                    if (!alive->load())
                        return;
                    refreshButtons();
                    if (onChange_)
                        onChange_();
                },
                /*closeOnSignIn=*/true));
        });
        dlg->open();
    }

    void chooseSourceAndStart(bool forcePicker) {
        InstallSourceContext ctx;
        if (settings_)
            ctx.settings = settings_->get();
        if (!nativeHosAvailable()) ctx.settings.nativeBackgroundInstall = false;
        ctx.eshopMode = isEshopAppletMode();
        ctx.forcePicker = forcePicker;
        ctx.hasTitleId = !titleId_.empty();
        ctx.isAutorun = entry_.isAutorun();
        ctx.hasCatalogTorrent = !entry_.infoHash.empty() && !entry_.isUltraNxSynthetic();
        ctx.ultraNxAvailableForTitle = ultraNxAvailable();
        ctx.ultraNxAuthenticated = ultraNxAuthenticated();

        const InstallSourcePlan plan = planInstallSources(ctx);
        if (plan.options.empty()) {
            switch (plan.emptyReason()) {
                case InstallSourceEmptyReason::NeedsUltraNxSignIn:
                    promptUltraNxSignIn();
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
                    break;
            }
            return;
        }
        if (plan.options.size() == 1) {
            const auto& single = plan.options.front();
            if (single.requiresSignIn) {
                promptUltraNxSignIn();
                return;
            }
            executeInstallSourceAction(single.action, forcePicker);
            return;
        }

        const bool showDeliveryMode = !ctx.eshopMode && plan.hasEshopOption();
        auto alive = alive_;
        showInstallSourceChooser(
            tr("pipensx/ultranx/choose_source_question"),
            detailPageTitle(presentation_.title),
            plan,
            showDeliveryMode,
            [this, alive, forcePicker](const InstallSourceOption& chosen) {
                if (!alive->load())
                    return;
                if (chosen.requiresSignIn) {
                    promptUltraNxSignIn();
                    return;
                }
                executeInstallSourceAction(chosen.action, forcePicker);
            });
    }

    // One-tap: resolve the magnet inline, then import immediately (no second
    // dialog) unless forcePicker is set (the "Select files" path), which always
    // opens the per-file selection screen after resolve.
    void startInstall(bool forcePicker) {
        if (busy_)
            return;
        if (debridModeActive(settings_)) {
            startDebridInstall(TransferMode::StreamInstall, forcePicker);
            return;
        }
        setBusy(true);
        operationMessage_.clear();
        cancelled_->store(false);
        setButtonStateIfChanged(primary_, brls::ButtonState::DISABLED,
                                lastPrimaryState_);
        setButtonStateIfChanged(secondary_, brls::ButtonState::DISABLED,
                                lastSecondaryState_);
        primary_->setText(tr("pipensx/detail/resolving"));
        statusLabel_->setText(tr("pipensx/detail/finding_peers") +
                              tr("pipensx/detail/cancel_hint"));

        auto alive = alive_;
        auto cancelled = cancelled_;
        const std::string rootPath = manager_->rootPath();
        const std::string lowerHash = catalogLower(entry_.infoHash);
        const DownloadTask* existing = currentTask();
        std::string existingHint =
            (existing && !existing->metainfoPath.empty())
                ? existing->metainfoPath
                : std::string();
        uint32_t serial = gCatalogTempSerial.fetch_add(1);
        std::string tmp = rootPath + "/_catalog_tmp_" + lowerHash + "_" +
                          std::to_string(serial) + ".torrent";
        std::string magnet = entry_.magnetUri;
        std::vector<uint8_t> infoDict = entry_.infoDict;
        uint64_t startedMs = now_ms();
        brls::async([this, alive, cancelled, rootPath, lowerHash, existingHint,
                     magnet, infoDict, tmp, forcePicker, startedMs] {
            std::string existingMetainfo;
            if (!existingHint.empty() &&
                ::access(existingHint.c_str(), R_OK) == 0) {
                existingMetainfo = existingHint;
            } else {
                for (int s = 0; s < 10; ++s) {
                    std::string candidate = rootPath + "/_catalog_tmp_" +
                                            lowerHash + "_" +
                                            std::to_string(s) + ".torrent";
                    if (::access(candidate.c_str(), R_OK) == 0) {
                        existingMetainfo = std::move(candidate);
                        break;
                    }
                }
            }

            std::string err;
            std::vector<uint8_t> initialPeers;
            bool ok = false;
            if (!existingMetainfo.empty() &&
                copyMetainfoFile(existingMetainfo, tmp)) {
                ok = true;
            } else {
                MagnetResolver resolver;
                auto progress = [this, alive, last = std::string()](
                                    const pipensx::MagnetProgress& p) mutable {
                    std::string text;
                    switch (p.stage) {
                        case pipensx::MagnetProgress::Stage::FindingPeers:
                            text = tr("pipensx/detail/finding_peers");
                            break;
                        case pipensx::MagnetProgress::Stage::Connecting:
                            text = tr("pipensx/detail/contacting_peer",
                                      p.peerIndex, p.peerCount);
                            break;
                        case pipensx::MagnetProgress::Stage::FetchingMetadata:
                            text = tr("pipensx/detail/fetching_metadata",
                                      p.completedPieces, p.totalPieces);
                            break;
                        case pipensx::MagnetProgress::Stage::Validating:
                            text = tr("pipensx/detail/validating");
                            break;
                    }
                    if (text == last)
                        return;
                    last = text;
                    brls::sync([this, alive, text] {
                        if (alive->load() && busy_) {
                            primary_->setText(text);
                            statusLabel_->setText(
                                text + tr("pipensx/detail/cancel_hint"));
                        }
                    });
                };
                ok = resolver.resolveToFile(
                    magnet, tmp, *cancelled, progress, err, &initialPeers,
                    infoDict.empty() ? nullptr : &infoDict);
                telemetry_log("magnet", lowerHash.c_str(),
                              "event=resolve ok=%d cancelled=%d "
                              "duration_ms=%llu verified_peers=%u",
                              ok ? 1 : 0, cancelled->load() ? 1 : 0,
                              (unsigned long long)(now_ms() - startedMs),
                              static_cast<unsigned>(initialPeers.size() / 6));
            }

            pipensx::TorrentPreview preview;
            std::string previewError;
            bool previewOk = false;
            if (ok)
                previewOk = DownloadManager::previewTorrent(tmp, preview,
                                                            previewError);

            brls::sync([this, alive, ok, err = std::move(err), previewOk,
                        previewError = std::move(previewError),
                        preview = std::move(preview), tmp, forcePicker,
                        initialPeers = std::move(initialPeers)]() mutable {
                if (!alive->load()) {
                    ::unlink(tmp.c_str());
                    return;
                }
                setBusy(false);
                std::string hash = catalogLower(entry_.infoHash);
                if (!ok) {
                    std::string reason = classifyResolveFailure(err);
                    if (onFailure_)
                        onFailure_(hash, reason);
                    diagnostic_error("magnet", hash.c_str(), "error=%s",
                                     err.c_str());
                    operationMessage_ = reason;
                    refreshButtons();
                    brls::Application::notify(err);
                    ::unlink(tmp.c_str());
                    return;
                }
                if (onFailure_)
                    onFailure_(hash, "");  // clear stale failure
                if (!previewOk) {
                    diagnostic_error("catalog", "preview", "error=%s",
                                     previewError.c_str());
                    operationMessage_ = previewError;
                    refreshButtons();
                    brls::Application::notify(previewError);
                    ::unlink(tmp.c_str());
                    return;
                }
                finishImport(tmp, std::move(preview), forcePicker,
                             std::move(initialPeers));
            });
        });
    }

    struct PortImportPending {
        std::string torrentPath;
        TorrentPreview preview;
        std::vector<uint8_t> peers;
        DebridImport debrid;
        bool debridMode = false;
        DebridProviderKind providerKind = DebridProviderKind::TorBox;
        std::string debridKey;
        std::string debridId;
        bool reusedExisting = false;
        DebridInfo debridInfo;
        std::string title;
    };

    static std::string portLayoutStatus(const TorrentPreview& preview) {
        return torrentHasLayeredFsPayload(preview)
            ? tr("pipensx/port_install/layout_layered")
            : torrentPortLayoutDetected(preview)
                ? tr("pipensx/port_install/layout_detected")
                : tr("pipensx/port_install/layout_missing");
    }

    void beginResolvedPortInstall(
        std::shared_ptr<PortImportPending> pending) {
        if (!pending)
            return;
        setBusy(true);
        operationMessage_.clear();
        cancelled_->store(false);
        auto host = std::make_shared<PortInstallDialogHost>();
        auto alive = alive_;
        auto cancelled = cancelled_;
        DownloadManager* manager = manager_;
        const bool keepUncached = settings_ && settings_->get().keepUncachedDebrid;
        *host = openPortInstallDialog(
            [this, alive, pending] {
                if (!alive->load())
                    return;
                finishPortImport(*pending, true);
            },
            [this, alive, pending] {
                if (alive->load()) finishPortImport(*pending, false);
            },
            [this, alive, cancelled, pending, manager, keepUncached] {
                cancelled->store(true);
                if (!pending->torrentPath.empty())
                    ::unlink(pending->torrentPath.c_str());
                if (pending->debridMode && !pending->debridId.empty()) {
                    retainOrRemoveDebridTransfer(
                        manager, keepUncached, pending->reusedExisting,
                        pending->providerKind, pending->debridKey,
                        pending->debridId, pending->debrid.infoHash,
                        pending->title, pending->debridInfo);
                }
                if (alive->load()) {
                    setBusy(false);
                    refreshButtons();
                }
            });
        setPortInstallReady(*host, portLayoutStatus(pending->preview));
    }

    void finishPortImport(PortImportPending& pending, bool automatic) {
        std::vector<uint8_t> mask =
            automatic ? selectPortInstallActions(pending.preview)
                      : std::vector<uint8_t>(pending.preview.files.size(),
                                            static_cast<uint8_t>(FileAction::Download));
        std::string id;
        std::string err;
        bool ok = false;
        if (pending.debridMode) {
            pending.debrid.fileSelection = mask;
            pending.debrid.packageCount = 0;
            for (size_t i = 0; i < mask.size() &&
                               i < pending.preview.files.size(); ++i) {
                if (pending.preview.files[i].package &&
                    mask[i] != static_cast<uint8_t>(FileAction::Skip))
                    ++pending.debrid.packageCount;
            }
            pending.debrid.mode = automatic ? TransferMode::PortInstall : TransferMode::DownloadOnly;
            if (!automatic) pending.debrid.packageCount = 0;
            ok = manager_->importDebrid(pending.debrid, id, err);
            if (!ok && !pending.debridId.empty()) {
                retainOrRemoveDebridTransfer(
                    manager_,
                    settings_ && settings_->get().keepUncachedDebrid,
                    pending.reusedExisting, pending.providerKind,
                    pending.debridKey, pending.debridId,
                    pending.debrid.infoHash, pending.title,
                    pending.debridInfo);
            }
        } else {
            ok = manager_->importTorrentActions(pending.torrentPath, mask, id,
                                                err, pending.peers);
            ::unlink(pending.torrentPath.c_str());
            pending.torrentPath.clear();
        }
        if (ok) {
            if (automatic && deploy_)
                deploy_->armAutoCopy(id);
            const auto message = tr(automatic ? "pipensx/port_install/queued"
                                              : "pipensx/port_install/download_queued");
            statusLabel_->setText(message);
            brls::Application::notify(message);
            if (onChange_)
                onChange_();
        } else if (catalogLower(err).find("already in the download manager") !=
                   std::string::npos) {
            if (automatic && deploy_)
                deploy_->armAutoCopy(catalogLower(entry_.infoHash));
            statusLabel_->setText(tr("pipensx/detail/already_in_downloads"));
            if (onChange_)
                onChange_();
        } else {
            operationMessage_ = err;
            brls::Application::notify(err.empty()
                ? tr("pipensx/detail/no_installable") : err);
        }
        setBusy(false);
        refreshButtons();
    }

    std::optional<PendingDebridEntry> currentPendingDebrid() const {
        if (!manager_ || !debridModeActive(settings_))
            return std::nullopt;
        return manager_->pendingDebrid().find(
            settings_->get().debridProvider, catalogLower(entry_.infoHash));
    }

    void refreshPendingDebridStatus(bool continueIfReady) {
        const auto pending = currentPendingDebrid();
        if (!pending) {
            if (continueIfReady)
                startDebridInstall(TransferMode::StreamInstall, false);
            return;
        }
        if (pendingQueryInFlight_) {
            if (continueIfReady) {
                pendingContinueRequested_ = true;
                statusLabel_->setText(tr("pipensx/debrid/validating"));
            }
            return;
        }
        const AppSettingsData values = settings_->get();
        const DebridProviderKind providerKind = pending->provider;
        const std::string key = debridKeyFor(values, providerKind);
        if (key.empty()) {
            if (continueIfReady)
                ensureDebridLinked(settings_, manager_);
            return;
        }
        pendingQueryInFlight_ = true;
        pendingContinueRequested_ = continueIfReady;
        if (continueIfReady)
            statusLabel_->setText(tr("pipensx/debrid/validating"));

        auto alive = alive_;
        const std::string hash = catalogLower(entry_.infoHash);
        const PendingDebridEntry snapshot = *pending;
        DownloadManager* manager = manager_;
        brls::async([this, alive, manager, providerKind, key, hash, snapshot] {
            DebridInfo info;
            std::string err;
            const bool ok = makeDebridProvider(providerKind, key)
                                ->fetchInfo(snapshot.debridId, info, err);
            brls::sync([this, alive, manager, providerKind, key, hash, snapshot,
                        ok, info = std::move(info),
                        err = std::move(err)]() mutable {
                if (!alive->load())
                    return;
                pendingQueryInFlight_ = false;
                const bool shouldContinue = pendingContinueRequested_;
                pendingContinueRequested_ = false;
                if (ok) {
                    if (info.phase == DebridInfo::Phase::Failed) {
                        std::string ignored;
                        manager->pendingDebrid().remove(
                            providerKind, hash, ignored);
                        removeDebridTransferAsync(
                            providerKind, key, snapshot.debridId);
                        observedPendingGeneration_ =
                            manager->pendingDebrid().generation();
                        operationMessage_ =
                            tr("pipensx/debrid/magnet_unavailable");
                        refreshButtons();
                        if (shouldContinue)
                            brls::Application::notify(operationMessage_);
                        return;
                    }
                    PendingDebridEntry updated = snapshot;
                    if (!info.name.empty())
                        updated.title = info.name;
                    updated.progress = info.progress;
                    updated.ready = info.phase == DebridInfo::Phase::Ready &&
                                    !info.files.empty();
                    std::string ignored;
                    manager->pendingDebrid().upsert(updated, ignored);
                    observedPendingGeneration_ =
                        manager->pendingDebrid().generation();
                    if (shouldContinue && updated.ready) {
                        operationMessage_.clear();
                        refreshButtons();
                        startDebridInstall(TransferMode::StreamInstall, false);
                        return;
                    }
                    operationMessage_.clear();
                    refreshButtons();
                    if (shouldContinue) {
                        brls::Application::notify(
                            tr("pipensx/debrid/caching_status",
                               debridProviderName(providerKind),
                               percentOf(static_cast<float>(
                                   updated.progress))));
                    }
                    return;
                }
                if (isDebridNotFoundError(err)) {
                    std::string ignored;
                    manager->pendingDebrid().remove(
                        providerKind, hash, ignored);
                    observedPendingGeneration_ =
                        manager->pendingDebrid().generation();
                    refreshButtons();
                    if (shouldContinue)
                        startDebridInstall(TransferMode::StreamInstall, false);
                    return;
                }
                if (shouldContinue) {
                    const std::string formatted =
                        formatDebridValidateError(err);
                    operationMessage_ = formatted;
                    refreshButtons();
                    brls::Application::notify(formatted);
                }
            });
        });
    }

    void startDebridInstall(TransferMode mode, bool forcePicker = false) {
        if (busy_ || !ensureDebridLinked(settings_, manager_))
            return;
        setBusy(true);
        cancelled_->store(false);
        setButtonStateIfChanged(primary_, brls::ButtonState::DISABLED,
                                lastPrimaryState_);
        setButtonStateIfChanged(secondary_, brls::ButtonState::DISABLED,
                                lastSecondaryState_);
        primary_->setText(tr("pipensx/debrid/submitting"));
        statusLabel_->setText(tr("pipensx/debrid/sending_magnet") +
                              tr("pipensx/detail/cancel_hint"));

        auto alive = alive_;
        auto cancelled = cancelled_;
        const AppSettingsData values = settings_->get();
        const DebridProviderKind providerKind = values.debridProvider;
        const bool keepUncached = values.keepUncachedDebrid;
        const std::string hash = catalogLower(entry_.infoHash);
        const auto existingPending =
            manager_->pendingDebrid().find(providerKind, hash);
        const std::string existingDebridId =
            existingPending ? existingPending->debridId : std::string();
        log_msg("[debrid-intent] source=switch phase=install-click hash=%s provider=%d\n",
                entry_.infoHash.c_str(), static_cast<int>(providerKind));
        const std::string key = activeDebridKey(values);
        const CatalogEntry entry = entry_;
        const std::string title = presentation_.title;
        DownloadManager* manager = manager_;
        const std::string root = manager_->rootPath();
        const uint32_t serial = gCatalogTempSerial.fetch_add(1);
        brls::async([this, alive, cancelled, manager, providerKind, key, entry,
                     hash, title, mode, forcePicker, root, serial, keepUncached,
                     existingDebridId] {
            auto provider = makeDebridProvider(providerKind, key);
            std::string debridId;
            std::string error;
            DebridInfo info;
            bool reusedExisting = false;
            const std::string tmp =
                root + "/_debrid_tmp_" + hash + "_" +
                std::to_string(serial) + ".torrent";
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(60);
            auto onStage = [this, alive](DebridCreateStage stage) {
                std::string text;
                switch (stage) {
                    case DebridCreateStage::FetchingTorrent:
                        text = tr("pipensx/debrid/fetching_torrent");
                        break;
                    case DebridCreateStage::UploadingTorrent:
                        text = tr("pipensx/debrid/submitting");
                        break;
                    case DebridCreateStage::SendingMagnet:
                    default:
                        text = tr("pipensx/debrid/sending_magnet");
                        break;
                }
                brls::sync([this, alive, text] {
                    if (alive->load() && busy_)
                        statusLabel_->setText(
                            text + tr("pipensx/detail/cancel_hint"));
                });
            };
            const bool ok = createDebridWithMetainfoFallback(
                *provider, entry.magnetUri, hash, entry.infoDict, tmp,
                *cancelled, deadline, debridId, info, error, onStage,
                keepUncached, existingDebridId, &reusedExisting);
            log_msg("[DEBUG-debrid-picker] create ok=%d id=%s files=%u\n",
                    ok ? 1 : 0, debridId.c_str(),
                    static_cast<unsigned>(info.files.size()));
            brls::sync([this, alive, cancelled, manager, ok, error, debridId,
                        info, entry, hash, title, providerKind, key, mode,
                        forcePicker, keepUncached, reusedExisting,
                        hadExisting = !existingDebridId.empty()] {
                auto makeAbandon = [manager, keepUncached, reusedExisting,
                                    providerKind, key, debridId, hash, title,
                                    info]() {
                    retainOrRemoveDebridTransfer(
                        manager, keepUncached, reusedExisting, providerKind,
                        key, debridId, hash, title, info);
                };
                if (!alive->load() || cancelled->load()) {
                    const bool retained = retainOrRemoveDebridTransfer(
                        manager, keepUncached, reusedExisting, providerKind,
                        key, debridId, hash, title, info);
                    if (retained && !reusedExisting) {
                        brls::Application::notify(
                            tr("pipensx/debrid/kept_on_exit",
                               debridProviderName(providerKind)));
                    }
                    if (alive->load()) {
                        operationMessage_.clear();
                        setBusy(false);
                        refreshButtons();
                    }
                    return;
                }
                setBusy(false);
                if (!ok) {
                    const bool retained = retainOrRemoveDebridTransfer(
                        manager, keepUncached, reusedExisting, providerKind,
                        key, debridId, hash, title, info);
                    if (!retained && hadExisting && isDebridNotFoundError(error)) {
                        std::string ignored;
                        manager->pendingDebrid().remove(
                            providerKind, hash, ignored);
                    }
                    if (retained) {
                        operationMessage_.clear();
                        refreshButtons();
                        brls::Application::notify(
                            tr("pipensx/debrid/kept_on_exit",
                               debridProviderName(providerKind)));
                    } else {
                        operationMessage_ = error.empty()
                            ? tr("pipensx/debrid/magnet_unavailable") : error;
                        refreshButtons();
                        brls::Application::notify(operationMessage_);
                    }
                    return;
                }
                DebridImport import;
                import.infoHash = hash;
                import.name = info.name.empty() ? entry.title : info.name;
                import.totalBytes = info.bytes ? info.bytes : entry.size;
                import.provider = providerKind;
                import.debridId = debridId;
                import.mode = mode;
                TorrentPreview layoutPreview = previewFromDebridFiles(
                    info, entry.title, entry.size);
                import.name = layoutPreview.name;
                import.totalBytes = layoutPreview.totalBytes;
                if (forcePicker && !layoutPreview.files.empty()) {
                    StreamSelection selection = settings_->get().streamSelection;
                    log_msg("[DEBUG-debrid-picker] push id=%s files=%u\n",
                            debridId.c_str(), layoutPreview.fileCount);
                    brls::Application::pushActivity(new TorrentSelectionActivity(
                        manager_, "", std::move(layoutPreview),
                        TransferMode::StreamInstall, selection, {}, import,
                        makeAbandon, deploy_, entry));
                    log_msg("[DEBUG-debrid-picker] push complete id=%s\n",
                            debridId.c_str());
                    return;
                }
                auto queueResolved = [this, alive, import, layoutPreview, entry,
                                      title, info, makeAbandon]() mutable {
                const OneTapPlan plan =
                    planCatalogOneTap(layoutPreview, oneTapContext());
                if (plan.mode == TransferMode::AutoRunInstall) {
                    import.fileSelection = plan.fileSelection;
                    import.packageCount = 0;
                    import.mode = TransferMode::AutoRunInstall;
                    if (entry.autorun)
                        import.autorunFolder = entry.autorun->targetFolder;
                    std::string id;
                    std::string importError;
                    if (!manager_->importDebrid(import, id, importError)) {
                        makeAbandon();
                        operationMessage_ = importError;
                        brls::Application::notify(importError);
                    } else {
                        if (entry.autorun) {
                            std::string profileError;
                            auto profile = *entry.autorun;
                            profile.coverUrl = presentation_.coverUrl;
                            saveAutorunProfile(manager_->rootPath(), id, profile, profileError);
                        }
                        if (deploy_)
                            deploy_->armAutoCopy(id);
                        statusLabel_->setText(tr("pipensx/autorun/queued"));
                        brls::Application::notify(tr("pipensx/autorun/queued"));
                        if (onChange_)
                            onChange_();
                    }
                    refreshButtons();
                    return;
                }
                if (plan.outcome == OneTapOutcome::QueuePort) {
                    auto pending = std::make_shared<PortImportPending>();
                    pending->debridMode = true;
                    pending->providerKind = import.provider;
                    pending->debridKey = activeDebridKey(settings_->get());
                    pending->debridId = import.debridId;
                    pending->reusedExisting = false;
                    pending->debridInfo = info;
                    pending->title = title;
                    pending->preview = std::move(layoutPreview);
                    pending->debrid = import;
                    pending->debrid.infoHash = catalogLower(entry.infoHash);
                    pending->debrid.name = pending->preview.name;
                    pending->debrid.totalBytes = pending->preview.totalBytes;
                    beginResolvedPortInstall(pending);
                    return;
                }
                if (plan.outcome == OneTapOutcome::NeedsChooser) {
                    operationMessage_ = oneTapBlockText(plan.block);
                    refreshButtons();
                    brls::Application::notify(operationMessage_);
                    brls::Application::pushActivity(new TorrentSelectionActivity(
                        manager_, "", std::move(layoutPreview),
                        plan.chooserMode, settings_->get().streamSelection, {},
                        import, makeAbandon, deploy_, entry));
                    return;
                }
                import.fileSelection = plan.fileSelection;
                import.packageCount = plan.packageCount;
                import.mode = plan.mode;
                const SkippedExtraNotice extrasNotice = plan.extras;
                std::string id;
                std::string importError;
                if (!manager_->importDebrid(import, id, importError)) {
                    makeAbandon();
                    operationMessage_ = importError;
                    brls::Application::notify(importError);
                } else {
                    if (!notifyExtrasSkipped(extrasNotice))
                        statusLabel_->setText(tr("pipensx/debrid/queued"));
                    if (onChange_)
                        onChange_();
                }
                refreshButtons();
                };
                if (!entry.isAutorun() &&
                    torrentHasAmbiguousLayout(layoutPreview)) {
                    operationMessage_ = tr("pipensx/torrent/ambiguous_layout");
                    refreshButtons();
                    brls::Application::notify(operationMessage_);
                    brls::Application::pushActivity(new TorrentSelectionActivity(
                        manager_, "", std::move(layoutPreview), TransferMode::StreamInstall,
                        settings_->get().streamSelection, {}, import,
                        makeAbandon, deploy_, entry));
                } else if (!cardOneTapUsesPortInstall(layoutPreview) &&
                           !entry.isAutorun() &&
                           torrentHasInstallableExtras(layoutPreview)) {
                    showExtrasChoice(std::move(queueResolved),
                        [this, import, layoutPreview, entry, makeAbandon]() mutable {
                            brls::Application::pushActivity(new TorrentSelectionActivity(
                                manager_, "", std::move(layoutPreview), TransferMode::StreamInstall,
                                settings_->get().streamSelection, {}, import,
                                makeAbandon, deploy_, entry));
                        }, makeAbandon);
                } else {
                    queueResolved();
                }
            });
        });
    }

    void showExtrasChoice(std::function<void()> regular,
                          std::function<void()> picker,
                          std::function<void()> cancel) {
        setBusy(true);
        auto alive = alive_;
        auto resume = [this, alive](std::function<void()> action) {
            return [this, alive, action = std::move(action)] {
                if (!alive->load()) return;
                setBusy(false);
                refreshButtons();
                action();
            };
        };
        openPortInstallDialog(resume(std::move(regular)), resume(std::move(picker)),
            [this, alive, cancel = std::move(cancel)] {
                cancel();
                if (alive->load()) { setBusy(false); refreshButtons(); }
            }, tr("pipensx/port_install/extras_hint"), true,
            tr("pipensx/port_install/extras_warning"),
            tr("pipensx/port_install/regular_install"),
            tr("pipensx/port_install/choose_manually"));
    }

    void finishImport(const std::string& path, pipensx::TorrentPreview preview,
                      bool forcePicker, std::vector<uint8_t> initialPeers,
                      bool extrasAcknowledged = false) {
        // Picker path: the per-file picker owns the temp file and unlinks it
        // on cancel. Each row chooses Skip, Download, or Install directly.
        if (forcePicker) {
            openSelection(path, std::move(preview), std::move(initialPeers));
            return;
        }

        if (!entry_.isAutorun() && torrentHasAmbiguousLayout(preview)) {
            operationMessage_ = tr("pipensx/torrent/ambiguous_layout");
            refreshButtons();
            brls::Application::notify(operationMessage_);
            openSelection(path, std::move(preview), std::move(initialPeers));
            return;
        }

        const OneTapPlan plan = planCatalogOneTap(preview, oneTapContext());
        if (!extrasAcknowledged && !entry_.isAutorun() &&
            !cardOneTapUsesPortInstall(preview) &&
            torrentHasInstallableExtras(preview)) {
            showExtrasChoice(
                [this, path, preview, initialPeers]() mutable {
                    finishImport(path, std::move(preview), false,
                                 std::move(initialPeers), true);
                },
                [this, path, preview, initialPeers]() mutable {
                    openSelection(path, std::move(preview),
                                  std::move(initialPeers));
                },
                [path] { ::unlink(path.c_str()); });
            return;
        }
        if (plan.mode == TransferMode::AutoRunInstall) {
            std::string autorunFolder;
            if (entry_.autorun)
                autorunFolder = entry_.autorun->targetFolder;
            std::string id;
            std::string err;
            if (manager_->importTorrentActions(path, plan.fileSelection, id, err,
                                               initialPeers, TransferMode::AutoRunInstall,
                                               autorunFolder)) {
                log_msg("[autorun] queued autorun task %s in folder %s\n",
                        id.c_str(), autorunFolder.c_str());
                if (entry_.autorun) {
                    std::string profileError;
                    auto profile = *entry_.autorun;
                    profile.coverUrl = presentation_.coverUrl;
                    saveAutorunProfile(manager_->rootPath(), id, profile, profileError);
                }
                if (deploy_)
                    deploy_->armAutoCopy(id);
                statusLabel_->setText(tr("pipensx/autorun/queued"));
                brls::Application::notify(tr("pipensx/autorun/queued"));
                if (onChange_)
                    onChange_();
            } else if (catalogLower(err).find("already in the download manager") !=
                       std::string::npos) {
                statusLabel_->setText(tr("pipensx/detail/already_in_downloads"));
                if (onChange_)
                    onChange_();
            } else {
                log_msg("[catalog] autorun import failed from '%s': %s\n",
                        path.c_str(), err.c_str());
                diagnostic_error("catalog", "import", "error=%s", err.c_str());
                operationMessage_ = err;
                brls::Application::notify(err);
            }
            ::unlink(path.c_str());
            refreshButtons();
            return;
        }
        if (plan.outcome == OneTapOutcome::QueuePort) {
            auto pending = std::make_shared<PortImportPending>();
            pending->torrentPath = path;
            pending->preview = std::move(preview);
            pending->peers = std::move(initialPeers);
            beginResolvedPortInstall(pending);
            return;
        }
        if (plan.outcome == OneTapOutcome::NeedsChooser) {
            operationMessage_ = oneTapBlockText(plan.block);
            refreshButtons();
            brls::Application::notify(operationMessage_);
            openSelection(path, std::move(preview), std::move(initialPeers),
                          plan.chooserMode);
            return;
        }

        const bool titleInstalled = installed_ && installed_->contains(titleId_);
        const std::vector<uint8_t>& mask = plan.fileSelection;

        std::string id;
        std::string err;
        const std::string destination = installDestinationLabel(
            settings_ ? installTargetFor(settings_->get().installLocation)
                      : manager_->installTarget());
        if (manager_->importTorrentActions(path, mask, id, err, initialPeers)) {
            log_msg("[catalog] imported torrent %s\n", id.c_str());
            if (!notifyExtrasSkipped(skippedExtraNotice(preview, mask))) {
                if (titleInstalled) {
                    statusLabel_->setText(
                        tr("pipensx/detail/smart_installing_update", destination));
                    brls::Application::notify(
                        tr("pipensx/detail/smart_installing_update", destination));
                } else {
                    statusLabel_->setText(
                        tr("pipensx/detail/smart_installing_base", destination));
                    brls::Application::notify(
                        tr("pipensx/detail/smart_installing_base", destination));
                }
            }
            if (onChange_)
                onChange_();
        } else if (catalogLower(err).find("already in the download manager") !=
                   std::string::npos) {
            statusLabel_->setText(tr("pipensx/detail/already_in_downloads"));
            if (onChange_)
                onChange_();
        } else {
            log_msg("[catalog] import failed from '%s': %s\n",
                    path.c_str(), err.c_str());
            diagnostic_error("catalog", "import", "error=%s", err.c_str());
            operationMessage_ = err;
            refreshButtons();
            brls::Application::notify(err);
        }
        ::unlink(path.c_str());
        refreshButtons();
    }

    void openSelection(const std::string& path,
                       pipensx::TorrentPreview preview,
                       std::vector<uint8_t> initialPeers,
                       TransferMode preferred = TransferMode::StreamInstall) {
        if (entry_.isAutorun())
            preferred = TransferMode::AutoRunInstall;
        StreamSelection selection = settings_
            ? settings_->get().streamSelection : StreamSelection::AllFiles;
        brls::Application::pushActivity(new TorrentSelectionActivity(
            manager_, path, std::move(preview), preferred,
            selection, std::move(initialPeers), {}, {}, deploy_, entry_));
    }

    OneTapContext oneTapContext() const {
        OneTapContext context;
        context.titleId = titleId_;
        context.titleInstalled = installed_ && installed_->contains(titleId_);
        context.installedVersion = installedVersionForTitle();
        context.latestVersion = latestVersionForEntry();
        context.installedDlcIds = installedDlcIds();
        context.isAutorun = entry_.isAutorun();
        if (entry_.autorun)
            context.autorunProfile = *entry_.autorun;
        return context;
    }

    std::string oneTapBlockText(OneTapBlock block) const {
        if (block == OneTapBlock::UnidentifiedPackages)
            return tr("pipensx/detail/bundle_choose_files");
        if (block == OneTapBlock::CartridgeOnly)
            return tr("pipensx/detail/cartridge_only");
        if (block == OneTapBlock::NothingSelected &&
            installed_ && installed_->contains(titleId_))
            return tr("pipensx/detail/smart_open_options");
        return tr("pipensx/detail/no_installable");
    }

    void ensureInstalledCache() const {
        if (!installed_) {
            cachedInstalledGeneration_ = 0;
            cachedTitleInstalled_ = false;
            cachedTitleArchived_ = false;
            cachedTitleHasBase_ = false;
            cachedInstalledVersion_.clear();
            return;
        }
        const uint64_t gen = installed_->generation();
        if (gen == cachedInstalledGeneration_)
            return;
        cachedInstalledGeneration_ = gen;
        cachedTitleInstalled_ = !titleId_.empty() && installed_->contains(titleId_);
        cachedTitleArchived_ = !titleId_.empty() && installed_->isArchived(titleId_);
        cachedTitleHasBase_ = !titleId_.empty() && installed_->hasInstalledBase(titleId_);
        cachedInstalledVersion_.clear();
        if (cachedTitleInstalled_) {
            const std::string lowerId = catalogLower(titleId_);
            for (const InstalledTitle& title : installed_->titles()) {
                if (catalogLower(title.titleId) == lowerId) {
                    cachedInstalledVersion_ = title.version;
                    break;
                }
            }
        }
    }

    std::string installedVersionForTitle() const {
        ensureInstalledCache();
        return cachedInstalledVersion_;
    }

    bool installedTitleCopy(InstalledTitle& out) const {
        if (!installed_ || titleId_.empty())
            return false;
        for (const InstalledTitle& title : installed_->titles()) {
            if (catalogLower(title.titleId) == catalogLower(titleId_)) {
                out = title;
                return true;
            }
        }
        return false;
    }

    // B6: "5.0.0 (1.26.30)" — decimal patch plus NACP display_version.
    std::string installedVersionLabel() const {
        InstalledTitle current;
        if (!installedTitleCopy(current))
            return {};
        return formatInstalledVersionLabel(current.version,
                                            current.displayVersion);
    }

    bool hasModsForTitle() const {
        InstalledTitle current;
        return installedTitleCopy(current) && current.hasLayeredFsMods;
    }

    // B6: mods row for the facts table; empty (hidden) when none.
    std::string modsFact() const {
        if (!hasModsForTitle() || titleId_.empty())
            return {};
        return tr("pipensx/detail/mods_detected", titleId_);
    }

    // B6 / BUG-096: append the actionable hint to a raw backend error using
    // classifyUpdateFailure (sigpatches -> HOS version -> installed mods),
    // incorporating package-observed CNMT required_system_version and NCA
    // keyGeneration when available on the failed task.
    std::string withUpdateFailureHint(const std::string& error,
                                      uint32_t observedRequiredHos = 0,
                                      uint8_t observedKeyGen = 0) const {
        if (error.empty() || titleId_.empty())
            return error;
        unsigned hosMaj = 0, hosMin = 0, hosMic = 0;
        queryConsoleHosVersion(hosMaj, hosMin, hosMic);
        const uint32_t notedHos = parseRequiredHosFromNote(entry_.performance);
        const uint32_t keyGenHos =
            observedKeyGen ? minHosVersionForKeyGeneration(observedKeyGen) : 0;
        const uint32_t effectiveReqHos =
            std::max(std::max(notedHos, observedRequiredHos), keyGenHos);
        const HosCompatibilityResult hosEval = evaluateHosCompatibility(
            effectiveReqHos, observedKeyGen, hosMaj, hosMin, hosMic);
        if (hosEval.verdict == HosCompatVerdict::BlockKeyGeneration &&
            !hosEval.requiredHosText.empty() &&
            !hosEval.consoleHosText.empty()) {
            return error + "\n" +
                   tr("pipensx/hos/block_keygen_body",
                      hosEval.requiredHosText, hosEval.consoleHosText);
        }
        const UpdateFailureHint hint = classifyUpdateFailure(
            error, hasModsForTitle(), effectiveReqHos, hosMaj, hosMin, hosMic);
        switch (hint) {
            case UpdateFailureHint::SigPatches:
                return error + "\n" +
                       tr("pipensx/detail/update_failure_sigpatch_hint");
            case UpdateFailureHint::NeedsNewHos: {
                const std::string req = formatRequiredHosVersion(effectiveReqHos);
                const std::string cur = formatHosTriple(hosMaj, hosMin, hosMic);
                if (!req.empty() && !cur.empty()) {
                    return error + "\n" +
                           tr("pipensx/hos/block_keygen_body", req, cur);
                }
                return error + "\n" +
                       tr("pipensx/detail/update_failure_hos_hint");
            }
            case UpdateFailureHint::ModConflict:
                return error + "\n" +
                       tr("pipensx/detail/update_failure_mods_hint", titleId_);
            case UpdateFailureHint::None:
                break;
        }
        const std::string lower = catalogLower(error);
        if (lower.find("firmware") != std::string::npos ||
            lower.find("system update") != std::string::npos ||
            lower.find("required_system") != std::string::npos ||
            lower.find("required system") != std::string::npos)
            return error + "\n" +
                   tr("pipensx/detail/update_failure_hos_hint");
        return error;
    }

    std::string latestVersionForEntry() const {
        if (entry_.hasTitlesField || !entry_.titles.empty()) {
            for (const auto& title : entry_.titles)
                if (catalogLower(title.titleId) == catalogLower(titleId_))
                    return title.updateVersion;
            return {};
        }
        const std::string catalogVersion = catalogUpdateVersion(entry_, titleId_);
        if (!catalogVersion.empty())
            return catalogVersion;
        const GameMetadata* metadata =
            metadata_->findByInfoHash(entry_.infoHash, titleId_);
        return metadata ? metadata->latestVersion : std::string();
    }

    std::vector<std::string> installedDlcIds() const {
        return installed_ ? installed_->dlcTitleIds() : std::vector<std::string>();
    }

    // Sets the status line and the one-tap toast. Returns false when nothing
    // extra was skipped, so the caller can show the ordinary queued text.
    bool notifyExtrasSkipped(SkippedExtraNotice notice) {
        if (notice == SkippedExtraNotice::None)
            return false;
        statusLabel_->setText(tr("pipensx/detail/installing_extras_skipped"));
        brls::Application::notify(tr(
            notice == SkippedExtraNotice::Installable
                ? "pipensx/detail/installing_extras_skipped_hint"
                : "pipensx/detail/installing_extras_skipped_junk_hint"));
        return true;
    }

    std::string lowerInfoHash() const {
        std::string h = entry_.infoHash;
        std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return h;
    }

    bool hasPortReceiptCached() const {
        if (!receiptCacheValid_) {
            const std::string h = lowerInfoHash();
            cachedReceiptExists_ =
                portUninstall_ && !h.empty() && portUninstall_->receiptExists(h);
            receiptCacheValid_ = true;
        }
        return cachedReceiptExists_;
    }

    bool canUninstallCurrent() const {
        if (!allowUninstall_)
            return false;
        ensureInstalledCache();
        return cachedTitleInstalled_ || hasPortReceiptCached();
    }

    bool hasActiveStreamInstall() const {
        if (!manager_) return false;
        for (const DownloadTask& task : manager_->snapshotUi()) {
            if (task.mode != TransferMode::StreamInstall) continue;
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

    void onUninstall() {
        if (busy_ || uninstallInFlight_ || !canUninstallCurrent())
            return;
        if (hasActiveStreamInstall() || (deploy_ && deploy_->snapshot().active())) {
            brls::Application::notify(tr("pipensx/installed/busy"));
            return;
        }
        const std::string displayTitle = !presentation_.title.empty()
            ? presentation_.title : entry_.title;
        const bool hasTitle = installed_ && !titleId_.empty() && installed_->contains(titleId_);
        if (!portUninstall_) {
            if (!hasTitle)
                return;
            openPlainUninstallDialog(displayTitle);
            return;
        }
        std::vector<std::string> hashes;
        const std::string ownHash = lowerInfoHash();
        if (!ownHash.empty())
            hashes.push_back(ownHash);
        if (metadata_ && !titleId_.empty()) {
            std::vector<const GameMetadata*> entries;
            metadata_->findByTitleId(titleId_, entries);
            for (const GameMetadata* meta : entries) {
                if (meta && !meta->infoHash.empty() && meta->infoHash != ownHash)
                    hashes.push_back(meta->infoHash);
            }
        }
        uninstallInFlight_ = true;
        operationMessage_ = tr("pipensx/settings/checking");
        refreshButtons();
        auto alive = alive_;
        PortUninstallService* portUninstall = portUninstall_;
        const std::string titleId = titleId_;
        brls::async([this, alive, portUninstall, titleId, hashes = std::move(hashes),
                     displayTitle, hasTitle] {
            PortUninstallPlan portPlan;
            const bool hasPortPlan = portUninstall->plan(titleId, hashes, portPlan);
            brls::sync([this, alive, hasPortPlan, portPlan = std::move(portPlan),
                        displayTitle, hasTitle]() mutable {
                if (!alive->load())
                    return;
                uninstallInFlight_ = false;
                operationMessage_.clear();
                refreshButtons();
                if (hasPortPlan) {
                    openPortUninstallDialog(displayTitle, hasTitle, std::move(portPlan));
                    return;
                }
                if (!hasTitle)
                    return;
                openPlainUninstallDialog(displayTitle);
            });
        });
    }

    void openPortUninstallDialog(const std::string& displayTitle, bool hasTitle,
                                 PortUninstallPlan portPlan) {
        auto* box = new brls::Box(brls::Axis::COLUMN);
        box->setPadding(
            brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
            brls::Application::getStyle()["brls/dialog/paddingLeftRight"],
            brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
            brls::Application::getStyle()["brls/dialog/paddingLeftRight"]);
        auto addLine = [box](const std::string& text, bool primary) {
            auto* lbl = new brls::Label();
            lbl->setFontSize(primary
                ? brls::Application::getStyle()["brls/dialog/fontSize"]
                : theme::kFontSmall);
            lbl->setHorizontalAlign(brls::HorizontalAlign::CENTER);
            lbl->setSingleLine(false);
            if (!primary) {
                lbl->setTextColor(theme::textSecondary());
                lbl->setMarginTop(12);
            }
            lbl->setText(text);
            box->addView(lbl);
        };
        addLine(tr("pipensx/installed/uninstall_port_confirm", displayTitle), true);
        if (!portPlan.switchFiles.empty())
            addLine(tr("pipensx/installed/uninstall_port_files",
                       portPlan.switchFiles.size(), formatBytes(portPlan.switchBytes)), false);
        if (!portPlan.sdRootFiles.empty())
            addLine(tr("pipensx/installed/uninstall_layered_files",
                       portPlan.sdRootFiles.size(), formatBytes(portPlan.sdRootBytes)), false);
        for (const std::string& folder : portPlan.wholeFolders)
            addLine(tr("pipensx/installed/uninstall_port_folder", folder), false);
        if (portPlan.hasTask)
            addLine(tr("pipensx/installed/uninstall_port_task"), false);
        auto* dialog = new brls::Dialog(box);
        auto alive = alive_;
        dialog->addButton(tr("pipensx/installed/uninstall_action"),
                          [this, alive, displayTitle, hasTitle, portPlan = std::move(portPlan)] {
            if (alive->load())
                beginPortUninstall(displayTitle, hasTitle, portPlan);
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    void openPlainUninstallDialog(const std::string& displayTitle) {
        auto* dialog = new brls::Dialog(tr("pipensx/installed/uninstall_confirm", displayTitle));
        auto alive = alive_;
        dialog->addButton(tr("pipensx/installed/uninstall_action"), [this, alive, displayTitle] {
            if (alive->load())
                beginTitleUninstall(displayTitle);
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    void beginPortUninstall(const std::string& displayTitle, bool hasTitle,
                            const PortUninstallPlan& plan) {
        if (uninstallInFlight_ || !portUninstall_)
            return;
        uninstallInFlight_ = true;
        operationMessage_ = tr("pipensx/installed/uninstall_port_working", displayTitle);
        refreshButtons();
        auto alive = alive_;
        InstalledTitleService* installed = installed_;
        PortUninstallService* service = portUninstall_;
        const std::string titleId = titleId_;
        brls::async([this, alive, installed, service, titleId, displayTitle, hasTitle, plan] {
            PortUninstallReport report;
            const bool ok = service->uninstallPort(
                plan,
                [installed, titleId, hasTitle](std::string& error) {
                    if (!hasTitle || !installed || titleId.empty())
                        return true;
                    std::string refreshError;
                    return installed->uninstall(titleId, error, refreshError);
                },
                report);
            brls::sync([this, alive, ok, report, displayTitle] {
                if (!alive->load())
                    return;
                uninstallInFlight_ = false;
                receiptCacheValid_ = false;
                if (ok) {
                    operationMessage_.clear();
                    brls::Application::notify(tr("pipensx/installed/uninstall_port_done", displayTitle));
                    if (onChange_)
                        onChange_();
                    refreshButtons();
                    return;
                }
                const std::string error = report.error.empty()
                    ? tr("pipensx/installed/uninstall_port_failed")
                    : report.error;
                operationMessage_ = tr("pipensx/installed/uninstall_partial_short");
                refreshButtons();
                auto* dialog = new brls::Dialog(tr("pipensx/installed/uninstall_partial",
                                                   report.filesRemoved, report.filesFailed, error));
                dialog->addButton(tr("pipensx/common/ok"), [] {});
                dialog->open();
            });
        });
    }

    void beginTitleUninstall(const std::string& displayTitle) {
        if (uninstallInFlight_ || !installed_ || titleId_.empty())
            return;
        uninstallInFlight_ = true;
        operationMessage_ = tr("pipensx/installed/uninstalling", displayTitle);
        refreshButtons();
        auto alive = alive_;
        InstalledTitleService* installed = installed_;
        const std::string titleId = titleId_;
        brls::async([this, alive, installed, titleId, displayTitle] {
            std::string error, refreshError;
            const bool ok = installed->uninstall(titleId, error, refreshError);
            brls::sync([this, alive, ok, error] {
                if (!alive->load())
                    return;
                uninstallInFlight_ = false;
                receiptCacheValid_ = false;
                if (ok) {
                    operationMessage_.clear();
                    brls::Application::notify(tr("pipensx/installed/uninstall_done"));
                    if (onChange_)
                        onChange_();
                } else {
                    operationMessage_ = error.empty()
                        ? tr("pipensx/installed/uninstall_port_failed")
                        : error;
                }
                refreshButtons();
            });
        });
    }

    CatalogEntry entry_;
    CatalogPresentation presentation_;
    std::string lastFailure_;
    DownloadManager* manager_;
    GameMetadataService* metadata_;
    InstalledTitleService* installed_;
    AppSettings* settings_;
    FavoritesService* favorites_ = nullptr;
    SwitchDeployService* deploy_ = nullptr;
    AutorunService* autorun_ = nullptr;
    PortUninstallService* portUninstall_ = nullptr;
    UltraNxIndexService* ultraNxIndex_ = nullptr;
    UserCollectionsService* userCollections_ = nullptr;
    IdentityService* identity_ = nullptr;
    std::string titleId_;
    std::string playersFact_;
    std::string operationMessage_;
    FailureCallback onFailure_;
    ChangeCallback onChange_;
    CloseCallback onClose_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::shared_ptr<std::atomic<bool>> cancelled_;
    brls::AppletFrame* frame_ = nullptr;
    InstallButton* primary_ = nullptr;
    brls::Button* secondary_ = nullptr;
    brls::Button* uninstallBtn_ = nullptr;
    brls::Button* favorite_ = nullptr;
    brls::Box* secondaryActionsRow_ = nullptr;
    brls::Button* collectionBtn_ = nullptr;
    StorageMeter* sizeMeter_ = nullptr;
    brls::Label* statusLabel_ = nullptr;
    brls::Box* sourceBadgesRow_ = nullptr;
    brls::Box* ultraNxPill_ = nullptr;
    brls::Label* ultraNxPillLabel_ = nullptr;
    brls::Button* ultraNxModsBtn_ = nullptr;
    brls::Box* sourceChip_ = nullptr;
    brls::Label* sourceChipLabel_ = nullptr;
    AsyncRgbaImage* firstScreenshot_ = nullptr;
    brls::Button* descriptionMoreBtn_ = nullptr;
    int storageTick_ = 0;
    bool storageQueryInFlight_ = false;
    bool storageRefreshPending_ = false;
    bool storageMeterTargetValid_ = false;
    pipensx::install::InstallStorageTarget storageQueryTarget_ =
        pipensx::install::InstallStorageTarget::SdCard;
    pipensx::install::InstallStorageTarget storageMeterTarget_ =
        pipensx::install::InstallStorageTarget::SdCard;
    brls::RepeatingTimer timer_;
    std::vector<DownloadTask> cache_;
    bool busy_ = false;
    bool uninstallInFlight_ = false;
    bool autoInstall_ = false;
    bool pendingQueryInFlight_ = false;
    bool pendingContinueRequested_ = false;
    int pendingPollTick_ = 0;
    uint64_t observedPendingGeneration_ = 0;
    uint64_t lastTimerTickMs_ = 0;
    bool allowUninstall_ = false;
    bool wasDeploying_ = false;
    int lastFavoriteStarred_ = -1;
    int lastPrimaryState_ = -1;
    int lastSecondaryState_ = -1;
    int lastUninstallState_ = -1;
    int lastSecondaryRowMode_ = -1;
    int lastNavRouteState_ = -1;
    mutable uint64_t cachedInstalledGeneration_ = UINT64_MAX;
    mutable bool cachedTitleInstalled_ = false;
    mutable bool cachedTitleArchived_ = false;
    mutable bool cachedTitleHasBase_ = false;
    mutable std::string cachedInstalledVersion_;
    mutable bool receiptCacheValid_ = false;
    mutable bool cachedReceiptExists_ = false;
};

}  // namespace pipensx::ui
