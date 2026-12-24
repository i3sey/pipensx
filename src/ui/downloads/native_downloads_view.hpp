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
        headerRow->setFocusable(false);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/eshop/downloads_title"));
        title->setFontSize(theme::kFontHeading);
        title->setSingleLine(true);
        headerRow->addView(title);

        auto* pillsRow = new brls::Box(brls::Axis::ROW);
        pillsRow->setAlignItems(brls::AlignItems::CENTER);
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
        subtitle->setMarginBottom(14);
        addView(subtitle);

        // Scrollable task list
        scrollFrame_ = new brls::ScrollingFrame();
        scrollFrame_->setGrow(1.0f);
        scrollFrame_->setMarginBottom(14);

        listContainer_ = new brls::Box(brls::Axis::COLUMN);
        listContainer_->setWidthPercentage(100);
        listContainer_->setPadding(2, 4, 2, 4);
        listContainer_->setFocusable(false);
        scrollFrame_->setContentView(listContainer_);
        addView(scrollFrame_);

        // Bottom actions
        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setAlignItems(brls::AlignItems::CENTER);
        actions->setFocusable(false);

        refreshBtn_ = new theme::Button();
        refreshBtn_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        refreshBtn_->setText(tr("pipensx/common/refresh"));
        refreshBtn_->setHeight(44);
        refreshBtn_->setMarginRight(14);
        refreshBtn_->registerClickAction([this](brls::View*) {
            refreshAsync();
            return true;
        });
        actions->addView(refreshBtn_);

        homeBtn_ = new theme::Button();
        homeBtn_->setText(tr("pipensx/eshop/go_home"));
        homeBtn_->setHeight(44);
        homeBtn_->registerClickAction([](brls::View*) {
            requestReturnToHome();
            return true;
        });
        actions->addView(homeBtn_);

        addView(actions);

        timer_.setCallback([this] { refreshAsync(); });
    }

    ~NativeDownloadsView() override {
        alive_->store(false);
        timer_.stop();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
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
        pill.box->setFocusable(false);

        pill.label = new brls::Label();
        pill.label->setText(prefix + ": " + tr("pipensx/settings/checking"));
        pill.label->setFontSize(theme::kFontCaption);
        pill.label->setTextColor(theme::textSecondary());
        pill.label->setSingleLine(true);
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
        col->setFocusable(false);

        // Top line: title + badges
        auto* topRow = new brls::Box(brls::Axis::ROW);
        topRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        topRow->setAlignItems(brls::AlignItems::CENTER);
        topRow->setMarginBottom(4);
        topRow->setFocusable(false);

        w.titleLabel = new brls::Label();
        w.titleLabel->setText(title);
        w.titleLabel->setFontSize(theme::kFontBody);
        w.titleLabel->setTextColor(theme::textPrimary());
        w.titleLabel->setSingleLine(true);
        w.titleLabel->setGrow(1.0f);
        w.titleLabel->setMarginRight(10);
        topRow->addView(w.titleLabel);

        auto* badges = new brls::Box(brls::Axis::ROW);
        badges->setAlignItems(brls::AlignItems::CENTER);
        badges->setFocusable(false);

        w.sourceBadgeBox = new brls::Box();
        w.sourceBadgeBox->setCornerRadius(theme::kRadiusSmall);
        w.sourceBadgeBox->setPadding(2, 8, 2, 8);
        w.sourceBadgeBox->setMarginRight(6);
        w.sourceBadgeBox->setFocusable(false);
        w.sourceBadge = new brls::Label();
        w.sourceBadge->setFontSize(theme::kFontCaption);
        w.sourceBadge->setSingleLine(true);
        w.sourceBadgeBox->addView(w.sourceBadge);
        badges->addView(w.sourceBadgeBox);

        auto* pkgBox = new brls::Box();
        pkgBox->setBackgroundColor(theme::track());
        pkgBox->setCornerRadius(theme::kRadiusSmall);
        pkgBox->setPadding(2, 8, 2, 8);
        pkgBox->setMarginRight(8);
        pkgBox->setFocusable(false);
        w.pkgBadge = new brls::Label();
        w.pkgBadge->setFontSize(theme::kFontCaption);
        w.pkgBadge->setTextColor(theme::textSecondary());
        w.pkgBadge->setSingleLine(true);
        pkgBox->addView(w.pkgBadge);
        badges->addView(pkgBox);

        w.sizeLabel = new brls::Label();
        w.sizeLabel->setFontSize(theme::kFontCaption);
        w.sizeLabel->setTextColor(theme::textSecondary());
        w.sizeLabel->setSingleLine(true);
        badges->addView(w.sizeLabel);

        topRow->addView(badges);
        col->addView(topRow);

        // Middle line: stage + speed/ETA
        auto* metaRow = new brls::Box(brls::Axis::ROW);
        metaRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        metaRow->setAlignItems(brls::AlignItems::CENTER);
        metaRow->setMarginBottom(6);
        metaRow->setFocusable(false);

        w.stageLabel = new brls::Label();
        w.stageLabel->setFontSize(theme::kFontCaption);
        w.stageLabel->setSingleLine(true);
        w.stageLabel->setMarginRight(12);
        metaRow->addView(w.stageLabel);

        w.metricsLabel = new brls::Label();
        w.metricsLabel->setFontSize(theme::kFontCaption);
        w.metricsLabel->setTextColor(theme::textSecondary());
        w.metricsLabel->setSingleLine(true);
        metaRow->addView(w.metricsLabel);
        col->addView(metaRow);

        // Progress bar
        w.progressTrack = new brls::Box(brls::Axis::ROW);
        w.progressTrack->setHeight(6);
        w.progressTrack->setCornerRadius(3);
        w.progressTrack->setBackgroundColor(theme::track());
        w.progressTrack->setClipsToBounds(true);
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
            const std::string dispName = title;
            w.card->registerClickAction([this, baseTid, dispName](brls::View*) {
                confirmRemoveTask(baseTid, dispName);
                return true;
            });
            w.card->registerAction(
                tr("pipensx/eshop/remove_task_hint"), brls::BUTTON_X,
                [this, baseTid, dispName](brls::View*) {
                    confirmRemoveTask(baseTid, dispName);
                    return true;
                });
        }

        return w;
    }

    void updateTaskCard(TaskCardWidgets& w,
                        const GroupedTask& g,
                        const NativeSysmoduleLiveStatus& live) {
        // Source badge
        if (g.direct) {
            w.sourceBadge->setText("notUltraNX");
            w.sourceBadge->setTextColor(theme::accent());
            w.sourceBadgeBox->setBackgroundColor(nvgRGBA(45, 115, 220, 48));
        } else {
            w.sourceBadge->setText("TorrServer");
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
        w.pkgBadge->setText(pkg);

        w.sizeLabel->setText(g.totalSize > 0 ? formatBytes(g.totalSize) : "—");

        const bool isActive =
            live.reachable && live.activeStreams > 0 &&
            !live.activeTid.empty() &&
            baseTidOf(live.activeTid) == g.baseTitleId;

        if (!isActive) {
            w.stageLabel->setText(tr("pipensx/eshop/stage_queued"));
            w.stageLabel->setTextColor(theme::textSecondary());
            w.metricsLabel->setText(toUpperHex(g.baseTitleId));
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
            w.stageLabel->setText(
                tr("pipensx/eshop/stage_fast_forward",
                   formatBytes(live.ffDone), formatBytes(live.ffTarget)));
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
            w.metricsLabel->setText(m);
            return;
        }

        if (live.activePhase == "reconnecting") {
            w.stageLabel->setText(
                tr("pipensx/eshop/stage_reconnecting",
                   std::to_string(std::max<uint32_t>(1u, live.retryCount))));
            w.stageLabel->setTextColor(theme::warning());
            if (live.activeTotal > 0) {
                const float pct = std::min(
                    100.0f,
                    static_cast<float>(live.activeBytes * 100.0 /
                                       static_cast<double>(live.activeTotal)));
                w.progressFill->setWidthPercentage(pct);
                w.metricsLabel->setText(formatBytes(live.activeBytes) + " / " +
                                        formatBytes(live.activeTotal));
            } else {
                w.metricsLabel->setText("");
            }
            w.progressFill->setBackgroundColor(theme::warning());
            return;
        }

        // Normal streaming
        w.stageLabel->setText(tr("pipensx/eshop/downloads_streaming"));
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
            w.metricsLabel->setText(m);
        } else {
            w.progressFill->setWidthPercentage(0);
            w.metricsLabel->setText(
                live.activeSpeedBps > 0 ? formatSpeed(live.activeSpeedBps) : "");
        }
    }

    void wireNavigation() {
        if (!refreshBtn_)
            return;
        if (cardOrder_.empty()) {
            refreshBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                  nullptr);
            if (homeBtn_)
                homeBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                   nullptr);
            return;
        }
        for (size_t i = 0; i < cardOrder_.size(); ++i) {
            auto it = cards_.find(cardOrder_[i]);
            if (it == cards_.end() || !it->second.card)
                continue;
            brls::Box* card = it->second.card;
            if (i + 1 == cardOrder_.size()) {
                card->setCustomNavigationRoute(brls::FocusDirection::DOWN,
                                               refreshBtn_);
            } else {
                card->setCustomNavigationRoute(brls::FocusDirection::DOWN,
                                               nullptr);
            }
        }
        auto lastIt = cards_.find(cardOrder_.back());
        if (lastIt != cards_.end() && lastIt->second.card) {
            refreshBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                  lastIt->second.card);
            if (homeBtn_)
                homeBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                   lastIt->second.card);
        }
    }

    void showEmptyState() {
        if (emptyLabel_)
            return;
        emptyLabel_ = new brls::Label();
        emptyLabel_->setText(tr("pipensx/eshop/downloads_empty"));
        emptyLabel_->setFontSize(theme::kFontBody);
        emptyLabel_->setTextColor(theme::textSecondary());
        emptyLabel_->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        emptyLabel_->setMarginTop(48);
        listContainer_->addView(emptyLabel_);
    }

    void clearEmptyState() {
        if (!emptyLabel_)
            return;
        listContainer_->removeView(emptyLabel_);
        emptyLabel_ = nullptr;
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
        bool structureChanged = (desiredOrder != cardOrder_);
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
            // Protect focus before removing any focused card.
            brls::View* focused = brls::Application::getCurrentFocus();
            bool focusInsideList = false;
            for (const auto& kv : cards_) {
                if (kv.second.card == focused) {
                    focusInsideList = true;
                    break;
                }
            }
            if (focusInsideList && refreshBtn_) {
                brls::Application::giveFocus(refreshBtn_);
            }
            listContainer_->clearViews();
            emptyLabel_ = nullptr;
            cards_.clear();
            cardOrder_.clear();

            if (desiredOrder.empty()) {
                showEmptyState();
            } else {
                for (const auto& base : desiredOrder) {
                    TaskCardWidgets w = createTaskCard(grouped[base]);
                    listContainer_->addView(w.card);
                    cards_.emplace(base, std::move(w));
                    cardOrder_.push_back(base);
                }
            }
            wireNavigation();
            if (focusInsideList && !cardOrder_.empty()) {
                brls::Application::giveFocus(cards_[cardOrder_.front()].card);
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
    brls::RepeatingTimer timer_;

    StatusPill sysPill_;
    StatusPill tsPill_;
    StatusPill unxPill_;
    brls::ScrollingFrame* scrollFrame_ = nullptr;
    brls::Box* listContainer_ = nullptr;
    brls::Label* emptyLabel_ = nullptr;
    std::vector<std::string> cardOrder_;
    std::map<std::string, TaskCardWidgets> cards_;
    theme::Button* refreshBtn_ = nullptr;
    theme::Button* homeBtn_ = nullptr;
};

} // namespace pipensx::ui
