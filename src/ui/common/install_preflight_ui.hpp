#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <borealis.hpp>

#include "app/download_source_policy.hpp"
#include "app/game_update_install.hpp"
#include "app/native_install_service.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

inline std::string friendlyBackendName(const InstallSourceOption& opt) {
    if (opt.backend == InstallSourceBackend::DirectP2P ||
        opt.backendName == "P2P") {
        return tr("pipensx/native_install/backend_direct_torrent");
    }
    return opt.backendName;
}

inline std::string formatInstallSourceOptionLabel(
    const InstallSourceOption& opt, bool showDeliveryMode) {
    const std::string name = friendlyBackendName(opt);
    if (opt.requiresSignIn) {
        return tr("pipensx/native_install/source_option_sign_in", name);
    }
    if (opt.isEshopBackground) {
        return tr("pipensx/native_install/source_option_eshop", name);
    }
    if (showDeliveryMode) {
        return tr("pipensx/native_install/source_option_in_app", name);
    }
    return name;
}

inline std::string formatInstallSourceOptionSubtitle(
    const InstallSourceOption& opt) {
    if (opt.requiresSignIn)
        return tr("pipensx/native_install/source_desc_ultranx_signin");
    switch (opt.action) {
        case InstallSourceAction::NativeEshopUltraNx:
            return tr("pipensx/native_install/source_desc_native_ultranx");
        case InstallSourceAction::NativeEshopTorrServer:
            return tr("pipensx/native_install/source_desc_native_torrserver");
        case InstallSourceAction::InAppUltraNx:
            return tr("pipensx/native_install/source_desc_inapp_ultranx");
        case InstallSourceAction::InAppPrimary:
            switch (opt.backend) {
                case InstallSourceBackend::DirectP2P:
                    return tr("pipensx/native_install/source_desc_inapp_p2p");
                case InstallSourceBackend::TorrServer:
                    return tr("pipensx/native_install/source_desc_inapp_torrserver");
                case InstallSourceBackend::CloudDebrid:
                    return tr("pipensx/native_install/source_desc_inapp_debrid");
                case InstallSourceBackend::UltraNx:
                    return tr("pipensx/native_install/source_desc_inapp_ultranx");
            }
    }
    return {};
}

inline std::string formatInstallSourceOptionBadge(
    const InstallSourceOption& opt, bool showDeliveryMode,
    NVGcolor& badgeColorOut) {
    if (opt.requiresSignIn) {
        badgeColorOut = theme::warning();
        return tr("pipensx/native_install/badge_sign_in");
    }
    if (opt.isEshopBackground) {
        badgeColorOut = theme::success();
        return tr("pipensx/native_install/badge_home_bg");
    }
    if (showDeliveryMode) {
        badgeColorOut = theme::accent();
        return tr("pipensx/native_install/badge_in_app");
    }
    if (opt.backend == InstallSourceBackend::UltraNx) {
        badgeColorOut = theme::success();
        return "HTTPS";
    }
    if (opt.backend == InstallSourceBackend::DirectP2P) {
        badgeColorOut = theme::accent();
        return tr("pipensx/native_install/badge_torrent");
    }
    if (opt.backend == InstallSourceBackend::TorrServer) {
        badgeColorOut = theme::accent();
        return "LAN";
    }
    if (opt.backend == InstallSourceBackend::CloudDebrid) {
        badgeColorOut = theme::accent();
        return "HTTPS";
    }
    badgeColorOut = theme::accent();
    return {};
}

// Clear, plain-language source & delivery chooser shown when multiple install
// or update routes are available (replaces the cryptic raw Dropdown).
class InstallSourceChooserActivity : public brls::Activity {
public:
    using OnSelect = std::function<void(const InstallSourceOption&)>;

    InstallSourceChooserActivity(std::string title,
                                 std::string subtitle,
                                 std::vector<InstallSourceOption> options,
                                 bool showDeliveryMode,
                                 int defaultIndex,
                                 OnSelect onSelect)
        : title_(std::move(title)),
          subtitle_(std::move(subtitle)),
          options_(std::move(options)),
          showDeliveryMode_(showDeliveryMode),
          defaultIndex_(defaultIndex),
          onSelect_(std::move(onSelect)) {}

    bool isTranslucent() override { return true; }

    brls::View* createContentView() override {
        auto* backdrop = new brls::Box(brls::Axis::COLUMN);
        backdrop->setWidthPercentage(100);
        backdrop->setHeightPercentage(100);
        backdrop->setJustifyContent(brls::JustifyContent::CENTER);
        backdrop->setAlignItems(brls::AlignItems::CENTER);
        backdrop->setBackgroundColor(nvgRGBAf(0.0f, 0.0f, 0.0f, 0.68f));

        auto* panel = new brls::Box(brls::Axis::COLUMN);
        panel->setWidth(760.0f);
        panel->setMaxHeight(620.0f);
        panel->setPadding(24, 28, 22, 28);
        panel->setCornerRadius(theme::kRadiusLarge);
        panel->setBackgroundColor(theme::panel());
        panel->setBorderColor(theme::track());
        panel->setBorderThickness(1.5f);

        auto* heading = new brls::Label();
        heading->setText(title_);
        heading->setFontSize(theme::kFontHeading);
        heading->setTextColor(theme::textPrimary());
        heading->setSingleLine(false);
        heading->setMarginBottom(subtitle_.empty() ? 16.0f : 6.0f);
        panel->addView(heading);

        if (!subtitle_.empty()) {
            auto* sub = new brls::Label();
            sub->setText(subtitle_);
            sub->setFontSize(theme::kFontSmall);
            sub->setTextColor(theme::textSecondary());
            sub->setSingleLine(false);
            sub->setMarginBottom(16);
            panel->addView(sub);
        }

        auto* list = new brls::Box(brls::Axis::COLUMN);
        brls::View* initialFocus = nullptr;

        for (size_t i = 0; i < options_.size(); ++i) {
            const InstallSourceOption opt = options_[i];
            auto* card = makeOptionCard(opt, i + 1 == options_.size());
            list->addView(card);
            if (static_cast<int>(i) == defaultIndex_ || !initialFocus)
                initialFocus = card;
        }
        panel->addView(list);

        auto* hint = new brls::Label();
        hint->setText(tr("pipensx/native_install/chooser_footer_hint"));
        hint->setFontSize(theme::kFontCaption);
        hint->setTextColor(theme::textTertiary());
        hint->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        hint->setMarginTop(14);
        panel->addView(hint);

        backdrop->addView(panel);
        backdrop->registerAction(
            tr("pipensx/common/cancel"), brls::BUTTON_B,
            [](brls::View*) {
                brls::Application::popActivity(
                    brls::TransitionAnimation::FADE);
                return true;
            },
            /*hidden=*/true);

        defaultFocus_ = initialFocus;
        return backdrop;
    }

    void willAppear(bool resetState) override {
        brls::Activity::willAppear(resetState);
        if (defaultFocus_)
            brls::Application::giveFocus(defaultFocus_);
    }

private:
    class OptionCard : public brls::Box {
    public:
        OptionCard(const std::string& title,
                   const std::string& subtitle,
                   const std::string& badge,
                   NVGcolor badgeColor,
                   bool last,
                   std::function<void()> onPick)
            : brls::Box(brls::Axis::COLUMN), onPick_(std::move(onPick)) {
            setFocusable(true);
            setPadding(13, 18, 13, 18);
            if (!last)
                setMarginBottom(10);
            setCornerRadius(theme::kRadiusSmall);
            setHighlightCornerRadius(theme::kRadiusSmall);
            setHideHighlightBackground(true);
            applyStyle(false);

            auto* topRow = new brls::Box(brls::Axis::ROW);
            topRow->setFocusable(false);
            topRow->setAlignItems(brls::AlignItems::CENTER);

            auto* tLbl = new brls::Label();
            tLbl->setText(title);
            tLbl->setFontSize(theme::kFontBody);
            tLbl->setTextColor(theme::textPrimary());
            tLbl->setSingleLine(true);
            tLbl->setGrow(1.0f);
            tLbl->setShrink(1.0f);
            tLbl->setMinWidth(0.0f);
            topRow->addView(tLbl);

            if (!badge.empty()) {
                auto* chip = new brls::Box(brls::Axis::ROW);
                chip->setFocusable(false);
                chip->setShrink(0.0f);
                chip->setMarginLeft(10);
                chip->setPadding(3, 10, 3, 10);
                chip->setCornerRadius(9.0f);
                chip->setBackgroundColor(
                    nvgRGBAf(badgeColor.r, badgeColor.g, badgeColor.b, 0.20f));
                chip->setBorderColor(
                    nvgRGBAf(badgeColor.r, badgeColor.g, badgeColor.b, 0.55f));
                chip->setBorderThickness(1.0f);
                auto* bLbl = new brls::Label();
                bLbl->setText(badge);
                bLbl->setFontSize(13.0f);
                bLbl->setTextColor(badgeColor);
                bLbl->setSingleLine(true);
                chip->addView(bLbl);
                topRow->addView(chip);
            }
            addView(topRow);

            if (!subtitle.empty()) {
                auto* sLbl = new brls::Label();
                sLbl->setText(subtitle);
                sLbl->setFontSize(theme::kFontCaption);
                sLbl->setTextColor(theme::textSecondary());
                sLbl->setSingleLine(false);
                sLbl->setMarginTop(5);
                addView(sLbl);
            }

            registerClickAction([this](brls::View*) {
                if (onPick_)
                    onPick_();
                return true;
            });
            addGestureRecognizer(new brls::TapGestureRecognizer(this));
        }

        void onFocusGained() override {
            brls::Box::onFocusGained();
            applyStyle(true);
        }

        void onFocusLost() override {
            brls::Box::onFocusLost();
            applyStyle(false);
        }

    private:
        void applyStyle(bool focused) {
            setBackgroundColor(focused ? theme::surface()
                                       : nvgRGBAf(theme::surface().r,
                                                  theme::surface().g,
                                                  theme::surface().b, 0.55f));
            setBorderColor(focused ? theme::accent() : theme::track());
            setBorderThickness(focused ? 2.0f : 1.0f);
        }

        std::function<void()> onPick_;
    };

    brls::View* makeOptionCard(const InstallSourceOption& opt, bool last) {
        NVGcolor badgeCol = theme::accent();
        const std::string badge =
            formatInstallSourceOptionBadge(opt, showDeliveryMode_, badgeCol);
        const std::string title =
            formatInstallSourceOptionLabel(opt, showDeliveryMode_);
        const std::string sub = formatInstallSourceOptionSubtitle(opt);
        return new OptionCard(title, sub, badge, badgeCol, last, [this, opt] {
            auto cb = std::move(onSelect_);
            brls::Application::popActivity(
                brls::TransitionAnimation::FADE, [cb = std::move(cb), opt] {
                    if (cb)
                        cb(opt);
                });
        });
    }

    std::string title_;
    std::string subtitle_;
    std::vector<InstallSourceOption> options_;
    bool showDeliveryMode_ = false;
    int defaultIndex_ = 0;
    OnSelect onSelect_;
    brls::View* defaultFocus_ = nullptr;
};

inline void showInstallSourceChooser(
    const std::string& title,
    const std::string& subtitle,
    const InstallSourcePlan& plan,
    bool showDeliveryMode,
    InstallSourceChooserActivity::OnSelect onSelect) {
    brls::Application::pushActivity(
        new InstallSourceChooserActivity(
            title, subtitle, plan.options, showDeliveryMode,
            plan.defaultOptionIndex(), std::move(onSelect)),
        brls::TransitionAnimation::FADE);
}

// BUG-096: Pre-flight HOS firmware compatibility check before starting an
// install or update. Hard-blocks when NCA keyGeneration exceeds console max
// MasterKey; warns with explicit confirmation when CNMT required_system_version
// exceeds console HOS.
inline void checkHosCompatibilityAndProceed(
    uint32_t cnmtRequiredSystemVersion,
    uint8_t ncaKeyGeneration,
    bool eshopNative,
    std::function<void()> onProceed) {
    unsigned hosMaj = 0, hosMin = 0, hosMic = 0;
    queryConsoleHosVersion(hosMaj, hosMin, hosMic);
    const HosCompatibilityResult check = evaluateHosCompatibility(
        cnmtRequiredSystemVersion, ncaKeyGeneration, hosMaj, hosMin, hosMic);

    if (check.verdict == HosCompatVerdict::Ok) {
        if (onProceed)
            onProceed();
        return;
    }

    if (check.verdict == HosCompatVerdict::BlockKeyGeneration) {
        auto* dlg = new brls::Dialog(tr("pipensx/hos/block_keygen_body",
                                        check.requiredHosText,
                                        check.consoleHosText));
        dlg->addButton(tr("pipensx/common/ok"), [] {});
        dlg->open();
        return;
    }

    // WarnCnmtVersion
    const std::string body = tr(
        eshopNative ? "pipensx/hos/warn_eshop_body"
                    : "pipensx/hos/warn_in_app_body",
        check.requiredHosText, check.consoleHosText);
    auto* dlg = new brls::Dialog(body);
    dlg->addButton(tr("pipensx/common/cancel"), [] {});
    dlg->addButton(tr("pipensx/hos/continue_anyway"),
                   [onProceed = std::move(onProceed)] {
                       if (onProceed)
                           onProceed();
                   });
    dlg->open();
}

// Handles HOS verdicts returned by NativeInstallService::handoff*() after
// preparing package metadata. Returns true if the verdict was handled with a
// dialog (so the caller should not also show a generic error toast).
inline bool handleNativeHandoffHosResult(
    const NativeHandoffResult& res,
    std::function<void()> onConfirmAnyway) {
    if (res.hosCheck.verdict == HosCompatVerdict::BlockKeyGeneration) {
        auto* dlg = new brls::Dialog(tr("pipensx/hos/block_keygen_body",
                                        res.hosCheck.requiredHosText,
                                        res.hosCheck.consoleHosText));
        dlg->addButton(tr("pipensx/common/ok"), [] {});
        dlg->open();
        return true;
    }
    if (res.hosCheck.verdict == HosCompatVerdict::WarnCnmtVersion &&
        res.needsHosConfirmation) {
        auto* dlg = new brls::Dialog(tr("pipensx/hos/warn_eshop_body",
                                        res.hosCheck.requiredHosText,
                                        res.hosCheck.consoleHosText));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/hos/continue_anyway"),
                       [onConfirmAnyway = std::move(onConfirmAnyway)] {
                           if (onConfirmAnyway)
                               onConfirmAnyway();
                       });
        dlg->open();
        return true;
    }
    return false;
}

} // namespace pipensx::ui
