#pragma once

// Lightweight Downloads tab view used in eShop Applet Mode.
// Shows live status from the bundled native install sysmodule
// (4200000000004155) instead of the BitTorrent/in-app queue.

#include <atomic>
#include <memory>
#include <string>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/native_install_service.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

class NativeDownloadsView : public brls::Box {
public:
    explicit NativeDownloadsView(AppSettings* settings)
        : brls::Box(brls::Axis::COLUMN), settings_(settings),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        setGrow(1.0f);
        setPadding(24, 40, 24, 40);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/eshop/downloads_title"));
        title->setFontSize(theme::kFontHeading);
        title->setMarginBottom(6);
        addView(title);

        auto* subtitle = new brls::Label();
        subtitle->setText(tr("pipensx/eshop/downloads_subtitle"));
        subtitle->setFontSize(theme::kFontSmall);
        subtitle->setTextColor(theme::textSecondary());
        subtitle->setSingleLine(false);
        subtitle->setMarginBottom(20);
        addView(subtitle);

        auto* card = new brls::Box(brls::Axis::COLUMN);
        card->setBackgroundColor(theme::surface());
        card->setCornerRadius(theme::kRadiusLarge);
        card->setPadding(20, 24, 20, 24);
        card->setMarginBottom(20);
        card->setFocusable(false);

        sysmoduleValue_ = addRow(card, tr("pipensx/native_install/status_row"));
        torrserverValue_ = addRow(card, "TorrServer");
        ultraNxValue_ = addRow(card, "notUltraNX");
        activeStreamValue_ =
            addRow(card, tr("pipensx/eshop/downloads_active_row"));
        pinnedTasksValue_ =
            addRow(card, tr("pipensx/eshop/downloads_pinned_row"));

        progressWrap_ = new brls::Box(brls::Axis::COLUMN);
        progressWrap_->setMarginTop(12);
        progressWrap_->setFocusable(false);
        progressWrap_->setVisibility(brls::Visibility::GONE);

        progressLabel_ = new brls::Label();
        progressLabel_->setFontSize(theme::kFontCaption);
        progressLabel_->setTextColor(theme::textSecondary());
        progressLabel_->setMarginBottom(6);
        progressWrap_->addView(progressLabel_);

        progressTrack_ = new brls::Box(brls::Axis::ROW);
        progressTrack_->setHeight(10);
        progressTrack_->setCornerRadius(5);
        progressTrack_->setBackgroundColor(theme::track());
        progressTrack_->setClipsToBounds(true);
        progressTrack_->setFocusable(false);

        progressFill_ = new brls::Box();
        progressFill_->setHeight(10);
        progressFill_->setWidthPercentage(0);
        progressFill_->setBackgroundColor(theme::accent());
        progressFill_->setFocusable(false);
        progressTrack_->addView(progressFill_);
        progressWrap_->addView(progressTrack_);
        card->addView(progressWrap_);

        addView(card);

        auto* hint = new brls::Label();
        hint->setText(tr("pipensx/eshop/downloads_home_hint"));
        hint->setFontSize(theme::kFontCaption);
        hint->setTextColor(theme::textSecondary());
        hint->setSingleLine(false);
        hint->setMarginBottom(20);
        addView(hint);

        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setAlignItems(brls::AlignItems::CENTER);

        refreshBtn_ = new theme::Button();
        refreshBtn_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        refreshBtn_->setText(tr("pipensx/common/refresh"));
        refreshBtn_->setHeight(48);
        refreshBtn_->setMarginRight(16);
        refreshBtn_->registerClickAction([this](brls::View*) {
            refreshAsync();
            return true;
        });
        actions->addView(refreshBtn_);

        homeBtn_ = new theme::Button();
        homeBtn_->setText(tr("pipensx/eshop/go_home"));
        homeBtn_->setHeight(48);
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
        timer_.start(3000);
    }

    void willDisappear(bool resetState) override {
        timer_.stop();
        brls::Box::willDisappear(resetState);
    }

    brls::View* getDefaultFocus() override {
        return refreshBtn_ ? static_cast<brls::View*>(refreshBtn_)
                           : brls::Box::getDefaultFocus();
    }

private:
    brls::Label* addRow(brls::Box* parent, const std::string& key) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setMarginBottom(10);
        row->setFocusable(false);

        auto* k = new brls::Label();
        k->setText(key);
        k->setFontSize(theme::kFontSmall);
        k->setTextColor(theme::textSecondary());
        k->setSingleLine(true);
        k->setMarginRight(16);
        row->addView(k);

        auto* v = new brls::Label();
        v->setText(tr("pipensx/settings/checking"));
        v->setFontSize(theme::kFontSmall);
        v->setTextColor(theme::textPrimary());
        v->setSingleLine(true);
        row->addView(v);

        parent->addView(row);
        return v;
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
            brls::sync([this, alive, configuredUrl, st = std::move(st),
                        live = std::move(live)]() mutable {
                if (!alive->load())
                    return;
                probeInFlight_ = false;
                applyStatus(configuredUrl, st, live);
            });
        });
    }

    void applyStatus(const std::string& configuredUrl,
                     const NativeSysmoduleInstallStatus& st,
                     const NativeSysmoduleLiveStatus& live) {
        if (!st.exefsInstalled) {
            sysmoduleValue_->setText(
                tr("pipensx/native_install/status_not_installed"));
            sysmoduleValue_->setTextColor(theme::error());
        } else if (!live.reachable) {
            sysmoduleValue_->setText(
                tr("pipensx/native_install/status_stopped"));
            sysmoduleValue_->setTextColor(theme::warning());
        } else {
            sysmoduleValue_->setText(
                live.version.empty() ? std::string("OK") : live.version);
            sysmoduleValue_->setTextColor(theme::success());
        }

        if (configuredUrl.empty()) {
            torrserverValue_->setText(
                tr("pipensx/eshop/torrserver_not_configured"));
            torrserverValue_->setTextColor(theme::warning());
        } else if (live.reachable && live.torrserverOk) {
            torrserverValue_->setText(
                live.torrserverVersion.empty() ? configuredUrl
                                               : live.torrserverVersion);
            torrserverValue_->setTextColor(theme::success());
        } else if (live.reachable) {
            torrserverValue_->setText(
                tr("pipensx/native_install/torrserver_offline"));
            torrserverValue_->setTextColor(theme::warning());
        } else {
            torrserverValue_->setText(configuredUrl);
            torrserverValue_->setTextColor(theme::textSecondary());
        }

        if (ultraNxValue_) {
            const auto vals = settings_ ? settings_->get() : AppSettingsData{};
            const bool unxAuthed =
                !vals.ultraNxAccessToken.empty() ||
                (!vals.ultraNxUsername.empty() && !vals.ultraNxPassword.empty());
            if (!vals.ultraNxEnabled) {
                ultraNxValue_->setText(tr("pipensx/diag/disabled"));
                ultraNxValue_->setTextColor(theme::textSecondary());
            } else if (!unxAuthed) {
                ultraNxValue_->setText(tr("pipensx/eshop/torrserver_not_configured"));
                ultraNxValue_->setTextColor(theme::warning());
            } else {
                ultraNxValue_->setText("OK");
                ultraNxValue_->setTextColor(theme::success());
            }
        }

        if (live.reachable && live.activeStreams > 0) {
            std::string active = live.activeTid.empty()
                ? tr("pipensx/eshop/downloads_streaming")
                : live.activeTid;
            if (live.activeTotal > 0) {
                const int pct = static_cast<int>(
                    (live.activeBytes * 100ULL) / live.activeTotal);
                active += " · " + std::to_string(pct) + "%";
                progressFill_->setWidthPercentage(
                    static_cast<float>(pct < 0 ? 0 : (pct > 100 ? 100 : pct)));
                progressLabel_->setText(formatBytes(live.activeBytes) + " / " +
                                        formatBytes(live.activeTotal));
                progressWrap_->setVisibility(brls::Visibility::VISIBLE);
            } else {
                progressWrap_->setVisibility(brls::Visibility::GONE);
            }
            activeStreamValue_->setText(active);
            activeStreamValue_->setTextColor(theme::accent());
        } else {
            activeStreamValue_->setText(tr("pipensx/eshop/downloads_idle"));
            activeStreamValue_->setTextColor(theme::textSecondary());
            progressWrap_->setVisibility(brls::Visibility::GONE);
        }

        if (live.reachable) {
            pinnedTasksValue_->setText(std::to_string(live.pinnedTasks));
            pinnedTasksValue_->setTextColor(theme::textPrimary());
        } else {
            pinnedTasksValue_->setText("—");
            pinnedTasksValue_->setTextColor(theme::textSecondary());
        }
    }

    AppSettings* settings_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
    bool probeInFlight_ = false;
    brls::RepeatingTimer timer_;
    brls::Label* sysmoduleValue_ = nullptr;
    brls::Label* torrserverValue_ = nullptr;
    brls::Label* ultraNxValue_ = nullptr;
    brls::Label* activeStreamValue_ = nullptr;
    brls::Label* pinnedTasksValue_ = nullptr;
    brls::Box* progressWrap_ = nullptr;
    brls::Label* progressLabel_ = nullptr;
    brls::Box* progressTrack_ = nullptr;
    brls::Box* progressFill_ = nullptr;
    theme::Button* refreshBtn_ = nullptr;
    theme::Button* homeBtn_ = nullptr;
};

} // namespace pipensx::ui
