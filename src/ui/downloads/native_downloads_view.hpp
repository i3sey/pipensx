#pragma once

// Downloads tab view used in eShop Applet Mode.
// Displays compact sysmodule/source status pills and a live scrollable list
// of pinned & active native installs from the bundled sysmodule
// (4200000000004155), with game identity, cover art, progress, speed, ETA,
// solid-NCZ fast-forward progress, and stale task cleanup.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/catalog_service.hpp"
#include "app/game_metadata_service.hpp"
#include "app/native_install_service.hpp"
#include "ui/common/async_image.hpp"
#include "ui/common/stick_scrolling_frame.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

class NativeDownloadsView : public brls::Box {
public:
    explicit NativeDownloadsView(AppSettings* settings,
                                 CatalogService* catalog = nullptr,
                                 GameMetadataService* metadata = nullptr)
        : brls::Box(brls::Axis::COLUMN), settings_(settings),
          catalog_(catalog), metadata_(metadata),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        setGrow(1.0f);
        setPadding(20, 36, 18, 36);

        // Header: title + compact infrastructure status pills
        auto* headerRow = new brls::Box(brls::Axis::ROW);
        headerRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        headerRow->setAlignItems(brls::AlignItems::CENTER);
        headerRow->setMarginBottom(6);
        headerRow->setShrink(0.0f);
        headerRow->setFocusable(false);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/eshop/downloads_title"));
        title->setFontSize(theme::kFontHeading);
        title->setSingleLine(true);
        title->setGrow(1.0f);
        title->setShrink(1.0f);
        title->setMinWidth(0.0f);
        title->setMarginRight(12);
        headerRow->addView(title);

        auto* pillsRow = new brls::Box(brls::Axis::ROW);
        pillsRow->setAlignItems(brls::AlignItems::CENTER);
        pillsRow->setShrink(0.0f);
        pillsRow->setFocusable(false);
        sysPill_ = makeStatusPill(pillsRow, "Sysmodule");
        tsPill_ = makeStatusPill(pillsRow, "TorrServer");
        unxPill_ = makeStatusPill(pillsRow, "notUltraNX");
        headerRow->addView(pillsRow);
        addView(headerRow);

        auto* subtitle = new brls::Label();
        subtitle->setText(tr("pipensx/eshop/downloads_home_hint"));
        subtitle->setFontSize(theme::kFontCaption);
        subtitle->setTextColor(theme::textSecondary());
        subtitle->setSingleLine(true);
        subtitle->setShrink(0.0f);
        subtitle->setMarginBottom(14);
        addView(subtitle);

        // Middle content area: swaps between scrollable task list and centered
        // empty state while keeping the bottom action row anchored.
        contentArea_ = new brls::Box(brls::Axis::COLUMN);
        contentArea_->setGrow(1.0f);
        contentArea_->setShrink(1.0f);
        contentArea_->setMinHeight(0.0f);
        contentArea_->setMarginBottom(14);
        contentArea_->setFocusable(false);

        // Scrollable task list (CENTERED scrolling + right-stick support)
        scrollFrame_ = new StickScrollingFrame();
        scrollFrame_->setGrow(1.0f);
        scrollFrame_->setShrink(1.0f);
        scrollFrame_->setMinHeight(0.0f);

        listContainer_ = new brls::Box(brls::Axis::COLUMN);
        listContainer_->setWidthPercentage(100);
        // Reserve right gutter for Borealis's scrolling indicator so it never
        // overlaps task cards or their focus outlines.
        listContainer_->setPadding(4, 24, 4, 4);
        listContainer_->setFocusable(false);
        scrollFrame_->setContentView(listContainer_);
        contentArea_->addView(scrollFrame_);
        addView(contentArea_);

        // Bottom actions
        actionsBox_ = new brls::Box(brls::Axis::ROW);
        actionsBox_->setJustifyContent(brls::JustifyContent::CENTER);
        actionsBox_->setAlignItems(brls::AlignItems::CENTER);
        actionsBox_->setShrink(0.0f);
        actionsBox_->setFocusable(false);

        refreshBtn_ = new theme::Button();
        refreshBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        refreshBtn_->setText(tr("pipensx/common/refresh"));
        refreshBtn_->setWidth(180);
        refreshBtn_->setHeight(48);
        refreshBtn_->setMarginRight(16);
        refreshBtn_->setShrink(0.0f);
        refreshBtn_->registerClickAction([this](brls::View*) {
            refreshAsync();
            return true;
        });
        actionsBox_->addView(refreshBtn_);

        homeBtn_ = new theme::Button();
        homeBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        homeBtn_->setText(tr("pipensx/eshop/go_home"));
        homeBtn_->setWidth(180);
        homeBtn_->setHeight(48);
        homeBtn_->setShrink(0.0f);
        homeBtn_->registerClickAction([](brls::View*) {
            requestReturnToHome();
            return true;
        });
        actionsBox_->addView(homeBtn_);

        addView(actionsBox_);

        timer_.setCallback([this] { refreshAsync(); });
    }

    ~NativeDownloadsView() override {
        alive_->store(false);
        timer_.stop();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        if (cardOrder_.empty())
            initialFocusClaimed_ = false;
        refreshAsync();
        timer_.start(2500);
    }

    void willDisappear(bool resetState) override {
        timer_.stop();
        brls::Box::willDisappear(resetState);
    }

    brls::View* getDefaultFocus() override {
        if (!cardOrder_.empty()) {
            auto it = cards_.find(cardOrder_.front());
            if (it != cards_.end() && it->second.card)
                return it->second.card;
        }
        return refreshBtn_ ? static_cast<brls::View*>(refreshBtn_)
                           : brls::Box::getDefaultFocus();
    }

    brls::View* getNextFocus(brls::FocusDirection direction,
                             brls::View* currentView) override {
        if (direction == brls::FocusDirection::UP &&
            currentView == actionsBox_) {
            if (!cardOrder_.empty()) {
                auto it = cards_.find(cardOrder_.back());
                if (it != cards_.end() && it->second.card)
                    return it->second.card;
            }
            if (hasParent())
                return getParent()->getNextFocus(direction, this);
        }
        return brls::Box::getNextFocus(direction, currentView);
    }

private:
    struct StatusPill {
        brls::Box* box = nullptr;
        brls::Label* label = nullptr;
    };

    struct GroupedTask {
        std::string baseTitleId; // lowercase 16-hex (...000)
        bool hasBase = false;
        bool hasPatch = false;
        bool isNsz = false;
        bool direct = false;
        bool pinned = false;
        uint32_t patchVersion = 0;
        uint64_t totalSize = 0;
    };

    struct TaskCardWidgets {
        brls::Box* card = nullptr;
        AsyncRgbaImage* cover = nullptr;
        std::shared_ptr<ImageRequestState> imgState;
        std::string coverUrl;
        brls::Label* titleLabel = nullptr;
        brls::Label* sourceBadge = nullptr;
        brls::Box* sourceBadgeBox = nullptr;
        brls::Label* pkgBadge = nullptr;
        brls::Label* sizeLabel = nullptr;
        brls::Label* stageLabel = nullptr;
        brls::Label* metricsLabel = nullptr;
        brls::Box* progressTrack = nullptr;
        brls::Box* progressFill = nullptr;
        std::string displayName;
        bool pinned = false;
    };

    static std::string toLowerHex(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        return s;
    }

    static std::string toUpperHex(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::toupper(c));
                       });
        return s;
    }

    static std::string baseTidOf(const std::string& tid) {
        std::string lo = toLowerHex(tid);
        if (lo.size() == 16) {
            lo[13] = '0';
            lo[14] = '0';
            lo[15] = '0';
        }
        return lo;
    }

    StatusPill makeStatusPill(brls::Box* parent, const std::string& prefix) {
        StatusPill pill;
        pill.box = new brls::Box(brls::Axis::ROW);
        pill.box->setBackgroundColor(theme::surface());
        pill.box->setCornerRadius(theme::kRadiusSmall);
        pill.box->setPadding(5, 10, 5, 10);
        pill.box->setMarginLeft(8);
        pill.box->setShrink(0.0f);
        pill.box->setFocusable(false);

        pill.label = new brls::Label();
        pill.label->setText(prefix + ": " + tr("pipensx/settings/checking"));
        pill.label->setFontSize(theme::kFontCaption);
        pill.label->setTextColor(theme::textSecondary());
        pill.label->setSingleLine(true);
        pill.label->setShrink(0.0f);
        pill.box->addView(pill.label);

        parent->addView(pill.box);
        return pill;
    }

    void resolveGameIdentity(const std::string& baseTid,
                             std::string& nameOut,
                             std::string& imageUrlOut) const {
        nameOut.clear();
        imageUrlOut.clear();
        if (metadata_) {
            if (const GameMetadata* m = metadata_->findArtworkByTitleId(baseTid)) {
                if (!m->name.empty())
                    nameOut = m->name;
                if (!m->iconUrl.empty())
                    imageUrlOut = m->iconUrl;
                else if (!m->bannerUrl.empty())
                    imageUrlOut = m->bannerUrl;
            }
        }
        if (catalog_ && (nameOut.empty() || imageUrlOut.empty())) {
            if (const CatalogEntry* e = catalog_->findPosterByTitleId(baseTid)) {
                if (nameOut.empty() && !e->title.empty())
                    nameOut = e->title;
                if (imageUrlOut.empty() && !e->posterUrl.empty())
                    imageUrlOut = e->posterUrl;
            }
        }
        if (nameOut.empty())
            nameOut = toUpperHex(baseTid);
    }

    void refreshAsync() {
        if (probeInFlight_)
            return;
        probeInFlight_ = true;
        const std::string configuredUrl =
            settings_ ? settings_->get().torrserverUrl : std::string();
        auto alive = alive_;
        brls::async([this, alive, configuredUrl] {
            NativeInstallService svc;
            NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
            NativeSysmoduleLiveStatus live;
            std::string err;
            svc.probeLiveStatus(live, err);
            std::vector<NativePinnedTask> tasks;
            if (live.reachable) {
                std::string taskErr;
                svc.fetchPinnedTasks(tasks, taskErr);
            }
            brls::sync([this, alive, configuredUrl, st = std::move(st),
                        live = std::move(live),
                        tasks = std::move(tasks)]() mutable {
                if (!alive->load())
                    return;
                probeInFlight_ = false;
                applyState(configuredUrl, st, live, tasks);
            });
        });
    }

    void updateStatusPills(const std::string& configuredUrl,
                           const NativeSysmoduleInstallStatus& st,
                           const NativeSysmoduleLiveStatus& live) {
        if (!st.exefsInstalled) {
            sysPill_.label->setText(
                "Sysmodule: " +
                tr("pipensx/native_install/status_not_installed"));
            sysPill_.label->setTextColor(theme::error());
        } else if (!live.reachable) {
            sysPill_.label->setText(
                "Sysmodule: " + tr("pipensx/native_install/status_stopped"));
            sysPill_.label->setTextColor(theme::warning());
        } else {
            sysPill_.label->setText(
                "Sysmodule: " +
                (live.version.empty() ? std::string("OK") : live.version));
            sysPill_.label->setTextColor(theme::success());
        }

        if (configuredUrl.empty()) {
            tsPill_.label->setText(
                "TorrServer: " +
                tr("pipensx/eshop/torrserver_not_configured"));
            tsPill_.label->setTextColor(theme::textSecondary());
        } else if (live.reachable && live.torrserverOk) {
            tsPill_.label->setText(
                "TorrServer: " +
                (live.torrserverVersion.empty() ? std::string("OK")
                                                : live.torrserverVersion));
            tsPill_.label->setTextColor(theme::success());
        } else if (live.reachable) {
            tsPill_.label->setText(
                "TorrServer: " +
                tr("pipensx/native_install/torrserver_offline"));
            tsPill_.label->setTextColor(theme::warning());
        } else {
            tsPill_.label->setText("TorrServer: —");
            tsPill_.label->setTextColor(theme::textSecondary());
        }

        const auto vals = settings_ ? settings_->get() : AppSettingsData{};
        const bool unxAuthed =
            !vals.ultraNxAccessToken.empty() ||
            (!vals.ultraNxUsername.empty() && !vals.ultraNxPassword.empty());
        if (!vals.ultraNxEnabled) {
            unxPill_.label->setText("notUltraNX: " + tr("pipensx/diag/disabled"));
            unxPill_.label->setTextColor(theme::textSecondary());
        } else if (!unxAuthed) {
            unxPill_.label->setText(
                "notUltraNX: " + tr("pipensx/eshop/not_signed_in"));
            unxPill_.label->setTextColor(theme::warning());
        } else {
            unxPill_.label->setText("notUltraNX: OK");
            unxPill_.label->setTextColor(theme::success());
        }
    }

    void confirmRemoveTask(const std::string& baseTid,
                           const std::string& displayName) {
        auto* dialog = new brls::Dialog(
            tr("pipensx/eshop/confirm_remove_task", displayName));
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->addButton(tr("pipensx/eshop/remove_task_hint"),
                          [this, baseTid] { removeTaskAsync(baseTid); });
        dialog->open();
    }

    void removeTaskAsync(const std::string& baseTid) {
        auto alive = alive_;
        brls::async([this, alive, baseTid] {
            NativeInstallService svc;
            std::string err;
            const bool ok = svc.removePinnedTask(baseTid, err);
            brls::sync([this, alive, ok, err = std::move(err)] {
                if (!alive->load())
                    return;
                if (ok) {
                    brls::Application::notify(tr("pipensx/eshop/task_removed"));
                    refreshAsync();
                } else if (!err.empty()) {
                    brls::Application::notify(err);
                }
            });
        });
    }

    TaskCardWidgets createTaskCard(const GroupedTask& g) {
        TaskCardWidgets w;
        w.pinned = g.pinned;
        w.imgState = std::make_shared<ImageRequestState>();

        w.card = new brls::Box(brls::Axis::ROW);
        w.card->setBackgroundColor(theme::surface());
        w.card->setCornerRadius(theme::kRadiusMedium);
        w.card->setPadding(12, 16, 12, 14);
        w.card->setMarginBottom(10);
        w.card->setAlignItems(brls::AlignItems::CENTER);
        w.card->setShrink(0.0f);
        w.card->setFocusable(true);

        std::string title;
        std::string coverUrl;
        resolveGameIdentity(g.baseTitleId, title, coverUrl);
        w.displayName = title;
        w.coverUrl = coverUrl;

        // Cover art thumbnail
        auto* coverWrap = new brls::Box();
        coverWrap->setWidth(64);
        coverWrap->setHeight(64);
        coverWrap->setCornerRadius(theme::kRadiusSmall);
        coverWrap->setBackgroundColor(theme::track());
        coverWrap->setClipsToBounds(true);
        coverWrap->setMarginRight(14);
        coverWrap->setShrink(0.0f);
        coverWrap->setFocusable(false);

        w.cover = new AsyncRgbaImage();
        w.cover->setWidth(64);
        w.cover->setHeight(64);
        w.cover->setScalingType(brls::ImageScalingType::FILL);
        w.cover->setFocusable(false);
        coverWrap->addView(w.cover);
        w.card->addView(coverWrap);

        if (metadata_ && !coverUrl.empty()) {
            const uint64_t gen = w.imgState->generation.fetch_add(1) + 1;
            loadImageInto(w.cover, metadata_, coverUrl, w.imgState, gen, 160,
                          GameMetadataService::ImagePriority::Visible);
        }

        // Info column
        auto* col = new brls::Box(brls::Axis::COLUMN);
        col->setGrow(1.0f);
        col->setShrink(1.0f);
        col->setMinWidth(0.0f);
        col->setFocusable(false);

        // Top line: title + badges
        auto* topRow = new brls::Box(brls::Axis::ROW);
        topRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        topRow->setAlignItems(brls::AlignItems::CENTER);
        topRow->setMarginBottom(4);
        topRow->setShrink(0.0f);
        topRow->setMinWidth(0.0f);
        topRow->setFocusable(false);

        w.titleLabel = new brls::Label();
        w.titleLabel->setText(title);
        w.titleLabel->setFontSize(theme::kFontBody);
        w.titleLabel->setTextColor(theme::textPrimary());
        w.titleLabel->setSingleLine(true);
        w.titleLabel->setGrow(1.0f);
        w.titleLabel->setShrink(1.0f);
        w.titleLabel->setMinWidth(0.0f);
        w.titleLabel->setMarginRight(10);
        topRow->addView(w.titleLabel);

        auto* badges = new brls::Box(brls::Axis::ROW);
        badges->setAlignItems(brls::AlignItems::CENTER);
        badges->setShrink(0.0f);
        badges->setFocusable(false);

        w.sourceBadgeBox = new brls::Box();
        w.sourceBadgeBox->setCornerRadius(theme::kRadiusSmall);
        w.sourceBadgeBox->setPadding(2, 8, 2, 8);
        w.sourceBadgeBox->setMarginRight(6);
        w.sourceBadgeBox->setShrink(0.0f);
        w.sourceBadgeBox->setFocusable(false);
        w.sourceBadge = new brls::Label();
        w.sourceBadge->setFontSize(theme::kFontCaption);
        w.sourceBadge->setSingleLine(true);
        w.sourceBadge->setShrink(0.0f);
        w.sourceBadgeBox->addView(w.sourceBadge);
        badges->addView(w.sourceBadgeBox);

        auto* pkgBox = new brls::Box();
        pkgBox->setBackgroundColor(theme::track());
        pkgBox->setCornerRadius(theme::kRadiusSmall);
        pkgBox->setPadding(2, 8, 2, 8);
        pkgBox->setMarginRight(8);
        pkgBox->setShrink(0.0f);
        pkgBox->setFocusable(false);
        w.pkgBadge = new brls::Label();
        w.pkgBadge->setFontSize(theme::kFontCaption);
        w.pkgBadge->setTextColor(theme::textSecondary());
        w.pkgBadge->setSingleLine(true);
        w.pkgBadge->setShrink(0.0f);
        pkgBox->addView(w.pkgBadge);
        badges->addView(pkgBox);

        w.sizeLabel = new brls::Label();
        w.sizeLabel->setFontSize(theme::kFontCaption);
        w.sizeLabel->setTextColor(theme::textSecondary());
        w.sizeLabel->setSingleLine(true);
        w.sizeLabel->setShrink(0.0f);
        badges->addView(w.sizeLabel);

        topRow->addView(badges);
        col->addView(topRow);

        // Middle line: stage + speed/ETA
        auto* metaRow = new brls::Box(brls::Axis::ROW);
        metaRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        metaRow->setAlignItems(brls::AlignItems::CENTER);
        metaRow->setMarginBottom(6);
        metaRow->setShrink(0.0f);
        metaRow->setMinWidth(0.0f);
        metaRow->setFocusable(false);

        w.stageLabel = new brls::Label();
        w.stageLabel->setFontSize(theme::kFontCaption);
        w.stageLabel->setSingleLine(true);
        w.stageLabel->setGrow(1.0f);
        w.stageLabel->setShrink(1.0f);
        w.stageLabel->setMinWidth(0.0f);
        w.stageLabel->setMarginRight(12);
        metaRow->addView(w.stageLabel);

        w.metricsLabel = new brls::Label();
        w.metricsLabel->setFontSize(theme::kFontCaption);
        w.metricsLabel->setTextColor(theme::textSecondary());
        w.metricsLabel->setSingleLine(true);
        w.metricsLabel->setShrink(0.0f);
        metaRow->addView(w.metricsLabel);
        col->addView(metaRow);

        // Progress bar
        w.progressTrack = new brls::Box(brls::Axis::ROW);
        w.progressTrack->setHeight(6);
        w.progressTrack->setCornerRadius(3);
        w.progressTrack->setBackgroundColor(theme::track());
        w.progressTrack->setClipsToBounds(true);
        w.progressTrack->setShrink(0.0f);
        w.progressTrack->setFocusable(false);

        w.progressFill = new brls::Box();
        w.progressFill->setHeight(6);
        w.progressFill->setWidthPercentage(0);
        w.progressFill->setBackgroundColor(theme::accent());
        w.progressFill->setFocusable(false);
        w.progressTrack->addView(w.progressFill);
        col->addView(w.progressTrack);

        w.card->addView(col);

        if (g.pinned) {
            const std::string baseTid = g.baseTitleId;
            auto triggerRemove = [this, baseTid](brls::View*) {
                auto it = cards_.find(baseTid);
                const std::string dispName =
                    (it != cards_.end() && !it->second.displayName.empty())
                        ? it->second.displayName
                        : toUpperHex(baseTid);
                confirmRemoveTask(baseTid, dispName);
                return true;
            };
            w.card->registerClickAction(triggerRemove);
            w.card->registerAction(
                tr("pipensx/eshop/remove_task_hint"), brls::BUTTON_X,
                triggerRemove);
        }

        return w;
    }

    static void setLabelText(brls::Label* label, const std::string& text) {
        if (label && label->getFullText() != text)
            label->setText(text);
    }

    void updateTaskCard(TaskCardWidgets& w,
                        const GroupedTask& g,
                        const NativeSysmoduleLiveStatus& live) {
        // Refresh game title & cover art in place once metadata/catalog load.
        std::string title;
        std::string coverUrl;
        resolveGameIdentity(g.baseTitleId, title, coverUrl);
        if (title != w.displayName) {
            w.displayName = title;
            setLabelText(w.titleLabel, title);
        }
        if (metadata_ && !coverUrl.empty() && coverUrl != w.coverUrl) {
            w.coverUrl = coverUrl;
            if (w.cover && w.imgState) {
                const uint64_t gen = w.imgState->generation.fetch_add(1) + 1;
                loadImageInto(w.cover, metadata_, coverUrl, w.imgState, gen,
                              160, GameMetadataService::ImagePriority::Visible);
            }
        }

        // Source badge
        if (g.direct) {
            setLabelText(w.sourceBadge, "notUltraNX");
            w.sourceBadge->setTextColor(theme::accent());
            w.sourceBadgeBox->setBackgroundColor(nvgRGBA(45, 115, 220, 48));
        } else {
            setLabelText(w.sourceBadge, "TorrServer");
            w.sourceBadge->setTextColor(theme::success());
            w.sourceBadgeBox->setBackgroundColor(nvgRGBA(46, 170, 110, 48));
        }

        // Package type badge
        std::string pkg;
        if (g.hasBase && g.hasPatch)
            pkg = tr("pipensx/eshop/pkg_base_update");
        else if (g.hasPatch)
            pkg = tr("pipensx/eshop/pkg_update");
        else
            pkg = tr("pipensx/eshop/pkg_base");
        if (g.isNsz)
            pkg += " · NSZ";
        setLabelText(w.pkgBadge, pkg);

        setLabelText(w.sizeLabel,
                     g.totalSize > 0 ? formatBytes(g.totalSize) : "—");

        const bool isActive =
            live.reachable && live.activeStreams > 0 &&
            !live.activeTid.empty() &&
            baseTidOf(live.activeTid) == g.baseTitleId;

        if (!isActive) {
            setLabelText(w.stageLabel, tr("pipensx/eshop/stage_queued"));
            w.stageLabel->setTextColor(theme::textSecondary());
            setLabelText(w.metricsLabel, toUpperHex(g.baseTitleId));
            w.progressFill->setWidthPercentage(0);
            w.progressFill->setBackgroundColor(theme::track());
            return;
        }

        if (live.activePhase == "fast_forward" && live.ffTarget > 0) {
            const float pct = std::min(
                100.0f,
                std::max(0.0f,
                         static_cast<float>(live.ffDone * 100.0 /
                                            static_cast<double>(live.ffTarget))));
            setLabelText(w.stageLabel,
                         tr("pipensx/eshop/stage_fast_forward",
                            formatBytes(live.ffDone),
                            formatBytes(live.ffTarget)));
            w.stageLabel->setTextColor(theme::warning());
            w.progressFill->setWidthPercentage(pct);
            w.progressFill->setBackgroundColor(theme::warning());

            std::string m = std::to_string(static_cast<int>(pct)) + "%";
            if (live.activeSpeedBps > 0) {
                m += " · " + formatSpeed(live.activeSpeedBps);
                if (live.ffTarget > live.ffDone) {
                    const uint64_t remSec =
                        (live.ffTarget - live.ffDone) / live.activeSpeedBps;
                    m += " · " + formatEtaSeconds(remSec);
                }
            }
            setLabelText(w.metricsLabel, m);
            return;
        }

        if (live.activePhase == "reconnecting") {
            setLabelText(
                w.stageLabel,
                tr("pipensx/eshop/stage_reconnecting",
                   std::to_string(std::max<uint32_t>(1u, live.retryCount))));
            w.stageLabel->setTextColor(theme::warning());
            if (live.activeTotal > 0) {
                const float pct = std::min(
                    100.0f,
                    static_cast<float>(live.activeBytes * 100.0 /
                                       static_cast<double>(live.activeTotal)));
                w.progressFill->setWidthPercentage(pct);
                setLabelText(w.metricsLabel, formatBytes(live.activeBytes) +
                                                 " / " +
                                                 formatBytes(live.activeTotal));
            } else {
                setLabelText(w.metricsLabel, "");
            }
            w.progressFill->setBackgroundColor(theme::warning());
            return;
        }

        // Normal streaming
        setLabelText(w.stageLabel, tr("pipensx/eshop/downloads_streaming"));
        w.stageLabel->setTextColor(theme::accent());
        w.progressFill->setBackgroundColor(theme::accent());

        if (live.activeTotal > 0) {
            const float pct = std::min(
                100.0f,
                std::max(0.0f,
                         static_cast<float>(live.activeBytes * 100.0 /
                                            static_cast<double>(live.activeTotal))));
            w.progressFill->setWidthPercentage(pct);
            std::string m = formatBytes(live.activeBytes) + " / " +
                            formatBytes(live.activeTotal) + " (" +
                            std::to_string(static_cast<int>(pct)) + "%)";
            if (live.activeSpeedBps > 0) {
                m += " · " + formatSpeed(live.activeSpeedBps);
                if (live.activeTotal > live.activeBytes) {
                    const uint64_t remSec =
                        (live.activeTotal - live.activeBytes) /
                        live.activeSpeedBps;
                    m += " · " + formatEtaSeconds(remSec);
                }
            }
            setLabelText(w.metricsLabel, m);
        } else {
            w.progressFill->setWidthPercentage(0);
            setLabelText(
                w.metricsLabel,
                live.activeSpeedBps > 0 ? formatSpeed(live.activeSpeedBps) : "");
        }
    }

    void wireNavigation() {
        if (!refreshBtn_ || cardOrder_.empty())
            return;
        // Wire explicit UP/DOWN routes between consecutive cards and from the
        // last card down to the bottom actions. Never pass nullptr to
        // setCustomNavigationRoute — Borealis inserts nullptr into
        // customFocusByPtr and blocks navigation in that direction.
        // Leave card 0's UP unset so pressing UP reaches the top tab bar.
        // UP from refreshBtn_/homeBtn_ is handled in getNextFocus().
        for (size_t i = 0; i < cardOrder_.size(); ++i) {
            auto it = cards_.find(cardOrder_[i]);
            if (it == cards_.end() || !it->second.card)
                continue;
            brls::Box* card = it->second.card;
            if (i > 0) {
                auto prevIt = cards_.find(cardOrder_[i - 1]);
                if (prevIt != cards_.end() && prevIt->second.card) {
                    card->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                   prevIt->second.card);
                }
            }
            if (i + 1 < cardOrder_.size()) {
                auto nextIt = cards_.find(cardOrder_[i + 1]);
                if (nextIt != cards_.end() && nextIt->second.card) {
                    card->setCustomNavigationRoute(brls::FocusDirection::DOWN,
                                                   nextIt->second.card);
                }
            } else {
                card->setCustomNavigationRoute(brls::FocusDirection::DOWN,
                                               refreshBtn_);
            }
        }
    }

    class EmptyDownloadIcon : public brls::View {
    public:
        explicit EmptyDownloadIcon(float size = 60.0f) {
            setWidth(size);
            setHeight(size);
            setAlignSelf(brls::AlignSelf::CENTER);
            setShrink(0.0f);
            setFocusable(false);
        }

        void draw(NVGcontext* vg, float x, float y, float width, float height,
                  brls::Style, brls::FrameContext*) override {
            constexpr float kGlyph = 24.0f;
            const float side = std::min(width, height);
            const float scale = side / kGlyph;

            NVGcolor color = theme::accent();
            color.a *= 0.55f;

            nvgSave(vg);
            nvgTranslate(vg, x + (width - side) / 2.0f,
                         y + (height - side) / 2.0f);
            nvgScale(vg, scale, scale);
            nvgLineCap(vg, NVG_ROUND);
            nvgLineJoin(vg, NVG_ROUND);
            nvgStrokeColor(vg, color);
            nvgStrokeWidth(vg, 1.8f);

            const float cx = kGlyph / 2.0f;
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx, 3.0f);
            nvgLineTo(vg, cx, 14.0f);
            nvgStroke(vg);

            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - 4.5f, 9.5f);
            nvgLineTo(vg, cx, 14.5f);
            nvgLineTo(vg, cx + 4.5f, 9.5f);
            nvgStroke(vg);

            nvgBeginPath(vg);
            nvgMoveTo(vg, 3.5f, 15.5f);
            nvgLineTo(vg, 3.5f, 20.5f);
            nvgLineTo(vg, kGlyph - 3.5f, 20.5f);
            nvgLineTo(vg, kGlyph - 3.5f, 15.5f);
            nvgStroke(vg);

            nvgRestore(vg);
        }
    };

    void showEmptyState() {
        if (scrollFrame_)
            scrollFrame_->setVisibility(brls::Visibility::GONE);
        if (!emptyStateBox_) {
            emptyStateBox_ = new brls::Box(brls::Axis::COLUMN);
            emptyStateBox_->setGrow(1.0f);
            emptyStateBox_->setShrink(1.0f);
            emptyStateBox_->setMinHeight(0.0f);
            emptyStateBox_->setPadding(0, 48, 0, 48);
            emptyStateBox_->setJustifyContent(brls::JustifyContent::CENTER);
            emptyStateBox_->setAlignItems(brls::AlignItems::CENTER);
            emptyStateBox_->setFocusable(false);

            auto* icon = new EmptyDownloadIcon(60.0f);
            icon->setMarginBottom(16);
            emptyStateBox_->addView(icon);

            auto* emptyTitle = new brls::Label();
            emptyTitle->setText(tr("pipensx/eshop/downloads_empty"));
            emptyTitle->setFontSize(theme::kFontHeading);
            emptyTitle->setTextColor(theme::textPrimary());
            emptyTitle->setSingleLine(false);
            emptyTitle->setHorizontalAlign(brls::HorizontalAlign::CENTER);
            emptyTitle->setMarginBottom(8);
            emptyTitle->setFocusable(false);
            emptyStateBox_->addView(emptyTitle);

            auto* emptyHint = new brls::Label();
            emptyHint->setText(tr("pipensx/eshop/downloads_empty_hint"));
            emptyHint->setFontSize(theme::kFontSmall);
            emptyHint->setTextColor(theme::textSecondary());
            emptyHint->setSingleLine(false);
            emptyHint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
            emptyHint->setFocusable(false);
            emptyStateBox_->addView(emptyHint);

            contentArea_->addView(emptyStateBox_);
        }
        emptyStateBox_->setVisibility(brls::Visibility::VISIBLE);
    }

    void clearEmptyState() {
        if (emptyStateBox_)
            emptyStateBox_->setVisibility(brls::Visibility::GONE);
        if (scrollFrame_)
            scrollFrame_->setVisibility(brls::Visibility::VISIBLE);
    }

    void applyState(const std::string& configuredUrl,
                    const NativeSysmoduleInstallStatus& st,
                    const NativeSysmoduleLiveStatus& live,
                    const std::vector<NativePinnedTask>& tasks) {
        updateStatusPills(configuredUrl, st, live);

        // Group pinned tasks by baseTitleId, preserving arrival order.
        std::vector<std::string> desiredOrder;
        std::map<std::string, GroupedTask> grouped;
        for (const auto& t : tasks) {
            const std::string base = baseTidOf(t.baseTitleId);
            if (base.empty())
                continue;
            auto it = grouped.find(base);
            if (it == grouped.end()) {
                GroupedTask g;
                g.baseTitleId = base;
                g.direct = t.direct;
                g.pinned = true;
                desiredOrder.push_back(base);
                it = grouped.emplace(base, std::move(g)).first;
            }
            if (t.isPatch) {
                it->second.hasPatch = true;
                it->second.patchVersion =
                    std::max(it->second.patchVersion, t.version);
            } else {
                it->second.hasBase = true;
            }
            if (t.isNsz)
                it->second.isNsz = true;
            if (t.direct)
                it->second.direct = true;
            it->second.totalSize += t.fileSize;
        }

        // If an active stream isn't in pinned tasks (e.g. auto-indexed), show it.
        if (live.reachable && live.activeStreams > 0 &&
            !live.activeTid.empty()) {
            const std::string activeBase = baseTidOf(live.activeTid);
            if (grouped.find(activeBase) == grouped.end()) {
                GroupedTask g;
                g.baseTitleId = activeBase;
                g.hasBase = true;
                g.totalSize = live.activeTotal;
                g.pinned = false;
                desiredOrder.insert(desiredOrder.begin(), activeBase);
                grouped.emplace(activeBase, std::move(g));
            }
        }

        // Check if card list membership changed; rebuild only when needed so
        // focus & cover textures stay rock-steady across 2.5s polls!
        bool structureChanged =
            !hasRenderedOnce_ || (desiredOrder != cardOrder_) ||
            (desiredOrder.empty() && !emptyStateBox_);
        if (!structureChanged) {
            for (const auto& base : desiredOrder) {
                auto it = cards_.find(base);
                if (it == cards_.end() ||
                    it->second.pinned != grouped[base].pinned) {
                    structureChanged = true;
                    break;
                }
            }
        }

        if (structureChanged) {
            // Do not destroy cards while a confirmation dialog or other
            // overlay owns the activity stack (Borealis keeps the underlying
            // focused card on focusStack).
            if (activityStackHasOverlay(this))
                return;
            hasRenderedOnce_ = true;

            // Protect focus before removing any focused card, remembering
            // which task/index was focused so we restore it cleanly.
            brls::View* focused = brls::Application::getCurrentFocus();
            bool focusInsideList = false;
            std::string focusedTid;
            size_t focusedIdx = 0;
            for (size_t i = 0; i < cardOrder_.size(); ++i) {
                auto it = cards_.find(cardOrder_[i]);
                if (it != cards_.end() && it->second.card == focused) {
                    focusInsideList = true;
                    focusedTid = cardOrder_[i];
                    focusedIdx = i;
                    break;
                }
            }
            const bool focusOnRefreshFallback =
                !initialFocusClaimed_ && !focusInsideList &&
                focused == refreshBtn_;
            if (focusInsideList && refreshBtn_) {
                brls::Application::giveFocus(refreshBtn_);
            }
            listContainer_->clearViews();
            cards_.clear();
            cardOrder_.clear();

            if (desiredOrder.empty()) {
                showEmptyState();
            } else {
                clearEmptyState();
                for (const auto& base : desiredOrder) {
                    TaskCardWidgets w = createTaskCard(grouped[base]);
                    listContainer_->addView(w.card);
                    cards_.emplace(base, std::move(w));
                    cardOrder_.push_back(base);
                }
            }
            wireNavigation();

            if (!cardOrder_.empty()) {
                initialFocusClaimed_ = true;
                if (focusInsideList) {
                    brls::Box* restore = nullptr;
                    auto it = cards_.find(focusedTid);
                    if (it != cards_.end() && it->second.card) {
                        restore = it->second.card;
                    } else {
                        const size_t clamped =
                            std::min(focusedIdx, cardOrder_.size() - 1);
                        restore = cards_[cardOrder_[clamped]].card;
                    }
                    if (restore) {
                        brls::Application::giveFocus(restore);
                        scrollFrame_->revealFocusAfterLayout();
                    }
                } else if (focusOnRefreshFallback) {
                    brls::Application::giveFocus(
                        cards_[cardOrder_.front()].card);
                    scrollFrame_->revealFocusAfterLayout();
                }
            }
        }

        for (const auto& base : cardOrder_) {
            auto it = cards_.find(base);
            if (it != cards_.end()) {
                updateTaskCard(it->second, grouped[base], live);
            }
        }
    }

    AppSettings* settings_ = nullptr;
    CatalogService* catalog_ = nullptr;
    GameMetadataService* metadata_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
    bool probeInFlight_ = false;
    bool hasRenderedOnce_ = false;
    bool initialFocusClaimed_ = false;
    brls::RepeatingTimer timer_;

    StatusPill sysPill_;
    StatusPill tsPill_;
    StatusPill unxPill_;
    brls::Box* contentArea_ = nullptr;
    StickScrollingFrame* scrollFrame_ = nullptr;
    brls::Box* listContainer_ = nullptr;
    brls::Box* emptyStateBox_ = nullptr;
    brls::Box* actionsBox_ = nullptr;
    std::vector<std::string> cardOrder_;
    std::map<std::string, TaskCardWidgets> cards_;
    theme::Button* refreshBtn_ = nullptr;
    theme::Button* homeBtn_ = nullptr;
};

} // namespace pipensx::ui
