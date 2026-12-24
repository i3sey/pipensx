#pragma once

// UI: Switch-style top navigation frame.
//
// Replaces brls::TabFrame. A 72px top bar carries the wordmark
// and icon tabs with a label on the active tab (L/R cycle them).
// Tab views are created lazily
// and kept alive so a stream-install is not torn down mid-flight.

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>

#include "app/download_manager.hpp"
#include "app/install_space.hpp"
#include "app/web_server.hpp"
#include "ui/common/footer_storage.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"
#ifdef __SWITCH__
#include <nanovg/dk_renderer.hpp>
#endif

namespace pipensx::ui {

enum class NavIconType {
    Home, Catalog, Collections, Ports, AutoRun, Downloads, Installed, Settings, Help, About, Homebrew, Retro, Sysmodules
};

inline const char* navTabTag(NavIconType icon) {
    switch (icon) {
        case NavIconType::Home: return "home";
        case NavIconType::Catalog: return "games";
        case NavIconType::Collections: return "collections";
        case NavIconType::Ports: return "ports";
        case NavIconType::AutoRun: return "autorun";
        case NavIconType::Downloads: return "downloads";
        case NavIconType::Installed: return "installed";
        case NavIconType::Settings: return "settings";
        case NavIconType::Help: return "help";
        case NavIconType::About: return "about";
        case NavIconType::Homebrew: return "homebrew";
        case NavIconType::Retro: return "retro";
        case NavIconType::Sysmodules: return "sysmodules";
    }
    return "unknown";
}

inline constexpr int kNavTabCount = 13;
inline constexpr float kTopbarHeight = 72.0f;

inline int navTabIndex(NavIconType icon) {
    return static_cast<int>(icon);
}

// No-op kept so older call sites compile until they are deleted.
inline void installSidebarStyle() {}

class TopTab;

class NavIcon : public brls::View {
public:
    NavIcon(NavIconType type, TopTab* owner)
        : type_(type), owner_(owner) {
        this->setWidth(24.0f);
        this->setHeight(24.0f);
        this->setAlignSelf(brls::AlignSelf::CENTER);
        this->setFocusable(false);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override;

private:
    static void drawHome(NVGcontext* vg, float gx, float gy, float s);
    static void drawCatalog(NVGcontext* vg, float gx, float gy, float s);
    static void drawCollections(NVGcontext* vg, float gx, float gy, float s);
    static void drawPorts(NVGcontext* vg, float gx, float gy, float s);
    static void drawRetro(NVGcontext* vg, float gx, float gy, float s);
    static void drawHomebrew(NVGcontext* vg, float gx, float gy, float s);
    static void drawSysmodules(NVGcontext* vg, float gx, float gy, float s);
    static void drawAutoRun(NVGcontext* vg, float gx, float gy, float s);
    static void drawDownloads(NVGcontext* vg, float gx, float gy, float s);
    static void drawInstalled(NVGcontext* vg, float gx, float gy, float s);
    static void drawSettings(NVGcontext* vg, float gx, float gy, float s);
    static void drawAbout(NVGcontext* vg, float gx, float gy, float s);
    static void drawHelp(NVGcontext* vg, float gx, float gy, float s);

    NavIconType type_;
    TopTab* owner_;
};

class TopTab : public brls::Box {
public:
    TopTab(const std::string& label, NavIconType icon,
           std::function<void()> onSelect, std::function<void()> onEnter,
           std::function<brls::View*()> nextDown = {})
        : brls::Box(brls::Axis::ROW), onSelect_(std::move(onSelect)),
          onEnter_(std::move(onEnter)), nextDown_(std::move(nextDown)) {
        setFocusable(true);
        setHeight(48.0f);
        setMinWidth(44.0f);
        setAlignItems(brls::AlignItems::CENTER);
        setJustifyContent(brls::JustifyContent::CENTER);
        setCornerRadius(theme::navigationRadius());
        setHighlightCornerRadius(theme::navigationRadius());
        setPadding(0, 8, 0, 8);
        setShrink(0.0f);
        iconWrap_ = new brls::Box();
        iconWrap_->setFocusable(false);
        iconWrap_->setWidth(24.0f);
        iconWrap_->setHeight(24.0f);
        iconWrap_->setShrink(0.0f);
        iconWrap_->setAlignSelf(brls::AlignSelf::CENTER);
        iconWrap_->addView(new NavIcon(icon, this));
        dot_ = new brls::Box();
        dot_->setFocusable(false);
        dot_->setWidth(8.0f);
        dot_->setHeight(8.0f);
        dot_->setCornerRadius(4.0f);
        dot_->setBackgroundColor(theme::accent());
        dot_->setPositionType(brls::PositionType::ABSOLUTE);
        dot_->setPositionTop(0);
        dot_->setPositionRight(0);
        dot_->setVisibility(brls::Visibility::GONE);
        iconWrap_->addView(dot_);
        addView(iconWrap_);
        label_ = new brls::Label();
        label_->setText(label);
        label_->setFontSize(theme::kFontSmall);
        label_->setSingleLine(true);
        label_->setMarginLeft(8);
        label_->setVisibility(brls::Visibility::GONE);
        addView(label_);
        registerAction("", brls::BUTTON_A,
                       [this](brls::View*) {
                           if (onEnter_)
                               onEnter_();
                           return true;
                       },
                       /*hidden=*/true);
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
    }

    bool isTabActive() const { return active_; }

    void setTabActive(bool active) {
        active_ = active;
        setHideHighlight(false);
        label_->setVisibility(active ? brls::Visibility::VISIBLE
                                     : brls::Visibility::GONE);
        label_->setTextColor(active ? theme::accent()
                                    : theme::textSecondary());
        setBackgroundColor(active ? theme::sidebarActive()
                                  : brls::TRANSPARENT);
        if (isTerminalTheme(theme::activeTheme)) {
            setLineColor(theme::accent());
            setLineBottom(active ? 2 : 0);
        }
        setPadding(0, active ? 16 : 8, 0, active ? 16 : 8);
    }

    // Update indicator is a small dot in the icon corner, not a number:
    // any non-zero count shows the dot, zero hides it.
    void setBadgeCount(size_t count) {
        dot_->setVisibility(count == 0 ? brls::Visibility::GONE
                                       : brls::Visibility::VISIBLE);
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        if (onSelect_)
            onSelect_();
    }

    brls::View* getNextFocus(brls::FocusDirection direction,
                             brls::View* current) override {
        if (direction == brls::FocusDirection::DOWN && nextDown_) {
            if (brls::View* down = nextDown_())
                return down;
        }
        return brls::Box::getNextFocus(direction, current);
    }

private:
    brls::Label* label_ = nullptr;
    brls::Box* iconWrap_ = nullptr;
    brls::Box* dot_ = nullptr;
    std::function<void()> onSelect_;
    std::function<void()> onEnter_;
    std::function<brls::View*()> nextDown_;
    bool active_ = false;
};

inline void NavIcon::draw(NVGcontext* vg, float x, float y, float width,
                          float height, brls::Style, brls::FrameContext*) {
    const NVGcolor c = (owner_ && owner_->isTabActive())
                           ? theme::accent()
                           : theme::textSecondary();
    nvgStrokeColor(vg, c);
    nvgFillColor(vg, c);
    nvgStrokeWidth(vg, 2.0f);
    nvgLineCap(vg, isTerminalTheme(theme::activeTheme) ? NVG_SQUARE : NVG_ROUND);
    nvgLineJoin(vg, isTerminalTheme(theme::activeTheme) ? NVG_MITER : NVG_ROUND);
    const float s = 24.0f;
    const float gx = x + (width - s) / 2.0f;
    const float gy = y + (height - s) / 2.0f;
    switch (type_) {
        case NavIconType::Home:      drawHome(vg, gx, gy, s); break;
        case NavIconType::Catalog:   drawCatalog(vg, gx, gy, s); break;
        case NavIconType::Collections: drawCollections(vg, gx, gy, s); break;
        case NavIconType::Ports:     drawPorts(vg, gx, gy, s); break;
        case NavIconType::Retro:     drawRetro(vg, gx, gy, s); break;
        case NavIconType::Homebrew:  drawHomebrew(vg, gx, gy, s); break;
        case NavIconType::Sysmodules: drawSysmodules(vg, gx, gy, s); break;
        case NavIconType::AutoRun:   drawAutoRun(vg, gx, gy, s); break;
        case NavIconType::Downloads: drawDownloads(vg, gx, gy, s); break;
        case NavIconType::Installed: drawInstalled(vg, gx, gy, s); break;
        case NavIconType::Settings:  drawSettings(vg, gx, gy, s); break;
        case NavIconType::Help:      drawHelp(vg, gx, gy, s); break;
        case NavIconType::About:     drawAbout(vg, gx, gy, s); break;
    }
}

inline void NavIcon::drawHome(NVGcontext* vg, float gx, float gy, float s) {
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 3.0f, gy + 11.0f);
    nvgLineTo(vg, gx + s / 2.0f, gy + 3.0f);
    nvgLineTo(vg, gx + s - 3.0f, gy + 11.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 5.5f, gy + 10.2f);
    nvgLineTo(vg, gx + 5.5f, gy + s - 3.0f);
    nvgLineTo(vg, gx + s - 5.5f, gy + s - 3.0f);
    nvgLineTo(vg, gx + s - 5.5f, gy + 10.2f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 10.0f, gy + s - 3.0f);
    nvgLineTo(vg, gx + 10.0f, gy + 14.0f);
    nvgLineTo(vg, gx + 14.0f, gy + 14.0f);
    nvgLineTo(vg, gx + 14.0f, gy + s - 3.0f);
    nvgStroke(vg);
}

inline void NavIcon::drawCatalog(NVGcontext* vg, float gx, float gy, float s) {
    const float cell = 9.0f;
    const float step = s - cell;
    for (int i = 0; i < 4; i++) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, gx + (i % 2) * step, gy + (i / 2) * step, cell,
                       cell, 2.0f);
        nvgStroke(vg);
    }
}

inline void NavIcon::drawCollections(NVGcontext* vg, float gx, float gy, float s) {
    // Stacked collection cards with a bookmark notch on the front card.
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 5.0f, gy + 3.0f);
    nvgLineTo(vg, gx + s - 5.0f, gy + 3.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 3.5f, gy + 6.5f);
    nvgLineTo(vg, gx + s - 3.5f, gy + 6.5f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, gx + 2.0f, gy + 10.0f, s - 4.0f, s - 12.0f, 2.5f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 10.0f, gy + 10.0f);
    nvgLineTo(vg, gx + 10.0f, gy + 17.5f);
    nvgLineTo(vg, gx + 12.0f, gy + 15.5f);
    nvgLineTo(vg, gx + 14.0f, gy + 17.5f);
    nvgLineTo(vg, gx + 14.0f, gy + 10.0f);
    nvgStroke(vg);
}

inline void NavIcon::drawPorts(NVGcontext* vg, float gx, float gy, float s) {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, gx + 4.0f, gy + 2.0f, s - 8.0f, s - 4.0f, 3.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 8.0f, gy + 2.0f);
    nvgLineTo(vg, gx + 8.0f, gy + s - 2.0f);
    nvgStroke(vg);
}

inline void NavIcon::drawRetro(NVGcontext* vg, float gx, float gy, float s) {
    const float cx = gx + s / 2.0f;
    const float cy = gy + s / 2.0f;
    const float h = 3.2f;
    const float pad = 2.5f;
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - h, gy + pad);
    nvgLineTo(vg, cx + h, gy + pad);
    nvgLineTo(vg, cx + h, cy - h);
    nvgLineTo(vg, gx + s - pad, cy - h);
    nvgLineTo(vg, gx + s - pad, cy + h);
    nvgLineTo(vg, cx + h, cy + h);
    nvgLineTo(vg, cx + h, gy + s - pad);
    nvgLineTo(vg, cx - h, gy + s - pad);
    nvgLineTo(vg, cx - h, cy + h);
    nvgLineTo(vg, gx + pad, cy + h);
    nvgLineTo(vg, gx + pad, cy - h);
    nvgLineTo(vg, cx - h, cy - h);
    nvgClosePath(vg);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, 1.8f);
    nvgStroke(vg);
}

inline void NavIcon::drawHomebrew(NVGcontext* vg, float gx, float gy, float s) {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, gx + 1, gy + 3, s - 2, s - 6, 2);
    nvgMoveTo(vg, gx + 1, gy + 8);
    nvgLineTo(vg, gx + s - 1, gy + 8);
    nvgMoveTo(vg, gx + 6, gy + 12);
    nvgLineTo(vg, gx + 9, gy + 15);
    nvgLineTo(vg, gx + 6, gy + 18);
    nvgMoveTo(vg, gx + 13, gy + 18);
    nvgLineTo(vg, gx + 18, gy + 18);
    nvgStroke(vg);
}

inline void NavIcon::drawSysmodules(NVGcontext* vg, float gx, float gy, float s) {
    // IC microchip with 8 pins and central die core.
    const float inset = 6.0f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, gx + inset, gy + inset, s - 2.0f * inset, s - 2.0f * inset, 2.5f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, gx + 9.5f, gy + 9.5f, s - 19.0f, s - 19.0f, 1.0f);
    nvgFill(vg);
    const float p1 = 9.0f;
    const float p2 = s - 9.0f;
    nvgBeginPath(vg);
    // Top pins
    nvgMoveTo(vg, gx + p1, gy + 2.0f); nvgLineTo(vg, gx + p1, gy + inset);
    nvgMoveTo(vg, gx + p2, gy + 2.0f); nvgLineTo(vg, gx + p2, gy + inset);
    // Bottom pins
    nvgMoveTo(vg, gx + p1, gy + s - inset); nvgLineTo(vg, gx + p1, gy + s - 2.0f);
    nvgMoveTo(vg, gx + p2, gy + s - inset); nvgLineTo(vg, gx + p2, gy + s - 2.0f);
    // Left pins
    nvgMoveTo(vg, gx + 2.0f, gy + p1); nvgLineTo(vg, gx + inset, gy + p1);
    nvgMoveTo(vg, gx + 2.0f, gy + p2); nvgLineTo(vg, gx + inset, gy + p2);
    // Right pins
    nvgMoveTo(vg, gx + s - inset, gy + p1); nvgLineTo(vg, gx + s - 2.0f, gy + p1);
    nvgMoveTo(vg, gx + s - inset, gy + p2); nvgLineTo(vg, gx + s - 2.0f, gy + p2);
    nvgStroke(vg);
}

inline void NavIcon::drawAutoRun(NVGcontext* vg, float gx, float gy, float s) {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, gx + 2.0f, gy + 3.0f, s - 4.0f, s - 10.0f, 2.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + s / 2.0f, gy + s - 7.0f);
    nvgLineTo(vg, gx + s / 2.0f, gy + s - 3.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 6.0f, gy + s - 3.0f);
    nvgLineTo(vg, gx + s - 6.0f, gy + s - 3.0f);
    nvgStroke(vg);
}

inline void NavIcon::drawDownloads(NVGcontext* vg, float gx, float gy, float s) {
    const float cx = gx + s / 2.0f;
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx, gy + 1.0f);
    nvgLineTo(vg, cx, gy + 14.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - 5.0f, gy + 9.0f);
    nvgLineTo(vg, cx, gy + 14.0f);
    nvgLineTo(vg, cx + 5.0f, gy + 9.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 3.0f, gy + 15.0f);
    nvgLineTo(vg, gx + 3.0f, gy + 21.0f);
    nvgLineTo(vg, gx + s - 3.0f, gy + 21.0f);
    nvgLineTo(vg, gx + s - 3.0f, gy + 15.0f);
    nvgStroke(vg);
}

inline void NavIcon::drawInstalled(NVGcontext* vg, float gx, float gy, float s) {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, gx + 1.0f, gy + 1.0f, s - 2.0f, s - 2.0f, 4.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, gx + 6.0f, gy + 12.0f);
    nvgLineTo(vg, gx + 10.0f, gy + 16.0f);
    nvgLineTo(vg, gx + 17.0f, gy + 8.0f);
    nvgStroke(vg);
}

inline void NavIcon::drawSettings(NVGcontext* vg, float gx, float gy, float s) {
    const float ys[3] = {gy + 5.0f, gy + 12.0f, gy + 19.0f};
    const float knob[3] = {gx + 8.0f, gx + 16.0f, gx + 11.0f};
    for (int i = 0; i < 3; i++) {
        nvgBeginPath(vg);
        nvgMoveTo(vg, gx + 2.0f, ys[i]);
        nvgLineTo(vg, gx + s - 2.0f, ys[i]);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, knob[i], ys[i], 2.6f);
        nvgFill(vg);
    }
}

inline void NavIcon::drawAbout(NVGcontext* vg, float gx, float gy, float s) {
    const float cx = gx + s / 2.0f;
    nvgBeginPath(vg);
    nvgCircle(vg, cx, gy + s / 2.0f, s / 2.0f - 1.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, gy + 7.0f, 1.3f);
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx, gy + 11.0f);
    nvgLineTo(vg, cx, gy + 17.0f);
    nvgStroke(vg);
}

inline void NavIcon::drawHelp(NVGcontext* vg, float gx, float gy, float s) {
    const float cx = gx + s / 2.0f;
    nvgBeginPath(vg);
    nvgCircle(vg, cx, gy + s / 2.0f, s / 2.0f - 1.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - 3.0f, gy + 8.0f);
    nvgBezierTo(vg, cx - 3.0f, gy + 3.0f, cx + 6.0f, gy + 4.0f,
                cx + 3.0f, gy + 10.0f);
    nvgLineTo(vg, cx, gy + 13.0f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, gy + 17.0f, 1.0f);
    nvgFill(vg);
}

class ThemeNavigationBar : public brls::Box {
public:
    ThemeNavigationBar() : brls::Box(brls::Axis::ROW) {}
    ~ThemeNavigationBar() override {
        if (backdropImage_ > 0)
            nvgDeleteImage(brls::Application::getNVGContext(), backdropImage_);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (isGlassTheme(theme::activeTheme)) {
#ifdef __SWITCH__
            if (backdropImage_ == 0)
                backdropImage_ = nvgCreateImageRGBA(vg, 640, 360, NVG_IMAGE_BACKDROP, nullptr);
#endif
            theme::drawGlassNavigation(vg, backdropImage_, x + 10, y + 5, width - 20, height - 10);
        }
        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }
private:
    int backdropImage_ = 0;
};

// Optional interface implemented by top-level tab views that expose horizontal
// sub-tabs cycled with ZL/ZR from anywhere on the screen (including the topbar).
class SubTabHost {
public:
    virtual ~SubTabHost() = default;
    virtual void cycleSubTab(int delta) = 0;
};

class MainFrame : public brls::Box {
public:
    MainFrame() : brls::Box(brls::Axis::COLUMN) {
        setGrow(1);

        topbar_ = new ThemeNavigationBar();
        topbar_->setHeight(kTopbarHeight);
        topbar_->setShrink(0.0f);
        topbar_->setAlignItems(brls::AlignItems::CENTER);
        topbar_->setPadding(0, 16, 0, 22);
        topbar_->setBackgroundColor(isGlassTheme(theme::activeTheme)
            ? brls::TRANSPARENT : theme::sidebar());
        topbar_->setLineColor(theme::track());
        topbar_->setLineBottom(isGlassTheme(theme::activeTheme) ? 0 : 1);

        auto* brand = new brls::Box(brls::Axis::ROW);
        brand->setFocusable(false);
        brand->setAlignItems(brls::AlignItems::CENTER);
        brand->setShrink(0.0f);
        brand->setMarginRight(8);
        auto* wordmark = new brls::Label();
        wordmark->setText(tr("pipensx/app/title"));
        wordmark->setFontSize(20.0f);
        wordmark->setLineHeight(1.0f);
        wordmark->setSingleLine(true);
        brand->addView(wordmark);
        eshopBadge_ = new brls::Box(brls::Axis::ROW);
        eshopBadge_->setFocusable(false);
        eshopBadge_->setAlignItems(brls::AlignItems::CENTER);
        eshopBadge_->setPadding(3, 8, 3, 8);
        eshopBadge_->setMarginLeft(8);
        eshopBadge_->setCornerRadius(theme::kRadiusSmall);
        eshopBadge_->setBackgroundColor(theme::sidebarActive());
        eshopBadge_->setBorderColor(nvgTransRGBA(theme::accent(), 90));
        eshopBadge_->setBorderThickness(1.0f);
        eshopBadge_->setVisibility(brls::Visibility::GONE);
        auto* eshopBadgeLabel = new brls::Label();
        eshopBadgeLabel->setText(tr("pipensx/eshop/badge"));
        eshopBadgeLabel->setFontSize(13.0f);
        eshopBadgeLabel->setLineHeight(1.0f);
        eshopBadgeLabel->setSingleLine(true);
        eshopBadgeLabel->setTextColor(theme::accent());
        eshopBadge_->addView(eshopBadgeLabel);
        brand->addView(eshopBadge_);
        topbar_->addView(brand);

        // BUG-089: Native Switch NintendoExt shoulder bumper glyphs (\uE0E4 /
        // \uE0E5) without a bulky box on Switch; compact asymmetric NanoVG
        // bumper outline fallback on PC.
        class ShoulderBumperView : public brls::View {
        public:
            explicit ShoulderBumperView(bool isLeft) : isLeft_(isLeft) {
                setFocusable(false);
                setShrink(0.0f);
                setWidth(22.0f);
                setHeight(15.0f);
                setAlignSelf(brls::AlignSelf::CENTER);
            }

            void draw(NVGcontext* vg, float x, float y, float width,
                      float height, brls::Style, brls::FrameContext*) override {
                const NVGcolor fg = a(theme::textTertiary());
                const NVGcolor fill = a(nvgTransRGBA(theme::textTertiary(), 28));
                const float rOuter = 6.5f;
                const float rInner = 2.5f;
                const float rTL = isLeft_ ? rOuter : rInner;
                const float rTR = isLeft_ ? rInner : rOuter;
                const float rBR = rInner;
                const float rBL = rInner;

                nvgBeginPath(vg);
                nvgRoundedRectVarying(vg, x + 0.75f, y + 0.75f,
                                      width - 1.5f, height - 1.5f,
                                      rTL, rTR, rBR, rBL);
                nvgFillColor(vg, fill);
                nvgFill(vg);
                nvgStrokeColor(vg, fg);
                nvgStrokeWidth(vg, 1.35f);
                nvgStroke(vg);

                nvgFontSize(vg, 10.5f);
                nvgFontFaceId(vg, brls::Application::getDefaultFont());
                nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
                nvgFillColor(vg, fg);
                nvgText(vg, x + width * 0.5f, y + height * 0.5f + 0.5f,
                        isLeft_ ? "L" : "R", nullptr);
            }

        private:
            bool isLeft_;
        };

        auto makeShoulderBadge = [](bool isLeft) -> brls::View* {
#ifdef __SWITCH__
            auto* lbl = new brls::Label();
            lbl->setFocusable(false);
            lbl->setShrink(0.0f);
            lbl->setAlignSelf(brls::AlignSelf::CENTER);
            lbl->setText(isLeft ? "\uE0E4" : "\uE0E5");
            lbl->setFontSize(19.0f);
            lbl->setLineHeight(1.0f);
            lbl->setTextColor(theme::textTertiary());
            lbl->setSingleLine(true);
            return lbl;
#else
            return new ShoulderBumperView(isLeft);
#endif
        };
        auto* navWrap = new brls::Box(brls::Axis::ROW);
        navWrap->setGrow(1.0f);
        navWrap->setAlignItems(brls::AlignItems::CENTER);
        navWrap->setJustifyContent(brls::JustifyContent::CENTER);
        auto* leftBadge = makeShoulderBadge(true);
        leftBadge->setMarginRight(8.0f);
        navWrap->addView(leftBadge);
        nav_ = new brls::Box(brls::Axis::ROW);
        nav_->setAlignItems(brls::AlignItems::CENTER);
        nav_->setMinWidth(0);
        navWrap->addView(nav_);
        auto* rightBadge = makeShoulderBadge(false);
        rightBadge->setMarginLeft(8.0f);
        navWrap->addView(rightBadge);
        topbar_->addView(navWrap);

        addView(topbar_);

        eshopBanner_ = new brls::Box(brls::Axis::ROW);
        eshopBanner_->setFocusable(false);
        eshopBanner_->setShrink(0.0f);
        eshopBanner_->setAlignItems(brls::AlignItems::CENTER);
        eshopBanner_->setPadding(8, 22, 8, 22);
        eshopBanner_->setBackgroundColor(nvgRGBA(217, 119, 6, 48));
        eshopBanner_->setLineColor(theme::warning());
        eshopBanner_->setLineBottom(1);
        eshopBanner_->setVisibility(brls::Visibility::GONE);
        eshopBannerLabel_ = new brls::Label();
        eshopBannerLabel_->setFontSize(theme::kFontCaption);
        eshopBannerLabel_->setTextColor(theme::warning());
        eshopBannerLabel_->setSingleLine(true);
        eshopBanner_->addView(eshopBannerLabel_);
        addView(eshopBanner_);

        contentHost_ = new brls::Box(brls::Axis::COLUMN);
        contentHost_->setGrow(1.0f);
        contentHost_->registerAction(
            "", brls::BUTTON_B,
            [this](brls::View*) {
                if (focusInTopbar())
                    return false;
                if (active_ < 0 || active_ >= static_cast<int>(tabs_.size()))
                    return false;
                brls::Application::giveFocus(tabs_[static_cast<size_t>(active_)].item);
                return true;
            },
            /*hidden=*/true, /*allowRepeating=*/false, brls::SOUND_BACK);
        addView(contentHost_);

        registerAction("", brls::BUTTON_LB,
                       [this](brls::View*) {
                           cycleTab(-1);
                           return true;
                       },
                       /*hidden=*/true, /*allowRepeating=*/true);
        registerAction("", brls::BUTTON_RB,
                       [this](brls::View*) {
                           cycleTab(1);
                           return true;
                       },
                       /*hidden=*/true, /*allowRepeating=*/true);
        registerAction("", brls::BUTTON_LT,
                       [this](brls::View*) {
                           return cycleContentSubTab(-1);
                       },
                       /*hidden=*/true, /*allowRepeating=*/true);
        registerAction("", brls::BUTTON_RT,
                       [this](brls::View*) {
                           return cycleContentSubTab(1);
                       },
                       /*hidden=*/true, /*allowRepeating=*/true);
    }

    void addNavTab(const std::string& label, NavIconType icon,
                   brls::TabViewCreator creator, bool countBadge = false) {
        const int display = static_cast<int>(tabs_.size());
        auto* item = new TopTab(
            label, icon,
            [this, display] { selectTab(display, false); },
            [this, display] { selectTab(display, true); },
            [this, display] {
                selectTab(display, false);
                if (!content_)
                    return static_cast<brls::View*>(nullptr);
                brls::View* target = content_->getDefaultFocus();
                return target ? target : content_;
            });
        item->setMarginLeft(1);
        item->setMarginRight(1);
        nav_->addView(item);
        TabEntry entry;
        entry.icon = icon;
        entry.creator = std::move(creator);
        entry.item = item;
        entry.countBadge = countBadge;
        tabs_.push_back(std::move(entry));
        if (countBadge)
            badgeTab_ = item;
        if (tabs_.size() == 1)
            item->setTabActive(true);
    }

    void addSeparator() {
        auto* sep = new brls::Box();
        sep->setWidth(1.0f);
        sep->setHeight(28.0f);
        sep->setFocusable(false);
        sep->setBackgroundColor(theme::track());
        sep->setMarginLeft(9);
        sep->setMarginRight(9);
        sep->setShrink(0.0f);
        nav_->addView(sep);
    }

    void focusTab(int position) {
        if (position < 0 || position >= static_cast<int>(tabs_.size()))
            return;
        brls::Application::giveFocus(tabs_[static_cast<size_t>(position)].item);
    }

    void focusTab(NavIconType icon) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].icon == icon) {
                focusTab(static_cast<int>(i));
                return;
            }
        }
    }

    void selectTab(NavIconType icon, bool focusContent = false) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].icon == icon) {
                selectTab(static_cast<int>(i), focusContent);
                if (!focusContent)
                    focusTab(static_cast<int>(i));
                return;
            }
        }
    }

    const char* activeTabName() const {
        if (active_ < 0 || active_ >= static_cast<int>(tabs_.size()))
            return "";
        return navTabTag(tabs_[static_cast<size_t>(active_)].icon);
    }

    bool selectTabByName(const std::string& name, bool focusContent = false) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].item->getVisibility() == brls::Visibility::GONE)
                continue;
            if (name == navTabTag(tabs_[i].icon)) {
                selectTab(static_cast<int>(i), focusContent);
                if (!focusContent)
                    focusTab(static_cast<int>(i));
                return true;
            }
        }
        return false;
    }

    std::vector<std::string> visibleTabNames() const {
        std::vector<std::string> names;
        names.reserve(tabs_.size());
        for (const auto& tab : tabs_) {
            if (tab.item->getVisibility() != brls::Visibility::GONE)
                names.emplace_back(navTabTag(tab.icon));
        }
        return names;
    }

    TopTab* navItem(int position) {
        if (position < 0 || position >= static_cast<int>(tabs_.size()))
            return nullptr;
        return tabs_[static_cast<size_t>(position)].item;
    }

    int navTabCount() const { return static_cast<int>(tabs_.size()); }

    brls::View* tabView(NavIconType icon) {
        const int index = navTabIndex(icon);
        if (index < 0 || index >= kNavTabCount)
            return nullptr;
        return tabViews_[index];
    }

    void setNavTabVisible(NavIconType icon, bool visible) {
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].icon != icon)
                continue;
            const bool wasVisible =
                tabs_[i].item->getVisibility() != brls::Visibility::GONE;
            if (wasVisible == visible)
                return;
            const bool hadFocus =
                !visible &&
                viewContains(tabs_[i].item,
                             brls::Application::getCurrentFocus());
            tabs_[i].item->setVisibility(
                visible ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
            tabs_[i].item->setFocusable(visible);
            if (!visible && (active_ == static_cast<int>(i) || hadFocus)) {
                const int fallback = firstVisibleDisplay(NavIconType::Catalog);
                selectTab(fallback, false);
                if (hadFocus)
                    focusTab(fallback);
            }
            return;
        }
    }

    void setUpdateCountBadge(size_t count) {
        if (badgeTab_)
            badgeTab_->setBadgeCount(count);
    }

    void setEshopBadgeVisible(bool visible) {
        if (eshopBadge_)
            eshopBadge_->setVisibility(visible ? brls::Visibility::VISIBLE
                                               : brls::Visibility::GONE);
    }

    void setEshopBanner(const std::string& message) {
        if (!eshopBanner_ || !eshopBannerLabel_)
            return;
        if (message.empty()) {
            eshopBanner_->setVisibility(brls::Visibility::GONE);
        } else {
            eshopBannerLabel_->setText(message);
            eshopBanner_->setVisibility(brls::Visibility::VISIBLE);
        }
    }

    // The selected install-storage indicator lives in the AppletFrame bottom
    // bar where the clock was: installFooterWidget hides the time label and
    // docks a much smaller FooterStorage (pill + "SD: 72GB" / "NAND: 20GB")
    // into the same right-hand cluster.
    // Called after the AppletFrame wrapping this frame exists.
    void attachStorageFooter(DownloadManager* manager,
                             brls::AppletFrame* frame = nullptr) {
        manager_ = manager;
        if (frame)
            installFooterWidget(frame);
        queryTimer_.setCallback([this] { scheduleRefresh(); });
        queryTimer_.start(2000);
        scheduleRefresh();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        if (active_ < 0 && !tabs_.empty())
            selectTab(firstVisibleDisplay(), false);
        for (brls::View* node = this; node; node = node->getParent()) {
            if (dynamic_cast<brls::AppletFrame*>(node)) {
                setShellHintStyle(node);
                break;
            }
        }
        if (footerStorage_ && manager_) {
            queryTimer_.start(2000);
            scheduleRefresh();
        }
    }

    void willDisappear(bool resetState) override {
        queryTimer_.stop();
        brls::Box::willDisappear(resetState);
    }

    ~MainFrame() override {
        queryTimer_.stop();
        alive_->store(false);
        for (int i = 0; i < kNavTabCount; ++i)
            dropDetachedTab(tabViews_[i]);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        theme::drawBackdrop(vg, x, y, width, height);
        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }

private:
    struct TabEntry {
        NavIconType icon = NavIconType::Home;
        brls::TabViewCreator creator;
        TopTab* item = nullptr;
        bool countBadge = false;
    };

    int firstVisibleDisplay(NavIconType preferred = NavIconType::Home) const {
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].icon == preferred &&
                tabs_[i].item->getVisibility() != brls::Visibility::GONE)
                return static_cast<int>(i);
        }
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].item->getVisibility() != brls::Visibility::GONE)
                return static_cast<int>(i);
        }
        return 0;
    }

    bool focusInTopbar() const {
        brls::View* focus = brls::Application::getCurrentFocus();
        for (brls::View* view = focus; view; view = view->getParent()) {
            if (view == topbar_)
                return true;
        }
        return false;
    }

    bool isDirectChild(brls::View* view) {
        if (!view)
            return false;
        for (brls::View* child : contentHost_->getChildren()) {
            if (child == view)
                return true;
        }
        return false;
    }

    void dropDetachedTab(brls::View*& slot) {
        if (!slot)
            return;
        if (!isDirectChild(slot))
            slot->freeView();
        slot = nullptr;
    }

    brls::View* ensureView(int display) {
        TabEntry& entry = tabs_[static_cast<size_t>(display)];
        const int index = navTabIndex(entry.icon);
        const char* tag = navTabTag(entry.icon);
        if (index >= 0 && index < kNavTabCount && tabViews_[index])
            return tabViews_[index];
        const uint64_t startedUs = telemetry_enabled() ? now_us() : 0;
        uint64_t loggingUs = 0;
        uint64_t logStartedUs = startedUs ? now_us() : 0;
        log_msg("[ui] tab=%s\n", tag);
        if (logStartedUs)
            loggingUs += now_us() - logStartedUs;
        switch_crashlog_stage(tag);
        brls::View* view = nullptr;
        try {
            view = entry.creator();
        } catch (const std::exception& error) {
            logStartedUs = startedUs ? now_us() : 0;
            diagnostic_error("ui", tag,
                             "event=tab_create_failed error=%s",
                             error.what());
            if (logStartedUs)
                loggingUs += now_us() - logStartedUs;
            view = new brls::Box();
        } catch (...) {
            logStartedUs = startedUs ? now_us() : 0;
            diagnostic_error("ui", tag,
                             "event=tab_create_failed error=unknown_exception");
            if (logStartedUs)
                loggingUs += now_us() - logStartedUs;
            view = new brls::Box();
        }
        if (!view)
            view = new brls::Box();
        view->setGrow(1.0f);
        if (index >= 0 && index < kNavTabCount)
            tabViews_[index] = view;
        logStartedUs = startedUs ? now_us() : 0;
        log_msg("[ui] tab=%s ready\n", tag);
        if (logStartedUs)
            loggingUs += now_us() - logStartedUs;
        if (startedUs) {
            const uint64_t totalUs = now_us() - startedUs;
            const uint64_t durationUs = totalUs > loggingUs
                ? totalUs - loggingUs : 0;
            telemetry_log(
                "ui", "main",
                "event=tab_create duration_us=%llu logging_us=%llu tab=%s",
                (unsigned long long)durationUs,
                (unsigned long long)loggingUs, tag);
        }
        return view;
    }

    void selectTab(int display, bool focusContent) {
        if (display < 0 || display >= static_cast<int>(tabs_.size()))
            return;
        brls::View* view = ensureView(display);
        // removeView detaches the page but leaves parent pointers in place, so
        // a focused row keeps its screen frame. Borealis draws that highlight
        // on top of the new tab (Help and About have nothing that takes it).
        brls::View* outgoing = nullptr;
        bool outgoingHadFocus = false;
        if (active_ != display) {
            outgoing = content_;
            // Move focus while the outgoing tree is still attached: its
            // disappearance handlers may rebuild or hide the focused row.
            outgoingHadFocus = outgoing &&
                viewContains(outgoing, brls::Application::getCurrentFocus());
            if (outgoingHadFocus)
                brls::Application::giveFocus(
                    tabs_[static_cast<size_t>(display)].item);
            if (content_) {
                // Box::getDefaultFocus consults this cached child before its
                // current children, including after a tab has been removed.
                contentHost_->setLastFocusedView(nullptr);
                contentHost_->removeView(content_, false);
                content_->setParent(nullptr);
            }
            content_ = view;
            contentHost_->addView(content_);
            active_ = display;
            activeTabTag_ = navTabTag(tabs_[static_cast<size_t>(display)].icon);
            log_msg("[ui] tab=%s\n", activeTabTag_.c_str());
        }
        for (size_t i = 0; i < tabs_.size(); ++i)
            tabs_[i].item->setTabActive(static_cast<int>(i) == display);
        const bool stale =
            outgoing &&
            viewContains(outgoing, brls::Application::getCurrentFocus());
        if (focusContent || outgoingHadFocus || stale) {
            brls::View* target = content_ ? content_->getDefaultFocus() : nullptr;
            // ScrollingFrame::getDefaultFocus() can return its content box
            // when that box is not focusable. giveFocus then does nothing
            // and the previous row keeps its highlight.
            if (target && !target->getDefaultFocus())
                target = nullptr;
            if (target)
                brls::Application::giveFocus(target);
            if (outgoing &&
                viewContains(outgoing, brls::Application::getCurrentFocus()))
                brls::Application::giveFocus(
                    tabs_[static_cast<size_t>(display)].item);
        }
    }

    void cycleTab(int delta) {
        if (tabs_.empty())
            return;
        const int n = static_cast<int>(tabs_.size());
        int next = active_ < 0 ? 0 : active_;
        for (int step = 0; step < n; ++step) {
            next = (next + delta % n + n) % n;
            if (tabs_[static_cast<size_t>(next)].item->getVisibility() !=
                brls::Visibility::GONE)
                break;
        }
        const bool fromTop = focusInTopbar();
        if (fromTop)
            brls::Application::giveFocus(tabs_[static_cast<size_t>(next)].item);
        else {
            selectTab(next, true);
        }
    }

    bool cycleContentSubTab(int delta) {
        auto* host = dynamic_cast<SubTabHost*>(content_);
        if (!host)
            return false;
        host->cycleSubTab(delta);
        return true;
    }

    void installFooterWidget(brls::AppletFrame* frame) {
        if (!frame || footerStorage_)
            return;
        brls::Box* bottom = frame->getFooter();
        if (!bottom)
            return;
        brls::View* time = bottom->getView("brls/hints/time");
        brls::Box* slot = nullptr;
        if (time) {
            time->setVisibility(brls::Visibility::GONE);
            slot = time->getParent();
        }
        if (!slot)
            slot = bottom;
        footerStorage_ = new FooterStorage();
        footerStorage_->setShrink(0.0f);
        slot->addView(footerStorage_);
    }

    void scheduleRefresh() {
        if (!footerStorage_ || !manager_ || queryInFlight_)
            return;
        queryInFlight_ = true;
        auto alive = alive_;
        std::string root = manager_->rootPath();
        const auto target = manager_->installTarget();
        const std::string label =
            target == pipensx::install::InstallStorageTarget::Nand
                ? "NAND"
                : "SD";
        if (!footerTargetValid_ || footerTarget_ != target) {
            footerTarget_ = target;
            footerTargetValid_ = true;
            footerStorage_->setUnavailable(label);
        }
        brls::async([this, alive, root, target, label] {
            const pipensx::StorageSpaceSnapshot storage =
                pipensx::queryInstallStorageSpace(target, root);
            brls::sync([this, alive, target, label, storage] {
                if (!alive->load())
                    return;
                queryInFlight_ = false;
                if (!manager_ || manager_->installTarget() != target) {
                    scheduleRefresh();
                    return;
                }
                if (storage.available)
                    footerStorage_->setStorage(label, storage.totalBytes,
                                               storage.freeBytes);
                else
                    footerStorage_->setUnavailable(label);
            });
        });
    }

    brls::Box* topbar_ = nullptr;
    brls::Box* eshopBadge_ = nullptr;
    brls::Box* eshopBanner_ = nullptr;
    brls::Label* eshopBannerLabel_ = nullptr;
    brls::Box* nav_ = nullptr;
    brls::Box* contentHost_ = nullptr;
    brls::View* content_ = nullptr;
    FooterStorage* footerStorage_ = nullptr;
    TopTab* badgeTab_ = nullptr;
    std::vector<TabEntry> tabs_;
    int active_ = -1;
    DownloadManager* manager_ = nullptr;
    brls::View* tabViews_[kNavTabCount] = {};
    std::string activeTabTag_ = "unknown";
    brls::RepeatingTimer queryTimer_;
    bool queryInFlight_ = false;
    bool footerTargetValid_ = false;
    pipensx::install::InstallStorageTarget footerTarget_ =
        pipensx::install::InstallStorageTarget::SdCard;
    std::shared_ptr<std::atomic<bool>> alive_ =
        std::make_shared<std::atomic<bool>>(true);
};

}  // namespace pipensx::ui
