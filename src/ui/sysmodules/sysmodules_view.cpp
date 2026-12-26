#include "sysmodules_view.hpp"

#include "app/eshop_override_service.hpp"
#include "ui/common/stick_scrolling_frame.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <utility>

namespace pipensx::ui {
namespace {

constexpr uint64_t kKiB = 1024ULL;
constexpr uint64_t kMiB = 1024ULL * 1024ULL;

std::string formatRamShort(uint64_t bytes) {
    char buf[32];
    if (bytes == 0)
        return "0 MB";
    if (bytes >= kMiB) {
        const double mb = static_cast<double>(bytes) / static_cast<double>(kMiB);
        std::snprintf(buf, sizeof(buf), mb >= 100.0 ? "%.0f MB" : "%.1f MB", mb);
        return buf;
    }
    const double kb = static_cast<double>(bytes) / static_cast<double>(kKiB);
    std::snprintf(buf, sizeof(buf), "%.0f KB", kb);
    return buf;
}

const char* categoryLabelKey(SysmoduleCategory cat) {
    switch (cat) {
        case SysmoduleCategory::Native:      return "pipensx/sysmods/cat_native";
        case SysmoduleCategory::System:      return "pipensx/sysmods/cat_system";
        case SysmoduleCategory::Performance: return "pipensx/sysmods/cat_performance";
        case SysmoduleCategory::Controllers: return "pipensx/sysmods/cat_controllers";
        case SysmoduleCategory::Network:     return "pipensx/sysmods/cat_network";
        case SysmoduleCategory::Media:       return "pipensx/sysmods/cat_media";
        case SysmoduleCategory::Other:       return "pipensx/sysmods/cat_other";
    }
    return "pipensx/sysmods/cat_other";
}

const char* filterLabelKey(SysmoduleFilter filter) {
    switch (filter) {
        case SysmoduleFilter::All:       return "pipensx/sysmods/filter_all";
        case SysmoduleFilter::Installed: return "pipensx/sysmods/filter_installed";
        case SysmoduleFilter::Catalog:   return "pipensx/sysmods/filter_catalog";
    }
    return "pipensx/sysmods/filter_all";
}

std::string activeUiLang() {
    return preferCatalogNativeText() ? "ru" : "en";
}

NVGcolor freeRamHealthColor(uint64_t freeBytes) {
    if (freeBytes >= 8ULL * kMiB)
        return theme::success();
    if (freeBytes >= 4ULL * kMiB)
        return theme::warning();
    return theme::error();
}

// ---------------------------------------------------------------------------
// Visual primitives (100% theme-token driven, zero hardcoded nvgRGB literals)
// ---------------------------------------------------------------------------

class StatusDot : public brls::View {
public:
    explicit StatusDot(float diameter = 10.0f) : diameter_(diameter) {
        setWidth(diameter);
        setHeight(diameter);
        setShrink(0);
        setAlignSelf(brls::AlignSelf::CENTER);
        setFocusable(false);
    }

    void setColor(NVGcolor c, bool hollow = false) {
        color_ = c;
        hollow_ = hollow;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        const float r = std::min(width, height) * 0.5f;
        const float cx = x + width * 0.5f;
        const float cy = y + height * 0.5f;
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, hollow_ ? std::max(1.0f, r - 0.75f) : r);
        if (hollow_) {
            nvgFillColor(vg, a(theme::meterTrack()));
            nvgFill(vg);
            nvgStrokeWidth(vg, 1.25f);
            nvgStrokeColor(vg, a(theme::meterBorder()));
            nvgStroke(vg);
        } else {
            nvgFillColor(vg, a(color_));
            nvgFill(vg);
        }
    }

private:
    float diameter_ = 10.0f;
    NVGcolor color_ = theme::textTertiary();
    bool hollow_ = false;
};

class AccentRailBar : public brls::View {
public:
    AccentRailBar() {
        setWidth(4.0f);
        setHeight(30.0f);
        setAlignSelf(brls::AlignSelf::CENTER);
        setFocusable(false);
        setMarginLeft(6.0f);
        setMarginRight(10.0f);
    }

    void setActive(bool active) { active_ = active; }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        if (!active_)
            return;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 2.0f);
        nvgFillColor(vg, a(theme::accent()));
        nvgFill(vg);
    }

private:
    bool active_ = false;
};

class SysRamBar : public brls::View {
public:
    SysRamBar() {
        setFocusable(false);
        setHeight(16.0f);
        setShrink(0);
    }

    void setData(uint64_t total,
                 uint64_t osBase,
                 uint64_t nativeBytes,
                 uint64_t otherModsBytes,
                 uint64_t previewBytes,
                 bool previewOverflow) {
        total_ = total;
        osBase_ = osBase;
        nativeBytes_ = nativeBytes;
        otherModsBytes_ = otherModsBytes;
        previewBytes_ = previewBytes;
        previewOverflow_ = previewOverflow;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        if (width <= 1.0f || height <= 1.0f)
            return;

        const float radius = std::min(theme::kRadiusSmall, height * 0.5f);

        // Background track = Free System RAM
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, radius);
        nvgFillColor(vg, a(theme::meterTrack()));
        nvgFill(vg);

        if (total_ > 0) {
            const uint64_t used = std::min(total_, osBase_ + nativeBytes_ + otherModsBytes_);
            const bool overflowScale =
                previewOverflow_ && previewBytes_ > 0 &&
                previewBytes_ <= std::numeric_limits<uint64_t>::max() - used;
            const uint64_t denom = overflowScale ? (used + previewBytes_) : total_;
            const double scale = static_cast<double>(width) / static_cast<double>(denom);

            struct Slice {
                uint64_t bytes;
                NVGcolor color;
            };
            Slice slices[4] = {
                {osBase_, theme::textTertiary()},
                {nativeBytes_, theme::accent()},
                {otherModsBytes_, theme::success()},
                {previewBytes_, previewOverflow_ ? theme::error() : theme::warning()},
            };

            float cursor = 0.0f;
            float prevEnd = 0.0f;
            int drawn = 0;
            for (const Slice& s : slices) {
                if (s.bytes == 0 || cursor >= width)
                    continue;
                float w = static_cast<float>(static_cast<double>(s.bytes) * scale);
                if (w < 3.0f)
                    w = 3.0f;
                w = std::min(w, width - cursor);
                if (w <= 0.0f)
                    continue;

                const bool roundLeft = (drawn == 0);
                const bool roundRight = (cursor + w >= width - 0.5f);
                const float rL = roundLeft ? std::min(radius, w * 0.5f) : 0.0f;
                const float rR = roundRight ? std::min(radius, w * 0.5f) : 0.0f;
                nvgBeginPath(vg);
                nvgRoundedRectVarying(vg, x + cursor, y, w, height, rL, rR, rR, rL);
                nvgFillColor(vg, a(s.color));
                nvgFill(vg);

                if (drawn > 0 && prevEnd >= 3.0f && w >= 3.0f) {
                    nvgBeginPath(vg);
                    nvgRect(vg, x + cursor - 1.0f, y, 2.0f, height);
                    nvgFillColor(vg, a(theme::meterTrack()));
                    nvgFill(vg);
                }

                cursor += w;
                prevEnd = w;
                ++drawn;
            }

            if (overflowScale) {
                const float markerX =
                    x + static_cast<float>(static_cast<double>(total_) * scale);
                if (markerX > x + 3.0f && markerX < x + width - 3.0f) {
                    nvgBeginPath(vg);
                    nvgRect(vg, markerX - 1.0f, y, 2.0f, height);
                    nvgFillColor(vg, a(theme::textPrimary()));
                    nvgFill(vg);
                }
            }
        }

        const bool failing = previewOverflow_ && previewBytes_ > 0;
        const float stroke = failing ? 2.0f : 1.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x + stroke * 0.5f, y + stroke * 0.5f,
                       width - stroke, height - stroke, radius);
        nvgStrokeWidth(vg, stroke);
        nvgStrokeColor(vg, a(failing ? theme::error() : theme::meterBorder()));
        nvgStroke(vg);
    }

private:
    uint64_t total_ = 0;
    uint64_t osBase_ = 0;
    uint64_t nativeBytes_ = 0;
    uint64_t otherModsBytes_ = 0;
    uint64_t previewBytes_ = 0;
    bool previewOverflow_ = false;
};

class PlateCard : public brls::Box {
public:
    explicit PlateCard(brls::Axis axis = brls::Axis::COLUMN)
        : brls::Box(axis) {
        setCornerRadius(theme::kRadiusMedium);
        setHighlightCornerRadius(theme::kRadiusMedium);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (theme::isCustom()) {
            theme::drawPlate(vg, x, y, width, height, getCornerRadius(), isFocused());
        } else {
            nvgSave(vg);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x, y, width, height, getCornerRadius());
            nvgFillColor(vg, a(isFocused() ? theme::sidebarActive() : theme::panel()));
            nvgFill(vg);
            nvgStrokeWidth(vg, 1.0f);
            nvgStrokeColor(vg, a(isFocused() ? theme::accent() : theme::track()));
            nvgStroke(vg);
            nvgRestore(vg);
        }
        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }
};

// ---------------------------------------------------------------------------
// Sysmodule Detail Activity (pushActivity on A)
// ---------------------------------------------------------------------------

struct SysInstallJob {
    std::atomic<bool> alive{true};
    std::atomic<bool> cancelled{false};
    std::atomic<uint64_t> received{0};
    std::atomic<uint64_t> total{0};
    std::mutex stageMutex;
    std::string stage;
};

class SysmoduleDetailView : public brls::Box {
public:
    SysmoduleDetailView(SysmoduleInfo info,
                        SystemMemorySnapshot memory,
                        std::shared_ptr<SysmoduleManager> manager,
                        AppSettings* settings,
                        std::function<void()> onMutated)
        : brls::Box(brls::Axis::ROW),
          info_(std::move(info)),
          memory_(memory),
          manager_(std::move(manager)),
          settings_(settings),
          onMutated_(std::move(onMutated)),
          job_(std::make_shared<SysInstallJob>()) {
        setGrow(1);
        setPadding(24, 36, 24, 36);

        // --- Left action & RAM summary rail ---
        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidth(332);
        left->setShrink(0);
        left->setMarginRight(28);

        auto* summaryCard = new PlateCard(brls::Axis::COLUMN);
        summaryCard->setPadding(16, 18, 16, 18);
        summaryCard->setMarginBottom(16);
        summaryCard->setFocusable(false);

        auto* statusRow = new brls::Box(brls::Axis::ROW);
        statusRow->setAlignItems(brls::AlignItems::CENTER);
        statusRow->setMarginBottom(10);
        statusDot_ = new StatusDot(12.0f);
        statusDot_->setMarginRight(10);
        statusRow->addView(statusDot_);
        statusHeadline_ = new brls::Label();
        statusHeadline_->setFontSize(theme::kFontBody);
        statusHeadline_->setSingleLine(true);
        statusHeadline_->setGrow(1);
        statusRow->addView(statusHeadline_);
        summaryCard->addView(statusRow);

        ramSummary_ = new brls::Label();
        ramSummary_->setFontSize(theme::kFontCaption);
        ramSummary_->setTextColor(theme::textSecondary());
        ramSummary_->setSingleLine(false);
        summaryCard->addView(ramSummary_);
        left->addView(summaryCard);

        installBtn_ = makeButton(left, tr("pipensx/common/install"), true,
                                 [this] { onInstallClicked(); });
        installBtn_->setHeight(54);

        liveBtn_ = makeButton(left, tr("pipensx/sysmods/action_start"), false,
                              [this] { onToggleLive(); });
        bootBtn_ = makeButton(left, tr("pipensx/sysmods/autostart_on"), false,
                              [this] { onToggleBoot(); });
        if (info_.bundledNative && settings_) {
            nativeBgBtn_ = makeButton(left, "", false,
                                      [this] { onToggleNativeBg(); });
            eshopOverrideBtn_ = makeButton(left, "", false,
                                           [this] { onToggleEshopOverride(); });
        }
        uninstallBtn_ = makeButton(left, tr("pipensx/installed/uninstall_action"), false,
                                   [this] { onUninstallClicked(); });
        cancelBtn_ = makeButton(left, tr("pipensx/common/cancel"), false, [this] {
            job_->cancelled.store(true);
            progressLabel_->setText(tr("pipensx/homebrew/cancelling"));
        });
        cancelBtn_->setVisibility(brls::Visibility::GONE);

        progressLabel_ = new brls::Label();
        progressLabel_->setFontSize(theme::kFontCaption);
        progressLabel_->setTextColor(theme::textSecondary());
        progressLabel_->setSingleLine(false);
        progressLabel_->setMarginTop(8);
        progressLabel_->setVisibility(brls::Visibility::GONE);
        left->addView(progressLabel_);

        addView(left);

        // --- Right details pane ---
        auto* content = new brls::Box(brls::Axis::COLUMN);
        content->setPadding(4, 24, 24, 8);

        auto* title = new brls::Label();
        title->setText(info_.name);
        title->setFontSize(theme::kFontTitle);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(false);
        title->setMarginBottom(6);
        content->addView(title);

        auto* meta = new brls::Label();
        std::string metaText = info_.author;
        if (!info_.installedVersion.empty())
            metaText += " · " + info_.installedVersion;
        else if (!info_.catalogVersion.empty())
            metaText += " · " + info_.catalogVersion;
        metaText += " · " + tr(categoryLabelKey(info_.category));
        meta->setText(metaText);
        meta->setFontSize(theme::kFontSmall);
        meta->setTextColor(theme::textSecondary());
        meta->setMarginBottom(18);
        content->addView(meta);

        auto* desc = new brls::Label();
        desc->setText(info_.localizedDescription(activeUiLang()));
        desc->setFontSize(theme::kFontBody);
        desc->setTextColor(theme::textPrimary());
        desc->setSingleLine(false);
        desc->setMarginBottom(20);
        content->addView(desc);

        // Technical specifications card
        auto* specCard = new PlateCard(brls::Axis::COLUMN);
        specCard->setPadding(16, 18, 16, 18);
        specCard->setMarginBottom(16);
        specCard->setFocusable(false);

        addSpecRow(specCard, tr("pipensx/sysmods/detail_tid"), info_.titleId);
        addSpecRow(specCard, tr("pipensx/sysmods/detail_source"),
                   info_.bundledNative
                       ? tr("pipensx/sysmods/source_bundled")
                       : (!info_.githubRepo.empty()
                              ? ("github.com/" + info_.githubRepo)
                              : tr("pipensx/sysmods/source_local")));
        addSpecRow(specCard, tr("pipensx/sysmods/detail_mode"),
                   info_.requiresReboot
                       ? tr("pipensx/sysmods/mode_reboot")
                       : tr("pipensx/sysmods/mode_live"));

        std::string ramDetail;
        if (info_.transientBootOnly) {
            ramDetail = tr("pipensx/sysmods/ram_boot_only");
        } else {
            const uint64_t eff = info_.effectiveRamBytes();
            if (info_.measuredExefsBytes > 0 && info_.measuredExefsBytes == eff) {
                ramDetail = formatRamShort(eff) + " (exefs)";
            } else {
                ramDetail = "~" + formatRamShort(eff);
                if (info_.measuredExefsBytes > 0)
                    ramDetail += " (exefs " + formatRamShort(info_.measuredExefsBytes) + ")";
            }
        }
        addSpecRow(specCard, tr("pipensx/sysmods/detail_ram"), ramDetail);

        if (info_.bundledNative) {
            nativeDetailRow_ = addSpecRow(specCard,
                                          tr("pipensx/native_install/status_row"),
                                          "-");
            eshopDetailRow_ = addSpecRow(specCard,
                                         tr("pipensx/eshop/override_cell"),
                                         "-");
        }
        content->addView(specCard);

        auto* note = new brls::Label();
        note->setText(info_.bundledNative
                          ? tr("pipensx/native_install/section_hint")
                          : tr("pipensx/sysmods/detail_note"));
        note->setFontSize(theme::kFontCaption);
        note->setTextColor(theme::textTertiary());
        note->setSingleLine(false);
        content->addView(note);

        auto* scroll = new StickScrollingFrame();
        scroll->setGrow(1);
        scroll->setShrink(1);
        scroll->setMinWidth(0);
        scroll->setContentView(content);
        addView(scroll);

        pollTimer_.setCallback([this] { pollProgress(); });
        refreshControls();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        pollTimer_.start(150);
        if (info_.bundledNative) {
            auto job = job_;
            brls::async([this, job] {
                EshopOverrideService eshopSvc;
                EshopOverrideStatus st = eshopSvc.inspect();
                brls::sync([this, job, st = std::move(st)]() mutable {
                    if (!job->alive.load())
                        return;
                    eshopStatus_ = std::move(st);
                    eshopStatusLoaded_ = true;
                    refreshControls();
                });
            });
        }
    }

    void willDisappear(bool resetState) override {
        pollTimer_.stop();
        brls::Box::willDisappear(resetState);
    }

    void dismiss(std::function<void()> callback) override {
        brls::Application::popActivity(brls::TransitionAnimation::NONE, std::move(callback));
    }

    ~SysmoduleDetailView() override {
        pollTimer_.stop();
        job_->alive.store(false);
        job_->cancelled.store(true);
    }

private:
    theme::Button* makeButton(brls::Box* parent,
                              const std::string& text,
                              bool primary,
                              std::function<void()> onClick) {
        auto* btn = new theme::Button();
        btn->setText(text);
        btn->setHeight(46);
        btn->setShrink(0);
        btn->setMarginBottom(10);
        if (primary)
            btn->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        btn->registerClickAction([fn = std::move(onClick)](brls::View*) {
            fn();
            return true;
        });
        parent->addView(btn);
        return btn;
    }

    brls::Label* addSpecRow(brls::Box* parent,
                            const std::string& key,
                            const std::string& value) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setMarginBottom(8);
        row->setFocusable(false);

        auto* k = new brls::Label();
        k->setText(key);
        k->setFontSize(theme::kFontCaption);
        k->setTextColor(theme::textSecondary());
        k->setSingleLine(true);
        k->setMarginRight(12);
        row->addView(k);

        auto* v = new brls::Label();
        v->setText(value);
        v->setFontSize(theme::kFontCaption);
        v->setTextColor(theme::textPrimary());
        v->setSingleLine(true);
        row->addView(v);

        parent->addView(row);
        return v;
    }

    brls::View* firstVisibleControl() const {
        brls::View* candidates[] = {installBtn_, liveBtn_, bootBtn_, nativeBgBtn_, eshopOverrideBtn_, uninstallBtn_, cancelBtn_};
        for (brls::View* v : candidates) {
            if (v && v->getVisibility() == brls::Visibility::VISIBLE && v->isFocusable())
                return v;
        }
        return nullptr;
    }

    void setControlVisible(brls::View* ctrl, bool visible) {
        if (!ctrl)
            return;
        const bool wasVisible = ctrl->getVisibility() == brls::Visibility::VISIBLE;
        if (wasVisible == visible)
            return;
        const bool hadFocus = !visible && viewContains(ctrl, brls::Application::getCurrentFocus());
        ctrl->setVisibility(visible ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        if (hadFocus) {
            if (brls::View* fb = firstVisibleControl())
                brls::Application::giveFocus(fb);
        }
    }

    void refreshControls() {
        // Status headline & dot
        if (info_.running) {
            statusDot_->setColor(theme::success());
            statusHeadline_->setText(tr("pipensx/sysmods/state_running"));
            statusHeadline_->setTextColor(theme::success());
        } else if (info_.installed && info_.transientBootOnly) {
            statusDot_->setColor(theme::success());
            statusHeadline_->setText(tr("pipensx/sysmods/state_boot_active"));
            statusHeadline_->setTextColor(theme::success());
        } else if (info_.installed && info_.bootEnabled) {
            statusDot_->setColor(theme::warning());
            statusHeadline_->setText(tr("pipensx/sysmods/state_autostart"));
            statusHeadline_->setTextColor(theme::warning());
        } else if (info_.installed) {
            statusDot_->setColor(theme::textTertiary());
            statusHeadline_->setText(tr("pipensx/sysmods/state_stopped"));
            statusHeadline_->setTextColor(theme::textSecondary());
        } else {
            statusDot_->setColor(theme::accent(), true);
            statusHeadline_->setText(tr("pipensx/sysmods/state_not_installed"));
            statusHeadline_->setTextColor(theme::textSecondary());
        }

        // RAM summary text
        if (memory_.available && memory_.system.valid) {
            const uint64_t modRam = info_.effectiveRamBytes();
            std::string txt = tr("pipensx/sysmods/ram_pool_free",
                                 formatRamShort(memory_.system.freeBytes),
                                 formatRamShort(memory_.system.totalBytes));
            if (!info_.running && modRam > 0) {
                if (modRam > memory_.system.freeBytes) {
                    txt += "\n" + tr("pipensx/sysmods/ram_warning_exceeds",
                                     formatRamShort(modRam));
                    ramSummary_->setTextColor(theme::error());
                } else {
                    txt += "\n" + tr("pipensx/sysmods/ram_after_enable",
                                     formatRamShort(memory_.system.freeBytes - modRam));
                    ramSummary_->setTextColor(theme::textSecondary());
                }
            } else {
                ramSummary_->setTextColor(theme::textSecondary());
            }
            ramSummary_->setText(txt);
        } else {
            ramSummary_->setText(info_.transientBootOnly
                                     ? tr("pipensx/sysmods/ram_boot_only")
                                     : tr("pipensx/sysmods/ram_est_only",
                                          formatRamShort(info_.effectiveRamBytes())));
            ramSummary_->setTextColor(theme::textSecondary());
        }

        if (nativeDetailRow_) {
            if (!info_.installed) {
                nativeDetailRow_->setText(tr("pipensx/native_install/status_not_installed"));
                nativeDetailRow_->setTextColor(theme::textSecondary());
            } else if (info_.nativeLive.reachable) {
                const bool hasTs = info_.nativeLive.torrserverOk;
                if (info_.updateAvailable) {
                    nativeDetailRow_->setText(tr("pipensx/sysmods/native_status_update"));
                    nativeDetailRow_->setTextColor(theme::warning());
                } else {
                    nativeDetailRow_->setText(tr(
                        hasTs ? "pipensx/sysmods/native_status_ready_both"
                              : "pipensx/sysmods/native_status_ready_unx"));
                    nativeDetailRow_->setTextColor(theme::success());
                }
            } else if (info_.running) {
                nativeDetailRow_->setText(tr("pipensx/sysmods/native_running_no_http"));
                nativeDetailRow_->setTextColor(theme::warning());
            } else {
                nativeDetailRow_->setText(tr("pipensx/native_install/status_stopped"));
                nativeDetailRow_->setTextColor(theme::warning());
            }
        }

        if (eshopDetailRow_) {
            if (!eshopStatusLoaded_) {
                eshopDetailRow_->setText(tr("pipensx/settings/checking"));
                eshopDetailRow_->setTextColor(theme::textSecondary());
            } else if (!info_.installed) {
                eshopDetailRow_->setText(tr("pipensx/eshop/need_native_short"));
                eshopDetailRow_->setTextColor(theme::textSecondary());
            } else if (eshopStatus_.updateAvailable) {
                eshopDetailRow_->setText(tr("pipensx/native_install/update_available"));
                eshopDetailRow_->setTextColor(theme::warning());
            } else if (eshopStatus_.fullyInstalled()) {
                eshopDetailRow_->setText(
                    tr("pipensx/eshop/status_active", eshopStatus_.targetTitleId));
                eshopDetailRow_->setTextColor(theme::success());
            } else {
                eshopDetailRow_->setText(tr("pipensx/native_install/not_installed"));
                eshopDetailRow_->setTextColor(theme::textSecondary());
            }
        }

        // Action buttons
        const bool showInstall = !busy_ && info_.inCatalog;
        if (installBtn_) {
            if (!info_.installed)
                installBtn_->setText(tr("pipensx/common/install"));
            else if (info_.updateAvailable)
                installBtn_->setText(tr("pipensx/sysmods/action_update"));
            else if (info_.incomplete)
                installBtn_->setText(tr("pipensx/native_install/repair_cell"));
            else
                installBtn_->setText(tr("pipensx/homebrew/reinstall"));
            setControlVisible(installBtn_, showInstall);
        }

        const bool showLive =
            !busy_ && info_.installed && !info_.protectedFromStop &&
            (!info_.requiresReboot || (info_.bundledNative && info_.running &&
                                       !info_.nativeLive.activeStreams));
        if (liveBtn_) {
            liveBtn_->setText(info_.running ? tr("pipensx/sysmods/action_stop")
                                            : tr("pipensx/sysmods/action_start"));
            setControlVisible(liveBtn_, showLive);
        }

        const bool showBoot = !busy_ && info_.installed;
        if (bootBtn_) {
            bootBtn_->setText(info_.bootEnabled ? tr("pipensx/sysmods/autostart_on")
                                                : tr("pipensx/sysmods/autostart_off"));
            setControlVisible(bootBtn_, showBoot);
        }

        if (nativeBgBtn_ && settings_) {
            const bool on = settings_->get().nativeBackgroundInstall;
            nativeBgBtn_->setText(on ? tr("pipensx/sysmods/native_bg_on")
                                     : tr("pipensx/sysmods/native_bg_off"));
            setControlVisible(nativeBgBtn_, !busy_);
        }

        if (eshopOverrideBtn_) {
            if (eshopStatus_.updateAvailable) {
                eshopOverrideBtn_->setText(tr("pipensx/eshop/update_cell"));
            } else if (eshopStatus_.fullyInstalled()) {
                eshopOverrideBtn_->setText(tr("pipensx/eshop/remove_cell"));
            } else {
                eshopOverrideBtn_->setText(tr("pipensx/eshop/override_cell"));
            }
            setControlVisible(eshopOverrideBtn_, !busy_ && info_.installed);
        }

        setControlVisible(uninstallBtn_, !busy_ && info_.installed);
        setControlVisible(cancelBtn_, busy_ && !info_.bundledNative);
    }

    void pollProgress() {
        if (!busy_ || job_->cancelled.load())
            return;
        std::string stage;
        {
            std::lock_guard<std::mutex> lock(job_->stageMutex);
            stage = job_->stage;
        }
        const uint64_t rec = job_->received.load();
        const uint64_t tot = job_->total.load();
        std::string text;
        if (stage == "resolving") {
            text = tr("pipensx/sysmods/stage_resolving");
        } else if (stage == "downloading") {
            if (tot > 0) {
                const int pct = static_cast<int>(std::min<uint64_t>(100, (rec * 100ULL) / tot));
                text = tr("pipensx/homebrew/downloading", pct);
            } else {
                text = tr("pipensx/sysmods/stage_downloading_bytes", formatRamShort(rec));
            }
        } else if (stage == "extracting") {
            text = tr("pipensx/homebrew/installing");
        } else {
            text = tr("pipensx/native_install/working");
        }
        progressLabel_->setText(text);
        progressLabel_->setVisibility(brls::Visibility::VISIBLE);
    }

    void reloadSingle() {
        const std::string tid = info_.titleId;
        auto job = job_;
        auto mgr = manager_;
        brls::async([this, job, mgr, tid] {
            SystemMemorySnapshot mem = mgr->queryMemory();
            auto list = mgr->scan(true);
            SysmoduleInfo updated = info_;
            for (const auto& item : list) {
                if (item.titleId == tid) {
                    updated = item;
                    break;
                }
            }
            EshopOverrideStatus eshopSt;
            if (info_.bundledNative) {
                EshopOverrideService eshopSvc;
                eshopSt = eshopSvc.inspect();
            }
            brls::sync([this, job, mem, updated = std::move(updated),
                        eshopSt = std::move(eshopSt)]() mutable {
                if (!job->alive.load())
                    return;
                memory_ = mem;
                info_ = std::move(updated);
                if (info_.bundledNative) {
                    eshopStatus_ = std::move(eshopSt);
                    eshopStatusLoaded_ = true;
                }
                refreshControls();
                if (onMutated_)
                    onMutated_();
            });
        });
    }

    void enableExosphereMemModeAsync() {
        if (busy_)
            return;
        busy_ = true;
        progressLabel_->setText(tr("pipensx/native_install/working"));
        progressLabel_->setVisibility(brls::Visibility::VISIBLE);
        refreshControls();
        auto job = job_;
        brls::async([this, job] {
            NativeInstallService svc;
            bool needsReboot = false;
            std::string err;
            const bool ok = svc.enableExosphereMemMode(needsReboot, err);
            brls::sync([this, job, ok, err = std::move(err)]() mutable {
                if (!job->alive.load())
                    return;
                busy_ = false;
                progressLabel_->setVisibility(brls::Visibility::GONE);
                if (ok) {
                    auto* info = new brls::Dialog(tr(
                        "pipensx/native_install/mem_mode_enabled_restart_body"));
                    info->addButton(tr("pipensx/common/ok"), [] {});
                    info->open();
                } else {
                    brls::Application::notify(
                        err.empty()
                            ? tr("pipensx/native_install/mem_mode_enable_failed")
                            : err);
                }
                reloadSingle();
            });
        });
    }

    void onInstallClicked() {
        if (info_.bundledNative && !nativeHosAvailable(true)) return;
        if (busy_)
            return;
        if (info_.bundledNative) {
            const bool sameRunning = isSameNativeBinaryRunning(
                info_.nativeInstall, info_.nativeLive);
            if (info_.running && !sameRunning) {
                brls::Application::notify(
                    "Stop the old background module before updating.");
                return;
            }
            const SystemMemorySnapshot mem = manager_->queryMemory();
            const NativeRamCheckResult ram = evaluateNativeSystemRam(
                mem.available && mem.system.valid, mem.system.freeBytes,
                sameRunning);
            if (!ram.sufficient) {
                memory_ = mem;
                refreshControls();
                auto job = job_;
                showNativeRamBlockedDialog(
                    formatRamShort(ram.freeBytes),
                    formatRamShort(ram.requiredBytes),
                    info_.nativeInstall.exosphereMemModeEnabled,
                    [this, job] {
                        if (job->alive.load())
                            enableExosphereMemModeAsync();
                    },
                    ram.checked);
                return;
            }
        }
        auto* dlg = new brls::Dialog(tr("pipensx/sysmods/confirm_install",
                                        info_.name,
                                        info_.catalogVersion.empty()
                                            ? std::string("latest")
                                            : info_.catalogVersion));
        auto job = job_;
        dlg->addButton(tr("pipensx/common/install"), [this, job] {
            if (job->alive.load())
                startInstall();
        });
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->open();
    }

    void startInstall() {
        busy_ = true;
        job_->cancelled.store(false);
        job_->received.store(0);
        job_->total.store(0);
        {
            std::lock_guard<std::mutex> lock(job_->stageMutex);
            job_->stage = "resolving";
        }
        progressLabel_->setText(tr("pipensx/sysmods/stage_resolving"));
        progressLabel_->setVisibility(brls::Visibility::VISIBLE);
        refreshControls();
        if (cancelBtn_->getVisibility() == brls::Visibility::VISIBLE)
            brls::Application::giveFocus(cancelBtn_);

        const std::string tid = info_.titleId;
        const std::string tsUrl = settings_ ? settings_->get().torrserverUrl : std::string();
        const bool isNative = info_.bundledNative;
        auto job = job_;
        auto mgr = manager_;

        brls::async([this, job, mgr, tid, tsUrl, isNative] {
            if (isNative) {
                NativeInstallService svc;
                const NativeSysmoduleInstallStatus st =
                    svc.inspectInstallStatus();
                NativeSysmoduleLiveStatus preLive{};
                std::string preErr;
                const bool liveReachable =
                    svc.probeLiveStatus(preLive, preErr) && preLive.reachable;
                const bool sameRunning =
                    isSameNativeBinaryRunning(st, preLive);
                if (!liveReachable || sameRunning) {
                    const SystemMemorySnapshot preMem = mgr->queryMemory();
                    const NativeRamCheckResult ram = evaluateNativeSystemRam(
                        preMem.available && preMem.system.valid,
                        preMem.system.freeBytes, sameRunning);
                    if (!ram.sufficient) {
                        brls::sync([this, job, preMem, ram, st] {
                            if (!job->alive.load())
                                return;
                            busy_ = false;
                            memory_ = preMem;
                            info_.nativeInstall = st;
                            progressLabel_->setVisibility(brls::Visibility::GONE);
                            refreshControls();
                            if (brls::View* fb = firstVisibleControl())
                                brls::Application::giveFocus(fb);
                            showNativeRamBlockedDialog(
                                formatRamShort(ram.freeBytes),
                                formatRamShort(ram.requiredBytes),
                                st.exosphereMemModeEnabled,
                                [this, job] {
                                    if (job->alive.load())
                                        enableExosphereMemModeAsync();
                                },
                                ram.checked);
                        });
                        return;
                    }
                }
            }
            SysmoduleInstallResult res = mgr->installFromCatalog(
                tid, tsUrl, job->cancelled,
                [job](uint64_t rec, uint64_t tot, const std::string& st) {
                    job->received.store(rec);
                    job->total.store(tot);
                    std::lock_guard<std::mutex> lock(job->stageMutex);
                    job->stage = st;
                });
            SystemMemorySnapshot mem = mgr->queryMemory();
            auto list = mgr->scan(true);
            SysmoduleInfo updated = info_;
            for (const auto& item : list) {
                if (item.titleId == tid) {
                    updated = item;
                    break;
                }
            }
            brls::sync([this, job, res = std::move(res), mem,
                        updated = std::move(updated), isNative]() mutable {
                if (!job->alive.load())
                    return;
                busy_ = false;
                memory_ = mem;
                info_ = std::move(updated);
                progressLabel_->setVisibility(brls::Visibility::GONE);
                if (res.ok && isNative && settings_) {
                    AppSettingsData vals = settings_->get();
                    if (!vals.nativeBackgroundInstall) {
                        vals.nativeBackgroundInstall = true;
                        std::string ignored;
                        settings_->update(vals, ignored);
                    }
                }
                refreshControls();
                if (brls::View* fb = firstVisibleControl())
                    brls::Application::giveFocus(fb);
                if (onMutated_)
                    onMutated_();

                if (res.ok) {
                    if (isNative) {
                        auto* dlg = new brls::Dialog(tr(
                            res.needsReboot
                                ? "pipensx/native_install/installed_restart_body"
                                : "pipensx/native_install/installed_ready_body"));
                        dlg->addButton(tr("pipensx/common/ok"), [] {});
                        dlg->open();
                    } else if (res.needsReboot) {
                        auto* dlg = new brls::Dialog(
                            tr("pipensx/sysmods/installed_reboot_body", info_.name));
                        dlg->addButton(tr("pipensx/common/ok"), [] {});
                        dlg->open();
                    } else {
                        brls::Application::notify(
                            tr("pipensx/sysmods/installed_ready_notify", info_.name));
                    }
                } else {
                    brls::Application::notify(
                        res.error.empty() ? tr("pipensx/sysmods/install_failed") : res.error);
                }
            });
        });
    }

    void onToggleLive() {
        if (busy_)
            return;
        busy_ = true;
        const bool stopping = info_.running;
        progressLabel_->setText(tr("pipensx/native_install/working"));
        progressLabel_->setVisibility(brls::Visibility::VISIBLE);
        refreshControls();

        const std::string tid = info_.titleId;
        auto job = job_;
        auto mgr = manager_;
        brls::async([this, job, mgr, tid, stopping] {
            std::string err;
            uint64_t delta = 0;
            const bool ok = stopping ? mgr->stopRunning(tid, &delta, err)
                                     : mgr->startRunning(tid, &delta, err);
            brls::sync([this, job, ok, stopping, err = std::move(err)]() mutable {
                if (!job->alive.load())
                    return;
                busy_ = false;
                progressLabel_->setVisibility(brls::Visibility::GONE);
                if (!ok && !err.empty()) {
                    brls::Application::notify(err);
                } else if (ok) {
                    brls::Application::notify(
                        tr(stopping ? "pipensx/sysmods/stopped_notify"
                                    : "pipensx/sysmods/started_notify",
                           info_.name));
                }
                reloadSingle();
            });
        });
    }

    void onToggleBoot() {
        if (busy_)
            return;
        const bool next = !info_.bootEnabled;
        if (next && info_.bundledNative) {
            if (!nativeHosAvailable(true)) return;
            const bool sameRunning = isSameNativeBinaryRunning(
                info_.nativeInstall, info_.nativeLive);
            const SystemMemorySnapshot mem = manager_->queryMemory();
            const NativeRamCheckResult ram = evaluateNativeSystemRam(
                mem.available && mem.system.valid, mem.system.freeBytes,
                sameRunning);
            if (!ram.sufficient) {
                memory_ = mem;
                refreshControls();
                auto job = job_;
                showNativeRamBlockedDialog(
                    formatRamShort(ram.freeBytes),
                    formatRamShort(ram.requiredBytes),
                    info_.nativeInstall.exosphereMemModeEnabled,
                    [this, job] {
                        if (job->alive.load())
                            enableExosphereMemModeAsync();
                    },
                    ram.checked);
                return;
            }
        }
        std::string err;
        if (!manager_->setBootEnabled(info_.titleId, next, err)) {
            brls::Application::notify(err.empty() ? tr("pipensx/common/error") : err);
            return;
        }
        info_.bootEnabled = next;
        refreshControls();
        if (onMutated_)
            onMutated_();
        brls::Application::notify(tr(next ? "pipensx/sysmods/boot_enabled_notify"
                                          : "pipensx/sysmods/boot_disabled_notify",
                                     info_.name));
    }

    void onToggleNativeBg() {
        if (!settings_)
            return;
        AppSettingsData vals = settings_->get();
        if (!vals.nativeBackgroundInstall && !nativeHosAvailable(true))
            return;
        vals.nativeBackgroundInstall = !vals.nativeBackgroundInstall;
        std::string err;
        if (!settings_->update(vals, err)) {
            brls::Application::notify(err.empty() ? tr("pipensx/common/error") : err);
            return;
        }
        const bool hasUltraNx =
            vals.ultraNxEnabled &&
            (!vals.ultraNxAccessToken.empty() ||
             (!vals.ultraNxUsername.empty() && !vals.ultraNxPassword.empty()));
        if (vals.nativeBackgroundInstall && vals.torrserverUrl.empty() && !hasUltraNx)
            brls::Application::notify(tr("pipensx/native_install/need_compatible_source"));
        if (vals.nativeBackgroundInstall && info_.installed) {
            auto job = job_;
            brls::async([this, job] {
                NativeInstallService svc;
                const auto before = svc.inspectInstallStatus();
                if (before.hostsConfigured && before.sleepDownloadsEnabled &&
                    before.dnsMitmEnabled)
                    return;
                bool needsReboot = false;
                std::string cfgErr;
                const bool ok = svc.ensureAtmosphereConfigs(needsReboot, cfgErr);
                brls::sync([this, job, ok, needsReboot,
                            cfgErr = std::move(cfgErr)] {
                    if (!job->alive.load())
                        return;
                    if (ok && needsReboot) {
                        auto* info = new brls::Dialog(tr(
                            "pipensx/native_install/configs_auto_updated_body"));
                        info->addButton(tr("pipensx/common/ok"), [] {});
                        info->open();
                    } else if (!ok && !cfgErr.empty()) {
                        brls::Application::notify(cfgErr);
                    }
                    reloadSingle();
                });
            });
        }
        refreshControls();
    }

    void onToggleEshopOverride() {
        if (busy_)
            return;
        if (!info_.installed) {
            brls::Application::notify(
                tr("pipensx/eshop/need_native_sysmodule"));
            return;
        }
        auto job = job_;
        if (eshopStatus_.fullyInstalled() && !eshopStatus_.updateAvailable) {
            auto* dlg = new brls::Dialog(tr("pipensx/eshop/confirm_remove_body"));
            dlg->addButton(tr("pipensx/common/cancel"), [] {});
            dlg->addButton(tr("pipensx/eshop/remove_cell"), [this, job] {
                if (!job->alive.load() || busy_)
                    return;
                busy_ = true;
                refreshControls();
                brls::async([this, job] {
                    EshopOverrideService svc;
                    std::string err;
                    const bool ok = svc.uninstall(err);
                    EshopOverrideStatus st = svc.inspect();
                    brls::sync([this, job, ok, err = std::move(err),
                                st = std::move(st)]() mutable {
                        if (!job->alive.load())
                            return;
                        busy_ = false;
                        eshopStatus_ = std::move(st);
                        eshopStatusLoaded_ = true;
                        refreshControls();
                        if (ok) {
                            brls::Application::notify(
                                tr("pipensx/eshop/removed_notify"));
                        } else if (!err.empty()) {
                            brls::Application::notify(err);
                        }
                    });
                });
            });
            dlg->open();
            return;
        }

        if (!eshopStatus_.bundledAvailable) {
            brls::Application::notify(
                tr("pipensx/native_install/bundle_missing"));
            return;
        }
        auto* dlg = new brls::Dialog(tr("pipensx/eshop/confirm_install_body",
                                        eshopStatus_.targetTitleId));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/common/install"), [this, job] {
            if (!job->alive.load() || busy_)
                return;
            busy_ = true;
            refreshControls();
            brls::async([this, job] {
                EshopOverrideService svc;
                std::string err;
                const bool ok = svc.install(err);
                EshopOverrideStatus st = svc.inspect();
                brls::sync([this, job, ok, err = std::move(err),
                            st = std::move(st)]() mutable {
                    if (!job->alive.load())
                        return;
                    busy_ = false;
                    eshopStatus_ = std::move(st);
                    eshopStatusLoaded_ = true;
                    refreshControls();
                    if (ok) {
                        auto* info = new brls::Dialog(tr(
                            "pipensx/eshop/installed_ready_body",
                            eshopStatus_.targetTitleId));
                        info->addButton(tr("pipensx/common/ok"), [] {});
                        info->open();
                    } else {
                        brls::Application::notify(
                            err.empty() ? tr("pipensx/eshop/install_failed")
                                        : err);
                    }
                });
            });
        });
        dlg->open();
    }

    void onUninstallClicked() {
        if (busy_)
            return;
        const std::string body = info_.bundledNative
            ? tr("pipensx/native_install/uninstall_confirm_body")
            : tr("pipensx/sysmods/confirm_uninstall", info_.name);
        auto* dlg = new brls::Dialog(body);
        auto job = job_;
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/installed/uninstall_action"), [this, job] {
            if (!job->alive.load() || busy_)
                return;
            busy_ = true;
            progressLabel_->setText(tr("pipensx/native_install/working"));
            progressLabel_->setVisibility(brls::Visibility::VISIBLE);
            refreshControls();

            const std::string tid = info_.titleId;
            const bool isNative = info_.bundledNative;
            auto mgr = manager_;
            brls::async([this, job, mgr, tid, isNative] {
                std::string err;
                const bool ok = mgr->uninstall(tid, err);
                brls::sync([this, job, ok, err = std::move(err), isNative]() mutable {
                    if (!job->alive.load())
                        return;
                    busy_ = false;
                    progressLabel_->setVisibility(brls::Visibility::GONE);
                    if (ok && isNative && settings_) {
                        AppSettingsData vals = settings_->get();
                        if (vals.nativeBackgroundInstall) {
                            vals.nativeBackgroundInstall = false;
                            std::string ignored;
                            settings_->update(vals, ignored);
                        }
                    }
                    if (ok) {
                        brls::Application::notify(
                            tr("pipensx/sysmods/uninstalled_notify", info_.name));
                        if (onMutated_)
                            onMutated_();
                        dismiss([] {});
                    } else {
                        brls::Application::notify(
                            err.empty() ? tr("pipensx/common/error") : err);
                        reloadSingle();
                    }
                });
            });
        });
        dlg->open();
    }

    SysmoduleInfo info_;
    SystemMemorySnapshot memory_;
    std::shared_ptr<SysmoduleManager> manager_;
    AppSettings* settings_ = nullptr;
    std::function<void()> onMutated_;
    std::shared_ptr<SysInstallJob> job_;
    bool busy_ = false;

    StatusDot* statusDot_ = nullptr;
    brls::Label* statusHeadline_ = nullptr;
    brls::Label* ramSummary_ = nullptr;
    brls::Label* nativeDetailRow_ = nullptr;
    brls::Label* eshopDetailRow_ = nullptr;
    brls::Label* progressLabel_ = nullptr;
    EshopOverrideStatus eshopStatus_;
    bool eshopStatusLoaded_ = false;

    theme::Button* installBtn_ = nullptr;
    theme::Button* liveBtn_ = nullptr;
    theme::Button* bootBtn_ = nullptr;
    theme::Button* nativeBgBtn_ = nullptr;
    theme::Button* eshopOverrideBtn_ = nullptr;
    theme::Button* uninstallBtn_ = nullptr;
    theme::Button* cancelBtn_ = nullptr;

    brls::RepeatingTimer pollTimer_;
};

// ---------------------------------------------------------------------------
// Sysmodule List Card Row
// ---------------------------------------------------------------------------

class SysmoduleRow : public PlateCard {
public:
    SysmoduleRow(const SysmoduleInfo& info,
                 const SystemMemorySnapshot& memory,
                 std::function<void()> onFocused,
                 std::function<void()> onOpen,
                 std::function<void()> onQuickToggle)
        : PlateCard(brls::Axis::ROW),
          onFocused_(std::move(onFocused)),
          onOpen_(std::move(onOpen)),
          onQuickToggle_(std::move(onQuickToggle)) {
        setFocusable(true);
        setAlignItems(brls::AlignItems::CENTER);
        setPadding(12, 18, 12, 16);
        setMarginBottom(10);
        setShrink(0);

        auto* dot = new StatusDot(10.0f);
        dot->setMarginRight(14);
        if (info.running || (info.installed && info.transientBootOnly))
            dot->setColor(theme::success());
        else if (info.installed && info.updateAvailable)
            dot->setColor(theme::accent());
        else if (info.installed && (info.bootEnabled || info.incomplete))
            dot->setColor(theme::warning());
        else if (info.installed)
            dot->setColor(theme::textTertiary());
        else
            dot->setColor(theme::textTertiary(), true);
        addView(dot);

        // Center column: Title + category + version, and 1-line subtitle.
        auto* center = new brls::Box(brls::Axis::COLUMN);
        center->setGrow(1);
        center->setShrink(1);
        center->setMinWidth(0);
        center->setMarginRight(14);
        center->setFocusable(false);

        auto* titleRow = new brls::Box(brls::Axis::ROW);
        titleRow->setAlignItems(brls::AlignItems::CENTER);
        titleRow->setMarginBottom(4);
        titleRow->setFocusable(false);

        auto* title = new brls::Label();
        title->setText(info.name);
        title->setFontSize(theme::kFontBody);
        title->setTextColor(info.bundledNative ? theme::accent() : theme::textPrimary());
        title->setSingleLine(true);
        title->setMarginRight(10);
        titleRow->addView(title);

        std::string tag = tr(categoryLabelKey(info.category));
        if (!info.installedVersion.empty())
            tag += " · " + info.installedVersion;
        else if (!info.catalogVersion.empty())
            tag += " · " + info.catalogVersion;
        auto* tagLabel = new brls::Label();
        tagLabel->setText(tag);
        tagLabel->setFontSize(theme::kFontCaption);
        tagLabel->setTextColor(theme::textTertiary());
        tagLabel->setSingleLine(true);
        titleRow->addView(tagLabel);
        center->addView(titleRow);

        auto* sub = new brls::Label();
        sub->setFontSize(theme::kFontCaption);
        sub->setTextColor(theme::textSecondary());
        sub->setSingleLine(true);
        if (info.bundledNative && info.installed && info.nativeLive.reachable) {
            if (info.updateAvailable) {
                sub->setText(tr("pipensx/sysmods/native_status_update"));
            } else {
                sub->setText(tr(
                    info.nativeLive.torrserverOk
                        ? "pipensx/sysmods/native_status_ready_both"
                        : "pipensx/sysmods/native_status_ready_unx"));
            }
        } else {
            sub->setText(info.localizedDescription(activeUiLang()));
        }
        center->addView(sub);
        addView(center);

        // Right column: Status badge + RAM pill.
        auto* right = new brls::Box(brls::Axis::COLUMN);
        right->setAlignItems(brls::AlignItems::FLEX_END);
        right->setShrink(0);
        right->setFocusable(false);

        auto* state = new brls::Label();
        state->setFontSize(theme::kFontSmall);
        state->setSingleLine(true);
        state->setMarginBottom(3);
        if (info.running) {
            state->setText(tr("pipensx/sysmods/state_running"));
            state->setTextColor(theme::success());
        } else if (info.installed && info.updateAvailable) {
            state->setText(tr("pipensx/sysmods/state_update"));
            state->setTextColor(theme::accent());
        } else if (info.installed && info.incomplete) {
            state->setText(tr("pipensx/native_install/incomplete"));
            state->setTextColor(theme::warning());
        } else if (info.installed && info.transientBootOnly) {
            state->setText(tr("pipensx/sysmods/state_boot_active"));
            state->setTextColor(theme::success());
        } else if (info.installed && info.bootEnabled) {
            state->setText(tr("pipensx/sysmods/state_autostart"));
            state->setTextColor(theme::warning());
        } else if (info.installed) {
            state->setText(tr("pipensx/sysmods/state_stopped"));
            state->setTextColor(theme::textSecondary());
        } else {
            state->setText(tr("pipensx/sysmods/state_available"));
            state->setTextColor(theme::textTertiary());
        }
        right->addView(state);

        auto* ram = new brls::Label();
        ram->setFontSize(theme::kFontCaption);
        ram->setSingleLine(true);
        const uint64_t ramBytes = info.effectiveRamBytes();
        if (info.transientBootOnly) {
            ram->setText(tr("pipensx/sysmods/ram_boot_short"));
            ram->setTextColor(theme::textTertiary());
        } else {
            const bool overflows =
                !info.running && memory.available && memory.system.valid &&
                ramBytes > memory.system.freeBytes;
            ram->setText((info.measuredExefsBytes > 0 ? "" : "~") + formatRamShort(ramBytes));
            ram->setTextColor(overflows ? theme::error() : theme::textTertiary());
        }
        right->addView(ram);
        addView(right);

        registerClickAction([this](brls::View*) {
            if (onOpen_)
                onOpen_();
            return true;
        });
        if (info.installed) {
            registerAction(
                info.requiresReboot || info.protectedFromStop
                    ? tr("pipensx/sysmods/hint_boot_toggle")
                    : tr("pipensx/sysmods/hint_live_toggle"),
                brls::BUTTON_X,
                [this](brls::View*) {
                    if (onQuickToggle_)
                        onQuickToggle_();
                    return true;
                });
        }
    }

    void onFocusGained() override {
        PlateCard::onFocusGained();
        if (onFocused_)
            onFocused_();
    }

private:
    std::function<void()> onFocused_;
    std::function<void()> onOpen_;
    std::function<void()> onQuickToggle_;
};

} // namespace

// ---------------------------------------------------------------------------
// Sidebar Filter Item & Live RAM Breakdown Card
// ---------------------------------------------------------------------------

class SysFilterItem : public brls::Box {
public:
    SysFilterItem(SysmoduleFilter filter,
                  std::string title,
                  std::function<void(SysmoduleFilter)> onSelected)
        : brls::Box(brls::Axis::ROW),
          filter_(filter),
          onSelected_(std::move(onSelected)) {
        setFocusable(true);
        setHeight(48.0f);
        setCornerRadius(theme::navigationRadius());
        setHighlightCornerRadius(theme::navigationRadius());
        setAlignItems(brls::AlignItems::CENTER);
        setPadding(0, 14, 0, 2);
        setMarginBottom(4);

        bar_ = new AccentRailBar();
        addView(bar_);

        label_ = new brls::Label();
        label_->setText(std::move(title));
        label_->setFontSize(theme::kFontSmall);
        label_->setSingleLine(true);
        label_->setGrow(1);
        label_->setTextColor(theme::textSecondary());
        addView(label_);

        count_ = new brls::Label();
        count_->setText("0");
        count_->setFontSize(theme::kFontCaption);
        count_->setSingleLine(true);
        count_->setTextColor(theme::textTertiary());
        addView(count_);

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
        bar_->setActive(active);
        label_->setTextColor(active ? theme::textPrimary() : theme::textSecondary());
        count_->setTextColor(active ? theme::accent() : theme::textTertiary());
        setBackgroundColor(active ? theme::sidebarActive()
                                  : (theme::isCustom() ? brls::TRANSPARENT : theme::sidebar()));
    }

    void setCount(size_t count) {
        count_->setText(std::to_string(count));
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        if (onSelected_)
            onSelected_(filter_);
    }

private:
    SysmoduleFilter filter_;
    std::function<void(SysmoduleFilter)> onSelected_;
    AccentRailBar* bar_ = nullptr;
    brls::Label* label_ = nullptr;
    brls::Label* count_ = nullptr;
};

class SysRamCard : public PlateCard {
public:
    SysRamCard() : PlateCard(brls::Axis::COLUMN) {
        setFocusable(false);
        setClipsToBounds(true);
        setPadding(14, 14, 14, 14);
        setMarginTop(10);

        auto* head = new brls::Box(brls::Axis::ROW);
        head->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        head->setAlignItems(brls::AlignItems::CENTER);
        head->setMarginBottom(8);
        head->setFocusable(false);

        auto* title = new brls::Label();
        title->setText(tr("pipensx/sysmods/ram_title"));
        title->setFontSize(theme::kFontSmall);
        title->setTextColor(theme::textPrimary());
        title->setSingleLine(true);
        head->addView(title);

        freeBadge_ = new brls::Label();
        freeBadge_->setText(tr("pipensx/settings/checking"));
        freeBadge_->setFontSize(theme::kFontCaption);
        freeBadge_->setTextColor(theme::textSecondary());
        freeBadge_->setSingleLine(true);
        head->addView(freeBadge_);
        addView(head);

        bar_ = new SysRamBar();
        addView(bar_);

        caption_ = new brls::Label();
        caption_->setFontSize(theme::kFontCaption);
        caption_->setTextColor(theme::textSecondary());
        caption_->setSingleLine(true);
        caption_->setMarginTop(7);
        caption_->setMarginBottom(10);
        addView(caption_);

        breakdownBox_ = new brls::Box(brls::Axis::COLUMN);
        breakdownBox_->setFocusable(false);
        addView(breakdownBox_);

        extraPools_ = new brls::Label();
        extraPools_->setFontSize(theme::kFontCaption);
        extraPools_->setTextColor(theme::textTertiary());
        extraPools_->setSingleLine(true);
        extraPools_->setMarginTop(8);
        extraPools_->setVisibility(brls::Visibility::GONE);
        addView(extraPools_);
    }

    void update(const SystemMemorySnapshot& memory,
                const std::vector<SysmoduleInfo>& modules,
                const SysmoduleInfo* previewMod) {
        const SysmoduleRamBreakdown brk = buildSysmoduleRamBreakdown(memory, modules);

        uint64_t nativeBytes = 0;
        uint64_t otherBytes = 0;
        for (const auto& seg : brk.segments) {
            if (seg.isOsBase)
                continue;
            if (seg.isNativePipensx)
                nativeBytes += seg.bytes;
            else
                otherBytes += seg.bytes;
        }

        uint64_t previewBytes = 0;
        bool previewOverflow = false;
        if (previewMod && !previewMod->running && !previewMod->transientBootOnly) {
            previewBytes = previewMod->effectiveRamBytes();
            if (brk.memoryAvailable && previewBytes > brk.freeBytes)
                previewOverflow = true;
        }

        if (brk.memoryAvailable) {
            bar_->setData(brk.totalBytes, brk.osBaseBytes, nativeBytes, otherBytes,
                          previewBytes, previewOverflow);
            freeBadge_->setText(tr("pipensx/sysmods/ram_free_badge",
                                   formatRamShort(brk.freeBytes)));
            freeBadge_->setTextColor(freeRamHealthColor(brk.freeBytes));

            if (previewBytes > 0 && previewMod) {
                if (previewOverflow) {
                    caption_->setText(tr("pipensx/sysmods/ram_preview_overflow",
                                         formatRamShort(previewBytes)));
                    caption_->setTextColor(theme::error());
                } else {
                    caption_->setText(tr("pipensx/sysmods/ram_preview_fit",
                                         formatRamShort(previewBytes),
                                         formatRamShort(brk.freeBytes - previewBytes)));
                    caption_->setTextColor(theme::warning());
                }
            } else {
                caption_->setText(tr("pipensx/sysmods/ram_used_of_total",
                                     formatRamShort(brk.usedBytes),
                                     formatRamShort(brk.totalBytes)));
                caption_->setTextColor(theme::textSecondary());
            }
        } else {
            bar_->setData(0, 0, 0, 0, 0, false);
            freeBadge_->setText(tr("pipensx/common/unavailable"));
            freeBadge_->setTextColor(theme::textTertiary());
            caption_->setText(tr("pipensx/sysmods/ram_switch_only"));
            caption_->setTextColor(theme::textTertiary());
        }

        // Rebuild compact breakdown rows (up to 6 rows max so sidebar never clips).
        breakdownBox_->clearViews();
        if (brk.memoryAvailable) {
            if (brk.osBaseBytes > 0) {
                addRow(theme::textTertiary(), false,
                       tr("pipensx/sysmods/ram_os_base"),
                       formatRamShort(brk.osBaseBytes));
            }
            size_t shownMods = 0;
            uint64_t collapsedBytes = 0;
            size_t collapsedCount = 0;
            for (const auto& seg : brk.segments) {
                if (seg.isOsBase)
                    continue;
                if (shownMods < 3) {
                    addRow(seg.isNativePipensx ? theme::accent() : theme::success(),
                           false, seg.label, formatRamShort(seg.bytes));
                    ++shownMods;
                } else {
                    collapsedBytes += seg.bytes;
                    ++collapsedCount;
                }
            }
            if (collapsedCount > 0) {
                addRow(theme::success(), false,
                       tr("pipensx/sysmods/ram_other_mods", collapsedCount),
                       formatRamShort(collapsedBytes));
            }
            if (previewBytes > 0 && previewMod) {
                addRow(previewOverflow ? theme::error() : theme::warning(), false,
                       "+ " + previewMod->name, formatRamShort(previewBytes));
            }
            addRow(theme::meterTrack(), true,
                   tr("pipensx/storage/legend_free"),
                   formatRamShort(brk.freeBytes));
        } else {
            // Even when kernel System pool is unavailable, show total estimated RAM of installed boot modules.
            uint64_t bootEst = 0;
            size_t bootCnt = 0;
            for (const auto& m : modules) {
                if (m.installed && m.bootEnabled && !m.transientBootOnly) {
                    bootEst += m.effectiveRamBytes();
                    ++bootCnt;
                }
            }
            addRow(theme::accent(), false,
                   tr("pipensx/sysmods/ram_boot_estimate", bootCnt),
                   "~" + formatRamShort(bootEst));
        }

        if (memory.systemUnsafe.valid && memory.systemUnsafe.totalBytes > 0) {
            extraPools_->setText(tr("pipensx/sysmods/ram_extra_pool",
                                    formatRamShort(memory.systemUnsafe.usedBytes),
                                    formatRamShort(memory.systemUnsafe.totalBytes)));
            extraPools_->setVisibility(brls::Visibility::VISIBLE);
        } else {
            extraPools_->setVisibility(brls::Visibility::GONE);
        }
    }

private:
    void addRow(NVGcolor color, bool hollow,
                const std::string& label, const std::string& value) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        row->setMarginBottom(5);
        row->setFocusable(false);

        auto* left = new brls::Box(brls::Axis::ROW);
        left->setAlignItems(brls::AlignItems::CENTER);
        left->setGrow(1);
        left->setShrink(1);
        left->setMinWidth(0);
        left->setMarginRight(8);
        left->setFocusable(false);

        auto* dot = new StatusDot(8.0f);
        dot->setColor(color, hollow);
        dot->setMarginRight(8);
        left->addView(dot);

        auto* name = new brls::Label();
        name->setText(label);
        name->setFontSize(theme::kFontCaption);
        name->setTextColor(theme::textSecondary());
        name->setSingleLine(true);
        name->setGrow(1);
        left->addView(name);
        row->addView(left);

        auto* val = new brls::Label();
        val->setText(value);
        val->setFontSize(theme::kFontCaption);
        val->setTextColor(theme::textPrimary());
        val->setSingleLine(true);
        val->setShrink(0);
        row->addView(val);

        breakdownBox_->addView(row);
    }

    brls::Label* freeBadge_ = nullptr;
    SysRamBar* bar_ = nullptr;
    brls::Label* caption_ = nullptr;
    brls::Box* breakdownBox_ = nullptr;
    brls::Label* extraPools_ = nullptr;
};

// ---------------------------------------------------------------------------
// SysmodulesView (Main Tab)
// ---------------------------------------------------------------------------

SysmodulesView::SysmodulesView(std::string appRoot,
                               std::string sdRoot,
                               AppSettings* settings)
    : brls::Box(brls::Axis::ROW),
      manager_(std::make_shared<SysmoduleManager>(std::move(appRoot), std::move(sdRoot))),
      settings_(settings),
      alive_(std::make_shared<std::atomic<bool>>(true)) {
    setGrow(1);
    setAlignItems(brls::AlignItems::STRETCH);

    // --- Left Sidebar (Filters + Live System RAM Breakdown) ---
    sidebar_ = new brls::Box(brls::Axis::COLUMN);
    sidebar_->setWidth(352.0f);
    sidebar_->setShrink(0);
    sidebar_->setAlignSelf(brls::AlignSelf::STRETCH);
    sidebar_->setBackgroundColor(theme::sidebar());
    sidebar_->setPadding(20, 14, 16, 14);

    auto* headRow = new brls::Box(brls::Axis::ROW);
    headRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    headRow->setAlignItems(brls::AlignItems::CENTER);
    headRow->setMarginBottom(10);
    headRow->setMarginLeft(10);
    headRow->setMarginRight(6);
    headRow->setFocusable(false);

    auto* railTitle = new brls::Label();
    railTitle->setText(tr("pipensx/nav/sysmodules"));
    railTitle->setFontSize(theme::kFontCaption);
    railTitle->setTextColor(theme::textTertiary());
    railTitle->setSingleLine(true);
    headRow->addView(railTitle);

    sidebarSummary_ = new brls::Label();
    sidebarSummary_->setText(tr("pipensx/settings/checking"));
    sidebarSummary_->setFontSize(theme::kFontCaption);
    sidebarSummary_->setTextColor(theme::textSecondary());
    sidebarSummary_->setSingleLine(true);
    headRow->addView(sidebarSummary_);
    sidebar_->addView(headRow);

    for (size_t i = 0; i < kSysmoduleFilterCount; ++i) {
        const auto f = static_cast<SysmoduleFilter>(i);
        auto* item = new SysFilterItem(f, tr(filterLabelKey(f)),
                                       [this](SysmoduleFilter picked) {
                                           setFilter(picked);
                                       });
        filterItems_[i] = item;
        sidebar_->addView(item);
    }
    filterItems_[0]->setActive(true);

    auto* divider = new brls::Box();
    divider->setHeight(1.0f);
    divider->setBackgroundColor(theme::track());
    divider->setMarginTop(8);
    divider->setMarginBottom(4);
    divider->setFocusable(false);
    sidebar_->addView(divider);

    ramCard_ = new SysRamCard();
    sidebar_->addView(ramCard_);

    addView(sidebar_);

    // --- Right Main Pane ---
    rightPane_ = new brls::Box(brls::Axis::COLUMN);
    rightPane_->setGrow(1);
    rightPane_->setShrink(1);
    rightPane_->setMinWidth(0);
    rightPane_->registerAction(
        "", brls::BUTTON_B,
        [this](brls::View*) {
            if (brls::Application::getInputType() == brls::InputType::TOUCH ||
                viewContains(sidebar_, brls::Application::getCurrentFocus()))
                return false;
            brls::Application::giveFocus(filterItems_[static_cast<size_t>(filter_)]);
            return true;
        },
        /*hidden=*/true, /*allowRepeating=*/false, brls::SOUND_BACK);

    auto* headerWrap = new brls::Box(brls::Axis::COLUMN);
    headerWrap->setPadding(20, 30, 10, 30);
    headerWrap->setShrink(0);
    headerWrap->setFocusable(false);

    heading_ = new brls::Label();
    heading_->setText(tr(filterLabelKey(filter_)));
    heading_->setFontSize(theme::kFontHeading);
    heading_->setTextColor(theme::textPrimary());
    heading_->setSingleLine(true);
    heading_->setMarginBottom(4);
    headerWrap->addView(heading_);

    subheading_ = new brls::Label();
    subheading_->setText(tr("pipensx/sysmods/subtitle"));
    subheading_->setFontSize(theme::kFontCaption);
    subheading_->setTextColor(theme::textSecondary());
    subheading_->setSingleLine(true);
    headerWrap->addView(subheading_);
    rightPane_->addView(headerWrap);

    listHost_ = new brls::Box(brls::Axis::COLUMN);
    listHost_->setPadding(6, 30, 28, 30);

    scroll_ = new StickScrollingFrame();
    scroll_->setGrow(1);
    scroll_->setContentView(listHost_);
    rightPane_->addView(scroll_);

    addView(rightPane_);

    registerAction(tr("pipensx/common/refresh"), brls::BUTTON_Y,
                   [this](brls::View*) {
                       refreshAsync(false);
                       return true;
                   });

    ramTimer_.setCallback([this] {
        if (!loading_ && !busyAction_) {
            memory_ = manager_->queryMemory();
            const SysmoduleInfo* focused = nullptr;
            for (const auto& m : modules_) {
                if (m.titleId == focusedTid_) {
                    focused = &m;
                    break;
                }
            }
            updateRamPreview(focused);
        }
    });
}

SysmodulesView::~SysmodulesView() {
    ramTimer_.stop();
    alive_->store(false);
}

void SysmodulesView::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    ramTimer_.start(3000);
    if (!initialized_) {
        initialized_ = true;
        refreshAsync(false);
    } else {
        refreshAsync(true);
    }
}

void SysmodulesView::willDisappear(bool resetState) {
    ramTimer_.stop();
    brls::Box::willDisappear(resetState);
}

void SysmodulesView::cycleSubTab(int delta) {
    const int cur = static_cast<int>(filter_);
    const int next = (cur + delta + static_cast<int>(kSysmoduleFilterCount)) %
                     static_cast<int>(kSysmoduleFilterCount);
    setFilter(static_cast<SysmoduleFilter>(next));
}

void SysmodulesView::setFilter(SysmoduleFilter filter) {
    if (filter == filter_)
        return;
    filter_ = filter;
    for (size_t i = 0; i < kSysmoduleFilterCount; ++i)
        filterItems_[i]->setActive(static_cast<SysmoduleFilter>(i) == filter_);
    heading_->setText(tr(filterLabelKey(filter_)));
    rebuildList();
}

void SysmodulesView::refreshAsync(bool silent) {
    if (loading_)
        return;
    loading_ = true;
    if (!silent && modules_.empty()) {
        listHost_->clearViews();
        auto* lbl = new brls::Label();
        lbl->setText(tr("pipensx/settings/checking"));
        lbl->setFontSize(theme::kFontBody);
        lbl->setTextColor(theme::textSecondary());
        listHost_->addView(lbl);
    }

    auto alive = alive_;
    auto mgr = manager_;
    brls::async([this, alive, mgr] {
        SystemMemorySnapshot mem = mgr->queryMemory();
        std::vector<SysmoduleInfo> scanned = mgr->scan(true);
        brls::sync([this, alive, mem, scanned = std::move(scanned)]() mutable {
            if (!alive->load())
                return;
            loading_ = false;
            memory_ = mem;
            modules_ = std::move(scanned);
            updateSidebarStats();
            rebuildList();
        });
    });
}

void SysmodulesView::updateSidebarStats() {
    size_t installedCount = 0;
    size_t runningCount = 0;
    size_t catalogCount = 0;
    for (const auto& m : modules_) {
        if (m.installed)
            ++installedCount;
        if (m.running)
            ++runningCount;
        if (m.inCatalog)
            ++catalogCount;
    }
    sidebarSummary_->setText(tr("pipensx/sysmods/sidebar_summary",
                                runningCount, installedCount));
    filterItems_[static_cast<size_t>(SysmoduleFilter::All)]->setCount(modules_.size());
    filterItems_[static_cast<size_t>(SysmoduleFilter::Installed)]->setCount(installedCount);
    filterItems_[static_cast<size_t>(SysmoduleFilter::Catalog)]->setCount(catalogCount);

    const SysmoduleInfo* focused = nullptr;
    for (const auto& m : modules_) {
        if (m.titleId == focusedTid_) {
            focused = &m;
            break;
        }
    }
    updateRamPreview(focused);
}

void SysmodulesView::updateRamPreview(const SysmoduleInfo* focused) {
    if (ramCard_)
        ramCard_->update(memory_, modules_, focused);
}

void SysmodulesView::rebuildList() {
    const bool focusWasInList = viewContains(listHost_, brls::Application::getCurrentFocus());
    if (focusWasInList)
        brls::Application::giveFocus(filterItems_[static_cast<size_t>(filter_)]);

    listHost_->clearViews();

    std::vector<const SysmoduleInfo*> visible;
    visible.reserve(modules_.size());
    for (const auto& mod : modules_) {
        if (filter_ == SysmoduleFilter::Installed && !mod.installed)
            continue;
        if (filter_ == SysmoduleFilter::Catalog && !mod.inCatalog)
            continue;
        visible.push_back(&mod);
    }

    // Order: pipensx Native Install pinned first, then running, then installed, then alphabetical.
    std::stable_sort(visible.begin(), visible.end(),
                     [](const SysmoduleInfo* a, const SysmoduleInfo* b) {
                         if (a->bundledNative != b->bundledNative)
                             return a->bundledNative;
                         if (a->running != b->running)
                             return a->running;
                         if (a->installed != b->installed)
                             return a->installed;
                         return a->name < b->name;
                     });

    if (visible.empty()) {
        auto* empty = new brls::Label();
        empty->setText(tr(filter_ == SysmoduleFilter::Installed
                              ? "pipensx/sysmods/empty_installed"
                              : "pipensx/sysmods/empty_catalog"));
        empty->setFontSize(theme::kFontBody);
        empty->setTextColor(theme::textSecondary());
        empty->setMarginTop(16);
        listHost_->addView(empty);
        updateRamPreview(nullptr);
        return;
    }

    brls::View* restoreTarget = nullptr;
    for (const SysmoduleInfo* modPtr : visible) {
        const SysmoduleInfo modCopy = *modPtr;
        auto* row = new SysmoduleRow(
            modCopy, memory_,
            [this, tid = modCopy.titleId] {
                focusedTid_ = tid;
                for (const auto& m : modules_) {
                    if (m.titleId == tid) {
                        updateRamPreview(&m);
                        return;
                    }
                }
            },
            [this, modCopy] { openDetail(modCopy); },
            [this, modCopy] { quickToggle(modCopy); });
        listHost_->addView(row);
        if (modCopy.titleId == focusedTid_ || !restoreTarget)
            restoreTarget = row;
    }

    if (focusWasInList && restoreTarget)
        brls::Application::giveFocus(restoreTarget);
}

void SysmodulesView::openDetail(const SysmoduleInfo& mod) {
    auto alive = alive_;
    auto* detail = new SysmoduleDetailView(
        mod, memory_, manager_, settings_,
        [this, alive] {
            if (alive->load())
                refreshAsync(true);
        });
    auto* frame = new brls::AppletFrame(detail);
    frame->setTitle(mod.name);
    brls::Application::pushActivity(new brls::Activity(frame));
}

void SysmodulesView::quickToggle(const SysmoduleInfo& mod) {
    if (busyAction_ || !mod.installed)
        return;
    if (mod.requiresReboot || mod.protectedFromStop) {
        std::string err;
        const bool next = !mod.bootEnabled;
        if (!manager_->setBootEnabled(mod.titleId, next, err)) {
            brls::Application::notify(err.empty() ? tr("pipensx/common/error") : err);
            return;
        }
        brls::Application::notify(tr(next ? "pipensx/sysmods/boot_enabled_notify"
                                          : "pipensx/sysmods/boot_disabled_notify",
                                     mod.name));
        refreshAsync(true);
        return;
    }

    busyAction_ = true;
    const bool stopping = mod.running;
    const std::string tid = mod.titleId;
    const std::string name = mod.name;
    auto alive = alive_;
    auto mgr = manager_;
    brls::async([this, alive, mgr, tid, name, stopping] {
        std::string err;
        uint64_t delta = 0;
        const bool ok = stopping ? mgr->stopRunning(tid, &delta, err)
                                 : mgr->startRunning(tid, &delta, err);
        brls::sync([this, alive, ok, name, stopping, err = std::move(err)]() mutable {
            if (!alive->load())
                return;
            busyAction_ = false;
            if (ok) {
                brls::Application::notify(
                    tr(stopping ? "pipensx/sysmods/stopped_notify"
                                : "pipensx/sysmods/started_notify",
                       name));
            } else if (!err.empty()) {
                brls::Application::notify(err);
            }
            refreshAsync(true);
        });
    });
}

} // namespace pipensx::ui
