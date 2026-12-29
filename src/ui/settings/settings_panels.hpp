#pragma once

// Settings hub panels. SettingsView (settings_view.hpp) hosts a section rail
// on the left; each rail entry shows one of the panels defined here on the
// right. The panels absorb the former SettingsView long list, the Advanced
// sub-page (proxy -> Network, diagnostics/reset -> System), the Storage
// Manager screen (Storage) and the Network Health screen (Network). Nothing
// here changes persist/network/web-server logic — it only moves.

#include <atomic>
#include <ctime>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/catalog_refresh.hpp"
#include "app/catalog_service.hpp"
#include "app/catalog_urls.hpp"
#include "app/download_manager.hpp"
#include "app/eshop_override_service.hpp"
#include "app/game_metadata_service.hpp"
#include "app/installed_title_service.hpp"
#include "app/native_install_service.hpp"
#include "app/storage_manager.hpp"
#include "app/sysmodule_manager.hpp"
#include "app/update_service.hpp"
#include "app/web_server.hpp"
#include "install/system_cleanup.hpp"
#include "ui/common/storage_meter.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/common/web_qr.hpp"
#include "ui/debrid_ui.hpp"
#include "ui/ultranx_ui.hpp"
#include "ui/i18n.hpp"
#include "ui/pending_debrid_view.hpp"
#include "ui/settings/settings_cells.hpp"
#include "ui/theme.hpp"

extern "C" {
#include "../core/dht.h"
}

namespace pipensx::ui {

enum class SettingsSection : size_t {
    General,
    Downloads,
    Source,
    Network,
    Catalog,
    Storage,
    System,
};

inline constexpr size_t kSettingsSectionCount = 7;

inline const char* settingsSectionTag(SettingsSection section) {
    switch (section) {
        case SettingsSection::General: return "general";
        case SettingsSection::Downloads: return "downloads";
        case SettingsSection::Source: return "source";
        case SettingsSection::Network: return "network";
        case SettingsSection::Catalog: return "catalog";
        case SettingsSection::Storage: return "storage";
        case SettingsSection::System: return "system";
    }
    return "unknown";
}

inline const char* settingsSectionLabelKey(SettingsSection section) {
    switch (section) {
        case SettingsSection::General: return "pipensx/settings/section_general";
        case SettingsSection::Downloads: return "pipensx/settings/section_downloads";
        case SettingsSection::Source: return "pipensx/settings/section_source";
        case SettingsSection::Network: return "pipensx/settings/section_network";
        case SettingsSection::Catalog: return "pipensx/settings/section_catalog";
        case SettingsSection::Storage: return "pipensx/storage/title";
        case SettingsSection::System: return "pipensx/settings/section_system";
    }
    return "pipensx/settings/section_general";
}

// ---------------------------------------------------------------------------
// Section rail (the settings sidebar)
// ---------------------------------------------------------------------------

// Line glyph for one settings section, drawn in the same 24px box and stroke
// style as the MainFrame nav icons. Colour follows the item's active state.
class SettingsSectionIcon : public brls::View {
public:
    explicit SettingsSectionIcon(SettingsSection section) : section_(section) {
        setWidth(28.0f);
        setHeight(28.0f);
        setAlignSelf(brls::AlignSelf::CENTER);
        setFocusable(false);
        setMarginRight(12.0f);
    }

    void setActive(bool active) {
        active_ = active;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        const NVGcolor c = active_ ? theme::accent() : theme::textSecondary();
        nvgStrokeColor(vg, c);
        nvgFillColor(vg, c);
        nvgStrokeWidth(vg, 2.0f);
        nvgLineCap(vg, NVG_ROUND);
        nvgLineJoin(vg, NVG_ROUND);

        const float s = 24.0f;
        const float gx = x + (width - s) / 2.0f;
        const float gy = y + (height - s) / 2.0f;
        switch (section_) {
            case SettingsSection::General: drawGeneral(vg, gx, gy, s); break;
            case SettingsSection::Downloads: drawDownloads(vg, gx, gy, s); break;
            case SettingsSection::Source: drawSource(vg, gx, gy, s); break;
            case SettingsSection::Network: drawNetwork(vg, gx, gy, s); break;
            case SettingsSection::Catalog: drawCatalog(vg, gx, gy, s); break;
            case SettingsSection::Storage: drawStorage(vg, gx, gy, s); break;
            case SettingsSection::System: drawSystem(vg, gx, gy, s); break;
        }
    }

private:
    // Three fader lines with offset knobs — the app-wide settings glyph.
    static void drawGeneral(NVGcontext* vg, float gx, float gy, float s) {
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

    // Down arrow dropping into a tray.
    static void drawDownloads(NVGcontext* vg, float gx, float gy, float s) {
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

    // Chain link: two interlocked rounded rings.
    static void drawSource(NVGcontext* vg, float gx, float gy, float s) {
        nvgSave(vg);
        nvgTranslate(vg, gx + s / 2.0f, gy + s / 2.0f);
        nvgRotate(vg, NVG_PI / 4.0f);
        const float w = 13.0f, h = 6.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, -w / 2.0f - 1.0f, -h / 2.0f, w, h, 3.0f);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, -w / 2.0f + 1.0f, -h / 2.0f, w, h, 3.0f);
        nvgStroke(vg);
        nvgRestore(vg);
    }

    // Wi-fi: three arcs and a dot.
    static void drawNetwork(NVGcontext* vg, float gx, float gy, float s) {
        const float cx = gx + s / 2.0f;
        const float cy = gy + s / 2.0f;
        nvgBeginPath(vg);
        nvgArc(vg, cx, cy, 9.0f, NVG_PI + 0.55f, -0.55f, NVG_CW);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgArc(vg, cx, cy, 6.0f, NVG_PI + 0.55f, -0.55f, NVG_CW);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy + 5.5f, 1.6f);
        nvgFill(vg);
    }

    // Stacked layers: a crest plus two chevrons.
    static void drawCatalog(NVGcontext* vg, float gx, float gy, float s) {
        const float cx = gx + s / 2.0f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx, gy + 2.0f);
        nvgLineTo(vg, cx + 6.5f, gy + 6.0f);
        nvgLineTo(vg, cx - 6.5f, gy + 6.0f);
        nvgClosePath(vg);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - 7.5f, gy + 10.5f);
        nvgLineTo(vg, cx, gy + 13.5f);
        nvgLineTo(vg, cx + 7.5f, gy + 10.5f);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - 7.5f, gy + 16.5f);
        nvgLineTo(vg, cx, gy + 19.5f);
        nvgLineTo(vg, cx + 7.5f, gy + 16.5f);
        nvgStroke(vg);
    }

    // SD card: body, corner notch, contact pins.
    static void drawStorage(NVGcontext* vg, float gx, float gy, float s) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, gx + 2.0f, gy + 3.0f, s - 4.0f, s - 6.0f, 2.0f);
        nvgStroke(vg);
        // Corner cut at the top right.
        nvgBeginPath(vg);
        nvgMoveTo(vg, gx + s - 2.0f, gy + 3.0f);
        nvgLineTo(vg, gx + s - 6.0f, gy + 3.0f);
        nvgLineTo(vg, gx + s - 6.0f, gy + 6.0f);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, gx + 5.0f, gy + 12.5f);
        nvgLineTo(vg, gx + 10.0f, gy + 12.5f);
        nvgMoveTo(vg, gx + 14.0f, gy + 12.5f);
        nvgLineTo(vg, gx + s - 5.0f, gy + 12.5f);
        nvgStroke(vg);
    }

    // Chip: body plus pins on four sides.
    static void drawSystem(NVGcontext* vg, float gx, float gy, float s) {
        const float cx = gx + s / 2.0f;
        const float cy = gy + s / 2.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - 3.2f, cy - 3.2f, 6.4f, 6.4f, 1.0f);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx, gy + 2.0f);
        nvgLineTo(vg, cx, cy - 5.5f);
        nvgMoveTo(vg, cx, cy + 5.5f);
        nvgLineTo(vg, cx, gy + s - 2.0f);
        nvgMoveTo(vg, gx + 2.0f, cy);
        nvgLineTo(vg, cx - 5.5f, cy);
        nvgMoveTo(vg, cx + 5.5f, cy);
        nvgLineTo(vg, gx + s - 2.0f, cy);
        nvgStroke(vg);
    }

    SettingsSection section_;
    bool active_ = false;
};

// Accent bar pinned to the left edge of an active section item. Always
// occupies its slot so labels keep a constant inset across the rail.
class SettingsSectionBar : public brls::View {
public:
    SettingsSectionBar() {
        setWidth(4.0f);
        setHeight(36.0f);
        setAlignSelf(brls::AlignSelf::CENTER);
        setFocusable(false);
        setMarginLeft(6.0f);
        setMarginRight(12.0f);
    }

    void setActive(bool active) {
        active_ = active;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        if (!active_)
            return;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 2.0f);
        nvgFillColor(vg, theme::accent());
        nvgFill(vg);
    }

private:
    bool active_ = false;
};

// One rail entry. Focus is the selection: gaining focus switches the hub to
// this section, exactly like the main sidebar selects tabs.
class SettingsNavItem : public brls::Box {
public:
    SettingsNavItem(SettingsSection section, std::string label,
                    std::function<void(SettingsSection)> onSelected)
        : brls::Box(brls::Axis::ROW), section_(section),
          onSelected_(std::move(onSelected)) {
        setFocusable(true);
        setHeight(56.0f);
        setCornerRadius(theme::navigationRadius());
        setHighlightCornerRadius(theme::navigationRadius());
        setAlignItems(brls::AlignItems::CENTER);
        setBackgroundColor(theme::sidebar());

        bar_ = new SettingsSectionBar();
        addView(bar_);

        icon_ = new SettingsSectionIcon(section);
        addView(icon_);

        label_ = new brls::Label();
        label_->setSingleLine(true);
        label_->setGrow(1);
        label_->setFontSize(18);
        label_->setTextColor(theme::textSecondary());
        label_->setText(std::move(label));
        addView(label_);

        // Tap gives focus (which selects the section). A / tap-release
        // walks into the panel, same as borealis SidebarItem.
        registerAction("", brls::BUTTON_A,
            [](brls::View*) {
                brls::Application::onControllerButtonPressed(
                    brls::BUTTON_NAV_RIGHT, false);
                return true;
            },
            /*hidden=*/true);
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
    }

    void setActive(bool active) {
        active_ = active;
        bar_->setActive(active);
        icon_->setActive(active);
        label_->setTextColor(active ? theme::textPrimary()
                                    : theme::textSecondary());
        setBackgroundColor(active ? theme::sidebarActive()
                                  : theme::isCustom() ? brls::TRANSPARENT : theme::sidebar());
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        if (onSelected_)
            onSelected_(section_);
    }

    SettingsSection section() const { return section_; }

private:
    SettingsSection section_;
    std::function<void(SettingsSection)> onSelected_;
    SettingsSectionBar* bar_ = nullptr;
    SettingsSectionIcon* icon_ = nullptr;
    brls::Label* label_ = nullptr;
    bool active_ = false;
};

// The rail: a header plus the seven section items. Fixed width, full height.
class SettingsSidebar : public brls::Box {
public:
    explicit SettingsSidebar(std::function<void(SettingsSection)> onSelected)
        : brls::Box(brls::Axis::COLUMN),
          onSelected_(std::move(onSelected)) {
        setWidth(kWidth);
        setAlignSelf(brls::AlignSelf::STRETCH);
        setBackgroundColor(theme::sidebar());
        setPadding(26, 12, 20, 12);

        auto* head = new brls::Label();
        head->setText(tr("pipensx/nav/settings"));
        head->setSingleLine(true);
        head->setFontSize(theme::kFontCaption);
        head->setTextColor(theme::textTertiary());
        head->setMarginBottom(10);
        head->setMarginLeft(12);
        addView(head);

        for (size_t i = 0; i < kSettingsSectionCount; ++i) {
            const auto section = static_cast<SettingsSection>(i);
            auto* item = new SettingsNavItem(
                section, tr(settingsSectionLabelKey(section)),
                [this](SettingsSection picked) {
                    if (onSelected_)
                        onSelected_(picked);
                });
            item->setId(std::string("settings-nav-") +
                        settingsSectionTag(section));
            items_[i] = item;
            addView(item);
        }
    }

    SettingsNavItem* item(SettingsSection section) {
        return items_[static_cast<size_t>(section)];
    }

    void setActive(SettingsSection section) {
        for (size_t i = 0; i < kSettingsSectionCount; ++i)
            items_[i]->setActive(static_cast<SettingsSection>(i) == section);
    }

    static constexpr float kWidth = 296.0f;

private:
    std::function<void(SettingsSection)> onSelected_;
    SettingsNavItem* items_[kSettingsSectionCount] = {};
};

// ---------------------------------------------------------------------------
// Panels
// ---------------------------------------------------------------------------

// Common pane scaffold: padded content inside a scrolling frame that fills
// the right-hand column. Panels stay constructed (and hidden) so switching
// sections is instant and every cell keeps its state.
class SettingsPanel : public brls::Box {
public:
    SettingsPanel() : brls::Box(brls::Axis::COLUMN) {
        setGrow(1);
        content_ = new theme::SettingsContent();
        content_->setPadding(16, 34, 40, 34);
        scroll_ = new brls::ScrollingFrame();
        scroll_->setGrow(1);
        scroll_->setContentView(content_);
        addView(scroll_);
    }

    // The panel became the visible one.
    virtual void onShown() {}

    // Re-sync cells from persisted settings (after a factory reset, a
    // first-run chooser round-trip, or the tab coming back on screen).
    virtual void applyValues() {}

protected:
    brls::Box* content_ = nullptr;
    brls::ScrollingFrame* scroll_ = nullptr;
};

// --- General: language + launch behaviour --------------------------------

class GeneralPanel : public SettingsPanel {
public:
    explicit GeneralPanel(AppSettings* settings,
                          std::function<void(bool)> onShowHomeTab = {})
        : settings_(settings), onShowHomeTab_(std::move(onShowHomeTab)) {
        addSection(content_, tr("pipensx/settings/language"));
        language_ = new brls::SelectorCell();
        language_->init(tr("pipensx/settings/language"),
            {tr("pipensx/settings/language_auto"),
             tr("pipensx/settings/language_en"),
             tr("pipensx/settings/language_ru"),
             tr("pipensx/settings/language_pt_br"),
             tr("pipensx/settings/language_fr"),
             tr("pipensx/settings/language_es"),
             tr("pipensx/settings/language_zh"),
             tr("pipensx/settings/language_it"),
             tr("pipensx/settings/language_ko")},
            languageIndex(settings_->get().language),
            [this](int selected) {
                AppSettingsData values = settings_->get();
                const std::string previous = values.language;
                values.language = kLanguageValues[selected];
                if (!persistSettings(settings_, values, "language")) {
                    language_->setSelection(languageIndex(previous), true);
                    return;
                }
                // Borealis loads translations once, inside Application::init().
                brls::Application::notify(
                    tr("pipensx/settings/language_restart"));
            });
        content_->addView(language_);

        theme_ = new brls::SelectorCell();
        theme_->init(tr("pipensx/settings/theme"),
            {tr("pipensx/settings/theme_system"),
             tr("pipensx/settings/theme_dark"),
             tr("pipensx/settings/theme_light"),
             tr("pipensx/settings/theme_liquid_glass") + " / " + tr("pipensx/settings/theme_dark"),
             tr("pipensx/settings/theme_terminal") + " / " + tr("pipensx/settings/theme_dark"),
             tr("pipensx/settings/theme_material_you") + " / " + tr("pipensx/settings/theme_light"),
             tr("pipensx/settings/theme_terminal") + " / " + tr("pipensx/settings/theme_light"),
             tr("pipensx/settings/theme_material_you") + " / " + tr("pipensx/settings/theme_dark"),
             tr("pipensx/settings/theme_liquid_glass") + " / " + tr("pipensx/settings/theme_light")},
            static_cast<int>(settings_->get().theme),
            [this](int selected) {
                AppSettingsData values = settings_->get();
                const AppTheme previous = values.theme;
                values.theme = static_cast<AppTheme>(selected);
                if (!persistSettings(settings_, values, "theme")) {
                    theme_->setSelection(static_cast<int>(previous), true);
                    return;
                }
                accent_->setVisibility(isTerminalTheme(values.theme) || isMaterialTheme(values.theme)
                    ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
                brls::Application::notify(tr("pipensx/settings/theme_restart"));
            });
        content_->addView(theme_);
        accent_ = new brls::SelectorCell();
        accent_->init(tr("pipensx/settings/theme_accent"),
            {tr("pipensx/settings/accent_default"), tr("pipensx/settings/accent_green"),
             tr("pipensx/settings/accent_blue"), tr("pipensx/settings/accent_purple"),
             tr("pipensx/settings/accent_amber"), tr("pipensx/settings/accent_rose")},
            accentIndex(settings_->get().themeAccent), [this](int selected) {
                auto values = settings_->get();
                const auto previous = values.themeAccent;
                values.themeAccent = kAccentValues[selected];
                if (!persistSettings(settings_, values, "theme_accent")) {
                    accent_->setSelection(accentIndex(previous), true);
                    return;
                }
                brls::Application::notify(tr("pipensx/settings/theme_restart"));
            });
        accent_->setVisibility(isTerminalTheme(settings_->get().theme) || isMaterialTheme(settings_->get().theme)
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        content_->addView(accent_);
        addNote(content_, tr("pipensx/settings/theme_restart"));

        showHomeTab_ = new brls::BooleanCell();
        showHomeTab_->init(tr("pipensx/settings/show_home"),
            settings_->get().showHomeTab,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.showHomeTab;
                values.showHomeTab = enabled;
                if (!persistSettings(settings_, values, "show_home_tab")) {
                    showHomeTab_->setOn(previous, false);
                    return;
                }
                if (onShowHomeTab_)
                    onShowHomeTab_(enabled);
            });
        content_->addView(showHomeTab_);
        addNote(content_, tr("pipensx/settings/show_home_note"));

        addSection(content_, tr("pipensx/settings/section_launch"));
        checkForUpdates_ = new brls::BooleanCell();
        checkForUpdates_->init(tr("pipensx/settings/check_updates"),
            settings_->get().checkForUpdatesOnLaunch,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.checkForUpdatesOnLaunch;
                values.checkForUpdatesOnLaunch = enabled;
                if (!persistSettings(settings_, values, "update_check"))
                    checkForUpdates_->setOn(previous, false);
            });
        content_->addView(checkForUpdates_);

        addSection(content_, tr("pipensx/settings/section_exit"));
        confirmExit_ = new brls::BooleanCell();
        confirmExit_->init(tr("pipensx/settings/confirm_exit"),
            settings_->get().confirmExit,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previousConfirm = values.confirmExit;
                values.confirmExit = enabled;
                if (!enabled)
                    values.warnOnActiveDownload = false;
                if (!persistSettings(settings_, values, "confirm_exit")) {
                    confirmExit_->setOn(previousConfirm, false);
                    return;
                }
                if (!enabled) {
                    warnActiveDownload_->setOn(false, false);
                }
                warnActiveDownload_->setEnabled(enabled);
            });
        content_->addView(confirmExit_);

        warnActiveDownload_ = new brls::BooleanCell();
        warnActiveDownload_->init(tr("pipensx/settings/warn_active_download"),
            settings_->get().warnOnActiveDownload,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.warnOnActiveDownload;
                values.warnOnActiveDownload = enabled;
                if (!persistSettings(settings_, values, "warn_active_download"))
                    warnActiveDownload_->setOn(previous, false);
            });
        warnActiveDownload_->setEnabled(settings_->get().confirmExit);
        content_->addView(warnActiveDownload_);
    }

    void applyValues() override {
        const AppSettingsData& values = settings_->get();
        language_->setSelection(languageIndex(values.language), true);
        theme_->setSelection(static_cast<int>(values.theme), true);
        accent_->setSelection(accentIndex(values.themeAccent), true);
        accent_->setVisibility(isTerminalTheme(values.theme) || isMaterialTheme(values.theme)
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        showHomeTab_->setOn(values.showHomeTab, false);
        checkForUpdates_->setOn(values.checkForUpdatesOnLaunch, false);
        confirmExit_->setOn(values.confirmExit, false);
        warnActiveDownload_->setOn(values.warnOnActiveDownload, false);
        warnActiveDownload_->setEnabled(values.confirmExit);
    }

private:
    inline static constexpr const char* kAccentValues[] = {"default", "green", "blue", "purple", "amber", "rose"};
    static int accentIndex(const std::string& value) {
        for (size_t i = 0; i < std::size(kAccentValues); ++i)
            if (value == kAccentValues[i]) return static_cast<int>(i);
        return 0;
    }
    // Settings-selector row for a stored language value; falls back to the
    // "auto" row so a value from a newer build cannot leave the cell blank.
    static int languageIndex(const std::string& value) {
        for (size_t i = 0; i < std::size(kLanguageValues); ++i) {
            if (value == kLanguageValues[i])
                return static_cast<int>(i);
        }
        return 0;
    }

    AppSettings* settings_;
    std::function<void(bool)> onShowHomeTab_;
    brls::SelectorCell* language_ = nullptr;
    brls::SelectorCell* theme_ = nullptr;
    brls::SelectorCell* accent_ = nullptr;
    brls::BooleanCell* showHomeTab_ = nullptr;
    brls::BooleanCell* checkForUpdates_ = nullptr;
    brls::BooleanCell* confirmExit_ = nullptr;
    brls::BooleanCell* warnActiveDownload_ = nullptr;
};

// --- Downloads: queue behaviour + install target -------------------------

class DownloadsPanel : public SettingsPanel {
public:
    DownloadsPanel(AppSettings* settings, DownloadManager* manager)
        : settings_(settings), manager_(manager) {
        addSection(content_, tr("pipensx/settings/section_download"));
        streamSelection_ = new brls::SelectorCell();
        streamSelection_->init(tr("pipensx/settings/stream_selection"),
            {tr("pipensx/settings/stream_all"),
             tr("pipensx/settings/stream_packages")},
            settings_->get().streamSelection == StreamSelection::PackagesOnly
                ? 1 : 0,
            [this](int selected) {
                AppSettingsData values = settings_->get();
                StreamSelection previous = values.streamSelection;
                values.streamSelection = selected == 1
                    ? StreamSelection::PackagesOnly
                    : StreamSelection::AllFiles;
                if (!persistSettings(settings_, values, "stream_selection")) {
                    streamSelection_->setSelection(
                        previous == StreamSelection::PackagesOnly ? 1 : 0,
                        true);
                    return;
                }
            });
        content_->addView(streamSelection_);

        maxActiveDownloads_ = new brls::SelectorCell();
        maxActiveDownloads_->init(tr("pipensx/settings/max_active_downloads"),
            {"1", "2", "3", "4"},
            static_cast<int>(settings_->get().maxActiveDownloads) - 1,
            [this](int selected) {
                AppSettingsData values = settings_->get();
                uint32_t previous = values.maxActiveDownloads;
                values.maxActiveDownloads =
                    pipensx::clampMaxActiveDownloads(
                        static_cast<uint64_t>(selected) + 1);
                if (!persistSettings(settings_, values,
                                     "max_active_downloads")) {
                    maxActiveDownloads_->setSelection(
                        static_cast<int>(previous) - 1, true);
                    return;
                }
                if (manager_)
                    manager_->setMaxActiveDownloads(
                        values.maxActiveDownloads);
            });
        content_->addView(maxActiveDownloads_);

        showCompleted_ = new brls::BooleanCell();
        showCompleted_->init(tr("pipensx/settings/show_completed"),
            settings_->get().showCompletedDownloads,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.showCompletedDownloads;
                values.showCompletedDownloads = enabled;
                if (!persistSettings(settings_, values, "show_completed"))
                    showCompleted_->setOn(previous, false);
            });
        content_->addView(showCompleted_);

        liveSeeding_ = new brls::BooleanCell();
        liveSeeding_->init(tr("pipensx/seeding/setting"),
            settings_->get().liveSeedingEnabled, [this](bool enabled) {
                auto values = settings_->get();
                const bool previous = values.liveSeedingEnabled;
                values.liveSeedingEnabled = enabled;
                if (!persistSettings(settings_, values, "live_seeding")) {
                    liveSeeding_->setOn(previous, false);
                    liveSeeding_->setDetailTextColor(theme::textSecondary());
                    return;
                }
                liveSeeding_->setOn(enabled, false);
                liveSeeding_->setDetailTextColor(theme::textSecondary());
                if (manager_) manager_->setLiveSeedingEnabled(enabled);
            });
        liveSeeding_->setDetailTextColor(theme::textSecondary());
        content_->addView(liveSeeding_);

        mseEncryption_ = new brls::SelectorCell();
        mseEncryption_->init(
            tr("pipensx/settings/mse_encryption"),
            {tr("pipensx/settings/mse_encryption_prefer"),
             tr("pipensx/settings/mse_encryption_disabled")},
            settings_->get().preferMse ? 0 : 1,
            [this](int selected) {
                AppSettingsData values = settings_->get();
                const bool previous = values.preferMse;
                values.preferMse = (selected == 0);
                if (!persistSettings(settings_, values, "prefer_mse")) {
                    mseEncryption_->setSelection(previous ? 0 : 1, true);
                    return;
                }
                if (manager_) manager_->setPreferMse(values.preferMse);
            });
        content_->addView(mseEncryption_);
        mseEncryptionNote_ = addNote(content_, tr("pipensx/settings/mse_encryption_note"));

        auto slowSkipIndex = [](uint32_t hours) -> int {
            for (size_t i = 0; i < sizeof(kSlowSkipHours) / sizeof(kSlowSkipHours[0]); ++i)
                if (kSlowSkipHours[i] == hours) return static_cast<int>(i);
            return 0;
        };
        slowSkipHours_ = new brls::SelectorCell();
        slowSkipHours_->init(
            tr("pipensx/settings/slow_skip_hours"),
            {tr("pipensx/settings/slow_skip_off"),
             tr("pipensx/settings/slow_skip_1h"),
             tr("pipensx/settings/slow_skip_2h"),
             tr("pipensx/settings/slow_skip_6h"),
             tr("pipensx/settings/slow_skip_12h"),
             tr("pipensx/settings/slow_skip_24h")},
            slowSkipIndex(settings_->get().slowSkipHours),
            [this, slowSkipIndex](int selected) {
                AppSettingsData values = settings_->get();
                const uint32_t previous = values.slowSkipHours;
                const size_t count =
                    sizeof(kSlowSkipHours) / sizeof(kSlowSkipHours[0]);
                const size_t idx = selected >= 0 && static_cast<size_t>(selected) < count
                                       ? static_cast<size_t>(selected)
                                       : 0;
                values.slowSkipHours = kSlowSkipHours[idx];
                if (!persistSettings(settings_, values, "slow_skip_hours")) {
                    slowSkipHours_->setSelection(slowSkipIndex(previous), true);
                    return;
                }
                if (manager_) manager_->setSlowSkipHours(values.slowSkipHours);
            });
        content_->addView(slowSkipHours_);
        addNote(content_, tr("pipensx/settings/slow_skip_hours_note"));

        addSection(content_, tr("pipensx/settings/section_install"));
        installLocation_ = new brls::SelectorCell();
        installLocation_->init(tr("pipensx/settings/install_location"),
            {tr("pipensx/settings/install_sd"),
             tr("pipensx/settings/install_nand")},
            settings_->get().installLocation == InstallLocation::SystemMemory
                ? 1 : 0,
            [this](int selected) {
                AppSettingsData values = settings_->get();
                InstallLocation previous = values.installLocation;
                values.installLocation = selected == 1
                    ? InstallLocation::SystemMemory
                    : InstallLocation::SdCard;
                if (!persistSettings(settings_, values, "install_location")) {
                    installLocation_->setSelection(
                        previous == InstallLocation::SystemMemory ? 1 : 0,
                        true);
                    return;
                }
                if (manager_)
                    manager_->setInstallTarget(
                        installTargetFor(values.installLocation));
            });
        content_->addView(installLocation_);

        ncaVerification_ = new brls::SelectorCell();
        auto ncaModeIndex = [](NcaVerificationMode mode) -> int {
            switch (mode) {
                case NcaVerificationMode::Off: return 0;
                case NcaVerificationMode::Warn: return 1;
                case NcaVerificationMode::Block: return 2;
            }
            return 1;
        };
        ncaVerification_->init(
            tr("pipensx/settings/nca_verification"),
            {tr("pipensx/settings/nca_verification_off"),
             tr("pipensx/settings/nca_verification_warn"),
             tr("pipensx/settings/nca_verification_block")},
            ncaModeIndex(settings_->get().ncaVerification),
            [this, ncaModeIndex](int selected) {
                AppSettingsData values = settings_->get();
                NcaVerificationMode previous = values.ncaVerification;
                if (selected == 0)
                    values.ncaVerification = NcaVerificationMode::Off;
                else if (selected == 2)
                    values.ncaVerification = NcaVerificationMode::Block;
                else
                    values.ncaVerification = NcaVerificationMode::Warn;
                if (!persistSettings(settings_, values, "nca_verification")) {
                    ncaVerification_->setSelection(ncaModeIndex(previous), true);
                    return;
                }
                if (manager_) {
                    manager_->setNcaVerifyMode(
                        ncaVerifyModeFor(values.ncaVerification));
                }
            });
        content_->addView(ncaVerification_);
        addNote(content_, tr("pipensx/settings/nca_verification_note"));

        addSection(content_, tr("pipensx/settings/section_display"));
        sleepAfterDownloads_ = new brls::BooleanCell();
        sleepAfterDownloads_->init(tr("pipensx/settings/sleep_after_downloads"),
            settings_->get().sleepAfterDownloads,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                const bool previous = values.sleepAfterDownloads;
                values.sleepAfterDownloads = enabled;
                if (!persistSettings(settings_, values, "sleep_after_downloads"))
                    sleepAfterDownloads_->setOn(previous, false);
            });
        content_->addView(sleepAfterDownloads_);
        addNote(content_, tr("pipensx/settings/sleep_after_downloads_note"));

        auto batteryPauseIndex = [](uint32_t pct) -> int {
            for (size_t i = 0; i < sizeof(kBatteryPausePercents) / sizeof(kBatteryPausePercents[0]); ++i)
                if (kBatteryPausePercents[i] == pct) return static_cast<int>(i);
            return 0;
        };
        lowBatteryPause_ = new brls::SelectorCell();
        lowBatteryPause_->init(
            tr("pipensx/settings/low_battery_pause"),
            {tr("pipensx/settings/low_battery_pause_off"),
             "10%", "15%", "20%"},
            batteryPauseIndex(settings_->get().lowBatteryPausePercent),
            [this, batteryPauseIndex](int selected) {
                AppSettingsData values = settings_->get();
                const uint32_t previous = values.lowBatteryPausePercent;
                const size_t count =
                    sizeof(kBatteryPausePercents) / sizeof(kBatteryPausePercents[0]);
                const size_t idx = selected >= 0 && static_cast<size_t>(selected) < count
                                       ? static_cast<size_t>(selected)
                                       : 0;
                values.lowBatteryPausePercent = kBatteryPausePercents[idx];
                if (!persistSettings(settings_, values, "low_battery_pause_percent")) {
                    lowBatteryPause_->setSelection(batteryPauseIndex(previous), true);
                }
            });
        content_->addView(lowBatteryPause_);
        addNote(content_, tr("pipensx/settings/low_battery_pause_note"));

        completionSound_ = new brls::BooleanCell();
        completionSound_->init(
            tr("pipensx/settings/completion_sound"),
            settings_->get().completionSoundEnabled,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                const bool previous = values.completionSoundEnabled;
                values.completionSoundEnabled = enabled;
                if (!persistSettings(settings_, values, "completion_sound_enabled"))
                    completionSound_->setOn(previous, false);
            });
        content_->addView(completionSound_);
        addNote(content_, tr("pipensx/settings/completion_sound_note"));
        screenSaver_ = new brls::BooleanCell();
        screenSaver_->init(tr("pipensx/settings/screen_saver"),
            settings_->get().screenSaverEnabled,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.screenSaverEnabled;
                values.screenSaverEnabled = enabled;
                if (!persistSettings(settings_, values, "screen_saver"))
                    screenSaver_->setOn(previous, false);
            });
        content_->addView(screenSaver_);
        addNote(content_, tr("pipensx/settings/screen_saver_note"));
        syncTorrentVisibility();
    }

    void onShown() override {
        syncTorrentVisibility();
    }

    void applyValues() override {
        const AppSettingsData& values = settings_->get();
        streamSelection_->setSelection(
            values.streamSelection == StreamSelection::PackagesOnly ? 1 : 0,
            true);
        maxActiveDownloads_->setSelection(
            static_cast<int>(values.maxActiveDownloads) - 1, true);
        showCompleted_->setOn(values.showCompletedDownloads, false);
        liveSeeding_->setOn(values.liveSeedingEnabled, false);
        liveSeeding_->setDetailTextColor(theme::textSecondary());
        if (mseEncryption_) {
            mseEncryption_->setSelection(values.preferMse ? 0 : 1, true);
        }
        if (slowSkipHours_) {
            int idx = 0;
            for (size_t i = 0; i < sizeof(kSlowSkipHours) / sizeof(kSlowSkipHours[0]); ++i) {
                if (kSlowSkipHours[i] == values.slowSkipHours) {
                    idx = static_cast<int>(i);
                    break;
                }
            }
            slowSkipHours_->setSelection(idx, true);
        }
        screenSaver_->setOn(values.screenSaverEnabled, false);
        sleepAfterDownloads_->setOn(values.sleepAfterDownloads, false);
        if (completionSound_)
            completionSound_->setOn(values.completionSoundEnabled, false);
        if (lowBatteryPause_) {
            int idx = 0;
            for (size_t i = 0; i < sizeof(kBatteryPausePercents) / sizeof(kBatteryPausePercents[0]); ++i) {
                if (kBatteryPausePercents[i] == values.lowBatteryPausePercent) {
                    idx = static_cast<int>(i);
                    break;
                }
            }
            lowBatteryPause_->setSelection(idx, true);
        }
        installLocation_->setSelection(
            values.installLocation == InstallLocation::SystemMemory ? 1 : 0,
            true);
        if (ncaVerification_) {
            const int idx = values.ncaVerification == NcaVerificationMode::Off
                                ? 0
                                : (values.ncaVerification == NcaVerificationMode::Block ? 2 : 1);
            ncaVerification_->setSelection(idx, true);
        }
        if (manager_) {
            manager_->setPreferMse(values.preferMse);
            manager_->setSlowSkipHours(values.slowSkipHours);
            manager_->setInstallTarget(
                installTargetFor(values.installLocation));
            manager_->setNcaVerifyMode(
                ncaVerifyModeFor(values.ncaVerification));
        }
        syncTorrentVisibility();
    }

private:
    void syncTorrentVisibility() {
        const bool showP2p = settings_ && settings_->get().torrentingEnabled;
        const brls::Visibility vis =
            showP2p ? brls::Visibility::VISIBLE : brls::Visibility::GONE;
        brls::View* focused = brls::Application::getCurrentFocus();
        if (!showP2p && showCompleted_ &&
            ((liveSeeding_ && viewContains(liveSeeding_, focused)) ||
             (mseEncryption_ && viewContains(mseEncryption_, focused)))) {
            brls::Application::giveFocus(showCompleted_);
        }
        if (liveSeeding_)
            liveSeeding_->setVisibility(vis);
        if (mseEncryption_)
            mseEncryption_->setVisibility(vis);
        if (mseEncryptionNote_)
            mseEncryptionNote_->setVisibility(vis);
    }

    AppSettings* settings_;
    DownloadManager* manager_;
    brls::SelectorCell* streamSelection_ = nullptr;
    brls::SelectorCell* maxActiveDownloads_ = nullptr;
    brls::BooleanCell* showCompleted_ = nullptr;
    brls::BooleanCell* liveSeeding_ = nullptr;
    brls::SelectorCell* mseEncryption_ = nullptr;
    brls::Label* mseEncryptionNote_ = nullptr;
    brls::SelectorCell* slowSkipHours_ = nullptr;
    brls::BooleanCell* screenSaver_ = nullptr;
    brls::BooleanCell* sleepAfterDownloads_ = nullptr;
    brls::BooleanCell* completionSound_ = nullptr;
    brls::SelectorCell* lowBatteryPause_ = nullptr;
    brls::SelectorCell* installLocation_ = nullptr;
    brls::SelectorCell* ncaVerification_ = nullptr;
};

// --- Source: the fetch method + current-source status --------------------

class SourcePanel : public SettingsPanel {
public:
    SourcePanel(AppSettings* settings, DownloadManager* manager,
                std::function<void()> onChangeSource,
                UltraNxIndexService* ultraNxIndex = nullptr,
                std::function<void()> onOpenNativeWizard = {})
        : settings_(settings), manager_(manager),
          onChangeSource_(std::move(onChangeSource)),
          onOpenNativeWizard_(std::move(onOpenNativeWizard)),
          ultraNxIndex_(ultraNxIndex),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        addSection(content_, tr("pipensx/settings/section_debrid"));
        // The source picker lives in the first-run chooser; Settings only
        // links to it so the two never drift apart (or duplicate each other).
        downloadSource_ = actionCell(tr("pipensx/settings/source_title"), "",
            [this] {
                if (onChangeSource_)
                    onChangeSource_();
            });
        // Same id as the old debrid-link cell for stable test ids.
        downloadSource_->setId("settings-debrid-link");
        content_->addView(downloadSource_);
        addNote(content_, tr("pipensx/settings/source_hint"));

        auto makeEshopChip = []() {
            auto* chip = new brls::Box(brls::Axis::ROW);
            chip->setFocusable(false);
            chip->setShrink(0.0f);
            chip->setAlignSelf(brls::AlignSelf::CENTER);
            chip->setAlignItems(brls::AlignItems::CENTER);
            chip->setPadding(2, 8, 2, 8);
            chip->setMarginLeft(8);
            chip->setCornerRadius(6.0f);
            chip->setBackgroundColor(theme::sidebarActive());
            chip->setBorderColor(nvgTransRGBA(theme::accent(), 90));
            chip->setBorderThickness(1.0f);
            auto* lbl = new brls::Label();
            lbl->setText(tr("pipensx/native_install/badge_home_bg"));
            lbl->setFontSize(12.0f);
            lbl->setLineHeight(1.0f);
            lbl->setSingleLine(true);
            lbl->setTextColor(theme::accent());
            chip->addView(lbl);
            return chip;
        };

        torrserverUrl_ = actionCell(tr("pipensx/settings/torrserver_url"), "",
            [this] { editTorrserverUrl(); });
        torrserverUrl_->setId("settings-torrserver-url");
        if (torrserverUrl_->title) {
            torrserverUrl_->title->setGrow(0.0f);
            torrserverUrl_->title->setMarginRight(0.0f);
            torrserverUrl_->addView(makeEshopChip(), 1);
            auto* flexSpacer = new brls::Box();
            flexSpacer->setGrow(1.0f);
            flexSpacer->setFocusable(false);
            torrserverUrl_->addView(flexSpacer, 2);
        }
        content_->addView(torrserverUrl_);
        torrserverUrlHint_ =
            addNote(content_, tr("pipensx/settings/torrserver_url_hint"));

        keepUncached_ = new brls::BooleanCell();
        keepUncached_->setId("settings-keep-uncached-debrid");
        keepUncached_->init(tr("pipensx/settings/keep_uncached_debrid"),
            settings_->get().keepUncachedDebrid, [this](bool enabled) {
                auto values = settings_->get();
                const bool previous = values.keepUncachedDebrid;
                values.keepUncachedDebrid = enabled;
                if (!persistSettings(settings_, values, "keep_uncached_debrid")) {
                    keepUncached_->setOn(previous, false);
                    return;
                }
                if (manager_)
                    manager_->setKeepUncachedDebrid(enabled);
            });
        content_->addView(keepUncached_);
        keepUncachedHint_ =
            addNote(content_, tr("pipensx/settings/keep_uncached_debrid_hint"));

        addSection(content_, tr("pipensx/settings/source_current"));
        statusValue_ = addStatusRow(content_,
                                    tr("pipensx/settings/source_status"));
        providerValue_ = addStatusRow(content_,
                                      tr("pipensx/settings/source_provider"));
        torrentingValue_ =
            addStatusRow(content_,
                         tr("pipensx/settings/source_torrenting"));

        {
            auto* spacer = new brls::Box();
            spacer->setHeight(12);
            spacer->setFocusable(false);
            content_->addView(spacer);
        }
        addSection(content_, tr("pipensx/native_install/section_title"));
        if (onOpenNativeWizard_) {
            auto* wizardCell = actionCell(
                tr("pipensx/native_install/wizard_cell"),
                tr("pipensx/native_install/wizard_detail"),
                [this] {
                    if (onOpenNativeWizard_)
                        onOpenNativeWizard_();
                });
            wizardCell->setId("settings-native-wizard");
            content_->addView(wizardCell);
        }
        nativeBgToggle_ = new brls::BooleanCell();
        nativeBgToggle_->setId("settings-native-bg-install");
        nativeBgToggle_->init(
            tr("pipensx/native_install/enable_toggle"),
            settings_->get().nativeBackgroundInstall,
            [this](bool enabled) {
                auto values = settings_->get();
                const bool previous = values.nativeBackgroundInstall;
                if (enabled && !nativeHosAvailable(true)) {
                    nativeBgToggle_->setOn(previous, false);
                    return;
                }
                values.nativeBackgroundInstall = enabled;
                if (!persistSettings(settings_, values,
                                     "native_background_install")) {
                    nativeBgToggle_->setOn(previous, false);
                    return;
                }
                const bool hasUltraNx =
                    values.ultraNxEnabled &&
                    (!values.ultraNxAccessToken.empty() ||
                     (!values.ultraNxUsername.empty() &&
                      !values.ultraNxPassword.empty()));
                if (enabled && values.torrserverUrl.empty() && !hasUltraNx) {
                    brls::Application::notify(
                        tr("pipensx/native_install/need_compatible_source"));
                }
                if (enabled) {
                    ensureNativeAtmosphereConfigsAsync();
                }
                refreshDetail();
            });
        content_->addView(nativeBgToggle_);

        nativeSysInstallCell_ = actionCell(
            tr("pipensx/native_install/install_cell"),
            tr("pipensx/settings/checking"),
            [this] { onInstallNativeSysmodule(); });
        nativeSysInstallCell_->setId("settings-native-sys-install");
        content_->addView(nativeSysInstallCell_);

        nativeSysUninstallCell_ = actionCell(
            tr("pipensx/native_install/uninstall_cell"),
            tr("pipensx/native_install/uninstall_detail"),
            [this] { onUninstallNativeSysmodule(); });
        nativeSysUninstallCell_->setId("settings-native-sys-uninstall");
        nativeSysUninstallCell_->setVisibility(brls::Visibility::GONE);
        content_->addView(nativeSysUninstallCell_);

        nativeSysStatusValue_ =
            addStatusRow(content_, tr("pipensx/native_install/status_row"));
        nativeSysStatusValue_->setText(tr("pipensx/settings/checking"));

        nativeSleepDownloadsCell_ = actionCell(
            tr("pipensx/native_install/sleep_cell"),
            tr("pipensx/settings/checking"),
            [this] { onEnableSleepDownloads(); });
        nativeSleepDownloadsCell_->setId("settings-native-sleep-downloads");
        content_->addView(nativeSleepDownloadsCell_);

        nativeRestoreBackupCell_ = actionCell(
            tr("pipensx/native_install/restore_backup_cell"),
            tr("pipensx/native_install/restore_backup_detail"),
            [this] { onRestoreSystemSettingsBackup(); });
        nativeRestoreBackupCell_->setId("settings-native-restore-backup");
        nativeRestoreBackupCell_->setVisibility(brls::Visibility::GONE);
        content_->addView(nativeRestoreBackupCell_);

        eshopOverrideCell_ = actionCell(
            tr("pipensx/eshop/override_cell"),
            tr("pipensx/settings/checking"),
            [this] { onInstallEshopOverride(); });
        eshopOverrideCell_->setId("settings-eshop-override");
        content_->addView(eshopOverrideCell_);

        eshopRemoveCell_ = actionCell(
            tr("pipensx/eshop/remove_cell"),
            tr("pipensx/eshop/remove_detail"),
            [this] { onRemoveEshopOverride(); });
        eshopRemoveCell_->setId("settings-eshop-remove");
        eshopRemoveCell_->setVisibility(brls::Visibility::GONE);
        content_->addView(eshopRemoveCell_);

        addNote(content_, tr("pipensx/native_install/section_hint"));

        if (ultraNxIndex_) {
            auto* spacer = new brls::Box();
            spacer->setHeight(12);
            spacer->setFocusable(false);
            content_->addView(spacer);
            auto* unxHeader = new brls::Box(brls::Axis::ROW);
            unxHeader->setFocusable(false);
            unxHeader->setAlignItems(brls::AlignItems::CENTER);
            unxHeader->setMarginTop(14);
            unxHeader->setMarginBottom(8);
            auto* unxTitle = new brls::Label();
            unxTitle->setText(tr("pipensx/ultranx/section_title"));
            unxTitle->setFontSize(25);
            unxHeader->addView(unxTitle);
            unxHeader->addView(makeEshopChip());
            content_->addView(unxHeader);
            ultraNxToggle_ = new brls::BooleanCell();
            ultraNxToggle_->setId("settings-ultranx-enabled");
            ultraNxToggle_->init(
                tr("pipensx/ultranx/enable_toggle"),
                settings_->get().ultraNxEnabled,
                [this](bool enabled) {
                    auto values = settings_->get();
                    const bool previous = values.ultraNxEnabled;
                    values.ultraNxEnabled = enabled;
                    if (!persistSettings(settings_, values, "ultranx_enabled")) {
                        ultraNxToggle_->setOn(previous, false);
                        return;
                    }
                    if (!enabled) {
                        ultraNxIndex_->clear();
                    } else if (values.ultraNxAccessToken.empty()) {
                        brls::Application::pushActivity(
                            new UltraNxAccountActivity(
                                settings_, manager_, ultraNxIndex_,
                                [this, alive = alive_] {
                                    if (alive->load())
                                        applyValues();
                                }));
                    } else if (ultraNxIndex_->count() == 0) {
                        if (!ultraNxRefreshing_) {
                            ultraNxRefreshing_ = true;
                            if (ultraNxIndexCell_)
                                ultraNxIndexCell_->setDetailText(
                                    tr("pipensx/ultranx/index_refreshing"));
                            loadOrRefreshUltraNxIndexAsync(
                                settings_, ultraNxIndex_, /*refreshOnMiss=*/true,
                                alive_,
                                [this](bool, const std::string&) {
                                    ultraNxRefreshing_ = false;
                                    refreshDetail();
                                });
                        }
                    }
                    refreshDetail();
                });
            content_->addView(ultraNxToggle_);

            ultraNxAccount_ = actionCell(
                tr("pipensx/ultranx/account_cell"), "", [this] {
                    brls::Application::pushActivity(new UltraNxAccountActivity(
                        settings_, manager_, ultraNxIndex_,
                        [this, alive = alive_] {
                            if (alive->load())
                                applyValues();
                        }));
                });
            ultraNxAccount_->setId("settings-ultranx-account");
            content_->addView(ultraNxAccount_);

            ultraNxIndexCell_ = actionCell(
                tr("pipensx/ultranx/index_cell"), "", [this] {
                    if (ultraNxRefreshing_)
                        return;
                    ultraNxRefreshing_ = true;
                    ultraNxIndexCell_->setDetailText(
                        tr("pipensx/ultranx/index_refreshing"));
                    refreshUltraNxIndexAsync(
                        settings_, ultraNxIndex_, alive_,
                        [this](bool ok, const std::string& err) {
                            ultraNxRefreshing_ = false;
                            if (ok) {
                                brls::Application::notify(
                                    tr("pipensx/ultranx/index_updated"));
                            } else if (!err.empty()) {
                                brls::Application::notify(err);
                            }
                            refreshDetail();
                        });
                });
            ultraNxIndexCell_->setId("settings-ultranx-index");
            content_->addView(ultraNxIndexCell_);

            ultraNxPref_ = new brls::SelectorCell();
            ultraNxPref_->setId("settings-ultranx-pref");
            ultraNxPref_->init(
                tr("pipensx/ultranx/pref_title"),
                {tr("pipensx/ultranx/pref_ask"),
                 tr("pipensx/ultranx/pref_ultranx"),
                 tr("pipensx/ultranx/pref_torrent")},
                static_cast<int>(settings_->get().ultraNxPreference),
                [](int) {},
                [this](int selected) {
                    if (selected < 0 || selected > 2)
                        return;
                    auto values = settings_->get();
                    const auto previous = values.ultraNxPreference;
                    values.ultraNxPreference =
                        static_cast<UltraNxSourcePreference>(selected);
                    if (!persistSettings(settings_, values,
                                         "ultranx_preference")) {
                        ultraNxPref_->setSelection(static_cast<int>(previous),
                                                   true);
                    }
                });
            content_->addView(ultraNxPref_);
            addNote(content_, tr("pipensx/ultranx/source_hint"));
            auto* bottomPad = new brls::Box();
            bottomPad->setHeight(32);
            bottomPad->setFocusable(false);
            content_->addView(bottomPad);
        }
        refreshDetail();
    }

    ~SourcePanel() override {
        if (alive_)
            alive_->store(false);
        if (torrserverValidationGen_)
            torrserverValidationGen_->fetch_add(1);
    }

    void onShown() override {
        applyValues();
        refreshNativeStatusAsync();
    }

    void applyValues() override {
        if (keepUncached_ && settings_)
            keepUncached_->setOn(settings_->get().keepUncachedDebrid, false);
        if (nativeBgToggle_ && settings_)
            nativeBgToggle_->setOn(settings_->get().nativeBackgroundInstall,
                                   false);
        if (ultraNxToggle_ && settings_)
            ultraNxToggle_->setOn(settings_->get().ultraNxEnabled, false);
        if (ultraNxPref_ && settings_)
            ultraNxPref_->setSelection(
                static_cast<int>(settings_->get().ultraNxPreference), true);
        refreshDetail();
    }

    void refreshDetail() {
        const AppSettingsData& values = settings_->get();
        if (values.torrentingEnabled) {
            downloadSource_->setDetailText(tr("pipensx/first_run/direct"));
        } else {
            const char* provider = debridProviderName(values.debridProvider);
            // Spelled out rather than picking the key with a ternary: the i18n
            // checker only sees keys that appear as a literal first argument.
            downloadSource_->setDetailText(
                activeDebridKey(values).empty()
                    ? tr("pipensx/settings/debrid_not_linked", provider)
                    : tr("pipensx/settings/debrid_linked", provider));
        }
        const bool tsActive = torrserverModeActive(settings_);
        const bool showTorrServer = tsActive ||
                                    values.nativeBackgroundInstall ||
                                    nativeInstallStatus_.exefsInstalled;
        const brls::Visibility torrserverVis =
            showTorrServer ? brls::Visibility::VISIBLE : brls::Visibility::GONE;
        if (torrserverUrl_) {
            if (!showTorrServer &&
                viewContains(torrserverUrl_,
                             brls::Application::getCurrentFocus()))
                brls::Application::giveFocus(downloadSource_);
            torrserverUrl_->setVisibility(torrserverVis);
            if (showTorrServer && !torrserverValidating_) {
                torrserverUrl_->setDetailText(
                    values.torrserverUrl.empty()
                        ? tr("pipensx/settings/torrserver_url_empty")
                        : formatUrlDetail(values.torrserverUrl));
            }
        }
        if (torrserverUrlHint_) {
            torrserverUrlHint_->setText(
                tr(tsActive ? "pipensx/settings/torrserver_url_hint"
                            : "pipensx/settings/torrserver_url_eshop_only_hint"));
            torrserverUrlHint_->setVisibility(torrserverVis);
        }
        const bool showCloudDebrid = cloudDebridModeActive(settings_);
        const brls::Visibility debridVis =
            showCloudDebrid ? brls::Visibility::VISIBLE : brls::Visibility::GONE;
        if (keepUncached_) {
            if (!showCloudDebrid &&
                viewContains(keepUncached_, brls::Application::getCurrentFocus()))
                brls::Application::giveFocus(downloadSource_);
            keepUncached_->setVisibility(debridVis);
        }
        if (keepUncachedHint_)
            keepUncachedHint_->setVisibility(debridVis);
        const bool configured = values.torrentingEnabled ||
                                !activeDebridKey(values).empty();
        statusValue_->setText(configured
            ? tr("pipensx/settings/source_connected")
            : tr("pipensx/settings/source_not_set_up"));
        statusValue_->setTextColor(configured ? theme::success()
                                              : theme::textSecondary());
        providerValue_->setText(providerText(values));
        torrentingValue_->setText(values.torrentingEnabled
            ? tr("pipensx/settings/on")
            : tr("pipensx/settings/off"));
        if (ultraNxAccount_) {
            ultraNxAccount_->setDetailText(
                !values.ultraNxAccessToken.empty() &&
                        !values.ultraNxUsername.empty()
                    ? values.ultraNxUsername
                    : tr("pipensx/ultranx/not_signed_in"));
        }
        if (ultraNxIndexCell_ && !ultraNxRefreshing_) {
            const size_t cnt = ultraNxIndex_ ? ultraNxIndex_->count() : 0;
            ultraNxIndexCell_->setDetailText(
                cnt > 0 ? tr("pipensx/ultranx/index_count", cnt)
                        : tr("pipensx/ultranx/index_empty"));
        }
        refreshNativeCells();
    }

private:
    static std::string providerText(const AppSettingsData& values) {
        if (values.torrentingEnabled)
            return tr("pipensx/first_run/direct");
        return std::string(debridProviderName(values.debridProvider)) + " · " +
               ((values.debridProvider == DebridProviderKind::TorrServer ||
                 values.debridProvider == DebridProviderKind::UltraNx)
                    ? tr("pipensx/first_run/chip_free")
                    : tr("pipensx/first_run/chip_paid"));
    }

    // Read-only label/value row for the "current source" block.
    static brls::Label* addStatusRow(brls::Box* content,
                                     const std::string& label) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setFocusable(false);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setPadding(10, 4, 10, 4);
        row->setLineBottom(1.0f);
        row->setLineColor(theme::track());

        auto* name = new brls::Label();
        name->setSingleLine(true);
        name->setGrow(1);
        name->setFontSize(18);
        name->setTextColor(theme::textSecondary());
        name->setText(label);
        row->addView(name);

        auto* value = new brls::Label();
        value->setSingleLine(true);
        value->setFontSize(18);
        value->setTextColor(theme::textPrimary());
        row->addView(value);
        content->addView(row);
        return value;
    }

    void editTorrserverUrl() {
        openDebridKeyboard(
            tr("pipensx/debrid/keyboard_prompt_url"),
            settings_->get().torrserverUrl, alive_,
            [this](std::string text) {
                const std::string key = trimDebridInput(text);
                if (key.empty()) {
                    brls::Application::notify(tr("pipensx/debrid/no_key"));
                    return;
                }
                torrserverValidating_ = true;
                if (torrserverUrl_)
                    torrserverUrl_->setDetailText(
                        tr("pipensx/debrid/validating"));
                auto alive = alive_;
                auto generation = torrserverValidationGen_;
                const uint64_t attempt = generation->fetch_add(1) + 1;
                brls::async([this, alive, generation, attempt, key] {
                    std::string error;
                    bool ok = false;
                    try {
                        ok = makeDebridProvider(DebridProviderKind::TorrServer,
                                                key)
                                 ->validate(error);
                    } catch (const std::exception& e) {
                        error = e.what();
                    } catch (...) {
                        error = "Validation failed.";
                    }
                    if (!ok)
                        error = formatDebridValidateError(error);
                    brls::sync([this, alive, generation, attempt, ok, key,
                                error = std::move(error)] {
                        if (!alive->load() || generation->load() != attempt)
                            return;
                        torrserverValidating_ = false;
                        if (!ok) {
                            brls::Application::notify(error);
                            refreshDetail();
                            return;
                        }
                        const std::string normalized =
                            TorrserverProvider::normalizeBaseUrl(key);
                        AppSettingsData values = settings_->get();
                        values.torrserverUrl = normalized;
                        if (persistSettings(settings_, values,
                                            "torrserver_url")) {
                            if (manager_)
                                manager_->setTorrserverUrl(normalized);
                            brls::async([this, alive, normalized] {
                                NativeInstallService svc;
                                if (svc.inspectInstallStatus().exefsInstalled) {
                                    std::string ignored;
                                    svc.syncConfig(normalized, ignored);
                                }
                                brls::sync([this, alive] {
                                    if (alive->load())
                                        refreshNativeStatusAsync();
                                });
                            });
                            brls::Application::notify(
                                tr("pipensx/debrid/linked_notify"));
                        }
                        refreshDetail();
                    });
                });
            });
    }

    void refreshNativeCells() {
        if (!nativeSysInstallCell_ || !nativeSysStatusValue_)
            return;
        if (eshopOverrideCell_) {
            const bool showEshopRemove =
                nativeStatusLoaded_ && !nativeBusy_ &&
                (eshopStatus_.installed || eshopStatus_.installedOnStaleTitleId);
            if (eshopRemoveCell_) {
                if (!showEshopRemove &&
                    viewContains(eshopRemoveCell_,
                                 brls::Application::getCurrentFocus()))
                    brls::Application::giveFocus(eshopOverrideCell_);
                eshopRemoveCell_->setVisibility(
                    showEshopRemove ? brls::Visibility::VISIBLE
                                    : brls::Visibility::GONE);
            }
            if (nativeBusy_) {
                eshopOverrideCell_->setDetailText(
                    tr("pipensx/native_install/working"));
            } else if (!nativeStatusLoaded_) {
                eshopOverrideCell_->setDetailText(
                    tr("pipensx/settings/checking"));
            } else if (!nativeInstallStatus_.exefsInstalled) {
                eshopOverrideCell_->setText(tr("pipensx/eshop/override_cell"));
                eshopOverrideCell_->setDetailText(
                    tr("pipensx/eshop/need_native_short"));
            } else if (!eshopStatus_.bundledAvailable) {
                eshopOverrideCell_->setText(tr("pipensx/eshop/override_cell"));
                eshopOverrideCell_->setDetailText(
                    tr("pipensx/native_install/bundle_missing"));
            } else if (eshopStatus_.updateAvailable) {
                eshopOverrideCell_->setText(tr("pipensx/eshop/update_cell"));
                eshopOverrideCell_->setDetailText(
                    tr("pipensx/native_install/update_available"));
            } else if (eshopStatus_.fullyInstalled()) {
                eshopOverrideCell_->setText(tr("pipensx/eshop/override_cell"));
                eshopOverrideCell_->setDetailText(
                    tr("pipensx/eshop/status_active",
                       eshopStatus_.targetTitleId));
            } else {
                eshopOverrideCell_->setText(tr("pipensx/eshop/override_cell"));
                eshopOverrideCell_->setDetailText(
                    tr("pipensx/native_install/not_installed"));
            }
        }
        if (nativeSleepDownloadsCell_) {
            if (nativeBusy_) {
                nativeSleepDownloadsCell_->setDetailText(
                    tr("pipensx/native_install/working"));
            } else if (!nativeStatusLoaded_) {
                nativeSleepDownloadsCell_->setDetailText(
                    tr("pipensx/settings/checking"));
            } else {
                const bool ok = nativeInstallStatus_.sleepDownloadsEnabled &&
                                nativeInstallStatus_.notificationsEnabled &&
                                nativeInstallStatus_.dnsMitmEnabled;
                nativeSleepDownloadsCell_->setDetailText(
                    ok ? tr("pipensx/native_install/sleep_enabled")
                       : tr("pipensx/native_install/sleep_disabled"));
            }
        }
        if (nativeRestoreBackupCell_) {
            const bool showRestore =
                nativeStatusLoaded_ && !nativeBusy_ &&
                nativeInstallStatus_.hasAnyConfigBackup();
            if (!showRestore &&
                viewContains(nativeRestoreBackupCell_,
                             brls::Application::getCurrentFocus()))
                brls::Application::giveFocus(nativeSleepDownloadsCell_);
            nativeRestoreBackupCell_->setVisibility(
                showRestore ? brls::Visibility::VISIBLE
                            : brls::Visibility::GONE);
        }
        if (nativeBusy_) {
            nativeSysInstallCell_->setDetailText(
                tr("pipensx/native_install/working"));
            return;
        }
        if (!nativeStatusLoaded_) {
            nativeSysInstallCell_->setDetailText(tr("pipensx/settings/checking"));
            nativeSysStatusValue_->setText(tr("pipensx/settings/checking"));
            nativeSysStatusValue_->setTextColor(theme::textSecondary());
            return;
        }

        const bool installed = nativeInstallStatus_.exefsInstalled;
        const bool showUninstall = installed;
        if (nativeSysUninstallCell_) {
            if (!showUninstall &&
                viewContains(nativeSysUninstallCell_,
                             brls::Application::getCurrentFocus()))
                brls::Application::giveFocus(nativeSysInstallCell_);
            nativeSysUninstallCell_->setVisibility(
                showUninstall ? brls::Visibility::VISIBLE
                              : brls::Visibility::GONE);
        }

        if (!installed) {
            nativeSysInstallCell_->setText(
                tr("pipensx/native_install/install_cell"));
            if (!nativeInstallStatus_.bundledAvailable) {
                nativeSysInstallCell_->setDetailText(
                    tr("pipensx/native_install/bundle_missing"));
                nativeSysStatusValue_->setText(
                    tr("pipensx/native_install/status_not_installed"));
                nativeSysStatusValue_->setTextColor(theme::textSecondary());
            } else if (!nativeInstallStatus_.prodKeysPresent) {
                nativeSysInstallCell_->setDetailText(
                    tr("pipensx/native_install/prod_keys_missing_short"));
                nativeSysStatusValue_->setText(
                    tr("pipensx/native_install/status_prod_keys_missing"));
                nativeSysStatusValue_->setTextColor(theme::error());
            } else {
                nativeSysInstallCell_->setDetailText(
                    tr("pipensx/native_install/not_installed"));
                nativeSysStatusValue_->setText(
                    tr("pipensx/native_install/status_not_installed"));
                nativeSysStatusValue_->setTextColor(theme::textSecondary());
            }
            return;
        }

        if (!nativeInstallStatus_.prodKeysPresent) {
            nativeSysInstallCell_->setText(
                tr("pipensx/native_install/repair_cell"));
            nativeSysInstallCell_->setDetailText(
                tr("pipensx/native_install/prod_keys_missing_short"));
        } else if (nativeInstallStatus_.updateAvailable) {
            nativeSysInstallCell_->setText(
                tr("pipensx/native_install/update_cell"));
            nativeSysInstallCell_->setDetailText(
                tr("pipensx/native_install/update_available"));
        } else if (!nativeInstallStatus_.fullyInstalled()) {
            nativeSysInstallCell_->setText(
                tr("pipensx/native_install/repair_cell"));
            nativeSysInstallCell_->setDetailText(
                tr("pipensx/native_install/incomplete"));
        } else {
            nativeSysInstallCell_->setText(
                tr("pipensx/native_install/reinstall_cell"));
            nativeSysInstallCell_->setDetailText(
                nativeLiveStatus_.reachable
                    ? tr("pipensx/native_install/running_ver",
                         nativeLiveStatus_.version.empty()
                             ? std::string("OK")
                             : nativeLiveStatus_.version)
                    : tr("pipensx/native_install/restart_required_short"));
        }

        if (!nativeInstallStatus_.prodKeysPresent) {
            nativeSysStatusValue_->setText(
                tr("pipensx/native_install/status_prod_keys_missing"));
            nativeSysStatusValue_->setTextColor(theme::error());
        } else if (nativeLiveStatus_.reachable) {
            std::string status = nativeInstallStatus_.updateAvailable
                ? tr("pipensx/sysmods/native_status_update")
                : tr(nativeLiveStatus_.torrserverOk
                         ? "pipensx/sysmods/native_status_ready_both"
                         : "pipensx/sysmods/native_status_ready_unx");
            if (nativeLiveStatus_.activeStreams > 0 &&
                nativeLiveStatus_.activeTotal > 0) {
                const int pct = static_cast<int>(
                    (nativeLiveStatus_.activeBytes * 100ULL) /
                    nativeLiveStatus_.activeTotal);
                status += " · " + std::to_string(pct) + "%";
            }
            nativeSysStatusValue_->setText(status);
            nativeSysStatusValue_->setTextColor(
                nativeInstallStatus_.updateAvailable ? theme::warning()
                                                     : theme::success());
        } else {
            nativeSysStatusValue_->setText(
                tr("pipensx/native_install/status_stopped"));
            nativeSysStatusValue_->setTextColor(theme::warning());
        }
    }

    void refreshNativeStatusAsync() {
        if (nativeProbeInFlight_)
            return;
        nativeProbeInFlight_ = true;
        auto alive = alive_;
        brls::async([this, alive] {
            NativeInstallService svc;
            NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
            NativeSysmoduleLiveStatus live;
            std::string err;
            svc.probeLiveStatus(live, err);
            EshopOverrideService eshopSvc;
            EshopOverrideStatus eshopSt = eshopSvc.inspect();
            brls::sync([this, alive, st = std::move(st),
                        live = std::move(live),
                        eshopSt = std::move(eshopSt)]() mutable {
                if (!alive->load())
                    return;
                nativeProbeInFlight_ = false;
                nativeStatusLoaded_ = true;
                nativeInstallStatus_ = std::move(st);
                nativeLiveStatus_ = std::move(live);
                eshopStatus_ = std::move(eshopSt);
                refreshDetail();
            });
        });
    }

    void onInstallNativeSysmodule() {
        if (!nativeHosAvailable(true)) return;
        if (nativeBusy_)
            return;
        nativeBusy_ = true;
        refreshNativeCells();
        const std::string tsUrl = settings_->get().torrserverUrl;
        auto alive = alive_;
        brls::async([this, alive, tsUrl] {
            NativeInstallService svc;
            NativeSysmoduleInstallStatus preSt = svc.inspectInstallStatus();
            NativeSysmoduleLiveStatus preLive;
            std::string preErr;
            const bool liveReachable =
                svc.probeLiveStatus(preLive, preErr) && preLive.reachable;
            if (!preSt.prodKeysPresent) {
                brls::sync([this, alive, st = std::move(preSt),
                            preLive = std::move(preLive)]() mutable {
                    if (!alive->load())
                        return;
                    nativeBusy_ = false;
                    nativeStatusLoaded_ = true;
                    nativeInstallStatus_ = std::move(st);
                    nativeLiveStatus_ = std::move(preLive);
                    refreshDetail();
                    showNativeProdKeysRequiredDialog();
                });
                return;
            }
            const bool sameRunning =
                isSameNativeBinaryRunning(preSt, preLive);
            if (!liveReachable || sameRunning) {
                const SystemMemorySnapshot mem = queryHorizonSystemMemory();
                const NativeRamCheckResult ram = evaluateNativeSystemRam(
                    mem.available && mem.system.valid, mem.system.freeBytes,
                    sameRunning);
                if (!ram.sufficient) {
                    brls::sync([this, alive, ram, st = std::move(preSt),
                                preLive = std::move(preLive)]() mutable {
                        if (!alive->load())
                            return;
                        nativeBusy_ = false;
                        nativeStatusLoaded_ = true;
                        nativeInstallStatus_ = std::move(st);
                        nativeLiveStatus_ = std::move(preLive);
                        refreshDetail();
                        showNativeRamBlockedDialog(
                            formatBytes(ram.freeBytes),
                            formatBytes(ram.requiredBytes),
                            ram.checked);
                    });
                    return;
                }
            }
            bool needsReboot = false;
            std::string error;
            const bool ok = svc.installSysmodule(tsUrl, needsReboot, error);
            NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
            NativeSysmoduleLiveStatus live;
            std::string ignored;
            svc.probeLiveStatus(live, ignored);
            brls::sync([this, alive, ok, needsReboot, error = std::move(error),
                        st = std::move(st), live = std::move(live)]() mutable {
                if (!alive->load())
                    return;
                nativeBusy_ = false;
                nativeStatusLoaded_ = true;
                nativeInstallStatus_ = std::move(st);
                nativeLiveStatus_ = std::move(live);
                if (ok) {
                    AppSettingsData values = settings_->get();
                    if (!values.nativeBackgroundInstall) {
                        values.nativeBackgroundInstall = true;
                        if (persistSettings(settings_, values,
                                            "native_background_install") &&
                            nativeBgToggle_) {
                            nativeBgToggle_->setOn(true, false);
                        }
                    }
                    refreshDetail();
                    auto* dlg = new brls::Dialog(tr(
                        needsReboot
                            ? "pipensx/native_install/installed_restart_body"
                            : "pipensx/native_install/installed_ready_body"));
                    dlg->addButton(tr("pipensx/common/ok"), [] {});
                    dlg->open();
                } else {
                    refreshDetail();
                    brls::Application::notify(
                        error.empty()
                            ? tr("pipensx/native_install/install_failed")
                            : error);
                }
            });
        });
    }

    void onUninstallNativeSysmodule() {
        if (nativeBusy_)
            return;
        auto alive = alive_;
        auto* dlg = new brls::Dialog(
            tr("pipensx/native_install/uninstall_confirm_body"));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/native_install/uninstall_cell"),
                       [this, alive] {
            if (!alive->load() || nativeBusy_)
                return;
            nativeBusy_ = true;
            refreshNativeCells();
            brls::async([this, alive] {
                NativeInstallService svc;
                std::string error;
                const bool ok = svc.uninstallSysmodule(error);
                NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
                NativeSysmoduleLiveStatus live;
                std::string ignored;
                svc.probeLiveStatus(live, ignored);
                brls::sync([this, alive, ok, error = std::move(error),
                            st = std::move(st),
                            live = std::move(live)]() mutable {
                    if (!alive->load())
                        return;
                    nativeBusy_ = false;
                    nativeStatusLoaded_ = true;
                    nativeInstallStatus_ = std::move(st);
                    nativeLiveStatus_ = std::move(live);
                    if (ok) {
                        AppSettingsData values = settings_->get();
                        if (values.nativeBackgroundInstall) {
                            values.nativeBackgroundInstall = false;
                            if (persistSettings(settings_, values,
                                                "native_background_install") &&
                                nativeBgToggle_) {
                                nativeBgToggle_->setOn(false, false);
                            }
                        }
                        brls::Application::notify(tr(
                            "pipensx/native_install/uninstalled_notify"));
                    } else if (!error.empty()) {
                        brls::Application::notify(error);
                    }
                    refreshDetail();
                });
            });
        });
        dlg->open();
    }

    void ensureNativeAtmosphereConfigsAsync() {
        if (nativeBusy_)
            return;
        auto alive = alive_;
        brls::async([this, alive] {
            NativeInstallService svc;
            const NativeSysmoduleInstallStatus before = svc.inspectInstallStatus();
            if (!before.exefsInstalled)
                return;
            if (before.hostsConfigured && before.sleepDownloadsEnabled &&
                before.notificationsEnabled && before.dnsMitmEnabled)
                return;
            bool needsReboot = false;
            std::string error;
            const bool ok = svc.ensureAtmosphereConfigs(needsReboot, error);
            NativeSysmoduleInstallStatus after = svc.inspectInstallStatus();
            brls::sync([this, alive, ok, needsReboot, error = std::move(error),
                        after = std::move(after)]() mutable {
                if (!alive->load())
                    return;
                nativeStatusLoaded_ = true;
                nativeInstallStatus_ = std::move(after);
                refreshDetail();
                if (ok && needsReboot) {
                    auto* info = new brls::Dialog(tr(
                        "pipensx/native_install/configs_auto_updated_body"));
                    info->addButton(tr("pipensx/common/ok"), [] {});
                    info->open();
                } else if (!ok && !error.empty()) {
                    brls::Application::notify(error);
                }
            });
        });
    }

    void onEnableSleepDownloads() {
        if (nativeBusy_)
            return;
        if (nativeStatusLoaded_ && nativeInstallStatus_.sleepDownloadsEnabled &&
            nativeInstallStatus_.notificationsEnabled &&
            nativeInstallStatus_.dnsMitmEnabled) {
            brls::Application::notify(
                tr("pipensx/native_install/sleep_already_enabled"));
            return;
        }
        auto alive = alive_;
        auto* dlg = new brls::Dialog(
            tr("pipensx/native_install/sleep_confirm_body"));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/native_install/sleep_cell"),
                       [this, alive] {
            if (!alive->load() || nativeBusy_)
                return;
            nativeBusy_ = true;
            refreshNativeCells();
            brls::async([this, alive] {
                NativeInstallService svc;
                bool needsReboot = false;
                std::string error;
                const bool ok = svc.enableSleepDownloads(needsReboot, error);
                NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
                brls::sync([this, alive, ok, needsReboot,
                            error = std::move(error),
                            st = std::move(st)]() mutable {
                    if (!alive->load())
                        return;
                    nativeBusy_ = false;
                    nativeStatusLoaded_ = true;
                    nativeInstallStatus_ = std::move(st);
                    refreshDetail();
                    if (ok) {
                        if (needsReboot) {
                            auto* info = new brls::Dialog(tr(
                                "pipensx/native_install/sleep_enabled_restart_body"));
                            info->addButton(tr("pipensx/common/ok"), [] {});
                            info->open();
                        } else {
                            brls::Application::notify(tr(
                                "pipensx/native_install/sleep_already_enabled"));
                        }
                    } else {
                        brls::Application::notify(
                            error.empty()
                                ? tr("pipensx/native_install/sleep_enable_failed")
                                : error);
                    }
                });
            });
        });
        dlg->open();
    }

    void onRestoreSystemSettingsBackup() {
        if (nativeBusy_)
            return;
        if (!nativeStatusLoaded_ || !nativeInstallStatus_.hasAnyConfigBackup())
            return;
        auto alive = alive_;
        auto* dlg = new brls::Dialog(
            tr("pipensx/native_install/restore_backup_confirm_body"));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/native_install/restore_backup_cell"),
                       [this, alive] {
            if (!alive->load() || nativeBusy_)
                return;
            nativeBusy_ = true;
            refreshNativeCells();
            brls::async([this, alive] {
                NativeInstallService svc;
                bool needsReboot = false;
                std::string error;
                const bool ok = svc.restoreConfigBackups(needsReboot, error);
                NativeSysmoduleInstallStatus st = svc.inspectInstallStatus();
                brls::sync([this, alive, ok, needsReboot,
                            error = std::move(error),
                            st = std::move(st)]() mutable {
                    if (!alive->load())
                        return;
                    nativeBusy_ = false;
                    nativeStatusLoaded_ = true;
                    nativeInstallStatus_ = std::move(st);
                    refreshDetail();
                    if (ok && needsReboot) {
                        auto* info = new brls::Dialog(tr(
                            "pipensx/native_install/restore_backup_done_body"));
                        info->addButton(tr("pipensx/common/ok"), [] {});
                        info->open();
                    } else if (!ok) {
                        brls::Application::notify(
                            error.empty()
                                ? tr("pipensx/native_install/restore_backup_failed")
                                : error);
                    }
                });
            });
        });
        dlg->open();
    }

    void onInstallEshopOverride() {
        if (nativeBusy_)
            return;
        if (!nativeStatusLoaded_)
            return;
        if (!nativeInstallStatus_.exefsInstalled) {
            brls::Application::notify(
                tr("pipensx/eshop/need_native_sysmodule"));
            return;
        }
        if (!eshopStatus_.bundledAvailable) {
            brls::Application::notify(
                tr("pipensx/native_install/bundle_missing"));
            return;
        }
        auto alive = alive_;
        auto* dlg = new brls::Dialog(tr("pipensx/eshop/confirm_install_body",
                                        eshopStatus_.targetTitleId));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/common/install"), [this, alive] {
            if (!alive->load() || nativeBusy_)
                return;
            nativeBusy_ = true;
            refreshNativeCells();
            brls::async([this, alive] {
                EshopOverrideService svc;
                std::string error;
                const bool ok = svc.install(error);
                EshopOverrideStatus st = svc.inspect();
                brls::sync([this, alive, ok, error = std::move(error),
                            st = std::move(st)]() mutable {
                    if (!alive->load())
                        return;
                    nativeBusy_ = false;
                    eshopStatus_ = std::move(st);
                    refreshDetail();
                    if (ok) {
                        auto* info = new brls::Dialog(tr(
                            "pipensx/eshop/installed_ready_body",
                            eshopStatus_.targetTitleId));
                        info->addButton(tr("pipensx/common/ok"), [] {});
                        info->open();
                    } else {
                        brls::Application::notify(
                            error.empty() ? tr("pipensx/eshop/install_failed")
                                          : error);
                    }
                });
            });
        });
        dlg->open();
    }

    void onRemoveEshopOverride() {
        if (nativeBusy_)
            return;
        auto alive = alive_;
        auto* dlg =
            new brls::Dialog(tr("pipensx/eshop/confirm_remove_body"));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/eshop/remove_cell"), [this, alive] {
            if (!alive->load() || nativeBusy_)
                return;
            nativeBusy_ = true;
            refreshNativeCells();
            brls::async([this, alive] {
                EshopOverrideService svc;
                std::string error;
                const bool ok = svc.uninstall(error);
                EshopOverrideStatus st = svc.inspect();
                brls::sync([this, alive, ok, error = std::move(error),
                            st = std::move(st)]() mutable {
                    if (!alive->load())
                        return;
                    nativeBusy_ = false;
                    eshopStatus_ = std::move(st);
                    refreshDetail();
                    if (ok) {
                        brls::Application::notify(
                            tr("pipensx/eshop/removed_notify"));
                    } else if (!error.empty()) {
                        brls::Application::notify(error);
                    }
                });
            });
        });
        dlg->open();
    }

    AppSettings* settings_;
    DownloadManager* manager_ = nullptr;
    std::function<void()> onChangeSource_;
    std::function<void()> onOpenNativeWizard_;
    UltraNxIndexService* ultraNxIndex_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::shared_ptr<std::atomic<uint64_t>> torrserverValidationGen_ =
        std::make_shared<std::atomic<uint64_t>>(0);
    bool torrserverValidating_ = false;
    bool ultraNxRefreshing_ = false;
    bool nativeProbeInFlight_ = false;
    bool nativeStatusLoaded_ = false;
    bool nativeBusy_ = false;
    NativeSysmoduleInstallStatus nativeInstallStatus_;
    NativeSysmoduleLiveStatus nativeLiveStatus_;
    EshopOverrideStatus eshopStatus_;
    brls::DetailCell* downloadSource_ = nullptr;
    brls::DetailCell* torrserverUrl_ = nullptr;
    brls::Label* torrserverUrlHint_ = nullptr;
    brls::BooleanCell* keepUncached_ = nullptr;
    brls::Label* keepUncachedHint_ = nullptr;
    brls::BooleanCell* nativeBgToggle_ = nullptr;
    brls::DetailCell* nativeSysInstallCell_ = nullptr;
    brls::DetailCell* nativeSysUninstallCell_ = nullptr;
    brls::DetailCell* nativeSleepDownloadsCell_ = nullptr;
    brls::DetailCell* nativeRestoreBackupCell_ = nullptr;
    brls::DetailCell* eshopOverrideCell_ = nullptr;
    brls::DetailCell* eshopRemoveCell_ = nullptr;
    brls::Label* nativeSysStatusValue_ = nullptr;
    brls::BooleanCell* ultraNxToggle_ = nullptr;
    brls::DetailCell* ultraNxAccount_ = nullptr;
    brls::DetailCell* ultraNxIndexCell_ = nullptr;
    brls::SelectorCell* ultraNxPref_ = nullptr;
    brls::Label* statusValue_ = nullptr;
    brls::Label* providerValue_ = nullptr;
    brls::Label* torrentingValue_ = nullptr;
};

// --- Network: web companion, proxy, live status --------------------------

class NetworkPanel : public SettingsPanel {
public:
    NetworkPanel(AppSettings* settings, DownloadManager* manager,
                 WebServer* webServer, std::string ipAddress)
        : settings_(settings), manager_(manager), webServer_(webServer),
          ipAddress_(std::move(ipAddress)),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        if (ipAddress_.empty())
            ipAddress_ = brls::Application::getPlatform()->getIpAddress();

        addSection(content_, tr("pipensx/settings/section_web"));
        webToggle_ = new brls::BooleanCell();
        webToggle_->init(tr("pipensx/settings/web_toggle"),
            isEshopAppletMode() ? false : settings_->get().webServerEnabled,
            [this](bool enabled) {
                if (isEshopAppletMode()) {
                    webToggle_->setOn(false, false);
                    showFullAppOnlyDialog();
                    return;
                }
                AppSettingsData values = settings_->get();
                bool previous = values.webServerEnabled;
                values.webServerEnabled = enabled;
                if (!persistSettings(settings_, values, "web_server")) {
                    webToggle_->setOn(previous, false);
                    return;
                }
                if (webServer_) {
                    if (enabled) {
                        if (!webServer_->start())
                            brls::Application::notify(
                                tr("pipensx/settings/web_start_failed"));
                    } else {
                        webServer_->stop();
                    }
                }
                updateWebCells();
            });
        content_->addView(webToggle_);
        webAddress_ = actionCell(tr("pipensx/settings/web_address"),
            "", [this] { showWebQr(); });
        content_->addView(webAddress_);
        webPin_ = actionCell(tr("pipensx/settings/web_pin"),
            "", [this] { editWebPin(); });
        content_->addView(webPin_);
        updateWebCells();

        addSection(content_, tr("pipensx/settings/proxy"));
        proxy_ = actionCell(tr("pipensx/settings/proxy"), "",
            [this] { editProxy(); });
        content_->addView(proxy_);
        refreshProxyDetail();
        addNote(content_, tr("pipensx/settings/proxy_note"));

        clockSync_ = actionCell(tr("pipensx/network/sync_clock_ntp"), "",
            [this] { runClockSync(); });
        content_->addView(clockSync_);
        refreshClockDetail();
        addNote(content_, tr("pipensx/network/sync_clock_hint"));

        addSection(content_, tr("pipensx/diag/title"));
        internet_ = addHealthRow(tr("pipensx/diag/internet"));
        dht_ = addHealthRow(tr("pipensx/diag/dht"));
        peers_ = addHealthRow(tr("pipensx/diag/peers"));
        source_ = addHealthRow(tr("pipensx/diag/source"));
        catalog_ = addHealthRow(tr("pipensx/diag/catalog"));
        proxyHealth_ = addHealthRow(tr("pipensx/diag/proxy"));

        auto* recheck = new brls::Button();
        recheck->setText(tr("pipensx/settings/recheck"));
        recheck->setMarginTop(16);
        recheck->registerClickAction([this](brls::View*) {
            refreshHealth();
            return true;
        });
        content_->addView(recheck);
    }

    ~NetworkPanel() override { alive_->store(false); }

    void onShown() override {
        // The console may have joined/left Wi-Fi since the last visit, and
        // the health rows are only refreshed on demand — never by a timer.
        refreshClockDetail();
        refreshHealth();
    }

    void updateWebCells() {
        if (webAddress_)
            webAddress_->setDetailText(webAddressText());
        if (webPin_)
            webPin_->setDetailText(
                settings_->get().webServerPin.empty() ? "——" : "••••");
    }

    void applyValues() override {
        const AppSettingsData& values = settings_->get();
        webToggle_->setOn(values.webServerEnabled, false);
        updateWebCells();
        // A reset clears the proxy, so the environment has to follow it.
        pipensx::applyProxySetting(values.proxyUrl);
        refreshProxyDetail();
        refreshHealth();
    }

private:
    std::string webAddressText() const {
        if (!settings_->get().webServerEnabled)
            return tr("pipensx/settings/web_disabled");
        std::string url = webCompanionUrl(webServer_, true);
        return url.empty() ? tr("pipensx/settings/web_address_none") : url;
    }

    void showWebQr() {
        const std::string url = webAddressText();
        if (url.rfind("http://", 0) != 0) {
            brls::Application::notify(url);
            return;
        }
        showWebQrDialog(url, settings_->get().webServerPin);
    }

    void editWebPin() {
        brls::Application::getImeManager()->openForText(
            [this](std::string text) {
                if (!pipensx::isValidWebPin(text)) {
                    brls::Application::notify(
                        tr("pipensx/settings/web_pin_invalid"));
                    return;
                }
                AppSettingsData values = settings_->get();
                values.webServerPin = text;
                if (!persistSettings(settings_, values, "web_pin"))
                    return;
                if (webServer_)
                    webServer_->setPin(settings_->get().webServerPin);
                updateWebCells();
            },
            tr("pipensx/settings/web_pin"),
            tr("pipensx/settings/web_pin_detail"), 8,
            settings_->get().webServerPin, brls::KEYBOARD_DISABLE_NONE);
    }

    void refreshProxyDetail() {
        const std::string& url = settings_->get().proxyUrl;
        proxy_->setDetailText(url.empty()
            ? tr("pipensx/settings/proxy_direct") : formatUrlDetail(url));
    }

    void editProxy() {
        brls::Application::getImeManager()->openForText(
            [this](std::string text) {
                if (!pipensx::isValidProxyUrl(text)) {
                    brls::Application::notify(
                        tr("pipensx/settings/proxy_invalid"));
                    return;
                }
                AppSettingsData values = settings_->get();
                values.proxyUrl = text;
                if (!persistSettings(settings_, values, "proxy_url"))
                    return;
                // Takes effect on the next request, not the next launch.
                pipensx::applyProxySetting(text);
                refreshProxyDetail();
            },
            tr("pipensx/settings/proxy"),
            tr("pipensx/settings/proxy_detail"), 128,
            settings_->get().proxyUrl, brls::KEYBOARD_DISABLE_NONE);
    }

    // Health rows: built once, values replaced in place (the old Network
    // Health screen minus its 1-second timer — refresh is on demand).
    brls::Label* addHealthRow(const std::string& label) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setFocusable(false);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setPadding(10, 4, 10, 4);
        row->setLineBottom(1.0f);
        row->setLineColor(theme::track());

        auto* name = new brls::Label();
        name->setSingleLine(true);
        name->setAutoAnimate(false);
        name->setGrow(1);
        name->setFontSize(18);
        name->setTextColor(theme::textSecondary());
        name->setText(label);
        row->addView(name);

        auto* value = new brls::Label();
        value->setSingleLine(true);
        value->setAutoAnimate(false);
        value->setFontSize(18);
        value->setTextColor(theme::textPrimary());
        row->addView(value);
        content_->addView(row);
        return value;
    }

    void setHealthValue(brls::Label* label, const std::string& text,
                        NVGcolor color) {
        setTextIfChanged(label, text);
        label->setTextColor(color);
    }

    static std::string catalogAge(uint64_t wallSec) {
        if (wallSec == 0)
            return tr("pipensx/diag/never");
        const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
        const uint64_t age = now > wallSec ? now - wallSec : 0;
        if (age < 3600)
            return tr("pipensx/diag/updated_m", age / 60);
        return tr("pipensx/diag/updated_h", age / 3600);
    }

    void refreshHealth() {
        const bool online = !ipAddress_.empty() && ipAddress_ != "-";
        setHealthValue(internet_,
                       online ? tr("pipensx/diag/connected")
                              : tr("pipensx/diag/offline"),
                       online ? theme::success() : theme::error());

        int dhtGood = 0;
        int dhtDubious = 0;
        const bool dhtOn = dht_shared_running();
        if (dhtOn)
            dht_shared_nodes(&dhtGood, &dhtDubious);
        if (!dhtOn) {
            setHealthValue(dht_, tr("pipensx/diag/dht_off"),
                           theme::textSecondary());
        } else if (dhtGood > 0) {
            setHealthValue(dht_,
                           tr("pipensx/diag/dht_nodes", dhtGood, dhtDubious),
                           theme::success());
        } else if (dhtDubious > 0) {
            setHealthValue(dht_,
                           tr("pipensx/diag/dht_nodes", dhtGood, dhtDubious),
                           theme::warning());
        } else {
            setHealthValue(dht_, tr("pipensx/diag/dht_bootstrapping"),
                           theme::warning());
        }

        uint32_t peers = 0;
        if (manager_) {
            for (const DownloadTask& task : manager_->snapshotUi())
                if (task.status == DownloadStatus::Downloading)
                    peers += task.peers;
        }
        setHealthValue(peers_, tr("pipensx/diag/peers_n", peers),
                       peers > 0 ? theme::success() : theme::textSecondary());

        const AppSettingsData values = settings_->get();
        if (values.torrentingEnabled) {
            setHealthValue(source_, tr("pipensx/first_run/direct"),
                           theme::accent());
        } else {
            const bool linked = !activeDebridKey(values).empty();
            const std::string text =
                linked ? debridProviderName(values.debridProvider)
                       : tr("pipensx/diag/not_linked");
            setHealthValue(source_, text,
                           linked ? theme::success()
                                  : theme::textSecondary());
        }
        setHealthValue(proxyHealth_,
                       values.proxyUrl.empty() ? tr("pipensx/diag/disabled")
                                               : tr("pipensx/diag/enabled"),
                       values.proxyUrl.empty() ? theme::textSecondary()
                                               : theme::accent());
        setHealthValue(catalog_, catalogAge(values.lastCatalogRefreshWallSec),
                       theme::textSecondary());
    }

    void refreshClockDetail() {
        if (!clockSync_)
            return;
        const SwitchClockSnapshot snap = pipensx::querySwitchClockSnapshot();
        if (snap.networkClockDesynced) {
            clockSync_->setDetailText(tr("pipensx/network/clock_desynced"));
            clockSync_->setDetailTextColor(theme::warning());
        } else {
            clockSync_->setDetailText(snap.networkClockIso);
            clockSync_->setDetailTextColor(theme::success());
        }
    }

    void runClockSync() {
        if (clockSyncInFlight_)
            return;
        clockSyncInFlight_ = true;
        if (clockSync_)
            clockSync_->setDetailText(tr("pipensx/network/syncing_clock"));
        brls::Application::notify(tr("pipensx/network/syncing_clock"));
        auto alive = alive_;
        brls::async([this, alive] {
            const NtpSyncResult res = pipensx::syncSwitchNetworkClockNtp();
            brls::sync([this, alive, res] {
                if (!alive->load())
                    return;
                clockSyncInFlight_ = false;
                if (res.ok) {
                    brls::Application::notify(
                        tr("pipensx/network/sync_clock_ok",
                           res.formattedUtc, res.server));
                } else {
                    brls::Application::notify(
                        tr("pipensx/network/sync_clock_failed",
                           res.error.empty() ? tr("pipensx/common/unknown")
                                             : res.error));
                }
                refreshClockDetail();
            });
        });
    }

    AppSettings* settings_;
    DownloadManager* manager_;
    WebServer* webServer_;
    std::string ipAddress_;
    std::shared_ptr<std::atomic<bool>> alive_;
    bool clockSyncInFlight_ = false;
    brls::BooleanCell* webToggle_ = nullptr;
    brls::DetailCell* webAddress_ = nullptr;
    brls::DetailCell* webPin_ = nullptr;
    brls::DetailCell* proxy_ = nullptr;
    brls::DetailCell* clockSync_ = nullptr;
    brls::Label* internet_ = nullptr;
    brls::Label* dht_ = nullptr;
    brls::Label* peers_ = nullptr;
    brls::Label* source_ = nullptr;
    brls::Label* catalog_ = nullptr;
    brls::Label* proxyHealth_ = nullptr;
};

// --- Catalog: refresh behaviour, source URL, manual refresh ---------------

class CatalogMirrorCell : public brls::SelectorCell {
public:
    CatalogMirrorCell() = default;

    void init(std::string cellTitle, std::vector<std::string> values,
              int selected, brls::Event<int>::Callback callback,
              brls::Event<int>::Callback dismissCb = [](int) {}) {
        brls::SelectorCell::init(
            std::move(cellTitle), std::move(values), selected,
            [this, cb = std::move(callback)](int sel) {
                updateFlagMargin();
                if (cb)
                    cb(sel);
            },
            std::move(dismissCb));
        updateFlagMargin();
    }

    void setSelection(int sel, bool silent = false) {
        brls::SelectorCell::setSelection(sel, silent);
        updateFlagMargin();
    }

    void updateFlagMargin() {
        const float margin = getSelection() == 2 ? 34.0f : 0.0f;
        if (lastFlagMargin_ != margin) {
            lastFlagMargin_ = margin;
            title->setMarginLeft(margin);
        }
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        brls::SelectorCell::draw(vg, x, y, width, height, style, ctx);
        if (getSelection() != 2) return;
        for (int stripe = 0; stripe < 3; ++stripe) {
            nvgBeginPath(vg);
            nvgRect(vg, x + 18, y + height / 2 - 9 + stripe * 6, 27, 6);
            nvgFillColor(vg, theme::kRussianFlagColors[stripe]);
            nvgFill(vg);
        }
        nvgBeginPath(vg);
        nvgRect(vg, x + 18, y + height / 2 - 9, 27, 18);
        nvgStrokeColor(vg, theme::textSecondary());
        nvgStrokeWidth(vg, 1);
        nvgStroke(vg);
    }

private:
    float lastFlagMargin_ = -1.0f;
};

class CatalogPanel : public SettingsPanel {
public:
    CatalogPanel(AppSettings* settings, CatalogService* catalog,
                 GameMetadataService* metadata,
                 std::shared_ptr<std::atomic<bool>> alive,
                 std::function<void()> onMetadataRefreshed,
                 std::function<void(bool)> onCatalogUltraNxOnlyChanged = {})
        : settings_(settings), catalog_(catalog), metadata_(metadata),
          alive_(std::move(alive)),
          onMetadataRefreshed_(std::move(onMetadataRefreshed)),
          onCatalogUltraNxOnlyChanged_(
              std::move(onCatalogUltraNxOnlyChanged)) {
        addSection(content_, tr("pipensx/settings/section_catalog"));
        refreshCatalog_ = new brls::BooleanCell();
        refreshCatalog_->init(tr("pipensx/settings/auto_refresh"),
            settings_->get().refreshCatalogOnLaunch,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.refreshCatalogOnLaunch;
                values.refreshCatalogOnLaunch = enabled;
                if (!persistSettings(settings_, values, "catalog_refresh"))
                    refreshCatalog_->setOn(previous, false);
            });
        content_->addView(refreshCatalog_);

        catalogUltraNxOnly_ = new brls::BooleanCell();
        catalogUltraNxOnly_->setId("settings-catalog-ultranx-only");
        catalogUltraNxOnly_->init(tr("pipensx/settings/catalog_ultranx_only"),
            settings_->get().catalogUltraNxOnly,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.catalogUltraNxOnly;
                values.catalogUltraNxOnly = enabled;
                if (enabled)
                    values.ultraNxEnabled = true;
                if (!persistSettings(settings_, values, "catalog_ultranx_only")) {
                    catalogUltraNxOnly_->setOn(previous, false);
                    return;
                }
                if (onCatalogUltraNxOnlyChanged_)
                    onCatalogUltraNxOnlyChanged_(enabled);
            });
        content_->addView(catalogUltraNxOnly_);
        addNote(content_, tr("pipensx/settings/catalog_ultranx_only_hint"));

        catalogPreset_ = new CatalogMirrorCell();
        catalogPreset_->init(tr("pipensx/settings/catalog_source"),
            {tr("pipensx/settings/catalog_mirror_github"),
             tr("pipensx/settings/catalog_mirror_gitlab"),
             tr("pipensx/settings/catalog_mirror_gitverse"),
             tr("pipensx/settings/catalog_source_custom")},
            catalogPresetIndex(), [this](int selected) {
                if (refreshInFlight_) {
                    refreshCatalogSourceDetail();
                    brls::Application::notify(tr("pipensx/catalog/updating_catalog"));
                    return;
                }
                if (selected == 3) {
                    refreshCatalogSourceDetail();
                    editCatalogSource();
                    return;
                }
                AppSettingsData values = settings_->get();
                values.catalogSourceUrl = selected == 1 ? kCatalogGitLabBaseUrl :
                    selected == 2 ? kCatalogGitVerseBaseUrl : "";
                if (!persistSettings(settings_, values, "catalog_source_url")) {
                    refreshCatalogSourceDetail();
                    return;
                }
                refreshCatalogSourceDetail();
                refreshCatalogNow();
            });
        content_->addView(catalogPreset_);
        addNote(content_, tr("pipensx/settings/catalog_mirror_fallback"));

        catalogSource_ = actionCell(tr("pipensx/settings/catalog_source_custom"), "",
            [this] { editCatalogSource(); });
        content_->addView(catalogSource_);
        refreshCatalogSourceDetail();

        content_->addView(actionCell(tr("pipensx/settings/update_now"),
            tr("pipensx/settings/update_now_detail"),
            [this] { refreshCatalogNow(); }));
    }

    void applyValues() override {
        const AppSettingsData& values = settings_->get();
        refreshCatalog_->setOn(values.refreshCatalogOnLaunch, false);
        if (catalogUltraNxOnly_)
            catalogUltraNxOnly_->setOn(values.catalogUltraNxOnly, false);
        refreshCatalogSourceDetail();
    }

private:
    void refreshCatalogNow(std::function<void()> onDone = {}) {
        if (refreshInFlight_)
            return;
        if (!tryBeginCatalogRefresh())
            return;
        refreshInFlight_ = true;
        brls::Application::notify(tr("pipensx/catalog/updating_catalog"));
        auto alive = alive_;
        CatalogService* catalog = catalog_;
        AppSettings* settings = settings_;
        const std::string catalogSourceUrl =
            effectiveCatalogSourceUrl(settings_->get().catalogSourceUrl,
                                      settings_->get().language,
                                      brls::Application::getLocale());
        brls::async([this, alive, catalog, settings, catalogSourceUrl,
                     onDone = std::move(onDone)]() mutable {
            auto snapshot = std::make_shared<CatalogSnapshot>();
            std::string error;
            bool ok = catalog->fetchLatest(*snapshot, error, catalogSourceUrl);
            brls::sync([this, alive, ok, snapshot,
                        error = std::move(error), catalogSourceUrl, catalog,
                        settings, onDone = std::move(onDone)]() mutable {
                RetiredCatalogSnapshot retired;
                if (ok) {
                    retired = catalog->adopt(std::move(*snapshot),
                                             catalogSourceUrl);
                    std::string stampError;
                    if (!recordCatalogRefreshSuccess(settings, true, false,
                                                     stampError) &&
                        !stampError.empty()) {
                        diagnostic_error("settings", "catalog_refresh_time",
                                         "error=%s", stampError.c_str());
                    }
                }
                auto retiredHolder = std::make_shared<RetiredCatalogSnapshot>(
                    std::move(retired));
                brls::sync([retiredHolder, snapshot] {
                    brls::async([retiredHolder, snapshot] {});
                });
                endCatalogRefresh();
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("catalog", "settings_refresh", "error=%s",
                                     error.c_str());
                    if (isCatalogTlsCertificateError(error) ||
                        pipensx::querySwitchClockSnapshot()
                            .networkClockDesynced) {
                        showSslClockFixDialog(error, [this, alive] {
                            if (alive->load())
                                refreshCatalogNow();
                        });
                    } else {
                        brls::Application::notify(
                            formatCatalogRefreshError(error));
                    }
                    return;
                }
                brls::Application::notify(
                    tr("pipensx/catalog/updated_catalog",
                       catalog->entries().size()));
                if (onDone)
                    onDone();
            });
        });
    }

    int catalogPresetIndex() const {
        const auto& url = settings_->get().catalogSourceUrl;
        if (url.empty())
            return 0;
        if (url == kCatalogGitLabBaseUrl) return 1;
        if (url == kCatalogGitVerseBaseUrl) return 2;
        return 3;
    }

    void refreshCatalogSourceDetail() {
        const std::string url = effectiveCatalogSourceUrl(
            settings_->get().catalogSourceUrl, settings_->get().language,
            brls::Application::getLocale());
        const int index = catalogPresetIndex();
        catalogPreset_->setSelection(index, true);
        const bool isCustom = (index == 3);
        catalogSource_->setVisibility(isCustom ? brls::Visibility::VISIBLE
                                               : brls::Visibility::GONE);
        if (isCustom)
            catalogSource_->setDetailText(formatUrlDetail(url));
    }

    void editCatalogSource() {
        if (refreshInFlight_) {
            refreshCatalogSourceDetail();
            brls::Application::notify(tr("pipensx/catalog/updating_catalog"));
            return;
        }
        const std::string current = settings_->get().catalogSourceUrl;
        const std::string initialText = current;
        bool shown = brls::Application::getImeManager()->openForText(
            [this](std::string text) {
                if (!pipensx::isValidCatalogSourceUrl(text)) {
                    brls::Application::notify(
                        tr("pipensx/settings/catalog_source_invalid"));
                    refreshCatalogSourceDetail();
                    return;
                }
                AppSettingsData values = settings_->get();
                values.catalogSourceUrl = text;
                if (!persistSettings(settings_, values, "catalog_source_url")) {
                    refreshCatalogSourceDetail();
                    return;
                }
                refreshCatalogSourceDetail();
                refreshCatalogNow();
            },
            tr("pipensx/settings/catalog_source_custom"),
            tr("pipensx/settings/catalog_source_detail"), 512,
            initialText, brls::KEYBOARD_DISABLE_NONE);
        if (!shown)
            refreshCatalogSourceDetail();
    }

    AppSettings* settings_;
    CatalogService* catalog_;
    GameMetadataService* metadata_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::function<void()> onMetadataRefreshed_;
    std::function<void(bool)> onCatalogUltraNxOnlyChanged_;
    brls::BooleanCell* refreshCatalog_ = nullptr;
    brls::BooleanCell* catalogUltraNxOnly_ = nullptr;
    CatalogMirrorCell* catalogPreset_ = nullptr;
    brls::DetailCell* catalogSource_ = nullptr;
    bool refreshInFlight_ = false;
};

// --- Storage: SD breakdown + cleanup (the former Storage screen) -----------

class StoragePanel : public SettingsPanel {
public:
    StoragePanel(DownloadManager* manager, GameMetadataService* metadata,
                 std::shared_ptr<std::atomic<bool>> alive)
        : manager_(manager), metadata_(metadata),
          alive_(std::move(alive)) {
        meter_ = new StorageMeter();
        meter_->setHeader(tr("pipensx/storage/title_sd_card"));
        content_->addView(meter_);

        addSection(content_, tr("pipensx/storage/breakdown"));
        breakdown_ = new brls::Box(brls::Axis::COLUMN);
        breakdown_->setPaddingBottom(12);
        breakdown_->setMarginBottom(8);
        breakdown_->setLineBottom(1.0f);
        breakdown_->setLineColor(theme::track());
        content_->addView(breakdown_);

        addSection(content_, tr("pipensx/storage/cleanup"));
        clearCompleted_ = actionCell(
            tr("pipensx/storage/clear_completed"), "", [this] {
                confirmClearCompleted();
            });
        content_->addView(clearCompleted_);
        clearImages_ = actionCell(
            tr("pipensx/storage/clear_images"), "", [this] {
                confirmClearImages();
            });
        content_->addView(clearImages_);
        clearTorrents_ = actionCell(
            tr("pipensx/storage/clear_torrents"), "", [this] {
                confirmClearTorrents();
            });
        content_->addView(clearTorrents_);
        clearOrphanDownloads_ = actionCell(
            tr("pipensx/storage/clear_orphan_downloads"), "", [this] {
                confirmClearOrphanDownloads();
            });
        content_->addView(clearOrphanDownloads_);
        clearSystemInstall_ = actionCell(
            tr("pipensx/storage/clear_system_install"), "", [this] {
                confirmClearSystemInstall();
            });
        content_->addView(clearSystemInstall_);
        clearUnusedTickets_ = actionCell(
            tr("pipensx/storage/clear_unused_tickets"), "", [this] {
                confirmClearUnusedTickets();
            });
        content_->addView(clearUnusedTickets_);
        clearTemporary_ = actionCell(
            tr("pipensx/storage/clear_temporary"), "", [this] {
                confirmClearTemporary();
            });
        content_->addView(clearTemporary_);

        canFree_ = new brls::Label();
        canFree_->setFontSize(17);
        canFree_->setTextColor(theme::success());
        canFree_->setMarginTop(14);
        canFree_->setVisibility(brls::Visibility::GONE);
        content_->addView(canFree_);
        meter_->setLoading();
        setLoading(true);
    }

    void onShown() override {
        refresh();
    }

private:
    struct ScanPayload {
        StorageBreakdown snapshot;
        uint64_t completedBytes = 0;
        uint64_t orphanBytes = 0;
        uint64_t orphanDownloadBytes = 0;
        size_t skippedBusy = 0;
        install::SystemCleanupSnapshot systemInstall;
        bool hasFinished = false;
    };

    static ScanPayload collectScan(DownloadManager* manager) {
        ScanPayload payload;
        payload.snapshot = scanStorageBreakdown(manager->rootPath());
        std::vector<DownloadTask> tasks = manager->snapshot();
        const std::string leased = manager->externalDeployTaskId();
        std::vector<std::string> active;
        std::vector<std::string> activeData;
        active.reserve(tasks.size());
        activeData.reserve(tasks.size());
        for (const DownloadTask& task : tasks) {
            active.push_back(task.id);
            activeData.push_back(task.dataPath);
            switch (classifyClearCompleted(task.status, task.id, leased)) {
            case ClearCompletedClass::Ignore:
                break;
            case ClearCompletedClass::Busy:
                ++payload.skippedBusy;
                break;
            case ClearCompletedClass::Clear: {
                payload.hasFinished = true;
                uint64_t size = 0;
                if (directorySize(task.dataPath, size))
                    payload.completedBytes =
                        size > UINT64_MAX - payload.completedBytes
                            ? UINT64_MAX
                            : payload.completedBytes + size;
                break;
            }
            }
        }
        payload.orphanBytes =
            pipensx::orphanTorrentBytes(manager->torrentRoot(), active);
        payload.orphanDownloadBytes = pipensx::orphanDownloadBytes(
            manager->downloadRoot(), activeData);
        std::string systemError;
        if (!isEshopAppletMode() &&
            !install::scanSystemInstallGarbage(
                manager->rootPath(), active, payload.systemInstall,
                systemError)) {
            diagnostic_error("storage", "system_scan", "error=%s",
                             systemError.c_str());
        }
        return payload;
    }

    void applyScan(const ScanPayload& payload) {
        snapshot_ = payload.snapshot;
        completedBytes_ = payload.completedBytes;
        orphanBytes_ = payload.orphanBytes;
        orphanDownloadBytes_ = payload.orphanDownloadBytes;
        skippedBusy_ = payload.skippedBusy;
        systemInstall_ = payload.systemInstall;
        hasFinished_ = payload.hasFinished;

        if (meter_) {
            if (snapshot_.available)
                meter_->setStorage(snapshot_.totalBytes, snapshot_.freeBytes);
            else
                meter_->setUnavailable();
        }

        rebuildRows();

        if (clearCompleted_)
            clearCompleted_->setDetailText(completedDownloadsDetail());
        if (clearImages_)
            clearImages_->setDetailText(
                recoverableDetail(snapshot_.imageCacheBytes));
        if (clearTorrents_)
            clearTorrents_->setDetailText(recoverableDetail(orphanBytes_));
        if (clearOrphanDownloads_)
            clearOrphanDownloads_->setDetailText(
                recoverableDetail(orphanDownloadBytes_));
        if (clearSystemInstall_)
            clearSystemInstall_->setDetailText(systemInstallDetail());
        if (clearUnusedTickets_)
            clearUnusedTickets_->setDetailText(unusedTicketsDetail());
        if (clearTemporary_)
            clearTemporary_->setDetailText(
                recoverableDetail(snapshot_.temporaryBytes));

        if (canFree_) {
            uint64_t total = orphanBytes_;
            const uint64_t parts[5] = {
                hasFinished_ ? completedBytes_ : 0,
                snapshot_.imageCacheBytes, snapshot_.temporaryBytes,
                orphanDownloadBytes_, systemInstall_.knownRecoverableBytes()};
            for (uint64_t part : parts)
                total = part > UINT64_MAX - total ? UINT64_MAX
                                                  : total + part;
            if (total > 0) {
                canFree_->setText(
                    tr("pipensx/storage/can_free", formatBytes(total)));
                canFree_->setVisibility(brls::Visibility::VISIBLE);
            } else {
                canFree_->setVisibility(brls::Visibility::GONE);
            }
        }
    }

    void setLoading(bool loading) {
        const std::string detail =
            loading ? tr("pipensx/settings/checking") : std::string();
        brls::DetailCell* actions[] = {
            clearCompleted_, clearImages_, clearTorrents_,
            clearOrphanDownloads_, clearSystemInstall_, clearUnusedTickets_,
            clearTemporary_};
        for (brls::DetailCell* action : actions) {
            if (!action)
                continue;
            action->setFocusable(!loading);
            if (loading)
                action->setDetailText(detail);
        }
        if (loading && breakdown_ && breakdown_->getChildren().empty()) {
            auto* placeholder = new brls::Label();
            placeholder->setFontSize(17);
            placeholder->setTextColor(theme::textSecondary());
            placeholder->setText(detail);
            breakdown_->addView(placeholder);
        }
        if (loading && canFree_)
            canFree_->setVisibility(brls::Visibility::GONE);
    }

    void refresh() {
        if (!manager_)
            return;
        if (refreshInFlight_) {
            refreshPending_ = true;
            return;
        }
        refreshInFlight_ = true;
        setLoading(true);
        auto alive = alive_;
        DownloadManager* manager = manager_;
        brls::async([this, alive, manager] {
            const uint64_t startedUs = telemetry_enabled() ? now_us() : 0;
            ScanPayload payload = collectScan(manager);
            if (startedUs)
                telemetry_log(
                    "ui", "storage", "event=scan duration_us=%llu",
                    (unsigned long long)(now_us() - startedUs));
            brls::sync([this, alive, payload = std::move(payload)] {
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                applyScan(payload);
                if (refreshPending_) {
                    refreshPending_ = false;
                    refresh();
                } else
                    setLoading(false);
            });
        });
    }

    void rebuildRows() {
        if (!breakdown_)
            return;
        breakdown_->clearViews();
        addRow(tr("pipensx/storage/cat_downloads"), snapshot_.downloadsBytes);
        addRow(tr("pipensx/storage/cat_torrents"), snapshot_.torrentBytes);
        addRow(tr("pipensx/storage/cat_images"), snapshot_.imageCacheBytes);
        addRow(tr("pipensx/storage/cat_metadata"),
               snapshot_.metadataCacheBytes);
        addRow(tr("pipensx/storage/cat_temporary"),
               snapshot_.temporaryBytes);
        addRow(tr("pipensx/storage/cat_icons"), snapshot_.iconsBytes);
        addRow(tr("pipensx/storage/cat_other"), snapshot_.otherBytes);
    }

    void addRow(const std::string& label, uint64_t bytes) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setFocusable(false);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setMarginBottom(4);

        auto* name = new brls::Label();
        name->setSingleLine(true);
        name->setGrow(1);
        name->setFontSize(17);
        name->setTextColor(theme::textSecondary());
        name->setText(label);
        row->addView(name);

        auto* value = new brls::Label();
        value->setSingleLine(true);
        value->setFontSize(17);
        value->setTextColor(theme::textPrimary());
        value->setText(formatBytes(bytes));
        row->addView(value);

        breakdown_->addView(row);
    }

    std::string recoverableDetail(uint64_t bytes) {
        return bytes == 0 ? tr("pipensx/storage/nothing_to_recover")
                          : tr("pipensx/storage/recoverable",
                               formatBytes(bytes));
    }

    std::string completedDownloadsDetail() {
        if (!hasFinished_)
            return tr("pipensx/storage/nothing_to_recover");
        return tr("pipensx/storage/recoverable",
                  formatBytes(completedBytes_));
    }

    std::string systemInstallDetail() {
        if (!systemInstall_.available)
            return tr("pipensx/storage/system_cleanup_unavailable");
        if (systemInstall_.installLeftoverItems() == 0)
            return tr("pipensx/storage/nothing_to_recover");
        return tr("pipensx/storage/system_cleanup_detail",
                  systemInstall_.installLeftoverItems(),
                  formatBytes(systemInstall_.knownRecoverableBytes()));
    }

    std::string unusedTicketsDetail() {
        if (!systemInstall_.available || !systemInstall_.ticketsAvailable)
            return tr("pipensx/storage/system_cleanup_unavailable");
        if (systemInstall_.unusedTicketCount == 0)
            return tr("pipensx/storage/nothing_to_recover");
        return tr("pipensx/storage/unused_tickets_detail",
                  systemInstall_.unusedTicketCount);
    }

    void confirmClearCompleted() {
        if (refreshInFlight_)
            return;
        if (!hasFinished_) {
            brls::Application::notify(skippedBusy_ == 0
                ? tr("pipensx/storage/nothing_to_recover")
                : tr("pipensx/storage/clear_completed_done", size_t{0},
                     skippedBusy_));
            return;
        }
        confirm(tr("pipensx/storage/clear_completed_confirm",
                   formatBytes(completedBytes_), skippedBusy_),
                [this] { clearCompleted(); });
    }

    void confirmClearImages() {
        if (refreshInFlight_)
            return;
        confirmAction(snapshot_.imageCacheBytes, [this] { clearImages(); });
    }

    void confirmClearTorrents() {
        if (refreshInFlight_)
            return;
        confirmAction(orphanBytes_, [this] { clearTorrents(); });
    }

    void confirmClearOrphanDownloads() {
        if (refreshInFlight_)
            return;
        confirmAction(orphanDownloadBytes_,
                      [this] { clearOrphanDownloads(); });
    }

    void confirmClearSystemInstall() {
        if (refreshInFlight_)
            return;
        if (manager_->hasActiveTransfer()) {
            brls::Application::notify(
                tr("pipensx/storage/busy_system_cleanup"));
            return;
        }
        if (!systemInstall_.available) {
            brls::Application::notify(
                tr("pipensx/storage/system_cleanup_unavailable"));
            return;
        }
        if (systemInstall_.installLeftoverItems() == 0) {
            brls::Application::notify(
                tr("pipensx/storage/nothing_to_recover"));
            return;
        }
        confirm(tr("pipensx/storage/system_cleanup_confirm",
                   systemInstall_.installLeftoverItems(),
                   formatBytes(systemInstall_.knownRecoverableBytes())),
                [this] {
                    clearSystemInstall(install::SystemCleanupOptions {},
                                       false);
                });
    }

    void confirmClearUnusedTickets() {
        if (refreshInFlight_)
            return;
        if (manager_->hasActiveTransfer()) {
            brls::Application::notify(
                tr("pipensx/storage/busy_system_cleanup"));
            return;
        }
        if (!systemInstall_.available || !systemInstall_.ticketsAvailable) {
            brls::Application::notify(
                tr("pipensx/storage/system_cleanup_unavailable"));
            return;
        }
        if (systemInstall_.unusedTicketCount == 0) {
            brls::Application::notify(
                tr("pipensx/storage/nothing_to_recover"));
            return;
        }
        confirm(tr("pipensx/storage/unused_tickets_confirm",
                   systemInstall_.unusedTicketCount),
                [this] {
                    clearSystemInstall(
                        install::SystemCleanupOptions::unusedTicketsOnly(),
                        true);
                });
    }

    void confirmClearTemporary() {
        if (refreshInFlight_)
            return;
        if (manager_->hasActiveTransfer()) {
            brls::Application::notify(tr("pipensx/storage/busy_transfer"));
            return;
        }
        confirmAction(snapshot_.temporaryBytes, [this] { clearTemporary(); });
    }

    void confirmAction(uint64_t bytes, const std::function<void()>& action) {
        if (bytes == 0) {
            brls::Application::notify(
                tr("pipensx/storage/nothing_to_recover"));
            return;
        }
        confirm(tr("pipensx/storage/confirm_recover", formatBytes(bytes)),
                action);
    }

    void confirm(const std::string& message,
                 const std::function<void()>& action) {
        auto alive = alive_;
        auto* dialog = new brls::Dialog(message);
        dialog->addButton(tr("pipensx/common/clear"), [alive, action] {
            if (alive->load())
                action();
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    void clearCompleted() {
        if (refreshInFlight_)
            return;
        refreshInFlight_ = true;
        setLoading(true);
        auto alive = alive_;
        DownloadManager* manager = manager_;
        brls::async([this, alive, manager] {
            std::string error;
            ClearCompletedResult result;
            const bool ok = manager->clearCompleted(true, error, &result);
            brls::sync([this, alive, ok, result, error = std::move(error)] {
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("storage", "completed", "error=%s",
                                     error.c_str());
                    if (!error.empty())
                        brls::Application::notify(error);
                } else {
                    brls::Application::notify(
                        tr("pipensx/storage/clear_completed_done",
                           result.cleared, result.skippedBusy));
                }
                refresh();
            });
        });
    }

    void clearImages() {
        if (refreshInFlight_)
            return;
        refreshInFlight_ = true;
        setLoading(true);
        auto alive = alive_;
        GameMetadataService* metadata = metadata_;
        brls::async([this, alive, metadata] {
            std::string error;
            const bool ok = metadata->clearImageCache(error);
            brls::sync([this, alive, ok, error = std::move(error)] {
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("storage", "images", "error=%s",
                                     error.c_str());
                    brls::Application::notify(error);
                } else {
                    brls::Application::notify(tr("pipensx/storage/cleared"));
                }
                refresh();
            });
        });
    }

    void clearTorrents() {
        if (refreshInFlight_)
            return;
        refreshInFlight_ = true;
        setLoading(true);
        std::vector<DownloadTask> tasks = manager_->snapshot();
        std::vector<std::string> active;
        active.reserve(tasks.size());
        for (const DownloadTask& task : tasks)
            active.push_back(task.id);
        const std::string torrentRoot = manager_->torrentRoot();
        auto alive = alive_;
        brls::async([this, alive, torrentRoot, active = std::move(active)] {
            std::string error;
            uint64_t recovered = 0;
            const bool ok = clearOrphanTorrents(torrentRoot, active, error,
                                                recovered);
            brls::sync([this, alive, ok, error = std::move(error)] {
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("storage", "torrents", "error=%s",
                                     error.c_str());
                    brls::Application::notify(error);
                } else {
                    brls::Application::notify(tr("pipensx/storage/cleared"));
                }
                refresh();
            });
        });
    }

    void clearOrphanDownloads() {
        if (refreshInFlight_)
            return;
        refreshInFlight_ = true;
        setLoading(true);
        std::vector<DownloadTask> tasks = manager_->snapshot();
        std::vector<std::string> activeData;
        activeData.reserve(tasks.size());
        for (const DownloadTask& task : tasks)
            activeData.push_back(task.dataPath);
        const std::string downloadRoot = manager_->downloadRoot();
        auto alive = alive_;
        brls::async([this, alive, downloadRoot,
                     activeData = std::move(activeData)] {
            std::string error;
            uint64_t recovered = 0;
            const bool ok = pipensx::clearOrphanDownloads(
                downloadRoot, activeData, error, recovered);
            brls::sync([this, alive, ok, error = std::move(error)] {
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("storage", "orphan_downloads", "error=%s",
                                     error.c_str());
                    brls::Application::notify(error);
                } else {
                    brls::Application::notify(tr("pipensx/storage/cleared"));
                }
                refresh();
            });
        });
    }

    void clearSystemInstall(const install::SystemCleanupOptions& options,
                            bool ticketsOnly) {
        if (isEshopAppletMode()) {
            showFullAppOnlyDialog();
            return;
        }
        std::string gateError;
        if (!manager_->beginSystemCleanup(gateError)) {
            brls::Application::notify(
                tr("pipensx/storage/busy_system_cleanup"));
            return;
        }
        std::vector<std::string> liveTaskIds;
        for (const DownloadTask& task : manager_->snapshot())
            liveTaskIds.push_back(task.id);
        refreshInFlight_ = true;
        setLoading(true);
        auto alive = alive_;
        DownloadManager* manager = manager_;
        brls::async([this, alive, manager, options, ticketsOnly,
                     liveTaskIds = std::move(liveTaskIds)] {
            install::SystemCleanupSnapshot removed;
            std::string error;
            bool ok = false;
            try {
                ok = install::clearSystemInstallGarbage(
                    manager->rootPath(), liveTaskIds, options, removed,
                    error);
            } catch (const std::exception& e) {
                error = std::string("System cleanup failed: ") + e.what();
            } catch (...) {
                error = "System cleanup failed unexpectedly.";
            }
            manager->endSystemCleanup();
            brls::sync([this, alive, ok, removed, error, ticketsOnly] {
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("storage", "system_cleanup", "error=%s",
                                     error.c_str());
                    brls::Application::notify(error);
                } else {
                    if (ticketsOnly)
                        brls::Application::notify(tr(
                            "pipensx/storage/unused_tickets_done",
                            removed.unusedTicketCount));
                    else
                        brls::Application::notify(tr(
                            "pipensx/storage/system_cleanup_done",
                            removed.installLeftoverItems(),
                            formatBytes(removed.knownRecoverableBytes())));
                }
                refresh();
            });
        });
    }

    void clearTemporary() {
        if (refreshInFlight_)
            return;
        if (manager_->hasActiveTransfer()) {
            brls::Application::notify(tr("pipensx/storage/busy_transfer"));
            return;
        }
        refreshInFlight_ = true;
        setLoading(true);
        const std::string rootPath = manager_->rootPath();
        auto alive = alive_;
        brls::async([this, alive, rootPath] {
            std::string error;
            uint64_t recovered = 0;
            const bool ok = clearTemporaryFiles(rootPath, error, recovered);
            brls::sync([this, alive, ok, error = std::move(error)] {
                if (!alive->load())
                    return;
                refreshInFlight_ = false;
                if (!ok) {
                    diagnostic_error("storage", "temporary", "error=%s",
                                     error.c_str());
                    brls::Application::notify(error);
                } else {
                    brls::Application::notify(tr("pipensx/storage/cleared"));
                }
                refresh();
            });
        });
    }

    DownloadManager* manager_;
    GameMetadataService* metadata_;
    std::shared_ptr<std::atomic<bool>> alive_;
    StorageMeter* meter_ = nullptr;
    brls::Box* breakdown_ = nullptr;
    brls::DetailCell* clearCompleted_ = nullptr;
    brls::DetailCell* clearImages_ = nullptr;
    brls::DetailCell* clearTorrents_ = nullptr;
    brls::DetailCell* clearOrphanDownloads_ = nullptr;
    brls::DetailCell* clearSystemInstall_ = nullptr;
    brls::DetailCell* clearUnusedTickets_ = nullptr;
    brls::DetailCell* clearTemporary_ = nullptr;
    brls::Label* canFree_ = nullptr;
    StorageBreakdown snapshot_;
    uint64_t completedBytes_ = 0;
    uint64_t orphanBytes_ = 0;
    uint64_t orphanDownloadBytes_ = 0;
    size_t skippedBusy_ = 0;
    install::SystemCleanupSnapshot systemInstall_;
    bool hasFinished_ = false;
    bool refreshInFlight_ = false;
    bool refreshPending_ = false;
};

// --- System: update check, diagnostics, factory reset ---------------------

class SystemPanel : public SettingsPanel {
public:
    SystemPanel(AppSettings* settings, DownloadManager* manager,
                CatalogService* catalog, GameMetadataService* metadata,
                InstalledTitleService* installed, UpdateService* updater,
                std::shared_ptr<std::atomic<bool>> alive,
                std::function<void()> onReset)
        : settings_(settings), manager_(manager), catalog_(catalog),
          metadata_(metadata), installed_(installed), updater_(updater),
          alive_(std::move(alive)), onReset_(std::move(onReset)) {
        addSection(content_, tr("pipensx/settings/section_updates"));
        updateAction_ = actionCell(tr("pipensx/settings/check_update_now"),
            tr("pipensx/settings/check_update_detail", PIPENSX_VERSION),
            [this] { checkForUpdateNow(); });
        if (updater_ && updater_->checkCompleted())
            markUpdateChecked();
        content_->addView(updateAction_);

        addSection(content_, tr("pipensx/settings/section_diagnostics"));
        addNote(content_, tr("pipensx/settings/diagnostics_note"));
        extendedTelemetry_ = new brls::BooleanCell();
        extendedTelemetry_->init(tr("pipensx/settings/extended_telemetry"),
            settings_->get().extendedTelemetry,
            [this](bool enabled) {
                AppSettingsData values = settings_->get();
                bool previous = values.extendedTelemetry;
                values.extendedTelemetry = enabled;
                if (!persistSettings(settings_, values,
                                     "extended_telemetry")) {
                    extendedTelemetry_->setOn(previous, false);
                    return;
                }
                telemetry_set_enabled(enabled ? 1 : 0);
                brls::Application::notify(enabled
                    ? tr("pipensx/settings/telemetry_on")
                    : tr("pipensx/settings/telemetry_off"));
            });
        content_->addView(extendedTelemetry_);

        content_->addView(actionCell(tr("pipensx/settings/capture_snapshot"),
            tr("pipensx/settings/capture_snapshot_detail"),
            [this] { captureSnapshot(); }));
        content_->addView(actionCell(tr("pipensx/settings/clear_log"),
            tr("pipensx/settings/clear_log_detail"),
            [this] { confirmClearLog(); }));

        auto* path = new brls::Label();
        path->setText(tr("pipensx/settings/log_path", LogPath));
        path->setFontSize(15);
        path->setTextColor(theme::textTertiary());
        path->setMarginTop(10);
        content_->addView(path);

        addSection(content_, tr("pipensx/settings/section_reset"));
        content_->addView(actionCell(tr("pipensx/settings/reset"),
            tr("pipensx/settings/reset_detail"),
            [this] { confirmReset(); }));
    }

    void applyValues() override {
        const AppSettingsData& values = settings_->get();
        extendedTelemetry_->setOn(values.extendedTelemetry, false);
        telemetry_set_enabled(values.extendedTelemetry ? 1 : 0);
    }

private:
    void checkForUpdateNow() {
        if (!updater_ || updateInFlight_)
            return;
        if (updater_->stagedReady()) {
            promptPendingInstall();
            return;
        }
        updateInFlight_ = true;
        updateAction_->setDetailText(tr("pipensx/settings/checking"));
        auto alive = alive_;
        UpdateService* updater = updater_;
        updater->checkAsync([this, alive](UpdateCheckResult result) {
            brls::sync([this, alive, result = std::move(result)]() mutable {
                if (!alive->load())
                    return;
                updateInFlight_ = false;
                markUpdateChecked();
                if (!result.ok) {
                    updateAction_->setDetailText(
                        tr("pipensx/settings/check_failed"));
                    diagnostic_error("update", "check", "error=%s",
                                     result.error.c_str());
                    brls::Application::notify(result.error);
                    return;
                }
                if (!result.updateAvailable) {
                    updateAction_->setDetailText(
                        tr("pipensx/settings/up_to_date"));
                    brls::Application::notify(
                        tr("pipensx/settings/up_to_date_notify"));
                    return;
                }
                updateAction_->setDetailText(
                    tr("pipensx/settings/version_detail",
                       result.release.version));
                confirmInstallUpdate(std::move(result.release));
            });
        });
    }

    void promptPendingInstall() {
        auto* dialog = new brls::Dialog(
            tr("pipensx/settings/update_pending_install"));
        dialog->addButton(tr("pipensx/settings/install_and_restart"), [this] {
#ifdef __SWITCH__
            if (!envHasNextLoad()) {
                brls::Application::notify(
                    tr("pipensx/settings/update_no_restart"));
                return;
            }
            const std::string helper = updater_->helperPath();
            const std::string arguments =
                "\"" + helper + "\" --finish-update \"" + updater_->targetPath() + "\"";
            const Result result = envSetNextLoad(helper.c_str(),
                                                 arguments.c_str());
            if (R_FAILED(result)) {
                diagnostic_error("update", "restart", "result=0x%08x",
                                 result);
                brls::Application::notify(
                    tr("pipensx/settings/update_restart_failed"));
                return;
            }
#endif
            brls::Application::quit();
        });
        dialog->addButton(tr("pipensx/common/later"), [] {});
        dialog->open();
    }

    void confirmInstallUpdate(ReleaseInfo release) {
        auto* dialog = new brls::Dialog(
            tr("pipensx/settings/update_available", release.version));
        dialog->addButton(tr("pipensx/settings/install_and_restart"),
                          [this, release = std::move(release)] {
            installUpdate(release);
        });
        dialog->addButton(tr("pipensx/common/later"), [] {});
        dialog->open();
    }

    void markUpdateChecked() {
        updateAction_->setTextColor(theme::accent());
        updateAction_->setDetailTextColor(theme::accent());
    }

    void installUpdate(const ReleaseInfo& release) {
        if (updateInFlight_ || !updater_)
            return;
        updateInFlight_ = true;
        updateAction_->setDetailText(tr("pipensx/settings/downloading"));
        auto alive = alive_;
        UpdateService* updater = updater_;
        auto lastPercent = std::make_shared<std::atomic<int>>(-1);
        updater->onInstallProgress(
            [this, alive, lastPercent](uint64_t received, uint64_t total) {
                const int percent =
                    static_cast<int>((received * 100) / total);
                if (lastPercent->exchange(percent) == percent)
                    return;
                brls::sync([this, alive, percent] {
                    if (!alive->load())
                        return;
                    updateAction_->setDetailText(
                        tr("pipensx/settings/downloading_percent", percent));
                });
            });
        updater->installAsync(release, [this, alive](bool installed,
                                                       std::string error) {
            brls::sync([this, alive, installed, error = std::move(error)] {
                if (!alive->load())
                    return;
                updateInFlight_ = false;
                if (!installed) {
                    updateAction_->setDetailText(
                        tr("pipensx/settings/install_failed"));
                    diagnostic_error("update", "install", "error=%s",
                                     error.c_str());
                    brls::Application::notify(error);
                    return;
                }
                updateAction_->setDetailText(
                    tr("pipensx/settings/restart_required"));
#ifdef __SWITCH__
                if (!envHasNextLoad()) {
                    brls::Application::notify(
                        tr("pipensx/settings/update_no_restart"));
                    return;
                }
                const std::string helper = updater_->helperPath();
                const std::string arguments =
                    "\"" + helper + "\" --finish-update \"" + updater_->targetPath() + "\"";
                const Result result = envSetNextLoad(helper.c_str(),
                                                     arguments.c_str());
                if (R_FAILED(result)) {
                    diagnostic_error("update", "restart", "result=0x%08x",
                                     result);
                    brls::Application::notify(
                        tr("pipensx/settings/update_restart_failed"));
                    return;
                }
#endif
                auto* dialog = new brls::Dialog(
                    tr("pipensx/settings/update_close_body"));
                dialog->setCancelable(false);
                dialog->addButton(tr("pipensx/settings/update_close_button"),
                                  [] { brls::Application::quit(); });
                dialog->open();
            });
        });
    }

    void captureSnapshot() {
        writeSystemSnapshot(manager_, catalog_, metadata_, installed_,
                            "manual");
        brls::Application::notify(tr("pipensx/settings/snapshot_written"));
    }

    void confirmClearLog() {
        auto* dialog = new brls::Dialog(
            tr("pipensx/settings/clear_log_question"));
        dialog->addButton(tr("pipensx/settings/clear_log"), [] {
            if (!clearApplicationLog())
                brls::Application::notify(
                    tr("pipensx/settings/clear_log_failed"));
            else
                brls::Application::notify(
                    tr("pipensx/settings/clear_log_done"));
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    // Factory reset. Every panel re-syncs through the hub's onReset callback
    // (the old Advanced page's applyOwnValues + SettingsView::applyValues).
    void confirmReset() {
        auto* dialog = new brls::Dialog(
            tr("pipensx/settings/reset_question"));
        dialog->addButton(tr("pipensx/settings/reset_action"), [this] {
            std::string error;
            if (!settings_->reset(error)) {
                diagnostic_error("settings", "reset", "error=%s",
                                 error.c_str());
                brls::Application::notify(error);
                return;
            }
            if (onReset_)
                onReset_();
            brls::Application::notify(tr("pipensx/settings/reset_done"));
        });
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->open();
    }

    AppSettings* settings_;
    DownloadManager* manager_;
    CatalogService* catalog_;
    GameMetadataService* metadata_;
    InstalledTitleService* installed_;
    UpdateService* updater_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::function<void()> onReset_;
    brls::BooleanCell* extendedTelemetry_ = nullptr;
    brls::DetailCell* updateAction_ = nullptr;
    bool updateInFlight_ = false;
};

}  // namespace pipensx::ui
