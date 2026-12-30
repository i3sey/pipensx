#pragma once

// Smooth fullscreen onboarding ("pipensx 2.0") and step-by-step Source Setup
// Wizard.
//
// Modes:
// - WhatsNew:         4 keynote slides introducing pipensx 2.0 (welcome,
//                     collections, 1-click ports, beta native HOME install)
//                     ending with CTAs to enter the app, open native install
//                     setup, or reconfigure the download source.
// - FirstRun:         Same 4 slides, gliding directly into the interactive
//                     Source Setup Wizard so new users pick a download method
//                     with clear pros/cons and region guidance.
// - SourceWizardOnly: Opens directly on the interactive Source Setup Wizard
//                     (used from the final CTA or the test control API).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <borealis.hpp>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "app/app_settings.hpp"
#include "app/direct_hint.hpp"
#include "app/download_manager.hpp"
#include "app/eshop_override_service.hpp"
#include "app/native_install_service.hpp"
#include "app/onboarding_state.hpp"
#include "app/sysmodule_manager.hpp"
#include "app/ultranx_client.hpp"
#include "ui/common/qr_view.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/debrid_ui.hpp"
#include "ui/first_run_view.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"
#include "ui/ultranx_ui.hpp"

namespace pipensx::ui {

inline constexpr uint32_t kCurrentOnboardingVersion = 2;

enum class OnboardingMode {
    WhatsNew,
    FirstRun,
    SourceWizardOnly,
    NativeWizardOnly,
};

struct OnboardingCallbacks {
    // Called when the user finishes without changing the download source
    // (WhatsNew dismissal).
    std::function<void()> onDismiss;
    // Called when the user taps "Configure background install" on the final
    // slide (navigates to Sysmodules / Native Install).
    std::function<void()> onOpenNativeInstall;
    // Called after the user completes the Source Setup Wizard (new user or
    // re-configuring source). `betaOptIn` reflects whether the user explicitly
    // opted into the Beta HOME background install on slide 3.
    std::function<void(DebridProviderKind, bool, bool)> onSourceConfigured;
};

namespace onboarding_detail {

inline NVGcolor withAlpha(NVGcolor c, float alpha) {
    return nvgRGBAf(c.r, c.g, c.b, std::clamp(alpha, 0.0f, 1.0f));
}

inline NVGcolor lerpColor(NVGcolor a, NVGcolor b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return nvgRGBAf(a.r + (b.r - a.r) * t,
                    a.g + (b.g - a.g) * t,
                    a.b + (b.b - a.b) * t,
                    a.a + (b.a - a.a) * t);
}

inline float smoothWindow(float p, float start, float end) {
    if (end <= start)
        return p >= end ? 1.0f : 0.0f;
    float t = std::clamp((p - start) / (end - start), 0.0f, 1.0f);
    // Cubic ease-out inside the window for buttery landings.
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

inline bool isLightUi() {
    if (theme::isCustom()) {
        return theme::activeTheme == AppTheme::LiquidGlassLight ||
               theme::activeTheme == AppTheme::TerminalLight ||
               theme::activeTheme == AppTheme::MaterialYou;
    }
    return brls::Application::getThemeVariant() == brls::ThemeVariant::LIGHT;
}

inline NVGcolor backgroundColor() {
    if (theme::isCustom())
        return theme::activePalette.background;
    return theme::overlay();
}

// Styled rounded pill button tuned for the fullscreen keynote aesthetic.
class OnboardingPillButton : public brls::Box {
public:
    OnboardingPillButton(const std::string& text, bool primary,
                         std::function<void()> onClick)
        : brls::Box(brls::Axis::ROW), primary_(primary),
          onClick_(std::move(onClick)) {
        setFocusable(true);
        setAlignItems(brls::AlignItems::CENTER);
        setJustifyContent(brls::JustifyContent::CENTER);
        setHeight(primary ? 48.0f : 42.0f);
        setPadding(0, 22, 0, 22);
        setCornerRadius(primary ? 24.0f : 21.0f);
        setHighlightCornerRadius(primary ? 24.0f : 21.0f);
        setHideHighlightBackground(true);
        applyStyle(false);

        label_ = new brls::Label();
        label_->setText(text);
        label_->setFontSize(primary ? theme::kFontSmall + 1.0f : theme::kFontSmall);
        label_->setSingleLine(true);
        label_->setTextColor(primary ? theme::onAccent() : theme::textPrimary());
        addView(label_);

        registerClickAction([this](brls::View*) {
            if (onClick_)
                onClick_();
            return true;
        });
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
    }

    void setText(const std::string& text) { label_->setText(text); }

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
        if (primary_) {
            setBackgroundColor(theme::accent());
            setBorderColor(focused ? theme::textPrimary()
                                   : withAlpha(theme::accent(), 0.0f));
            setBorderThickness(focused ? 2.0f : 0.0f);
        } else {
            setBackgroundColor(focused ? theme::surface()
                                       : withAlpha(theme::surface(), 0.72f));
            setBorderColor(focused ? theme::accent() : theme::track());
            setBorderThickness(focused ? 1.5f : 1.0f);
        }
    }

    bool primary_ = false;
    brls::Label* label_ = nullptr;
    std::function<void()> onClick_;
};

// Focusable option card used in the interactive Source Setup Wizard.
class WizardChoiceCard : public brls::Box {
public:
    WizardChoiceCard(const std::string& title, const std::string& subtitle,
                     std::function<void()> onChoose,
                     std::function<void()> onFocus,
                     const std::string& badge1 = "",
                     NVGcolor badge1Color = nvgRGBAf(0, 0, 0, 0),
                     const std::string& badge2 = "",
                     NVGcolor badge2Color = nvgRGBAf(0, 0, 0, 0))
        : brls::Box(brls::Axis::COLUMN), onChoose_(std::move(onChoose)),
          onFocus_(std::move(onFocus)) {
        setFocusable(true);
        setPadding(12, 18, 12, 18);
        setMarginBottom(10);
        setCornerRadius(theme::kRadiusLarge);
        setHighlightCornerRadius(theme::kRadiusLarge);
        setHideHighlightBackground(true);
        applyStyle(false);

        auto* topRow = new brls::Box(brls::Axis::ROW);
        topRow->setFocusable(false);
        topRow->setAlignItems(brls::AlignItems::CENTER);

        auto* titleLbl = new brls::Label();
        titleLbl->setText(title);
        titleLbl->setFontSize(theme::kFontSmall + 1.0f);
        titleLbl->setTextColor(theme::textPrimary());
        titleLbl->setSingleLine(true);
        titleLbl->setGrow(1);
        topRow->addView(titleLbl);

        auto addChip = [&](const std::string& text, NVGcolor col) {
            if (text.empty())
                return;
            auto* chip = new brls::Box(brls::Axis::ROW);
            chip->setFocusable(false);
            chip->setMarginLeft(8);
            chip->setPadding(3, 9, 3, 9);
            chip->setCornerRadius(10.0f);
            chip->setBackgroundColor(withAlpha(col, 0.20f));
            chip->setBorderColor(withAlpha(col, 0.55f));
            chip->setBorderThickness(1.0f);
            auto* lbl = new brls::Label();
            lbl->setText(text);
            lbl->setFontSize(13.0f);
            lbl->setTextColor(col);
            lbl->setSingleLine(true);
            chip->addView(lbl);
            topRow->addView(chip);
        };
        addChip(badge1, badge1Color);
        addChip(badge2, badge2Color);
        addView(topRow);

        if (!subtitle.empty()) {
            auto* subLbl = new brls::Label();
            subLbl->setText(subtitle);
            subLbl->setFontSize(14.5f);
            subLbl->setTextColor(theme::textSecondary());
            subLbl->setSingleLine(false);
            subLbl->setMarginTop(4);
            addView(subLbl);
        }

        registerClickAction([this](brls::View*) {
            if (onChoose_)
                onChoose_();
            return true;
        });
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        applyStyle(true);
        if (onFocus_)
            onFocus_();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        applyStyle(false);
    }

private:
    void applyStyle(bool focused) {
        setBackgroundColor(focused ? theme::surface()
                                   : withAlpha(theme::panel(), 0.85f));
        setBorderColor(focused ? theme::accent() : theme::track());
        setBorderThickness(focused ? 2.0f : 1.0f);
    }

    std::function<void()> onChoose_;
    std::function<void()> onFocus_;
};

// Framed 16:9 screenshot showcase card with smooth crossfade between two real
// Switch captures and subtle keynote depth shadow.
class ShowcaseCard : public brls::Box {
public:
    ShowcaseCard() : brls::Box(brls::Axis::COLUMN) {
        setFocusable(false);
        setAlignItems(brls::AlignItems::CENTER);

        frameBox_ = new brls::Box();
        frameBox_->setFocusable(false);
        frameBox_->setWidth(608.0f);
        frameBox_->setHeight(342.0f);
        frameBox_->setCornerRadius(16.0f);
        frameBox_->setClipsToBounds(true);
        frameBox_->setBackgroundColor(theme::panel());
        frameBox_->setBorderColor(withAlpha(theme::textPrimary(), 0.14f));
        frameBox_->setBorderThickness(1.5f);

        imgPrimary_ = new brls::Image();
        imgPrimary_->setFocusable(false);
        imgPrimary_->setPositionType(brls::PositionType::ABSOLUTE);
        imgPrimary_->setPositionTop(0);
        imgPrimary_->setPositionLeft(0);
        imgPrimary_->setWidth(608.0f);
        imgPrimary_->setHeight(342.0f);
        imgPrimary_->setScalingType(brls::ImageScalingType::FILL);
        imgPrimary_->setCornerRadius(15.0f);
        frameBox_->addView(imgPrimary_);

        imgSecondary_ = new brls::Image();
        imgSecondary_->setFocusable(false);
        imgSecondary_->setPositionType(brls::PositionType::ABSOLUTE);
        imgSecondary_->setPositionTop(0);
        imgSecondary_->setPositionLeft(0);
        imgSecondary_->setWidth(608.0f);
        imgSecondary_->setHeight(342.0f);
        imgSecondary_->setScalingType(brls::ImageScalingType::FILL);
        imgSecondary_->setCornerRadius(15.0f);
        imgSecondary_->setAlpha(0.0f);
        frameBox_->addView(imgSecondary_);

        addView(frameBox_);

        auto* footerRow = new brls::Box(brls::Axis::ROW);
        footerRow->setFocusable(false);
        footerRow->setMarginTop(14);
        footerRow->setAlignItems(brls::AlignItems::CENTER);
        footerRow->setJustifyContent(brls::JustifyContent::CENTER);

        caption_ = new brls::Label();
        caption_->setFontSize(14.0f);
        caption_->setTextColor(theme::textTertiary());
        caption_->setSingleLine(true);
        footerRow->addView(caption_);

        dotA_ = makeDot(true);
        dotB_ = makeDot(false);
        dotA_->setMarginLeft(12);
        dotB_->setMarginLeft(6);
        footerRow->addView(dotA_);
        footerRow->addView(dotB_);
        addView(footerRow);
    }

    ~ShowcaseCard() override {
        crossfade_.stop();
    }

    void setSlides(const std::string& resPrimary, const std::string& capPrimary,
                   const std::string& resSecondary,
                   const std::string& capSecondary, NVGcolor accentColor) {
        crossfade_.stop();
        showingSecondary_ = false;
        hasSecondary_ = !resSecondary.empty();
        capPrimary_ = capPrimary;
        capSecondary_ = capSecondary;
        accentColor_ = accentColor;

        imgPrimary_->setImageFromRes(resPrimary);
        imgPrimary_->setAlpha(1.0f);
        if (hasSecondary_) {
            imgSecondary_->setVisibility(brls::Visibility::VISIBLE);
            imgSecondary_->setImageFromRes(resSecondary);
            imgSecondary_->setAlpha(0.0f);
            dotA_->setVisibility(brls::Visibility::VISIBLE);
            dotB_->setVisibility(brls::Visibility::VISIBLE);
        } else {
            imgSecondary_->setVisibility(brls::Visibility::GONE);
            dotA_->setVisibility(brls::Visibility::GONE);
            dotB_->setVisibility(brls::Visibility::GONE);
        }
        frameBox_->setBorderColor(withAlpha(accentColor_, 0.35f));
        updateCaptionAndDots(false);
    }

    void toggleShot() {
        if (!hasSecondary_)
            return;
        showingSecondary_ = !showingSecondary_;
        const float from = imgSecondary_->getAlpha();
        const float to = showingSecondary_ ? 1.0f : 0.0f;
        crossfade_.stop();
        crossfade_.reset(from);
        crossfade_.addStep(to, 780, brls::EasingFunction::cubicInOut);
        crossfade_.setTickCallback([this] {
            imgSecondary_->setAlpha(crossfade_.getValue());
        });
        crossfade_.start();
        updateCaptionAndDots(showingSecondary_);
    }

    bool hasSecondary() const { return hasSecondary_; }

    void stopAnimations() { crossfade_.stop(); }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        // Soft ambient drop shadow & colored glow under the 16:9 device card.
        const auto f = frameBox_->getFrame();
        if (f.getWidth() > 0 && f.getHeight() > 0) {
            nvgSave(vg);
            const NVGpaint glow = nvgBoxGradient(
                vg, f.getMinX() - 4.0f, f.getMinY() + 8.0f,
                f.getWidth() + 8.0f, f.getHeight() + 8.0f, 20.0f, 36.0f,
                withAlpha(accentColor_, 0.22f * getAlpha()),
                withAlpha(accentColor_, 0.0f));
            nvgBeginPath(vg);
            nvgRoundedRect(vg, f.getMinX() - 36.0f, f.getMinY() - 24.0f,
                           f.getWidth() + 72.0f, f.getHeight() + 72.0f, 32.0f);
            nvgFillPaint(vg, glow);
            nvgFill(vg);
            nvgRestore(vg);
        }
        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }

private:
    brls::Box* makeDot(bool active) {
        auto* dot = new brls::Box();
        dot->setFocusable(false);
        dot->setWidth(active ? 16.0f : 6.0f);
        dot->setHeight(6.0f);
        dot->setCornerRadius(3.0f);
        dot->setBackgroundColor(active ? theme::accent() : theme::track());
        return dot;
    }

    void updateCaptionAndDots(bool secondary) {
        caption_->setText(secondary ? capSecondary_ : capPrimary_);
        dotA_->setWidth(secondary ? 6.0f : 16.0f);
        dotA_->setBackgroundColor(secondary ? theme::track() : accentColor_);
        dotB_->setWidth(secondary ? 16.0f : 6.0f);
        dotB_->setBackgroundColor(secondary ? accentColor_ : theme::track());
    }

    brls::Box* frameBox_ = nullptr;
    brls::Image* imgPrimary_ = nullptr;
    brls::Image* imgSecondary_ = nullptr;
    brls::Label* caption_ = nullptr;
    brls::Box* dotA_ = nullptr;
    brls::Box* dotB_ = nullptr;
    brls::Animatable crossfade_;
    bool showingSecondary_ = false;
    bool hasSecondary_ = false;
    std::string capPrimary_;
    std::string capSecondary_;
    NVGcolor accentColor_ = theme::accent();
};

// Right-hand inspector panel for the Source Setup Wizard: animated network
// diagram + plain-language explanation + Pros and Cons.
class SourceInfoPanel : public brls::Box {
public:
    SourceInfoPanel() : brls::Box(brls::Axis::COLUMN) {
        setFocusable(false);
        setBackgroundColor(withAlpha(theme::panel(), 0.90f));
        setBorderColor(theme::track());
        setBorderThickness(1.0f);
        setCornerRadius(16.0f);
        setPadding(22, 24, 22, 24);

        eyebrow_ = new brls::Label();
        eyebrow_->setFontSize(13.5f);
        eyebrow_->setTextColor(theme::textTertiary());
        eyebrow_->setMarginBottom(4);
        addView(eyebrow_);

        title_ = new brls::Label();
        title_->setFontSize(22.0f);
        title_->setTextColor(theme::accent());
        title_->setSingleLine(false);
        title_->setMarginBottom(10);
        addView(title_);

        diagram_ = new ModeDiagram();
        diagram_->setMarginBottom(12);
        addView(diagram_);

        whatText_ = new brls::Label();
        whatText_->setFontSize(15.5f);
        whatText_->setTextColor(theme::textPrimary());
        whatText_->setSingleLine(false);
        whatText_->setMarginBottom(14);
        addView(whatText_);

        prosHeading_ = new brls::Label();
        prosHeading_->setText(tr("pipensx/onboarding/pros_heading"));
        prosHeading_->setFontSize(14.0f);
        prosHeading_->setTextColor(theme::success());
        prosHeading_->setMarginBottom(4);
        addView(prosHeading_);

        prosText_ = new brls::Label();
        prosText_->setFontSize(15.0f);
        prosText_->setTextColor(theme::textSecondary());
        prosText_->setSingleLine(false);
        prosText_->setMarginBottom(12);
        addView(prosText_);

        consHeading_ = new brls::Label();
        consHeading_->setText(tr("pipensx/onboarding/cons_heading"));
        consHeading_->setFontSize(14.0f);
        consHeading_->setTextColor(theme::warning());
        consHeading_->setMarginBottom(4);
        addView(consHeading_);

        consText_ = new brls::Label();
        consText_->setFontSize(15.0f);
        consText_->setTextColor(theme::textSecondary());
        consText_->setSingleLine(false);
        addView(consText_);
    }

    ~SourceInfoPanel() override { pulse_.stop(); }

    void setContent(const std::string& eyebrow, const std::string& title,
                    ModeDiagram::Kind diagramKind, const std::string& what,
                    const std::string& pros, const std::string& cons) {
        eyebrow_->setText(eyebrow);
        title_->setText(title);
        diagram_->setKind(diagramKind);
        whatText_->setText(what);
        prosText_->setText(pros);
        consText_->setText(cons);

        // Gentle micro-transition when the user moves focus between sources.
        pulse_.stop();
        pulse_.reset(0.0f);
        setAlpha(0.75f);
        setTranslationY(6.0f);
        pulse_.addStep(1.0f, 240, brls::EasingFunction::cubicOut);
        pulse_.setTickCallback([this] {
            const float v = pulse_.getValue();
            setAlpha(0.75f + 0.25f * v);
            setTranslationY(6.0f * (1.0f - v));
        });
        pulse_.start();
    }

    void stopAnimations() { pulse_.stop(); }

private:
    brls::Label* eyebrow_ = nullptr;
    brls::Label* title_ = nullptr;
    ModeDiagram* diagram_ = nullptr;
    brls::Label* whatText_ = nullptr;
    brls::Label* prosHeading_ = nullptr;
    brls::Label* prosText_ = nullptr;
    brls::Label* consHeading_ = nullptr;
    brls::Label* consText_ = nullptr;
    brls::Animatable pulse_;
};

// Visual combination card for Wizard Step 2 (Primary source + notUltraNX).
class ComboDiagramCard : public brls::Box {
public:
    ComboDiagramCard() : brls::Box(brls::Axis::COLUMN) {
        setFocusable(false);
        setBackgroundColor(withAlpha(theme::panel(), 0.90f));
        setBorderColor(theme::track());
        setBorderThickness(1.0f);
        setCornerRadius(16.0f);
        setPadding(24, 26, 24, 26);

        auto* header = new brls::Label();
        header->setText(tr("pipensx/onboarding/combo_card_title"));
        header->setFontSize(14.5f);
        header->setTextColor(theme::textTertiary());
        header->setMarginBottom(16);
        addView(header);

        primaryRow_ = makeLayerCard(
            tr("pipensx/onboarding/combo_primary_badge"),
            theme::accent(), &primaryTitle_, &primaryDesc_);
        primaryRow_->setMarginBottom(14);
        addView(primaryRow_);

        auto* plus = new brls::Label();
        plus->setText("+");
        plus->setFontSize(22.0f);
        plus->setTextColor(theme::textTertiary());
        plus->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        plus->setMarginBottom(14);
        addView(plus);

        brls::Label* unxTitle = nullptr;
        brls::Label* unxDesc = nullptr;
        auto* unxRow = makeLayerCard(
            tr("pipensx/onboarding/combo_ultranx_badge"),
            theme::success(), &unxTitle, &unxDesc);
        unxTitle->setText(tr("pipensx/onboarding/combo_ultranx_title"));
        unxDesc->setText(tr("pipensx/onboarding/combo_ultranx_desc"));
        addView(unxRow);
    }

    void setPrimarySummary(const std::string& name, const std::string& desc) {
        primaryTitle_->setText(name);
        primaryDesc_->setText(desc);
    }

private:
    brls::Box* makeLayerCard(const std::string& badge, NVGcolor accent,
                             brls::Label** titleOut, brls::Label** descOut) {
        auto* card = new brls::Box(brls::Axis::COLUMN);
        card->setFocusable(false);
        card->setBackgroundColor(withAlpha(theme::surface(), 0.72f));
        card->setBorderColor(withAlpha(accent, 0.45f));
        card->setBorderThickness(1.0f);
        card->setCornerRadius(12.0f);
        card->setPadding(14, 18, 14, 18);

        auto* badgeLbl = new brls::Label();
        badgeLbl->setText(badge);
        badgeLbl->setFontSize(13.0f);
        badgeLbl->setTextColor(accent);
        badgeLbl->setMarginBottom(4);
        card->addView(badgeLbl);

        auto* titleLbl = new brls::Label();
        titleLbl->setFontSize(18.0f);
        titleLbl->setTextColor(theme::textPrimary());
        titleLbl->setMarginBottom(4);
        card->addView(titleLbl);

        auto* descLbl = new brls::Label();
        descLbl->setFontSize(14.5f);
        descLbl->setTextColor(theme::textSecondary());
        descLbl->setSingleLine(false);
        card->addView(descLbl);

        if (titleOut)
            *titleOut = titleLbl;
        if (descOut)
            *descOut = descLbl;
        return card;
    }

    brls::Box* primaryRow_ = nullptr;
    brls::Label* primaryTitle_ = nullptr;
    brls::Label* primaryDesc_ = nullptr;
};

// Vector badge circle for the Native Install checklist — draws a crisp NanoVG
// checkmark or dash so it never relies on missing Unicode font glyphs on Switch.
class ChecklistStepBadge : public brls::View {
public:
    enum class Kind { Number, Done, Skipped };

    ChecklistStepBadge(Kind kind, int number, NVGcolor accent, bool active)
        : kind_(kind), number_(number), accent_(accent), active_(active) {
        setFocusable(false);
        setWidth(32.0f);
        setHeight(32.0f);
        setMarginRight(14);
        setShrink(0.0f);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        const float cx = x + width * 0.5f;
        const float cy = y + height * 0.5f;
        const float r = std::min(width, height) * 0.5f - 1.0f;

        nvgSave(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r);
        if (kind_ == Kind::Done || active_) {
            nvgFillColor(vg, withAlpha(accent_, 0.22f));
        } else {
            nvgFillColor(vg, withAlpha(theme::surface(), 0.90f));
        }
        nvgFill(vg);

        nvgStrokeColor(vg, (kind_ == Kind::Done || active_)
                               ? accent_
                               : withAlpha(theme::textSecondary(), 0.45f));
        nvgStrokeWidth(vg, active_ ? 1.75f : 1.25f);
        nvgStroke(vg);

        if (kind_ == Kind::Done) {
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - 6.5f, cy + 0.5f);
            nvgLineTo(vg, cx - 1.5f, cy + 5.5f);
            nvgLineTo(vg, cx + 7.0f, cy - 4.5f);
            nvgStrokeColor(vg, accent_);
            nvgStrokeWidth(vg, 2.5f);
            nvgLineCap(vg, NVG_ROUND);
            nvgLineJoin(vg, NVG_ROUND);
            nvgStroke(vg);
        } else if (kind_ == Kind::Skipped) {
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - 5.5f, cy);
            nvgLineTo(vg, cx + 5.5f, cy);
            nvgStrokeColor(vg, theme::textSecondary());
            nvgStrokeWidth(vg, 2.2f);
            nvgLineCap(vg, NVG_ROUND);
            nvgStroke(vg);
        } else {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%d", number_);
            nvgFontFaceId(vg, brls::Application::getFont(brls::FONT_REGULAR));
            nvgFontSize(vg, 15.0f);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(vg, active_ ? accent_ : theme::textSecondary());
            nvgText(vg, cx, cy + 0.5f, buf, nullptr);
        }
        nvgRestore(vg);
    }

private:
    Kind kind_;
    int number_;
    NVGcolor accent_;
    bool active_;
};

// Live 4-step visual checklist shown on the right side of the interactive
// Native Install Setup Wizard.
class NativeChecklistCard : public brls::Box {
public:
    enum class StepState { Pending, Active, Done, Skipped };

    NativeChecklistCard(StepState s1, StepState s2, StepState s3, StepState s4)
        : brls::Box(brls::Axis::COLUMN) {
        setFocusable(false);
        setBackgroundColor(withAlpha(theme::panel(), 0.90f));
        setBorderColor(theme::track());
        setBorderThickness(1.0f);
        setCornerRadius(16.0f);
        setPadding(24, 26, 24, 26);

        auto* heading = new brls::Label();
        heading->setText(tr("pipensx/onboarding/nw_checklist_title"));
        heading->setFontSize(15.0f);
        heading->setTextColor(theme::textSecondary());
        heading->setMarginBottom(16);
        addView(heading);

        addRow(1, tr("pipensx/onboarding/nw_step1_short"),
               tr("pipensx/onboarding/nw_step1_sub"), s1);
        addRow(2, tr("pipensx/onboarding/nw_step2_short"),
               tr("pipensx/onboarding/nw_step2_sub"), s2);
        addRow(3, tr("pipensx/onboarding/nw_step3_short"),
               tr("pipensx/onboarding/nw_step3_sub"), s3);
        addRow(4, tr("pipensx/onboarding/nw_step4_short"),
               tr("pipensx/onboarding/nw_step4_sub"), s4, /*last=*/true);
    }

private:
    void addRow(int num, const std::string& title, const std::string& sub,
                StepState state, bool last = false) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setFocusable(false);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setPadding(12, 16, 12, 16);
        row->setCornerRadius(12.0f);
        if (!last)
            row->setMarginBottom(10);

        NVGcolor accent = theme::track();
        if (state == StepState::Done)
            accent = theme::success();
        else if (state == StepState::Active)
            accent = theme::accent();

        row->setBackgroundColor(
            state == StepState::Active
                ? withAlpha(theme::surface(), 0.90f)
                : withAlpha(theme::surface(), 0.48f));
        row->setBorderColor(
            state == StepState::Active
                ? withAlpha(theme::accent(), 0.65f)
                : (state == StepState::Done
                       ? withAlpha(theme::success(), 0.45f)
                       : theme::track()));
        row->setBorderThickness(state == StepState::Active ? 1.5f : 1.0f);

        using BK = ChecklistStepBadge::Kind;
        const BK bk = state == StepState::Done
                          ? BK::Done
                          : (state == StepState::Skipped ? BK::Skipped
                                                         : BK::Number);
        row->addView(new ChecklistStepBadge(
            bk, num, accent, state == StepState::Active));

        auto* textCol = new brls::Box(brls::Axis::COLUMN);
        textCol->setFocusable(false);
        textCol->setGrow(1);

        auto* tLbl = new brls::Label();
        tLbl->setText(title);
        tLbl->setFontSize(16.0f);
        tLbl->setTextColor(state == StepState::Pending
                               ? theme::textSecondary()
                               : theme::textPrimary());
        tLbl->setSingleLine(true);
        textCol->addView(tLbl);

        auto* sLbl = new brls::Label();
        sLbl->setText(sub);
        sLbl->setFontSize(14.5f);
        sLbl->setTextColor(theme::textSecondary());
        sLbl->setSingleLine(false);
        sLbl->setMarginTop(5);
        textCol->addView(sLbl);

        row->addView(textCol);
        addView(row);
    }
};

} // namespace onboarding_detail

// Fullscreen animated keynote & source-wizard view.
class OnboardingView : public brls::Box {
public:
    // Logical pages:
    // 0: Welcome pipensx 2.0 (Hero)
    // 1: Collections
    // 2: Smart 1-click Ports
    // 3: Native Background Install (Beta)
    // 4: Source Wizard Step 0 — Choose primary download method
    // 5: Source Wizard Step 1 — Choose paid Debrid provider (only when Debrid)
    // 6: Source Wizard Step 2 — Add notUltraNX account?
    // 7: Source Wizard Step 3 — Confirm "Only notUltraNX"
    static constexpr int kPageWelcome = 0;
    static constexpr int kPageCollections = 1;
    static constexpr int kPagePorts = 2;
    static constexpr int kPageNative = 3;
    static constexpr int kPageWizardMethod = 4;
    static constexpr int kPageWizardDebrid = 5;
    static constexpr int kPageWizardUltraNxAddon = 6;
    static constexpr int kPageWizardUltraNxOnly = 7;
    static constexpr int kPageNativeAccount = 8;
    static constexpr int kPageNativeSysmodule = 9;
    static constexpr int kPageNativeEshop = 10;
    static constexpr int kPageNativeFinish = 11;

    OnboardingView(AppSettings* settings, DownloadManager* manager,
                   UltraNxIndexService* ultraNxIndex, OnboardingMode mode,
                   OnboardingCallbacks callbacks, int initialSlide = 0)
        : brls::Box(brls::Axis::COLUMN), settings_(settings), manager_(manager),
          ultraNxIndex_(ultraNxIndex), mode_(mode),
          callbacks_(std::move(callbacks)) {
        setWidthPercentage(100);
        setHeightPercentage(100);
        setPadding(40, 56, 30, 56);
        setBackgroundColor(brls::TRANSPARENT);

        directHint_ = classifyDirectHint(consoleTimeZone(), consoleLanguage());
        if (directHint_ == DirectHint::None)
            directHint_ = classifyDirectHint("", brls::Application::getLocale());

        // Main stage fills vertical space above the progress footer.
        stage_ = new brls::Box(brls::Axis::COLUMN);
        stage_->setGrow(1);
        stage_->setJustifyContent(brls::JustifyContent::CENTER);
        addView(stage_);

        // Bottom footer: progress pills on left, subtle controller hints right.
        footer_ = new brls::Box(brls::Axis::ROW);
        footer_->setFocusable(false);
        footer_->setHeight(36.0f);
        footer_->setAlignItems(brls::AlignItems::CENTER);

        dotsRow_ = new brls::Box(brls::Axis::ROW);
        dotsRow_->setFocusable(false);
        dotsRow_->setAlignItems(brls::AlignItems::CENTER);
        dotsRow_->setGrow(1);
        footer_->addView(dotsRow_);

        hintLabel_ = new brls::Label();
        hintLabel_->setFontSize(14.5f);
        hintLabel_->setTextColor(theme::textTertiary());
        hintLabel_->setSingleLine(true);
        footer_->addView(hintLabel_);
        addView(footer_);

        // Global B handler: step backwards smoothly, or dismiss on page 0 when
        // allowed (never dismisses without a source on FirstRun).
        registerAction("", brls::BUTTON_B,
                       [this](brls::View*) {
                           handleBack();
                           return true;
                       },
                       /*hidden=*/true);

        // X toggles the secondary screenshot on feature slides immediately and
        // resets the auto-crossfade timer so it won't snap back right away.
        registerAction("", brls::BUTTON_X,
                       [this](brls::View*) {
                           if (showcaseCard_ && showcaseCard_->hasSecondary()) {
                               showcaseCard_->toggleShot();
                               syncCrossfadeTimer();
                               return true;
                           }
                           return false;
                       },
                       /*hidden=*/true);

        int startPage = kPageWelcome;
        if (mode_ == OnboardingMode::SourceWizardOnly) {
            if (initialSlide >= kPageWizardMethod &&
                initialSlide <= kPageWizardUltraNxOnly)
                startPage = initialSlide;
            else
                startPage = kPageWizardMethod;
        } else if (mode_ == OnboardingMode::NativeWizardOnly) {
            if (initialSlide >= kPageNativeAccount &&
                initialSlide <= kPageNativeFinish)
                startPage = initialSlide;
            else
                startPage = kPageNativeAccount;
        } else {
            if (initialSlide >= kPageWelcome &&
                initialSlide <= kPageNativeFinish)
                startPage = initialSlide;
        }
        currentAccent_ = accentForPage(startPage);
        targetAccent_ = currentAccent_;
        prevAccent_ = currentAccent_;
        showPage(startPage, /*direction=*/1, /*animate=*/true);
    }

    ~OnboardingView() override {
        *alive_ = false;
        stopAllTimersAndAnimations();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        syncCrossfadeTimer();
        if (pendingAccountRefresh_ && page_ == kPageNativeAccount) {
            pendingAccountRefresh_ = false;
            showPage(kPageNativeAccount, 0, /*animate=*/false);
            return;
        }
        if (defaultFocus_)
            brls::Application::giveFocus(defaultFocus_);
    }

    void willDisappear(bool resetState) override {
        stopAllTimersAndAnimations();
        brls::Box::willDisappear(resetState);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        // Gentle ambient breathing timer (~0.016s/frame at 60fps).
        ambientPhase_ += 0.012f;
        if (ambientPhase_ > 62.8318f)
            ambientPhase_ -= 62.8318f;

        nvgSave(vg);
        // Opaque theme-native backdrop.
        const NVGcolor base = onboarding_detail::backgroundColor();
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillColor(vg, nvgRGBAf(base.r, base.g, base.b, 1.0f));
        nvgFill(vg);

        // Breathing dual radial ambient glow tinted to current slide accent.
        const float driftX = std::sin(ambientPhase_ * 0.7f) * 38.0f;
        const float driftY = std::cos(ambientPhase_ * 0.5f) * 24.0f;
        const float glowA = onboarding_detail::isLightUi() ? 0.14f : 0.22f;
        const float glowB = onboarding_detail::isLightUi() ? 0.09f : 0.14f;

        const float cx1 = x + width * 0.76f + driftX;
        const float cy1 = y + height * 0.28f + driftY;
        const NVGpaint orb1 = nvgRadialGradient(
            vg, cx1, cy1, 40.0f, width * 0.52f,
            onboarding_detail::withAlpha(currentAccent_, glowA),
            onboarding_detail::withAlpha(currentAccent_, 0.0f));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillPaint(vg, orb1);
        nvgFill(vg);

        const NVGcolor secondTone = theme::accent();
        const float cx2 = x + width * 0.18f - driftX * 0.8f;
        const float cy2 = y + height * 0.82f - driftY * 0.6f;
        const NVGpaint orb2 = nvgRadialGradient(
            vg, cx2, cy2, 30.0f, width * 0.44f,
            onboarding_detail::withAlpha(secondTone, glowB),
            onboarding_detail::withAlpha(secondTone, 0.0f));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillPaint(vg, orb2);
        nvgFill(vg);
        nvgRestore(vg);

        // Apply subtle floating motion to hero badge when on Welcome slide.
        if (heroIconWrap_ && slideProgress_ >= 0.99f) {
            heroIconWrap_->setTranslationY(std::sin(ambientPhase_ * 1.4f) * 4.0f);
        }

        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }

private:
    void stopAllTimersAndAnimations() {
        slideAnim_.stop();
        colorAnim_.stop();
        crossfadeTimer_.stop();
        if (showcaseCard_)
            showcaseCard_->stopAnimations();
        if (sourceInfo_)
            sourceInfo_->stopAnimations();
    }

    void syncCrossfadeTimer() {
        crossfadeTimer_.stop();
        if (!showcaseCard_ || !showcaseCard_->hasSecondary())
            return;
        crossfadeTimer_.setCallback([this] {
            if (showcaseCard_ && showcaseCard_->hasSecondary())
                showcaseCard_->toggleShot();
        });
        crossfadeTimer_.start(4500);
    }

    NVGcolor accentForPage(int page) const {
        switch (page) {
            case kPageWelcome: return theme::accent();
            case kPageCollections: return theme::accent();
            case kPagePorts: return theme::success();
            case kPageNative: return theme::warning();
            case kPageWizardMethod:
            case kPageWizardDebrid: return theme::accent();
            case kPageWizardUltraNxAddon: return theme::success();
            case kPageWizardUltraNxOnly: return theme::warning();
            case kPageNativeAccount: return theme::accent();
            case kPageNativeSysmodule: return theme::warning();
            case kPageNativeEshop: return theme::accent();
            case kPageNativeFinish:
                return nativeState_.outcome() == NativeWizardOutcome::Ready
                           ? theme::success()
                           : theme::warning();
            default: return theme::accent();
        }
    }

    void markOnboardingSeen() {
        if (!settings_)
            return;
        AppSettingsData values = settings_->get();
        if (values.onboardingVersionSeen >= kCurrentOnboardingVersion)
            return;
        values.onboardingVersionSeen = kCurrentOnboardingVersion;
        std::string err;
        if (!settings_->update(values, err) && !err.empty())
            brls::Application::notify(err);
    }

    void dismissAndRun(std::function<void()> after) {
        stopAllTimersAndAnimations();
        markOnboardingSeen();
        brls::Application::popActivity(
            brls::TransitionAnimation::FADE,
            [cb = std::move(after)] {
                if (cb)
                    cb();
            });
    }

    void commitSourceChoice(DebridProviderKind provider, bool torrenting,
                            bool ultraNxEnabled, bool ultraNxOnly) {
        if (!settings_)
            return;
        AppSettingsData values = settings_->get();
        values.debridProvider = provider;
        values.torrentingEnabled = torrenting;
        values.ultraNxEnabled = ultraNxEnabled;
        values.catalogUltraNxOnly = ultraNxOnly;
        if (ultraNxOnly)
            values.ultraNxPreference = UltraNxSourcePreference::PreferUltraNx;
        values.firstRunCompleted = true;
        if (values.onboardingVersionSeen < kCurrentOnboardingVersion)
            values.onboardingVersionSeen = kCurrentOnboardingVersion;
        std::string error;
        if (!settings_->update(values, error)) {
            brls::Application::notify(error);
            return;
        }
        if (manager_) {
            manager_->setTorrentingEnabled(torrenting);
            manager_->setActiveDebridProvider(provider);
        }
        stopAllTimersAndAnimations();
        auto cb = std::move(callbacks_.onSourceConfigured);
        const bool betaOptIn = betaOptIn_;
        brls::Application::popActivity(
            brls::TransitionAnimation::FADE,
            [cb = std::move(cb), provider, torrenting, betaOptIn] {
                if (cb)
                    cb(provider, torrenting, betaOptIn);
            });
    }

    void handleBack() {
        switch (page_) {
            case kPageWelcome:
                if (mode_ == OnboardingMode::WhatsNew)
                    dismissAndRun(std::move(callbacks_.onDismiss));
                break;
            case kPageCollections:
                showPage(kPageWelcome, -1, true);
                break;
            case kPagePorts:
                showPage(kPageCollections, -1, true);
                break;
            case kPageNative:
                if (betaDetailsExpanded_) {
                    betaDetailsExpanded_ = false;
                    showPage(kPageNative, -1, false);
                } else {
                    showPage(kPagePorts, -1, true);
                }
                break;
            case kPageWizardMethod:
                if (mode_ == OnboardingMode::SourceWizardOnly) {
                    if (settings_ && settings_->get().firstRunCompleted)
                        dismissAndRun(std::move(callbacks_.onDismiss));
                } else {
                    showPage(kPageNative, -1, true);
                }
                break;
            case kPageWizardDebrid:
                showPage(kPageWizardMethod, -1, true);
                break;
            case kPageWizardUltraNxAddon:
                if (!selectedTorrenting_ &&
                    selectedProvider_ != DebridProviderKind::TorrServer &&
                    selectedProvider_ != DebridProviderKind::UltraNx)
                    showPage(kPageWizardDebrid, -1, true);
                else
                    showPage(kPageWizardMethod, -1, true);
                break;
            case kPageWizardUltraNxOnly:
                showPage(kPageWizardMethod, -1, true);
                break;
            case kPageNativeAccount:
                if (nativeBusy_)
                    break;
                if (mode_ == OnboardingMode::NativeWizardOnly)
                    dismissAndRun(std::move(callbacks_.onDismiss));
                else
                    showPage(kPageNative, -1, true);
                break;
            case kPageNativeSysmodule:
                if (!nativeBusy_)
                    showPage(kPageNativeAccount, -1, true);
                break;
            case kPageNativeEshop:
                if (!nativeBusy_)
                    showPage(kPageNativeSysmodule, -1, true);
                break;
            case kPageNativeFinish:
                if (!nativeBusy_)
                    showPage(kPageNativeEshop, -1, true);
                break;
        }
    }

    void rebuildProgressDots() {
        dotsRow_->clearViews();
        const bool inNativeWizard = page_ >= kPageNativeAccount;
        const bool inSourceWizard =
            page_ >= kPageWizardMethod && page_ <= kPageWizardUltraNxOnly;
        int totalDots = 4;
        int activeDot = page_;
        if (inNativeWizard) {
            totalDots = 4;
            activeDot = page_ - kPageNativeAccount;
        } else if (mode_ == OnboardingMode::FirstRun) {
            totalDots = 6;
            if (page_ <= kPageNative)
                activeDot = page_;
            else if (page_ == kPageWizardMethod || page_ == kPageWizardDebrid)
                activeDot = 4;
            else
                activeDot = 5;
        } else if (mode_ == OnboardingMode::SourceWizardOnly || inSourceWizard) {
            totalDots = 2;
            activeDot = (page_ == kPageWizardMethod || page_ == kPageWizardDebrid)
                            ? 0
                            : 1;
        }

        const NVGcolor accent = accentForPage(page_);
        for (int i = 0; i < totalDots; ++i) {
            auto* pill = new brls::Box();
            pill->setFocusable(false);
            const bool active = (i == activeDot);
            pill->setWidth(active ? 28.0f : 8.0f);
            pill->setHeight(8.0f);
            pill->setCornerRadius(4.0f);
            pill->setMarginRight(8);
            pill->setBackgroundColor(
                active
                    ? accent
                    : (i < activeDot
                           ? onboarding_detail::withAlpha(accent, 0.55f)
                           : onboarding_detail::withAlpha(
                                 theme::textSecondary(), 0.34f)));
            dotsRow_->addView(pill);
        }

        if (showcaseCard_ && showcaseCard_->hasSecondary()) {
            hintLabel_->setText(tr(
                (page_ == kPageNative && mode_ == OnboardingMode::WhatsNew)
                    ? "pipensx/onboarding/hints_select_with_shot"
                    : "pipensx/onboarding/hints_with_shot"));
        } else if (page_ == kPageWelcome && mode_ == OnboardingMode::WhatsNew) {
            hintLabel_->setText(tr("pipensx/onboarding/hints_welcome_whatsnew"));
        } else if (page_ == kPageWelcome && mode_ != OnboardingMode::WhatsNew) {
            hintLabel_->setText(tr("pipensx/onboarding/hints_forward_only"));
        } else {
            hintLabel_->setText(tr("pipensx/onboarding/hints_default"));
        }
    }

    void showPage(int page, int direction, bool animate) {
        slideAnim_.stop();
        if (showcaseCard_)
            showcaseCard_->stopAnimations();
        if (sourceInfo_)
            sourceInfo_->stopAnimations();

        page_ = page;
        if (page_ != kPageNative)
            betaDetailsExpanded_ = false;
        slideDir_ = direction >= 0 ? 1.0f : -1.0f;

        if (settings_)
            nativeState_.syncFromSettings(settings_->get());

        // Smoothly cross-tint the ambient background glow only when animating.
        targetAccent_ = accentForPage(page_);
        colorAnim_.stop();
        if (animate) {
            prevAccent_ = currentAccent_;
            colorAnim_.reset(0.0f);
            colorAnim_.addStep(1.0f, 520, brls::EasingFunction::cubicOut);
            colorAnim_.setTickCallback([this] {
                currentAccent_ = onboarding_detail::lerpColor(
                    prevAccent_, targetAccent_, colorAnim_.getValue());
            });
            colorAnim_.start();
        } else {
            currentAccent_ = targetAccent_;
        }

        // Clear focus & child pointers before wiping stage_ so a focused child
        // button is never torn down while still referenced as currentFocus.
        brls::Application::giveFocus(nullptr);
        animItems_.clear();
        showcaseCard_ = nullptr;
        sourceInfo_ = nullptr;
        heroIconWrap_ = nullptr;
        defaultFocus_ = nullptr;
        stage_->clearViews();

        switch (page_) {
            case kPageWelcome: buildWelcomeSlide(); break;
            case kPageCollections:
                buildFeatureSlide(
                    tr("pipensx/onboarding/collections_eyebrow"),
                    tr("pipensx/onboarding/collections_title"),
                    tr("pipensx/onboarding/collections_body_1"),
                    tr("pipensx/onboarding/collections_body_2"), "",
                    "onboarding/collections.jpg",
                    tr("pipensx/onboarding/collections_shot_1"),
                    "onboarding/collections_detail.jpg",
                    tr("pipensx/onboarding/collections_shot_2"),
                    theme::accent(),
                    tr("pipensx/onboarding/collections_next"),
                    [this] { showPage(kPagePorts, 1, true); },
                    [this] { showPage(kPageWelcome, -1, true); });
                break;
            case kPagePorts:
                buildFeatureSlide(
                    tr("pipensx/onboarding/ports_eyebrow"),
                    tr("pipensx/onboarding/ports_title"),
                    tr("pipensx/onboarding/ports_body_1"),
                    tr("pipensx/onboarding/ports_body_2"), "",
                    "onboarding/ports.jpg",
                    tr("pipensx/onboarding/ports_shot_1"),
                    "onboarding/ports_list.jpg",
                    tr("pipensx/onboarding/ports_shot_2"),
                    theme::success(),
                    tr("pipensx/onboarding/ports_next"),
                    [this] { showPage(kPageNative, 1, true); },
                    [this] { showPage(kPageCollections, -1, true); });
                break;
            case kPageNative:
                buildNativeSlide();
                break;
            case kPageWizardMethod:
                buildWizardMethodStep();
                break;
            case kPageWizardDebrid:
                buildWizardDebridStep();
                break;
            case kPageWizardUltraNxAddon:
                buildWizardUltraNxAddonStep();
                break;
            case kPageWizardUltraNxOnly:
                buildWizardUltraNxOnlyStep();
                break;
            case kPageNativeAccount:
                buildNativeAccountStep();
                break;
            case kPageNativeSysmodule:
                buildNativeSysmoduleStep();
                break;
            case kPageNativeEshop:
                buildNativeEshopStep();
                break;
            case kPageNativeFinish:
                buildNativeFinishStep();
                break;
        }

        rebuildProgressDots();
        syncCrossfadeTimer();

        if (defaultFocus_)
            brls::Application::giveFocus(defaultFocus_);

        if (animate) {
            playEntrance();
        } else {
            slideProgress_ = 1.0f;
            applyStagger(1.0f);
        }
    }

    struct AnimItem {
        brls::View* view = nullptr;
        float start = 0.0f;
        float end = 0.6f;
        float offsetX = 0.0f;
        float offsetY = 20.0f;
    };

    void registerAnim(brls::View* v, float start, float end, float ox, float oy) {
        if (!v)
            return;
        animItems_.push_back({v, start, end, ox, oy});
    }

    void applyStagger(float p) {
        for (const auto& item : animItems_) {
            const float e = onboarding_detail::smoothWindow(p, item.start, item.end);
            item.view->setAlpha(e);
            item.view->setTranslationX(item.offsetX * (1.0f - e));
            item.view->setTranslationY(item.offsetY * (1.0f - e));
        }
    }

    void playEntrance() {
        slideAnim_.stop();
        slideProgress_ = 0.0f;
        applyStagger(0.0f);
        slideAnim_.reset(0.0f);
        slideAnim_.addStep(1.0f, 540, brls::EasingFunction::cubicOut);
        slideAnim_.setTickCallback([this] {
            slideProgress_ = slideAnim_.getValue();
            applyStagger(slideProgress_);
        });
        slideAnim_.setEndCallback([this](bool finished) {
            if (finished) {
                slideProgress_ = 1.0f;
                applyStagger(1.0f);
            }
        });
        slideAnim_.start();
    }

    brls::Box* makeEyebrowPill(const std::string& text, NVGcolor color) {
        auto* wrap = new brls::Box(brls::Axis::ROW);
        wrap->setFocusable(false);
        wrap->setAlignSelf(brls::AlignSelf::FLEX_START);
        wrap->setPadding(5, 14, 5, 14);
        wrap->setCornerRadius(14.0f);
        wrap->setBackgroundColor(onboarding_detail::withAlpha(color, 0.16f));
        wrap->setBorderColor(onboarding_detail::withAlpha(color, 0.45f));
        wrap->setBorderThickness(1.0f);
        auto* lbl = new brls::Label();
        lbl->setText(text);
        lbl->setFontSize(14.0f);
        lbl->setTextColor(color);
        lbl->setSingleLine(true);
        wrap->addView(lbl);
        return wrap;
    }

    void buildWelcomeSlide() {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setAlignItems(brls::AlignItems::CENTER);
        root->setJustifyContent(brls::JustifyContent::CENTER);
        root->setWidthPercentage(100);

        heroIconWrap_ = new brls::Box(brls::Axis::ROW);
        heroIconWrap_->setFocusable(false);
        heroIconWrap_->setWidth(96.0f);
        heroIconWrap_->setHeight(96.0f);
        heroIconWrap_->setCornerRadius(22.0f);
        heroIconWrap_->setClipsToBounds(true);
        heroIconWrap_->setBackgroundColor(brls::TRANSPARENT);
        heroIconWrap_->setBorderColor(
            onboarding_detail::withAlpha(theme::accent(), 0.55f));
        heroIconWrap_->setBorderThickness(1.5f);
        heroIconWrap_->setAlignItems(brls::AlignItems::CENTER);
        heroIconWrap_->setJustifyContent(brls::JustifyContent::CENTER);
        heroIconWrap_->setMarginBottom(22);

        auto* icon = new brls::Image();
        icon->setWidth(96.0f);
        icon->setHeight(96.0f);
        icon->setCornerRadius(21.0f);
        icon->setScalingType(brls::ImageScalingType::FILL);
        icon->setImageFromRes("icon.png");
        heroIconWrap_->addView(icon);
        root->addView(heroIconWrap_);
        registerAnim(heroIconWrap_, 0.00f, 0.55f, 0.0f, 22.0f);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/welcome_badge"), theme::accent());
        pill->setAlignSelf(brls::AlignSelf::CENTER);
        pill->setMarginBottom(16);
        root->addView(pill);
        registerAnim(pill, 0.06f, 0.60f, 0.0f, 16.0f);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/welcome_title"));
        title->setFontSize(38.0f);
        title->setTextColor(theme::textPrimary());
        title->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        title->setSingleLine(false);
        title->setMaxWidth(820.0f);
        title->setMarginBottom(16);
        root->addView(title);
        registerAnim(title, 0.12f, 0.72f, 0.0f, 22.0f);

        auto* subtitle = new brls::Label();
        subtitle->setText(tr("pipensx/onboarding/welcome_body"));
        subtitle->setFontSize(20.0f);
        subtitle->setTextColor(theme::textSecondary());
        subtitle->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        subtitle->setSingleLine(false);
        subtitle->setMaxWidth(740.0f);
        subtitle->setMarginBottom(34);
        root->addView(subtitle);
        registerAnim(subtitle, 0.20f, 0.84f, 0.0f, 20.0f);

        auto* btnRow = new brls::Box(brls::Axis::ROW);
        btnRow->setAlignItems(brls::AlignItems::CENTER);
        btnRow->setJustifyContent(brls::JustifyContent::CENTER);

        auto* startBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/welcome_cta"), /*primary=*/true,
            [this] { showPage(kPageCollections, 1, true); });
        startBtn->setMinWidth(230.0f);
        btnRow->addView(startBtn);
        defaultFocus_ = startBtn;

        if (mode_ == OnboardingMode::WhatsNew) {
            auto* skipBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/skip"), /*primary=*/false,
                [this] { dismissAndRun(std::move(callbacks_.onDismiss)); });
            skipBtn->setMarginLeft(14);
            btnRow->addView(skipBtn);
        } else if (mode_ == OnboardingMode::FirstRun) {
            auto* skipBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/skip_to_setup"), /*primary=*/false,
                [this] { showPage(kPageWizardMethod, 1, true); });
            skipBtn->setMarginLeft(14);
            btnRow->addView(skipBtn);
        }

        root->addView(btnRow);
        registerAnim(btnRow, 0.30f, 1.00f, 0.0f, 18.0f);
        stage_->addView(root);
    }

    void buildFeatureSlide(
        const std::string& eyebrow, const std::string& headline,
        const std::string& body1, const std::string& body2,
        const std::string& callout, const std::string& imgPrimary,
        const std::string& shotCap1, const std::string& imgSecondary,
        const std::string& shotCap2, NVGcolor accentColor,
        const std::string& nextLabel, std::function<void()> onNext,
        std::function<void()> onBack) {
        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(44);
        left->setShrink(0);
        left->setMarginRight(36);

        auto* pill = makeEyebrowPill(eyebrow, accentColor);
        pill->setMarginBottom(16);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.52f, 0.0f, 14.0f);

        auto* title = new brls::Label();
        title->setText(headline);
        title->setFontSize(29.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(16);
        left->addView(title);
        registerAnim(title, 0.08f, 0.66f, 0.0f, 20.0f);

        auto* p1 = new brls::Label();
        p1->setText(body1);
        p1->setFontSize(17.5f);
        p1->setTextColor(theme::textSecondary());
        p1->setSingleLine(false);
        p1->setMarginBottom(12);
        left->addView(p1);
        registerAnim(p1, 0.15f, 0.78f, 0.0f, 18.0f);

        if (!body2.empty()) {
            auto* p2 = new brls::Label();
            p2->setText(body2);
            p2->setFontSize(17.5f);
            p2->setTextColor(theme::textSecondary());
            p2->setSingleLine(false);
            p2->setMarginBottom(callout.empty() ? 24 : 14);
            left->addView(p2);
            registerAnim(p2, 0.22f, 0.85f, 0.0f, 16.0f);
        }

        if (!callout.empty()) {
            auto* box = new brls::Box(brls::Axis::COLUMN);
            box->setFocusable(false);
            box->setPadding(12, 14, 12, 14);
            box->setCornerRadius(12.0f);
            box->setBackgroundColor(
                onboarding_detail::withAlpha(theme::warning(), 0.13f));
            box->setBorderColor(
                onboarding_detail::withAlpha(theme::warning(), 0.42f));
            box->setBorderThickness(1.0f);
            box->setMarginBottom(20);
            auto* lbl = new brls::Label();
            lbl->setText(callout);
            lbl->setFontSize(14.5f);
            lbl->setTextColor(theme::warning());
            lbl->setSingleLine(false);
            box->addView(lbl);
            left->addView(box);
            registerAnim(box, 0.26f, 0.90f, 0.0f, 14.0f);
        }

        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setAlignItems(brls::AlignItems::CENTER);

        auto* nextBtn = new onboarding_detail::OnboardingPillButton(
            nextLabel, /*primary=*/true, std::move(onNext));
        nextBtn->setMinWidth(210.0f);
        actions->addView(nextBtn);
        defaultFocus_ = nextBtn;

        if (onBack) {
            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                std::move(onBack));
            backBtn->setMarginLeft(12);
            actions->addView(backBtn);
        }

        left->addView(actions);
        registerAnim(actions, 0.30f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        auto* right = new brls::Box(brls::Axis::COLUMN);
        right->setGrow(1);
        right->setAlignItems(brls::AlignItems::CENTER);
        right->setJustifyContent(brls::JustifyContent::CENTER);

        showcaseCard_ = new onboarding_detail::ShowcaseCard();
        showcaseCard_->setSlides(imgPrimary, shotCap1, imgSecondary, shotCap2,
                                 accentColor);
        right->addView(showcaseCard_);
        registerAnim(showcaseCard_, 0.10f, 0.86f, 28.0f * slideDir_, 10.0f);
        split->addView(right);

        stage_->addView(split);
    }

    brls::Box* makeBetaTradeoffRow(const std::string& titleText,
                                   const std::string& descText, bool last) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setFocusable(false);
        row->setAlignItems(brls::AlignItems::FLEX_START);
        row->setPadding(12, 16, 12, 16);
        row->setCornerRadius(12.0f);
        row->setBackgroundColor(
            onboarding_detail::withAlpha(theme::surface(), 0.72f));
        row->setBorderColor(
            onboarding_detail::withAlpha(theme::warning(), 0.35f));
        row->setBorderThickness(1.0f);
        if (!last)
            row->setMarginBottom(10);

        auto* dot = new brls::Box();
        dot->setFocusable(false);
        dot->setWidth(10.0f);
        dot->setHeight(10.0f);
        dot->setCornerRadius(5.0f);
        dot->setShrink(0.0f);
        dot->setMarginTop(6);
        dot->setMarginRight(12);
        dot->setBackgroundColor(theme::warning());
        row->addView(dot);

        auto* col = new brls::Box(brls::Axis::COLUMN);
        col->setFocusable(false);
        col->setGrow(1);

        auto* tLbl = new brls::Label();
        tLbl->setText(titleText);
        tLbl->setFontSize(16.0f);
        tLbl->setTextColor(theme::textPrimary());
        tLbl->setSingleLine(false);
        col->addView(tLbl);

        auto* dLbl = new brls::Label();
        dLbl->setText(descText);
        dLbl->setFontSize(14.5f);
        dLbl->setTextColor(theme::textSecondary());
        dLbl->setSingleLine(false);
        dLbl->setMarginTop(4);
        col->addView(dLbl);

        row->addView(col);
        return row;
    }

    void buildNativeSlide() {
        if (betaDetailsExpanded_ && mode_ == OnboardingMode::FirstRun) {
            buildNativeDetailsSlide();
            return;
        }

        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(47);
        left->setShrink(0);
        left->setMarginRight(34);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/native_eyebrow"), theme::warning());
        pill->setMarginBottom(14);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.48f, 0.0f, 12.0f);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/native_title"));
        title->setFontSize(28.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(14);
        left->addView(title);
        registerAnim(title, 0.07f, 0.62f, 0.0f, 18.0f);

        auto* body = new brls::Label();
        body->setText(tr("pipensx/onboarding/native_optin_body"));
        body->setFontSize(17.0f);
        body->setTextColor(theme::textSecondary());
        body->setSingleLine(false);
        body->setMarginBottom(24);
        left->addView(body);
        registerAnim(body, 0.14f, 0.78f, 0.0f, 16.0f);

        auto* actions = new brls::Box(brls::Axis::COLUMN);
        auto* skipBetaBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/native_btn_skip_beta"), /*primary=*/true,
            [this] {
                betaOptIn_ = false;
                if (mode_ == OnboardingMode::FirstRun)
                    showPage(kPageWizardMethod, 1, true);
                else
                    dismissAndRun(std::move(callbacks_.onDismiss));
            });
        skipBetaBtn->setMarginBottom(10);
        actions->addView(skipBetaBtn);
        defaultFocus_ = skipBetaBtn;

        auto* tryBetaBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/native_btn_try_beta"), /*primary=*/false,
            [this] {
                betaOptIn_ = true;
                if (mode_ == OnboardingMode::WhatsNew) {
                    showPage(kPageNativeAccount, 1, true);
                } else {
                    betaDetailsExpanded_ = true;
                    showPage(kPageNative, 1, false);
                }
            });
        actions->addView(tryBetaBtn);

        left->addView(actions);
        registerAnim(actions, 0.26f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        auto* card = new brls::Box(brls::Axis::COLUMN);
        card->setFocusable(false);
        card->setGrow(1);
        card->setBackgroundColor(
            onboarding_detail::withAlpha(theme::panel(), 0.90f));
        card->setBorderColor(
            onboarding_detail::withAlpha(theme::warning(), 0.45f));
        card->setBorderThickness(1.25f);
        card->setCornerRadius(16.0f);
        card->setPadding(24, 26, 24, 26);

        auto* cardHeading = new brls::Label();
        cardHeading->setText(tr("pipensx/onboarding/native_tradeoffs_heading"));
        cardHeading->setFontSize(15.0f);
        cardHeading->setTextColor(theme::warning());
        cardHeading->setMarginBottom(16);
        card->addView(cardHeading);

        card->addView(makeBetaTradeoffRow(
            tr("pipensx/onboarding/native_tradeoff_source_title"),
            tr("pipensx/onboarding/native_tradeoff_source_desc"), false));
        card->addView(makeBetaTradeoffRow(
            tr("pipensx/onboarding/native_tradeoff_ram_title"),
            tr("pipensx/onboarding/native_tradeoff_ram_desc"), false));
        card->addView(makeBetaTradeoffRow(
            tr("pipensx/onboarding/native_tradeoff_reboot_title"),
            tr("pipensx/onboarding/native_tradeoff_reboot_desc"), true));

        split->addView(card);
        registerAnim(card, 0.12f, 0.88f, 24.0f * slideDir_, 12.0f);

        stage_->addView(split);
    }

    void buildNativeDetailsSlide() {
        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(44);
        left->setShrink(0);
        left->setMarginRight(36);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/native_eyebrow"), theme::warning());
        pill->setMarginBottom(14);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.48f, 0.0f, 12.0f);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/native_title"));
        title->setFontSize(28.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(14);
        left->addView(title);
        registerAnim(title, 0.07f, 0.62f, 0.0f, 18.0f);

        auto* p1 = new brls::Label();
        p1->setText(tr("pipensx/onboarding/native_body_first_run"));
        p1->setFontSize(17.0f);
        p1->setTextColor(theme::textSecondary());
        p1->setSingleLine(false);
        p1->setMarginBottom(14);
        left->addView(p1);
        registerAnim(p1, 0.14f, 0.76f, 0.0f, 16.0f);

        auto* notice = new brls::Box(brls::Axis::COLUMN);
        notice->setFocusable(false);
        notice->setPadding(11, 14, 11, 14);
        notice->setCornerRadius(12.0f);
        notice->setBackgroundColor(
            onboarding_detail::withAlpha(theme::accent(), 0.14f));
        notice->setBorderColor(
            onboarding_detail::withAlpha(theme::accent(), 0.45f));
        notice->setBorderThickness(1.0f);
        notice->setMarginBottom(18);
        auto* noticeLbl = new brls::Label();
        noticeLbl->setText(tr("pipensx/onboarding/native_ultranx_note"));
        noticeLbl->setFontSize(15.5f);
        noticeLbl->setTextColor(theme::textPrimary());
        noticeLbl->setSingleLine(false);
        notice->addView(noticeLbl);
        left->addView(notice);
        registerAnim(notice, 0.22f, 0.86f, 0.0f, 14.0f);

        auto* actions = new brls::Box(brls::Axis::ROW);
        auto* setupBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/native_next_setup"), /*primary=*/true,
            [this] { showPage(kPageWizardMethod, 1, true); });
        setupBtn->setGrow(1);
        actions->addView(setupBtn);
        defaultFocus_ = setupBtn;

        auto* backBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/back"), /*primary=*/false, [this] {
                betaDetailsExpanded_ = false;
                showPage(kPageNative, -1, false);
            });
        backBtn->setMarginLeft(10);
        actions->addView(backBtn);

        left->addView(actions);
        registerAnim(actions, 0.30f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        auto* right = new brls::Box(brls::Axis::COLUMN);
        right->setGrow(1);
        right->setAlignItems(brls::AlignItems::CENTER);
        right->setJustifyContent(brls::JustifyContent::CENTER);

        showcaseCard_ = new onboarding_detail::ShowcaseCard();
        showcaseCard_->setSlides(
            "onboarding/native_detail.jpg",
            tr("pipensx/onboarding/native_shot_1"),
            "onboarding/native_sysmods.jpg",
            tr("pipensx/onboarding/native_shot_2"),
            theme::warning());
        right->addView(showcaseCard_);
        registerAnim(showcaseCard_, 0.10f, 0.86f, 28.0f * slideDir_, 10.0f);
        split->addView(right);

        stage_->addView(split);
    }

    void buildWizardMethodStep() {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidthPercentage(100);

        auto* headerRow = new brls::Box(brls::Axis::COLUMN);
        headerRow->setMarginBottom(16);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/wizard_step1_badge"), theme::accent());
        pill->setMarginBottom(10);
        headerRow->addView(pill);
        registerAnim(pill, 0.00f, 0.45f, 0.0f, 12.0f);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/wizard_step1_title"));
        title->setFontSize(28.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(6);
        headerRow->addView(title);
        registerAnim(title, 0.06f, 0.60f, 0.0f, 16.0f);

        std::string regionText;
        NVGcolor regionColor = theme::textSecondary();
        if (directHint_ == DirectHint::Recommended) {
            regionText = tr("pipensx/onboarding/wizard_region_cis");
            regionColor = theme::success();
        } else if (directHint_ == DirectHint::Discouraged) {
            regionText = tr("pipensx/onboarding/wizard_region_strict");
            regionColor = theme::warning();
        } else {
            regionText = tr("pipensx/onboarding/wizard_region_neutral");
        }
        auto* sub = new brls::Label();
        sub->setText(regionText);
        sub->setFontSize(15.5f);
        sub->setTextColor(regionColor);
        sub->setSingleLine(false);
        headerRow->addView(sub);
        registerAnim(sub, 0.12f, 0.70f, 0.0f, 14.0f);
        root->addView(headerRow);

        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::STRETCH);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(47);
        left->setShrink(0);
        left->setMarginRight(26);

        auto updateDirect = [this] {
            if (!sourceInfo_)
                return;
            sourceInfo_->setContent(
                tr("pipensx/onboarding/src_direct_tag"),
                tr("pipensx/onboarding/src_direct_title"),
                ModeDiagram::Kind::Direct,
                tr("pipensx/onboarding/src_direct_what"),
                tr("pipensx/onboarding/src_direct_pros"),
                tr("pipensx/onboarding/src_direct_cons"));
        };
        auto updateTorrServer = [this] {
            if (!sourceInfo_)
                return;
            sourceInfo_->setContent(
                tr("pipensx/onboarding/src_torrserver_tag"),
                tr("pipensx/onboarding/src_torrserver_title"),
                ModeDiagram::Kind::TorrServer,
                tr("pipensx/onboarding/src_torrserver_what"),
                tr("pipensx/onboarding/src_torrserver_pros"),
                tr("pipensx/onboarding/src_torrserver_cons"));
        };
        auto updateDebrid = [this] {
            if (!sourceInfo_)
                return;
            sourceInfo_->setContent(
                tr("pipensx/onboarding/src_debrid_tag"),
                tr("pipensx/onboarding/src_debrid_title"),
                ModeDiagram::Kind::TorBox,
                tr("pipensx/onboarding/src_debrid_what"),
                tr("pipensx/onboarding/src_debrid_pros"),
                tr("pipensx/onboarding/src_debrid_cons"));
        };
        auto updateUltraNx = [this] {
            if (!sourceInfo_)
                return;
            sourceInfo_->setContent(
                tr("pipensx/onboarding/src_ultranx_tag"),
                tr("pipensx/onboarding/src_ultranx_title"),
                ModeDiagram::Kind::UltraNx,
                tr("pipensx/onboarding/src_ultranx_what"),
                tr("pipensx/onboarding/src_ultranx_pros"),
                tr("pipensx/onboarding/src_ultranx_cons"));
        };

        auto* directCard = new onboarding_detail::WizardChoiceCard(
            tr("pipensx/onboarding/src_direct_title"),
            tr("pipensx/onboarding/src_direct_short"),
            [this] {
                selectedProvider_ = DebridProviderKind::TorBox;
                selectedTorrenting_ = true;
                showPage(kPageWizardUltraNxAddon, 1, true);
            },
            updateDirect,
            tr("pipensx/first_run/chip_free"), theme::success(),
            directHint_ == DirectHint::Recommended
                ? tr("pipensx/onboarding/chip_cis")
                : "",
            theme::accent());

        auto* torrCard = new onboarding_detail::WizardChoiceCard(
            tr("pipensx/onboarding/src_torrserver_title"),
            tr("pipensx/onboarding/src_torrserver_short"),
            [this] {
                selectedProvider_ = DebridProviderKind::TorrServer;
                selectedTorrenting_ = false;
                showPage(kPageWizardUltraNxAddon, 1, true);
            },
            updateTorrServer,
            tr("pipensx/first_run/chip_free"), theme::success(),
            tr("pipensx/onboarding/chip_beta_home"), theme::accent());

        auto* debridCard = new onboarding_detail::WizardChoiceCard(
            tr("pipensx/onboarding/src_debrid_title"),
            tr("pipensx/onboarding/src_debrid_short"),
            [this] {
                selectedTorrenting_ = false;
                showPage(kPageWizardDebrid, 1, true);
            },
            updateDebrid,
            tr("pipensx/first_run/chip_paid"), theme::warning());

        auto* ultraCard = new onboarding_detail::WizardChoiceCard(
            tr("pipensx/onboarding/src_ultranx_title"),
            tr("pipensx/onboarding/src_ultranx_short"),
            [this] { showPage(kPageWizardUltraNxOnly, 1, true); },
            updateUltraNx,
            tr("pipensx/first_run/chip_free"), theme::success(),
            tr("pipensx/first_run/chip_not_all_games"), theme::warning());

        left->addView(directCard);
        left->addView(torrCard);
        left->addView(debridCard);
        left->addView(ultraCard);

        const bool preferDirect = directHint_ == DirectHint::Recommended;
        defaultFocus_ = preferDirect ? static_cast<brls::View*>(directCard)
                                     : static_cast<brls::View*>(torrCard);

        registerAnim(left, 0.16f, 0.85f, -18.0f * slideDir_, 14.0f);
        split->addView(left);

        sourceInfo_ = new onboarding_detail::SourceInfoPanel();
        sourceInfo_->setGrow(1);
        split->addView(sourceInfo_);
        registerAnim(sourceInfo_, 0.18f, 0.92f, 22.0f * slideDir_, 12.0f);

        if (preferDirect)
            updateDirect();
        else
            updateTorrServer();

        root->addView(split);
        stage_->addView(root);
    }

    void buildWizardDebridStep() {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidthPercentage(100);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/wizard_debrid_badge"), theme::warning());
        pill->setMarginBottom(10);
        root->addView(pill);
        registerAnim(pill, 0.00f, 0.45f, 0.0f, 12.0f);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/wizard_debrid_title"));
        title->setFontSize(28.0f);
        title->setTextColor(theme::textPrimary());
        title->setMarginBottom(16);
        root->addView(title);
        registerAnim(title, 0.08f, 0.62f, 0.0f, 16.0f);

        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::STRETCH);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(47);
        left->setShrink(0);
        left->setMarginRight(26);

        struct DebridEntry {
            DebridProviderKind kind;
            ModeDiagram::Kind diagram;
            const char* nameKey;
            const char* howKey;
            const char* setupKey;
        };
        const DebridEntry entries[] = {
            {DebridProviderKind::RealDebrid, ModeDiagram::Kind::RealDebrid,
             "pipensx/first_run/realdebrid", "pipensx/first_run/realdebrid_how",
             "pipensx/first_run/realdebrid_setup"},
            {DebridProviderKind::AllDebrid, ModeDiagram::Kind::AllDebrid,
             "pipensx/first_run/alldebrid", "pipensx/first_run/alldebrid_how",
             "pipensx/first_run/alldebrid_setup"},
            {DebridProviderKind::TorBox, ModeDiagram::Kind::TorBox,
             "pipensx/first_run/torbox", "pipensx/first_run/torbox_how",
             "pipensx/first_run/torbox_setup"},
            {DebridProviderKind::DebridLink, ModeDiagram::Kind::DebridLink,
             "pipensx/first_run/debridlink", "pipensx/first_run/debridlink_how",
             "pipensx/first_run/debridlink_setup"},
            {DebridProviderKind::Premiumize, ModeDiagram::Kind::Premiumize,
             "pipensx/first_run/premiumize", "pipensx/first_run/premiumize_how",
             "pipensx/first_run/premiumize_setup"},
        };

        auto showDebrid = [this](const DebridEntry& e) {
            if (!sourceInfo_)
                return;
            sourceInfo_->setContent(
                tr("pipensx/onboarding/src_debrid_tag"), tr(e.nameKey),
                e.diagram, tr(e.howKey),
                tr("pipensx/onboarding/src_debrid_pros"), tr(e.setupKey));
        };

        for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
            const DebridEntry entry = entries[i];
            auto* card = new onboarding_detail::WizardChoiceCard(
                tr(entry.nameKey), "",
                [this, entry] {
                    selectedProvider_ = entry.kind;
                    selectedTorrenting_ = false;
                    showPage(kPageWizardUltraNxAddon, 1, true);
                },
                [showDebrid, entry] { showDebrid(entry); },
                tr("pipensx/first_run/chip_paid"), theme::warning());
            left->addView(card);
            if (i == 0)
                defaultFocus_ = card;
        }
        registerAnim(left, 0.14f, 0.85f, -18.0f * slideDir_, 14.0f);
        split->addView(left);

        sourceInfo_ = new onboarding_detail::SourceInfoPanel();
        sourceInfo_->setGrow(1);
        split->addView(sourceInfo_);
        registerAnim(sourceInfo_, 0.16f, 0.92f, 22.0f * slideDir_, 12.0f);
        showDebrid(entries[0]);

        root->addView(split);
        stage_->addView(root);
    }

    void buildWizardUltraNxAddonStep() {
        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(48);
        left->setShrink(0);
        left->setMarginRight(34);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/wizard_step2_badge"), theme::success());
        pill->setMarginBottom(14);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.50f, 0.0f, 14.0f);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/wizard_ultranx_title"));
        title->setFontSize(28.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(14);
        left->addView(title);
        registerAnim(title, 0.08f, 0.65f, 0.0f, 18.0f);

        auto* body = new brls::Label();
        body->setText(tr("pipensx/onboarding/wizard_ultranx_body"));
        body->setFontSize(17.0f);
        body->setTextColor(theme::textSecondary());
        body->setSingleLine(false);
        body->setMarginBottom(14);
        left->addView(body);
        registerAnim(body, 0.16f, 0.80f, 0.0f, 16.0f);

        auto* note = new brls::Label();
        note->setText(tr("pipensx/onboarding/wizard_ultranx_note"));
        note->setFontSize(15.0f);
        note->setTextColor(theme::textTertiary());
        note->setSingleLine(false);
        note->setMarginBottom(24);
        left->addView(note);
        registerAnim(note, 0.22f, 0.86f, 0.0f, 14.0f);

        auto* actions = new brls::Box(brls::Axis::COLUMN);
        auto* yesBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/wizard_ultranx_yes"), /*primary=*/true,
            [this] {
                commitSourceChoice(selectedProvider_, selectedTorrenting_,
                                   /*ultraNxEnabled=*/true,
                                   /*ultraNxOnly=*/false);
            });
        yesBtn->setMarginBottom(10);
        actions->addView(yesBtn);
        defaultFocus_ = yesBtn;

        auto* noRow = new brls::Box(brls::Axis::ROW);
        auto* noBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/wizard_ultranx_no"), /*primary=*/false,
            [this] {
                commitSourceChoice(selectedProvider_, selectedTorrenting_,
                                   /*ultraNxEnabled=*/false,
                                   /*ultraNxOnly=*/false);
            });
        noBtn->setGrow(1);
        noRow->addView(noBtn);

        auto* backBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/back"), /*primary=*/false,
            [this] { handleBack(); });
        backBtn->setMarginLeft(10);
        noRow->addView(backBtn);
        actions->addView(noRow);

        left->addView(actions);
        registerAnim(actions, 0.30f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        auto* combo = new onboarding_detail::ComboDiagramCard();
        combo->setGrow(1);
        if (selectedTorrenting_) {
            combo->setPrimarySummary(
                tr("pipensx/onboarding/src_direct_title"),
                tr("pipensx/onboarding/combo_primary_full_catalog"));
        } else if (selectedProvider_ == DebridProviderKind::TorrServer) {
            combo->setPrimarySummary(
                tr("pipensx/onboarding/src_torrserver_title"),
                tr("pipensx/onboarding/combo_primary_full_catalog"));
        } else {
            combo->setPrimarySummary(
                tr("pipensx/onboarding/src_debrid_title"),
                tr("pipensx/onboarding/combo_primary_full_catalog"));
        }
        split->addView(combo);
        registerAnim(combo, 0.14f, 0.90f, 24.0f * slideDir_, 12.0f);

        stage_->addView(split);
    }

    void buildWizardUltraNxOnlyStep() {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidthPercentage(100);
        root->setAlignItems(brls::AlignItems::CENTER);
        root->setJustifyContent(brls::JustifyContent::CENTER);

        auto* card = new brls::Box(brls::Axis::COLUMN);
        card->setWidth(780.0f);
        card->setPadding(30, 34, 30, 34);
        card->setCornerRadius(18.0f);
        card->setBackgroundColor(
            onboarding_detail::withAlpha(theme::panel(), 0.94f));
        card->setBorderColor(
            onboarding_detail::withAlpha(theme::warning(), 0.45f));
        card->setBorderThickness(1.5f);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/ultranx_only_badge"), theme::warning());
        pill->setMarginBottom(14);
        card->addView(pill);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/ultranx_only_title"));
        title->setFontSize(26.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(14);
        card->addView(title);

        auto* body = new brls::Label();
        body->setText(tr("pipensx/onboarding/ultranx_only_body"));
        body->setFontSize(17.0f);
        body->setTextColor(theme::textSecondary());
        body->setSingleLine(false);
        body->setMarginBottom(12);
        card->addView(body);

        auto* tip = new brls::Label();
        tip->setText(tr("pipensx/onboarding/ultranx_only_tip"));
        tip->setFontSize(15.5f);
        tip->setTextColor(theme::warning());
        tip->setSingleLine(false);
        tip->setMarginBottom(24);
        card->addView(tip);

        auto* row = new brls::Box(brls::Axis::ROW);
        auto* confirmBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/ultranx_only_confirm"), /*primary=*/true,
            [this] {
                commitSourceChoice(DebridProviderKind::UltraNx,
                                   /*torrenting=*/false,
                                   /*ultraNxEnabled=*/true,
                                   /*ultraNxOnly=*/true);
            });
        confirmBtn->setGrow(1);
        row->addView(confirmBtn);
        defaultFocus_ = confirmBtn;

        auto* backBtn = new onboarding_detail::OnboardingPillButton(
            tr("pipensx/onboarding/back"), /*primary=*/false,
            [this] { showPage(kPageWizardMethod, -1, true); });
        backBtn->setMarginLeft(12);
        row->addView(backBtn);
        card->addView(row);

        root->addView(card);
        registerAnim(card, 0.05f, 0.85f, 0.0f, 22.0f);
        stage_->addView(root);
    }

    bool enableNativeBackgroundSetting() {
        if (!settings_ || !nativeHosAvailable() || !nativeState_.canEnableNativeBackground())
            return true;
        AppSettingsData vals = settings_->get();
        if (!vals.nativeBackgroundInstall) {
            vals.nativeBackgroundInstall = true;
            std::string err;
            if (!settings_->update(vals, err)) {
                brls::Application::notify(
                    err.empty() ? tr("pipensx/common/error") : err);
                return false;
            }
        }
        return true;
    }

    brls::Box* makeStatusBanner(const std::string& text, NVGcolor color) {
        auto* box = new brls::Box(brls::Axis::COLUMN);
        box->setFocusable(false);
        box->setPadding(11, 15, 11, 15);
        box->setCornerRadius(12.0f);
        box->setBackgroundColor(onboarding_detail::withAlpha(color, 0.14f));
        box->setBorderColor(onboarding_detail::withAlpha(color, 0.45f));
        box->setBorderThickness(1.0f);
        auto* lbl = new brls::Label();
        lbl->setText(text);
        lbl->setFontSize(15.5f);
        lbl->setTextColor(color);
        lbl->setSingleLine(false);
        box->addView(lbl);
        return box;
    }

    onboarding_detail::NativeChecklistCard* makeNativeChecklist(int activeStep) {
        using S = onboarding_detail::NativeChecklistCard::StepState;
        const S s1 = activeStep == 1
                         ? S::Active
                         : (nativeState_.hasCompatibleSource() ? S::Done
                                                               : S::Skipped);
        const bool sysmodUpToDate =
            nativeState_.sysmoduleInstalled &&
            !nativeState_.sysmoduleUpdatePending;
        const S s2 = activeStep == 2
                         ? S::Active
                         : (sysmodUpToDate
                                ? S::Done
                                : (activeStep > 2 ? S::Skipped : S::Pending));
        const bool eshopUpToDate =
            nativeState_.eshopInstalled && !nativeState_.eshopUpdatePending;
        const S s3 = activeStep == 3
                         ? S::Active
                         : (eshopUpToDate
                                ? S::Done
                                : (activeStep > 3 ? S::Skipped : S::Pending));
        const S s4 =
            activeStep == 4
                ? (nativeState_.outcome() == NativeWizardOutcome::Ready
                       ? S::Done
                       : S::Active)
                : S::Pending;
        return new onboarding_detail::NativeChecklistCard(s1, s2, s3, s4);
    }

    void openUltraNxLoginFromNativeWizard() {
        if (!settings_)
            return;
        AppSettingsData vals = settings_->get();
        if (!vals.ultraNxEnabled) {
            vals.ultraNxEnabled = true;
            std::string err;
            if (!settings_->update(vals, err) && !err.empty())
                brls::Application::notify(err);
        }
        pendingAccountRefresh_ = true;
        auto alive = alive_;
        brls::Application::pushActivity(new UltraNxAccountActivity(
            settings_, manager_, ultraNxIndex_,
            [this, alive] {
                if (!*alive)
                    return;
                pendingAccountRefresh_ = true;
            },
            /*closeOnSignIn=*/true));
    }

    void openTorrServerLinkFromNativeWizard() {
        if (!settings_)
            return;
        pendingAccountRefresh_ = true;
        DebridLinkView::push(settings_, manager_,
                             DebridProviderKind::TorrServer);
    }

    void buildNativeAccountStep() {
        if (!nativeStatusLoaded_)
            triggerNativeSysmoduleInspect();
        if (!eshopStatusLoaded_)
            triggerEshopInspect();
        const bool sourceReady = nativeState_.hasCompatibleSource();
        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(48);
        left->setShrink(0);
        left->setMarginRight(34);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/nw_step1_badge"), theme::accent());
        pill->setMarginBottom(12);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.48f, 0.0f, 12.0f);

        auto* title = new brls::Label();
        title->setText(tr(sourceReady
                              ? "pipensx/onboarding/nw_step1_title_ready"
                              : "pipensx/onboarding/nw_step1_title"));
        title->setFontSize(27.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(12);
        left->addView(title);
        registerAnim(title, 0.07f, 0.62f, 0.0f, 18.0f);

        auto* body = new brls::Label();
        body->setText(tr(sourceReady
                             ? "pipensx/onboarding/nw_step1_body_ready"
                             : "pipensx/onboarding/nw_step1_body_missing"));
        body->setFontSize(16.5f);
        body->setTextColor(theme::textSecondary());
        body->setSingleLine(false);
        body->setMarginBottom(14);
        left->addView(body);
        registerAnim(body, 0.14f, 0.76f, 0.0f, 16.0f);

        auto* status = makeStatusBanner(
            sourceReady
                ? tr("pipensx/onboarding/nw_step1_status_ready",
                     nativeState_.sourceLabel())
                : tr("pipensx/onboarding/nw_step1_status_missing"),
            sourceReady ? theme::success() : theme::warning());
        status->setMarginBottom(18);
        left->addView(status);
        registerAnim(status, 0.20f, 0.84f, 0.0f, 14.0f);

        auto* actions = new brls::Box(brls::Axis::COLUMN);
        if (sourceReady) {
            auto* nextBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_next_sysmodule"), /*primary=*/true,
                [this] { showPage(kPageNativeSysmodule, 1, true); });
            nextBtn->setMarginBottom(8);
            actions->addView(nextBtn);
            defaultFocus_ = nextBtn;

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* accountBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_ultranx_account"),
                /*primary=*/false,
                [this] { openUltraNxLoginFromNativeWizard(); });
            accountBtn->setGrow(1);
            row->addView(accountBtn);

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        } else {
            auto* loginBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_login_ultranx"),
                /*primary=*/true,
                [this] { openUltraNxLoginFromNativeWizard(); });
            loginBtn->setMarginBottom(8);
            actions->addView(loginBtn);
            defaultFocus_ = loginBtn;

            auto* tsBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_link_torrserver"),
                /*primary=*/false,
                [this] { openTorrServerLinkFromNativeWizard(); });
            tsBtn->setMarginBottom(8);
            actions->addView(tsBtn);

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* skipBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_skip_step"), /*primary=*/false,
                [this] { showPage(kPageNativeSysmodule, 1, true); });
            skipBtn->setGrow(1);
            row->addView(skipBtn);

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        }
        left->addView(actions);
        registerAnim(actions, 0.28f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        // Right card: QR registration card when missing, or live 4-step
        // checklist when already signed in.
        auto* right = new brls::Box(brls::Axis::COLUMN);
        right->setGrow(1);
        right->setAlignItems(brls::AlignItems::STRETCH);
        if (!sourceReady) {
            auto* qrCard = new brls::Box(brls::Axis::COLUMN);
            qrCard->setFocusable(false);
            qrCard->setAlignItems(brls::AlignItems::CENTER);
            qrCard->setBackgroundColor(
                onboarding_detail::withAlpha(theme::panel(), 0.90f));
            qrCard->setBorderColor(theme::track());
            qrCard->setBorderThickness(1.0f);
            qrCard->setCornerRadius(16.0f);
            qrCard->setPadding(22, 24, 22, 24);

            auto* qrTitle = new brls::Label();
            qrTitle->setText(tr("pipensx/onboarding/nw_qr_title"));
            qrTitle->setFontSize(17.5f);
            qrTitle->setTextColor(theme::textPrimary());
            qrTitle->setMarginBottom(6);
            qrCard->addView(qrTitle);

            auto* qrUrl = new brls::Label();
            qrUrl->setText("https://not.ultranx.ru/");
            qrUrl->setFontSize(15.0f);
            qrUrl->setTextColor(theme::accent());
            qrUrl->setMarginBottom(14);
            qrCard->addView(qrUrl);

            auto* qr = new QrCodeView("https://not.ultranx.ru/", true);
            qr->setMarginBottom(14);
            qrCard->addView(qr);

            auto* qrNote = new brls::Label();
            qrNote->setText(tr("pipensx/onboarding/nw_qr_hint"));
            qrNote->setFontSize(14.0f);
            qrNote->setTextColor(theme::textSecondary());
            qrNote->setHorizontalAlign(brls::HorizontalAlign::CENTER);
            qrNote->setSingleLine(false);
            qrCard->addView(qrNote);
            right->addView(qrCard);
        } else {
            right->addView(makeNativeChecklist(1));
        }
        registerAnim(right, 0.14f, 0.90f, 24.0f * slideDir_, 12.0f);
        split->addView(right);

        stage_->addView(split);
    }

    void triggerNativeSysmoduleInspect(bool force = false) {
        if (nativeInspectInFlight_)
            return;
        if (force) {
            nativeStatusLoaded_ = false;
        } else if (nativeStatusLoaded_) {
            return;
        }
        nativeInspectInFlight_ = true;
        const uint64_t gen = ++inspectGen_;
        auto alive = alive_;
        brls::async([this, alive, gen] {
            NativeInstallService svc;
            NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
            NativeSysmoduleLiveStatus live{};
            std::string liveErr;
            const bool liveOk = st.fullyInstalled() &&
                                svc.probeLiveStatus(live, liveErr) &&
                                live.reachable && live.protocol == 2;
            const SystemMemorySnapshot mem = queryHorizonSystemMemory();
            brls::sync([this, alive, gen, st = std::move(st), liveOk,
                        mem]() mutable {
                if (!*alive)
                    return;
                nativeInspectInFlight_ = false;
                if (gen != inspectGen_ && nativeStatusLoaded_)
                    return;
                nativeStatus_ = std::move(st);
                nativeStatusLoaded_ = true;
                nativeState_.sysmoduleInstalled = nativeStatus_.fullyInstalled();
                nativeState_.sysmoduleUpdatePending =
                    nativeStatus_.updateAvailable;
                nativeState_.sysmoduleLiveChecked = true;
                nativeState_.sysmoduleLiveReachable = liveOk;
                if (mem.available && mem.system.valid) {
                    nativeState_.systemRamChecked = true;
                    nativeState_.freeSystemRamBytes = mem.system.freeBytes;
                }
                if (page_ == kPageNativeSysmodule && !nativeBusy_)
                    showPage(kPageNativeSysmodule, 0, /*animate=*/false);
                else if (page_ == kPageNativeFinish && !nativeBusy_)
                    showPage(kPageNativeFinish, 0, /*animate=*/false);
            });
        });
    }

    void runInstallNativeSysmodule() {
        if (!nativeHosAvailable(true)) return;
        if (nativeBusy_)
            return;
        nativeBusy_ = true;
        showPage(kPageNativeSysmodule, 0, /*animate=*/false);
        const std::string tsUrl =
            settings_ ? settings_->get().torrserverUrl : std::string();
        auto alive = alive_;
        brls::async([this, alive, tsUrl] {
            NativeInstallService svc;
            NativeSysmoduleInstallStatus preSt = svc.inspectInstallStatus();
            if (!preSt.prodKeysPresent) {
                brls::sync([this, alive, st = std::move(preSt)]() mutable {
                    if (!*alive)
                        return;
                    nativeBusy_ = false;
                    nativeStatus_ = std::move(st);
                    nativeStatusLoaded_ = true;
                    nativeState_.sysmoduleInstalled =
                        nativeStatus_.fullyInstalled();
                    if (page_ == kPageNativeSysmodule)
                        showPage(kPageNativeSysmodule, 0, /*animate=*/false);
                    showNativeProdKeysRequiredDialog();
                });
                return;
            }
            NativeSysmoduleLiveStatus preLive{};
            std::string preErr;
            const bool liveReachable =
                svc.probeLiveStatus(preLive, preErr) && preLive.reachable;
            const bool sameRunning =
                isSameNativeBinaryRunning(preSt, preLive);
            if (!liveReachable || sameRunning) {
                const SystemMemorySnapshot mem = queryHorizonSystemMemory();
                const NativeRamCheckResult ram = evaluateNativeSystemRam(
                    mem.available && mem.system.valid, mem.system.freeBytes,
                    sameRunning);
                if (!ram.sufficient) {
                    brls::sync([this, alive, ram, st = std::move(preSt)]() mutable {
                        if (!*alive)
                            return;
                        nativeBusy_ = false;
                        nativeStatus_ = std::move(st);
                        nativeStatusLoaded_ = true;
                        nativeState_.systemRamChecked = ram.checked;
                        nativeState_.freeSystemRamBytes = ram.freeBytes;
                        if (page_ == kPageNativeSysmodule)
                            showPage(kPageNativeSysmodule, 0, /*animate=*/false);
                        showNativeRamBlockedDialog(
                            formatBytes(ram.freeBytes),
                            formatBytes(ram.requiredBytes),
                            ram.checked);
                    });
                    return;
                }
            }
            bool needsReboot = false;
            std::string err;
            const bool ok = svc.installSysmodule(tsUrl, needsReboot, err);
            NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
            brls::sync([this, alive, ok, needsReboot, err = std::move(err),
                        st = std::move(st)]() mutable {
                if (!*alive)
                    return;
                nativeBusy_ = false;
                nativeStatus_ = std::move(st);
                nativeStatusLoaded_ = true;
                nativeState_.sysmoduleInstalled = nativeStatus_.fullyInstalled();
                nativeState_.sysmoduleUpdatePending =
                    nativeStatus_.updateAvailable;
                if (ok) {
                    if (needsReboot)
                        nativeState_.rebootRequired = true;
                    enableNativeBackgroundSetting();
                    brls::Application::notify(
                        tr("pipensx/onboarding/nw_sysmod_installed_toast"));
                } else {
                    brls::Application::notify(
                        err.empty() ? tr("pipensx/native_install/install_failed")
                                    : err);
                }
                if (page_ == kPageNativeSysmodule)
                    showPage(kPageNativeSysmodule, 0, /*animate=*/false);
            });
        });
    }

    void runEnableSleepDownloads() {
        if (nativeBusy_)
            return;
        nativeBusy_ = true;
        showPage(kPageNativeSysmodule, 0, /*animate=*/false);
        auto alive = alive_;
        brls::async([this, alive] {
            NativeInstallService svc;
            bool needsReboot = false;
            std::string err;
            const bool ok = svc.enableSleepDownloads(needsReboot, err);
            NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
            brls::sync([this, alive, ok, needsReboot, err = std::move(err),
                        st = std::move(st)]() mutable {
                if (!*alive)
                    return;
                nativeBusy_ = false;
                nativeStatus_ = std::move(st);
                nativeStatusLoaded_ = true;
                if (ok) {
                    if (needsReboot)
                        nativeState_.rebootRequired = true;
                    brls::Application::notify(
                        tr("pipensx/onboarding/nw_sleep_enabled_toast"));
                } else {
                    brls::Application::notify(
                        err.empty()
                            ? tr("pipensx/native_install/sleep_enable_failed")
                            : err);
                }
                if (page_ == kPageNativeSysmodule)
                    showPage(kPageNativeSysmodule, 0, /*animate=*/false);
            });
        });
    }

    brls::Box* makeNativeReadinessCard() {
        auto* card = new brls::Box(brls::Axis::COLUMN);
        card->setFocusable(false);
        card->setPadding(12, 16, 12, 16);
        card->setCornerRadius(12.0f);
        card->setBackgroundColor(
            onboarding_detail::withAlpha(theme::panel(), 0.85f));
        card->setBorderColor(theme::track());
        card->setBorderThickness(1.0f);

        auto addRow = [&](const std::string& dotText, NVGcolor col,
                          const std::string& labelText, bool last) {
            auto* row = new brls::Box(brls::Axis::ROW);
            row->setFocusable(false);
            row->setAlignItems(brls::AlignItems::CENTER);
            if (!last)
                row->setMarginBottom(6);
            auto* dot = new brls::Label();
            dot->setText(dotText);
            dot->setFontSize(14.0f);
            dot->setTextColor(col);
            dot->setMarginRight(8);
            row->addView(dot);
            auto* lbl = new brls::Label();
            lbl->setText(labelText);
            lbl->setFontSize(14.0f);
            lbl->setTextColor(theme::textSecondary());
            lbl->setSingleLine(false);
            lbl->setGrow(1);
            row->addView(lbl);
            card->addView(row);
        };

        // 1. HOS version
        unsigned maj = 0, min = 0, mic = 0;
        queryConsoleHosVersion(maj, min, mic);
        char hosBuf[32];
        std::snprintf(hosBuf, sizeof(hosBuf), "%u.%u.%u", maj, min, mic);
        const bool hosOk = supportsNativeBackground(maj);
        addRow(hosOk ? "✓" : "✕", hosOk ? theme::success() : theme::error(),
               tr(hosOk ? "pipensx/onboarding/nw_check_hos_ok"
                        : "pipensx/onboarding/nw_check_hos_old",
                  std::string(hosBuf)),
               false);

        // 2. System RAM
        if (nativeState_.systemRamChecked) {
            const bool ramOk = !nativeState_.lowSystemRamWarning();
            addRow(ramOk ? "✓" : "!",
                   ramOk ? theme::success() : theme::error(),
                   tr(ramOk ? "pipensx/onboarding/nw_check_ram_ok"
                            : "pipensx/onboarding/nw_check_ram_low",
                      formatBytes(nativeState_.freeSystemRamBytes),
                      formatBytes(kNativeSysmoduleMinFreeRamBytes)),
                   false);
        } else {
            addRow("•", theme::textSecondary(),
                   tr("pipensx/onboarding/nw_check_ram_unknown"), false);
        }

        // 3. SSL patches
        const auto& ssl = nativeStatus_.sslPatch;
        if (!nativeStatusLoaded_) {
            addRow("•", theme::textSecondary(),
                   tr("pipensx/onboarding/nw_checking"), false);
        } else if (nativeStatus_.sslPatchesInstalled) {
            addRow("✓", theme::success(),
                   tr("pipensx/onboarding/nw_check_ssl_installed"), false);
        } else if (ssl.bothBundled()) {
            addRow("✓", theme::success(),
                   tr("pipensx/onboarding/nw_check_ssl_ready"), false);
        } else if (ssl.canGenerateOnDevice) {
            addRow("•", theme::accent(),
                   tr("pipensx/onboarding/nw_check_ssl_generate"), false);
        } else {
            addRow("!", theme::warning(),
                   tr("pipensx/onboarding/nw_check_ssl_unavailable"), false);
        }

        // 4. Atmosphère configs + backup
        const bool cfgReady = nativeStatus_.hostsConfigured &&
                              nativeStatus_.dnsMitmEnabled &&
                              nativeStatus_.sleepDownloadsEnabled &&
                              nativeStatus_.notificationsEnabled;
        addRow(cfgReady ? "✓" : "•",
               cfgReady ? theme::success() : theme::accent(),
               tr(cfgReady ? "pipensx/onboarding/nw_check_cfg_ready"
                           : "pipensx/onboarding/nw_check_cfg_auto"),
               false);

        // 5. Console keys (sdmc:/switch/prod.keys via Lockpick_RCM)
        const bool keysOk = nativeStatus_.prodKeysPresent;
        addRow(keysOk ? "✓" : "✕",
               keysOk ? theme::success() : theme::error(),
               tr(keysOk ? "pipensx/onboarding/nw_check_prod_keys_ok"
                         : "pipensx/onboarding/nw_check_prod_keys_missing"),
               true);

        return card;
    }

    void buildNativeSysmoduleStep() {
        if (!nativeStatusLoaded_)
            triggerNativeSysmoduleInspect();

        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(48);
        left->setShrink(0);
        left->setMarginRight(34);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/nw_step2_badge"), theme::warning());
        pill->setMarginBottom(12);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.48f, 0.0f, 12.0f);

        const bool installedUpToDate =
            nativeStatusLoaded_ && nativeStatus_.fullyInstalled() &&
            !nativeStatus_.updateAvailable;
        const bool updateReady =
            nativeStatusLoaded_ && nativeStatus_.fullyInstalled() &&
            nativeStatus_.updateAvailable;

        auto* title = new brls::Label();
        title->setText(tr(updateReady
                              ? "pipensx/onboarding/nw_step2_title_update"
                              : "pipensx/onboarding/nw_step2_title"));
        title->setFontSize(27.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(12);
        left->addView(title);
        registerAnim(title, 0.07f, 0.62f, 0.0f, 18.0f);

        auto* body = new brls::Label();
        body->setText(tr("pipensx/onboarding/nw_step2_body"));
        body->setFontSize(16.5f);
        body->setTextColor(theme::textSecondary());
        body->setSingleLine(false);
        body->setMarginBottom(14);
        left->addView(body);
        registerAnim(body, 0.14f, 0.76f, 0.0f, 16.0f);

        std::string statusText;
        NVGcolor statusCol = theme::accent();
        if (nativeBusy_) {
            statusText = tr("pipensx/onboarding/nw_working");
            statusCol = theme::accent();
        } else if (!nativeStatusLoaded_) {
            statusText = tr("pipensx/onboarding/nw_checking");
            statusCol = theme::textSecondary();
        } else if (installedUpToDate) {
            statusText = tr("pipensx/onboarding/nw_sysmod_ready");
            statusCol = theme::success();
        } else if (updateReady) {
            statusText = tr("pipensx/onboarding/nw_sysmod_update");
            statusCol = theme::warning();
        } else if (!nativeStatus_.bundledAvailable) {
            statusText = tr("pipensx/native_install/bundle_missing");
            statusCol = theme::error();
        } else if (!nativeStatus_.prodKeysPresent) {
            statusText = tr("pipensx/onboarding/nw_sysmod_prod_keys_missing");
            statusCol = theme::error();
        } else {
            statusText = tr("pipensx/onboarding/nw_sysmod_not_installed");
            statusCol = theme::warning();
        }
        auto* statusBox = makeStatusBanner(statusText, statusCol);
        statusBox->setMarginBottom(nativeStatusLoaded_ ? 10 : 18);
        left->addView(statusBox);
        registerAnim(statusBox, 0.20f, 0.84f, 0.0f, 14.0f);

        if (nativeStatusLoaded_) {
            auto* readinessCard = makeNativeReadinessCard();
            readinessCard->setMarginBottom(14);
            left->addView(readinessCard);
            registerAnim(readinessCard, 0.24f, 0.88f, 0.0f, 14.0f);
        }

        auto* actions = new brls::Box(brls::Axis::COLUMN);
        if (nativeBusy_ || !nativeStatusLoaded_) {
            auto* waitBtn = new onboarding_detail::OnboardingPillButton(
                tr(nativeBusy_ ? "pipensx/onboarding/nw_working"
                               : "pipensx/onboarding/nw_checking"),
                /*primary=*/true, [] {});
            actions->addView(waitBtn);
            defaultFocus_ = waitBtn;
        } else if (installedUpToDate) {
            auto* nextBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_next_eshop"), /*primary=*/true,
                [this] {
                    if (!enableNativeBackgroundSetting())
                        return;
                    showPage(kPageNativeEshop, 1, true);
                });
            nextBtn->setMarginBottom(8);
            actions->addView(nextBtn);
            defaultFocus_ = nextBtn;

            if (!nativeStatus_.sleepDownloadsEnabled ||
                !nativeStatus_.notificationsEnabled ||
                !nativeStatus_.dnsMitmEnabled) {
                auto* sleepBtn = new onboarding_detail::OnboardingPillButton(
                    tr("pipensx/onboarding/nw_btn_enable_sleep"),
                    /*primary=*/false,
                    [this] { runEnableSleepDownloads(); });
                sleepBtn->setMarginBottom(8);
                actions->addView(sleepBtn);
            }

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            actions->addView(backBtn);
        } else if (!nativeStatus_.prodKeysPresent) {
            auto* howBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_how_to_dump_keys"),
                /*primary=*/true,
                [] { showNativeProdKeysRequiredDialog(); });
            howBtn->setMarginBottom(8);
            actions->addView(howBtn);
            defaultFocus_ = howBtn;

            auto* recheckBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_recheck_prod_keys"),
                /*primary=*/false,
                [this] {
                    triggerNativeSysmoduleInspect(/*force=*/true);
                    showPage(kPageNativeSysmodule, 0, /*animate=*/false);
                });
            recheckBtn->setMarginBottom(8);
            actions->addView(recheckBtn);

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* skipBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_skip_step"), /*primary=*/false,
                [this] { showPage(kPageNativeEshop, 1, true); });
            skipBtn->setGrow(1);
            row->addView(skipBtn);

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        } else {
            if (nativeStatus_.bundledAvailable) {
                auto* installBtn = new onboarding_detail::OnboardingPillButton(
                    tr(updateReady ? "pipensx/onboarding/nw_btn_update_sysmod"
                                   : "pipensx/onboarding/nw_btn_install_sysmod"),
                    /*primary=*/true,
                    [this] { runInstallNativeSysmodule(); });
                installBtn->setMarginBottom(8);
                actions->addView(installBtn);
                defaultFocus_ = installBtn;
            }

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* skipBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_skip_step"), /*primary=*/false,
                [this] { showPage(kPageNativeEshop, 1, true); });
            skipBtn->setGrow(1);
            row->addView(skipBtn);
            if (!defaultFocus_)
                defaultFocus_ = skipBtn;

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        }
        left->addView(actions);
        registerAnim(actions, 0.28f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        auto* checklist = makeNativeChecklist(2);
        checklist->setGrow(1);
        split->addView(checklist);
        registerAnim(checklist, 0.14f, 0.90f, 24.0f * slideDir_, 12.0f);

        stage_->addView(split);
    }

    void triggerEshopInspect() {
        if (eshopStatusLoaded_ || eshopInspectInFlight_)
            return;
        eshopInspectInFlight_ = true;
        const uint64_t gen = ++eshopInspectGen_;
        auto alive = alive_;
        brls::async([this, alive, gen] {
            EshopOverrideService svc;
            EshopOverrideStatus st = svc.inspect();
            brls::sync([this, alive, gen, st = std::move(st)]() mutable {
                if (!*alive)
                    return;
                eshopInspectInFlight_ = false;
                if (gen != eshopInspectGen_ && eshopStatusLoaded_)
                    return;
                eshopStatus_ = std::move(st);
                eshopStatusLoaded_ = true;
                nativeState_.eshopInstalled = eshopStatus_.fullyInstalled();
                nativeState_.eshopUpdatePending = eshopStatus_.updateAvailable;
                if (page_ == kPageNativeEshop && !nativeBusy_)
                    showPage(kPageNativeEshop, 0, /*animate=*/false);
                else if (page_ == kPageNativeFinish && !nativeBusy_)
                    showPage(kPageNativeFinish, 0, /*animate=*/false);
            });
        });
    }

    void runInstallEshopOverride() {
        if (nativeBusy_)
            return;
        nativeBusy_ = true;
        showPage(kPageNativeEshop, 0, /*animate=*/false);
        auto alive = alive_;
        brls::async([this, alive] {
            EshopOverrideService svc;
            std::string err;
            const bool ok = svc.install(err);
            EshopOverrideStatus st = svc.inspect();
            brls::sync([this, alive, ok, err = std::move(err),
                        st = std::move(st)]() mutable {
                if (!*alive)
                    return;
                nativeBusy_ = false;
                eshopStatus_ = std::move(st);
                eshopStatusLoaded_ = true;
                nativeState_.eshopInstalled = eshopStatus_.fullyInstalled();
                nativeState_.eshopUpdatePending = eshopStatus_.updateAvailable;
                if (ok) {
                    brls::Application::notify(
                        tr("pipensx/onboarding/nw_eshop_installed_toast"));
                } else {
                    brls::Application::notify(
                        err.empty() ? tr("pipensx/eshop/install_failed") : err);
                }
                if (page_ == kPageNativeEshop)
                    showPage(kPageNativeEshop, 0, /*animate=*/false);
            });
        });
    }

    void buildNativeEshopStep() {
        if (!eshopStatusLoaded_)
            triggerEshopInspect();

        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(48);
        left->setShrink(0);
        left->setMarginRight(34);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/nw_step3_badge"), theme::accent());
        pill->setMarginBottom(12);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.48f, 0.0f, 12.0f);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/onboarding/nw_step3_title"));
        title->setFontSize(27.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(12);
        left->addView(title);
        registerAnim(title, 0.07f, 0.62f, 0.0f, 18.0f);

        auto* body = new brls::Label();
        body->setText(tr("pipensx/onboarding/nw_step3_body"));
        body->setFontSize(16.5f);
        body->setTextColor(theme::textSecondary());
        body->setSingleLine(false);
        body->setMarginBottom(14);
        left->addView(body);
        registerAnim(body, 0.14f, 0.76f, 0.0f, 16.0f);

        const bool installedUpToDate =
            eshopStatusLoaded_ && eshopStatus_.fullyInstalled() &&
            !eshopStatus_.updateAvailable;
        const bool updateReady =
            eshopStatusLoaded_ && eshopStatus_.fullyInstalled() &&
            eshopStatus_.updateAvailable;

        std::string statusText;
        NVGcolor statusCol = theme::accent();
        if (nativeBusy_) {
            statusText = tr("pipensx/onboarding/nw_working");
            statusCol = theme::accent();
        } else if (!eshopStatusLoaded_) {
            statusText = tr("pipensx/onboarding/nw_checking");
            statusCol = theme::textSecondary();
        } else if (installedUpToDate) {
            statusText = tr("pipensx/onboarding/nw_eshop_ready");
            statusCol = theme::success();
        } else if (updateReady) {
            statusText = tr("pipensx/onboarding/nw_eshop_update");
            statusCol = theme::warning();
        } else if (!eshopStatus_.bundledAvailable) {
            statusText = tr("pipensx/native_install/bundle_missing");
            statusCol = theme::error();
        } else {
            statusText = tr("pipensx/onboarding/nw_eshop_optional_hint");
            statusCol = theme::textSecondary();
        }
        auto* statusBox = makeStatusBanner(statusText, statusCol);
        statusBox->setMarginBottom(10);
        left->addView(statusBox);
        registerAnim(statusBox, 0.20f, 0.84f, 0.0f, 14.0f);

        auto* reqNote = makeStatusBanner(
            tr("pipensx/onboarding/nw_eshop_requirements_note"),
            theme::warning());
        reqNote->setMarginBottom(16);
        left->addView(reqNote);
        registerAnim(reqNote, 0.24f, 0.88f, 0.0f, 14.0f);

        auto* actions = new brls::Box(brls::Axis::COLUMN);
        if (nativeBusy_ || !eshopStatusLoaded_) {
            auto* waitBtn = new onboarding_detail::OnboardingPillButton(
                tr(nativeBusy_ ? "pipensx/onboarding/nw_working"
                               : "pipensx/onboarding/nw_checking"),
                /*primary=*/true, [] {});
            actions->addView(waitBtn);
            defaultFocus_ = waitBtn;
        } else if (installedUpToDate) {
            auto* nextBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_next_finish"), /*primary=*/true,
                [this] { showPage(kPageNativeFinish, 1, true); });
            nextBtn->setMarginBottom(8);
            actions->addView(nextBtn);
            defaultFocus_ = nextBtn;

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            actions->addView(backBtn);
        } else {
            if (eshopStatus_.bundledAvailable) {
                auto* installBtn = new onboarding_detail::OnboardingPillButton(
                    tr(updateReady ? "pipensx/onboarding/nw_btn_update_eshop"
                                   : "pipensx/onboarding/nw_btn_install_eshop"),
                    /*primary=*/true,
                    [this] { runInstallEshopOverride(); });
                installBtn->setMarginBottom(8);
                actions->addView(installBtn);
                defaultFocus_ = installBtn;
            }

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* skipBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_skip_step"), /*primary=*/false,
                [this] { showPage(kPageNativeFinish, 1, true); });
            skipBtn->setGrow(1);
            row->addView(skipBtn);
            if (!defaultFocus_)
                defaultFocus_ = skipBtn;

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        }
        left->addView(actions);
        registerAnim(actions, 0.28f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        auto* checklist = makeNativeChecklist(3);
        checklist->setGrow(1);
        split->addView(checklist);
        registerAnim(checklist, 0.14f, 0.90f, 24.0f * slideDir_, 12.0f);

        stage_->addView(split);
    }

    void confirmAndRebootConsole() {
        auto alive = alive_;
        auto* dlg = new brls::Dialog(
            tr("pipensx/onboarding/nw_reboot_confirm_body"));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/onboarding/nw_btn_reboot_confirm"), [this, alive] {
            if (!*alive)
                return;
            rebootConsole();
        });
        dlg->open();
    }

    void rebootConsole() {
        if (!enableNativeBackgroundSetting())
            return;
        markOnboardingSeen();
#ifdef __SWITCH__
        fsdevCommitDevice("sdmc");
        // Tier 1: applet reboot request in application mode (goes through am
        // for a clean Horizon OS shutdown/audio-mute sequence, and does not
        // compete for the single spsm session slot).
        Result appRc = 0;
        const bool triedApp = isApplicationMode();
        if (triedApp) {
            appRc = appletRequestToReboot();
            if (R_SUCCEEDED(appRc)) {
                stopAllTimersAndAnimations();
                return;
            }
        }
        // Tier 2: spsm (standard Horizon OS reboot; may return 0x615
        // sm::OutOfSessions if another sysmodule holds the single spsm slot).
        Result rc = spsmInitialize();
        if (R_SUCCEEDED(rc)) {
            stopAllTimersAndAnimations();
            rc = spsmShutdown(/*reboot=*/true);
            spsmExit();
        }
        if (R_SUCCEEDED(rc))
            return;
        // Tier 3: bpc hardware reboot fallback (last resort; bypasses graceful
        // audio teardown and can cause an audible speaker pop).
        Result bpcRc = bpcInitialize();
        if (R_SUCCEEDED(bpcRc)) {
            stopAllTimersAndAnimations();
            bpcRc = bpcRebootSystem();
            bpcExit();
        }
        if (R_SUCCEEDED(bpcRc))
            return;
        diagnostic_error(
            "onboarding", "reboot",
            "all tiers failed app_mode=%d app=0x%08x spsm=0x%08x bpc=0x%08x",
            triedApp ? 1 : 0, static_cast<unsigned>(appRc),
            static_cast<unsigned>(rc), static_cast<unsigned>(bpcRc));
        rc = bpcRc;
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%08x",
                      static_cast<unsigned>(rc));
        auto* dlg = new brls::Dialog(
            tr("pipensx/onboarding/nw_reboot_manual_body",
               std::string(buf)));
        dlg->addButton(tr("pipensx/common/ok"), [] {});
        dlg->open();
#else
        brls::Application::notify(tr("pipensx/onboarding/nw_reboot_pc_stub"));
#endif
    }

    void buildNativeFinishStep() {
        if (!nativeStatusLoaded_)
            triggerNativeSysmoduleInspect();
        if (!eshopStatusLoaded_)
            triggerEshopInspect();

        const NativeWizardOutcome outcome = nativeState_.outcome();
        const bool isSuccess = outcome == NativeWizardOutcome::Ready;
        const NVGcolor pillColor = isSuccess ? theme::success() : theme::warning();

        auto* split = new brls::Box(brls::Axis::ROW);
        split->setWidthPercentage(100);
        split->setAlignItems(brls::AlignItems::CENTER);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(48);
        left->setShrink(0);
        left->setMarginRight(34);

        auto* pill = makeEyebrowPill(
            tr("pipensx/onboarding/nw_step4_badge"), pillColor);
        pill->setMarginBottom(12);
        left->addView(pill);
        registerAnim(pill, 0.00f, 0.48f, 0.0f, 12.0f);

        const char* titleKey = "pipensx/onboarding/nw_step4_title_ready";
        const char* bodyKey = "pipensx/onboarding/nw_step4_body_ready";
        if (outcome == NativeWizardOutcome::NeedsReboot) {
            titleKey = "pipensx/onboarding/nw_step4_title_reboot";
            bodyKey = "pipensx/onboarding/nw_step4_body_reboot";
        } else if (outcome == NativeWizardOutcome::UpdateAvailable) {
            titleKey = "pipensx/onboarding/nw_step4_title_update";
            bodyKey = "pipensx/onboarding/nw_step4_body_update";
        } else if (outcome == NativeWizardOutcome::Partial) {
            titleKey = "pipensx/onboarding/nw_step4_title_partial";
            bodyKey = "pipensx/onboarding/nw_step4_body_partial";
        } else if (outcome == NativeWizardOutcome::NotConfigured) {
            titleKey = "pipensx/onboarding/nw_step4_title_incomplete";
            bodyKey = "pipensx/onboarding/nw_step4_body_incomplete";
        }

        auto* title = new brls::Label();
        title->setText(tr(titleKey));
        title->setFontSize(27.0f);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(12);
        left->addView(title);
        registerAnim(title, 0.07f, 0.62f, 0.0f, 18.0f);

        auto* body = new brls::Label();
        body->setText(tr(bodyKey));
        body->setFontSize(16.5f);
        body->setTextColor(theme::textSecondary());
        body->setSingleLine(false);
        body->setMarginBottom(18);
        left->addView(body);
        registerAnim(body, 0.14f, 0.78f, 0.0f, 16.0f);

        auto* actions = new brls::Box(brls::Axis::COLUMN);
        if (outcome == NativeWizardOutcome::NeedsReboot) {
            auto* rebootBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_reboot_now"), /*primary=*/true,
                [this] { confirmAndRebootConsole(); });
            rebootBtn->setMarginBottom(8);
            actions->addView(rebootBtn);
            defaultFocus_ = rebootBtn;

            auto* laterRow = new brls::Box(brls::Axis::ROW);
            auto* laterBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_reboot_later"), /*primary=*/false,
                [this] {
                    if (!enableNativeBackgroundSetting())
                        return;
                    dismissAndRun(std::move(callbacks_.onDismiss));
                });
            laterBtn->setGrow(1);
            laterRow->addView(laterBtn);

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            laterRow->addView(backBtn);
            actions->addView(laterRow);
        } else if (outcome == NativeWizardOutcome::UpdateAvailable) {
            auto* updateBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_go_update_sysmod"),
                /*primary=*/true,
                [this] { showPage(kPageNativeSysmodule, -1, true); });
            updateBtn->setMarginBottom(8);
            actions->addView(updateBtn);
            defaultFocus_ = updateBtn;

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* enterBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/cta_enter"), /*primary=*/false,
                [this] {
                    if (!enableNativeBackgroundSetting())
                        return;
                    dismissAndRun(std::move(callbacks_.onDismiss));
                });
            enterBtn->setGrow(1);
            row->addView(enterBtn);

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        } else if (outcome == NativeWizardOutcome::Ready) {
            auto* enterBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/cta_enter"), /*primary=*/true,
                [this] {
                    if (!enableNativeBackgroundSetting())
                        return;
                    dismissAndRun(std::move(callbacks_.onDismiss));
                });
            enterBtn->setMarginBottom(8);
            actions->addView(enterBtn);
            defaultFocus_ = enterBtn;

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* rebootBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_reboot_now"), /*primary=*/false,
                [this] { confirmAndRebootConsole(); });
            rebootBtn->setGrow(1);
            row->addView(rebootBtn);

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        } else {
            const int missingStep = nativeState_.firstIncompleteRequiredStep();
            const int targetPage =
                missingStep == 2 ? kPageNativeSysmodule : kPageNativeAccount;
            auto* finishSetupBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/nw_btn_complete_missing"),
                /*primary=*/true,
                [this, targetPage] { showPage(targetPage, -1, true); });
            finishSetupBtn->setMarginBottom(8);
            actions->addView(finishSetupBtn);
            defaultFocus_ = finishSetupBtn;

            if (nativeState_.shouldRecommendReboot()) {
                auto* rebootBtn = new onboarding_detail::OnboardingPillButton(
                    tr("pipensx/onboarding/nw_btn_reboot_now"),
                    /*primary=*/false,
                    [this] { confirmAndRebootConsole(); });
                rebootBtn->setMarginBottom(8);
                actions->addView(rebootBtn);
            }

            auto* row = new brls::Box(brls::Axis::ROW);
            auto* enterBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/cta_enter"), /*primary=*/false,
                [this] { dismissAndRun(std::move(callbacks_.onDismiss)); });
            enterBtn->setGrow(1);
            row->addView(enterBtn);

            auto* backBtn = new onboarding_detail::OnboardingPillButton(
                tr("pipensx/onboarding/back"), /*primary=*/false,
                [this] { handleBack(); });
            backBtn->setMarginLeft(10);
            row->addView(backBtn);
            actions->addView(row);
        }

        left->addView(actions);
        registerAnim(actions, 0.28f, 1.00f, 0.0f, 14.0f);
        split->addView(left);

        auto* checklist = makeNativeChecklist(4);
        checklist->setGrow(1);
        split->addView(checklist);
        registerAnim(checklist, 0.14f, 0.90f, 24.0f * slideDir_, 12.0f);

        stage_->addView(split);
    }

    AppSettings* settings_ = nullptr;
    DownloadManager* manager_ = nullptr;
    UltraNxIndexService* ultraNxIndex_ = nullptr;
    OnboardingMode mode_ = OnboardingMode::WhatsNew;
    OnboardingCallbacks callbacks_;
    DirectHint directHint_ = DirectHint::None;

    int page_ = kPageWelcome;
    float slideDir_ = 1.0f;
    float slideProgress_ = 1.0f;
    float ambientPhase_ = 0.0f;
    NVGcolor prevAccent_ = theme::accent();
    NVGcolor currentAccent_ = theme::accent();
    NVGcolor targetAccent_ = theme::accent();

    DebridProviderKind selectedProvider_ = DebridProviderKind::TorrServer;
    bool selectedTorrenting_ = false;
    bool betaOptIn_ = false;
    bool betaDetailsExpanded_ = false;

    bool pendingAccountRefresh_ = false;
    bool nativeBusy_ = false;
    bool nativeInspectInFlight_ = false;
    bool eshopInspectInFlight_ = false;
    bool nativeStatusLoaded_ = false;
    bool eshopStatusLoaded_ = false;
    uint64_t inspectGen_ = 0;
    uint64_t eshopInspectGen_ = 0;
    NativeWizardState nativeState_{};
    NativeSysmoduleInstallStatus nativeStatus_{};
    EshopOverrideStatus eshopStatus_{};

    brls::Box* stage_ = nullptr;
    brls::Box* footer_ = nullptr;
    brls::Box* dotsRow_ = nullptr;
    brls::Label* hintLabel_ = nullptr;
    brls::Box* heroIconWrap_ = nullptr;
    onboarding_detail::ShowcaseCard* showcaseCard_ = nullptr;
    onboarding_detail::SourceInfoPanel* sourceInfo_ = nullptr;
    brls::View* defaultFocus_ = nullptr;

    std::vector<AnimItem> animItems_;
    brls::Animatable slideAnim_;
    brls::Animatable colorAnim_;
    brls::RepeatingTimer crossfadeTimer_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// Borderless fullscreen Activity wrapper with a longer, dreamy 420ms fade.
class OnboardingActivity : public brls::Activity {
public:
    OnboardingActivity(AppSettings* settings, DownloadManager* manager,
                       UltraNxIndexService* ultraNxIndex, OnboardingMode mode,
                       OnboardingCallbacks callbacks, int initialSlide = 0)
        : settings_(settings), manager_(manager), ultraNxIndex_(ultraNxIndex),
          mode_(mode), callbacks_(std::move(callbacks)),
          initialSlide_(initialSlide) {}

    brls::View* createContentView() override {
        return new OnboardingView(settings_, manager_, ultraNxIndex_, mode_,
                                  std::move(callbacks_), initialSlide_);
    }

    float getShowAnimationDuration(brls::TransitionAnimation) override {
        return 420.0f;
    }

    bool isTranslucent() override { return false; }

private:
    AppSettings* settings_ = nullptr;
    DownloadManager* manager_ = nullptr;
    UltraNxIndexService* ultraNxIndex_ = nullptr;
    OnboardingMode mode_ = OnboardingMode::WhatsNew;
    OnboardingCallbacks callbacks_;
    int initialSlide_ = 0;
};

inline void pushOnboarding(AppSettings* settings, DownloadManager* manager,
                           UltraNxIndexService* ultraNxIndex,
                           OnboardingMode mode, OnboardingCallbacks callbacks,
                           int initialSlide = 0) {
    brls::Application::pushActivity(
        new OnboardingActivity(settings, manager, ultraNxIndex, mode,
                               std::move(callbacks), initialSlide),
        brls::TransitionAnimation::FADE);
}

} // namespace pipensx::ui
