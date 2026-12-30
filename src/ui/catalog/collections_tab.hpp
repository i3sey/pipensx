#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <borealis.hpp>

#include "ui/catalog/storefront_title.hpp"
#include "app/app_settings.hpp"
#include "app/autorun_service.hpp"
#include "app/catalog_presentation.hpp"
#include "app/catalog_service.hpp"
#include "app/download_manager.hpp"
#include "app/favorites_service.hpp"
#include "app/game_metadata_service.hpp"
#include "app/identity_service.hpp"
#include "app/installed_title_service.hpp"
#include "app/switch_deploy.hpp"
#include "app/ultranx_client.hpp"
#include "app/user_collections_service.hpp"
#include "ui/catalog/collections_sheet.hpp"
#include "ui/common/async_image.hpp"
#include "ui/common/smooth_recycler.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/detail/game_detail.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

// Shared service pointers needed to browse collections and push
// GameDetailActivity directly from any collection row.
struct CollectionUiContext {
    DownloadManager* manager = nullptr;
    CatalogService* catalog = nullptr;
    GameMetadataService* metadata = nullptr;
    InstalledTitleService* installed = nullptr;
    AppSettings* settings = nullptr;
    FavoritesService* favorites = nullptr;
    SwitchDeployService* deploy = nullptr;
    AutorunService* autorun = nullptr;
    PortUninstallService* portUninstall = nullptr;
    UltraNxIndexService* ultraNxIndex = nullptr;
    IdentityService* identity = nullptr;
    UserCollectionsService* userCollections = nullptr;
};

namespace collections_detail {

inline std::string upperHex(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return s;
}

inline bool isBetterCatalogMatch(const CatalogEntry& candidate,
                                 const CatalogEntry& current) {
    const bool candHidden = candidate.isHiddenByDefault();
    const bool curHidden = current.isHiddenByDefault();
    if (candHidden != curHidden)
        return !candHidden;
    if (candidate.hasPeerCount != current.hasPeerCount)
        return candidate.hasPeerCount;
    if (candidate.peerCount != current.peerCount)
        return candidate.peerCount > current.peerCount;
    if (candidate.sourceUpdatedAt != current.sourceUpdatedAt)
        return candidate.sourceUpdatedAt > current.sourceUpdatedAt;
    if (candidate.publishedAt != current.publishedAt)
        return candidate.publishedAt > current.publishedAt;
    return false;
}

inline std::string lowerUtf8Basic(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ) {
        const unsigned char c0 = static_cast<unsigned char>(input[i]);
        if (c0 < 0x80) {
            out.push_back(static_cast<char>(std::tolower(c0)));
            ++i;
            continue;
        }
        if (i + 1 < input.size()) {
            const unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
            // Cyrillic: Ё (U+0401: D0 81 -> D1 91), А-П (U+0410..041F: D0 90..9F -> D0 B0..BF),
            // Р-Я (U+0420..042F: D0 A0..AF -> D1 80..8F).
            if (c0 == 0xD0) {
                if (c1 == 0x81) {
                    out.push_back(static_cast<char>(0xD1));
                    out.push_back(static_cast<char>(0x91));
                    i += 2;
                    continue;
                }
                if (c1 >= 0x90 && c1 <= 0x9F) {
                    out.push_back(static_cast<char>(0xD0));
                    out.push_back(static_cast<char>(c1 + 0x20));
                    i += 2;
                    continue;
                }
                if (c1 >= 0xA0 && c1 <= 0xAF) {
                    out.push_back(static_cast<char>(0xD1));
                    out.push_back(static_cast<char>(c1 - 0x20));
                    i += 2;
                    continue;
                }
            }
            // Latin-1 uppercase À-Ö, Ø-Þ (U+00C0..00DE except U+00D7: C3 80..9E -> C3 A0..BE).
            if (c0 == 0xC3 && c1 >= 0x80 && c1 <= 0x9E && c1 != 0x97) {
                out.push_back(static_cast<char>(0xC3));
                out.push_back(static_cast<char>(c1 + 0x20));
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<char>(c0));
        ++i;
    }
    return out;
}

inline std::unordered_map<std::string, size_t> buildTitleIdIndexLookup(
    const CatalogService* catalog,
    const std::vector<std::string>& wantedTitleIds,
    std::shared_ptr<const std::vector<CatalogEntry>>& outEntries) {
    std::unordered_map<std::string, size_t> result;
    outEntries.reset();
    if (!catalog || wantedTitleIds.empty())
        return result;

    std::unordered_set<std::string> wanted;
    wanted.reserve(wantedTitleIds.size());
    for (const auto& raw : wantedTitleIds) {
        const std::string norm = UserCollectionsService::normalizeTitleId(raw);
        if (!norm.empty())
            wanted.insert(norm);
    }
    if (wanted.empty())
        return result;

    const auto entriesPtr = catalog->sharedEntries();
    if (!entriesPtr || entriesPtr->empty())
        return result;

    const auto& entries = *entriesPtr;
    auto consider = [&](const std::string& rawTid, size_t idx) {
        const std::string norm = UserCollectionsService::normalizeTitleId(rawTid);
        if (norm.empty() || wanted.count(norm) == 0)
            return;
        auto it = result.find(norm);
        if (it == result.end() ||
            isBetterCatalogMatch(entries[idx], entries[it->second])) {
            result[norm] = idx;
        }
    };

    for (size_t i = 0; i < entries.size(); ++i) {
        consider(entries[i].titleId, i);
        for (const auto& t : entries[i].titles)
            consider(t.titleId, i);
    }
    outEntries = entriesPtr;
    return result;
}

inline std::unordered_map<std::string, CatalogEntry> buildTitleIdLookup(
    const CatalogService* catalog,
    const std::vector<std::string>& wantedTitleIds) {
    std::unordered_map<std::string, CatalogEntry> result;
    if (!catalog || wantedTitleIds.empty())
        return result;

    std::unordered_set<std::string> wanted;
    wanted.reserve(wantedTitleIds.size());
    for (const auto& raw : wantedTitleIds) {
        const std::string norm = UserCollectionsService::normalizeTitleId(raw);
        if (!norm.empty())
            wanted.insert(norm);
    }
    if (wanted.empty())
        return result;

    const auto entriesPtr = catalog->sharedEntries();
    if (!entriesPtr)
        return result;

    auto consider = [&](const std::string& rawTid, const CatalogEntry& entry) {
        const std::string norm = UserCollectionsService::normalizeTitleId(rawTid);
        if (norm.empty() || wanted.count(norm) == 0)
            return;
        auto it = result.find(norm);
        if (it == result.end() || isBetterCatalogMatch(entry, it->second))
            result[norm] = entry;
    };

    for (const auto& entry : *entriesPtr) {
        consider(entry.titleId, entry);
        for (const auto& t : entry.titles)
            consider(t.titleId, entry);
    }
    return result;
}

inline std::string compactLanguageTag(const CatalogEntry& entry) {
    bool hasRu = false;
    bool hasEn = false;
    for (const auto& lang : entry.languagesInterface) {
        const std::string lower = storefront::lowerAscii(lang);
        if (lower.find("ru") != std::string::npos ||
            lower.find("rus") != std::string::npos) {
            hasRu = true;
        } else if (lower.find("en") != std::string::npos) {
            hasEn = true;
        }
    }
    if (!hasRu && !entry.interfaceLang.empty()) {
        const std::string lower = storefront::lowerAscii(entry.interfaceLang);
        if (lower.find("ru") != std::string::npos ||
            entry.interfaceLang.find("Рус") != std::string::npos ||
            entry.interfaceLang.find("рус") != std::string::npos) {
            hasRu = true;
        } else if (lower.find("en") != std::string::npos ||
                   entry.interfaceLang.find("Англ") != std::string::npos ||
                   entry.interfaceLang.find("англ") != std::string::npos) {
            hasEn = true;
        }
    }
    if (hasRu)
        return "RU";
    if (hasEn)
        return "EN";
    return {};
}

inline bool isFocusInside(brls::View* container) {
    if (!container)
        return false;
    brls::View* focus = brls::Application::getCurrentFocus();
    for (brls::View* v = focus; v; v = v->getParent()) {
        if (v == container)
            return true;
    }
    return false;
}

inline void safeMoveFocusOutOf(brls::View* container, brls::View* fallback) {
    if (fallback && isFocusInside(container))
        brls::Application::giveFocus(fallback);
}

inline brls::Button* makeCompactButton(const std::string& text,
                                       const brls::ButtonStyle* style,
                                       std::function<void()> onClick) {
    auto* btn = new brls::Button();
    btn->setStyle(style);
    btn->setHeight(38);
    btn->setPadding(0, 14, 0, 14);
    btn->setMarginRight(8);
    btn->setShrink(0.0f);
    btn->setFontSize(theme::kFontCaption);
    btn->setText(text);
    btn->registerClickAction([onClick = std::move(onClick)](brls::View*) {
        onClick();
        return true;
    });
    return btn;
}

inline brls::Box* makePill(const std::string& text,
                           NVGcolor bgColor,
                           NVGcolor textColor,
                           brls::Label** outLabel = nullptr,
                           float fontSize = 13.0f,
                           float marginRight = 6.0f) {
    auto* pill = new brls::Box(brls::Axis::ROW);
    pill->setAlignItems(brls::AlignItems::CENTER);
    pill->setPadding(3, 9, 3, 9);
    pill->setCornerRadius(10.0f);
    pill->setBackgroundColor(bgColor);
    pill->setMarginRight(marginRight);
    pill->setShrink(0.0f);

    auto* label = new brls::Label();
    label->setText(text);
    label->setFontSize(fontSize);
    label->setTextColor(textColor);
    label->setSingleLine(true);
    pill->addView(label);
    if (outLabel)
        *outLabel = label;
    return pill;
}

// Clean bottom action sheet (no misleading radio checkmark like brls::Dropdown).
class ActionSheetActivity : public brls::Activity {
public:
    ActionSheetActivity(std::string title,
                        std::vector<std::string> items,
                        std::function<void(int)> onSelect)
        : title_(std::move(title)),
          items_(std::move(items)),
          onSelect_(std::move(onSelect)) {}

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidthPercentage(100.0f);
        root->setHeightPercentage(100.0f);
        root->setJustifyContent(brls::JustifyContent::FLEX_END);
        root->setBackgroundColor(nvgRGBA(0, 0, 0, 155));

        auto* panel = new brls::Box(brls::Axis::COLUMN);
        panel->setWidthPercentage(100.0f);
        panel->setBackgroundColor(theme::panel());
        panel->setPadding(18, 44, 24, 44);
        panel->setLineColor(nvgTransRGBA(theme::meterBorder(), 70));
        panel->setLineTop(1.0f);

        auto* titleLbl = new brls::Label();
        titleLbl->setText(title_);
        titleLbl->setFontSize(22.0f);
        titleLbl->setTextColor(theme::textPrimary());
        titleLbl->setSingleLine(true);
        titleLbl->setMarginBottom(14);
        panel->addView(titleLbl);

        for (size_t i = 0; i < items_.size(); ++i) {
            auto* row = new brls::DetailCell();
            row->title->setText(items_[i]);
            row->detail->setText("");
            const int idx = static_cast<int>(i);
            row->registerClickAction([this, idx](brls::View*) {
                auto cb = onSelect_;
                brls::Application::popActivity(brls::TransitionAnimation::FADE,
                                               [cb, idx] {
                                                   if (cb)
                                                       cb(idx);
                                               });
                return true;
            });
            row->addGestureRecognizer(new brls::TapGestureRecognizer(row));
            panel->addView(row);
            if (i == 0)
                firstRow_ = row;
        }

        root->registerAction(
            tr("pipensx/common/cancel"), brls::BUTTON_B,
            [](brls::View*) {
                brls::Application::popActivity(brls::TransitionAnimation::FADE);
                return true;
            });

        root->addView(panel);
        return root;
    }

    void onContentAvailable() override {
        if (firstRow_)
            brls::Application::giveFocus(firstRow_);
    }

    bool isTranslucent() override { return true; }

private:
    std::string title_;
    std::vector<std::string> items_;
    std::function<void(int)> onSelect_;
    brls::View* firstRow_ = nullptr;
};

// Multi-line text view clamped strictly to maxLines with UTF-8 ellipsis so
// cards in a 2-column storefront row keep identical height and alignment.
class ClampedTextView : public brls::View {
public:
    ClampedTextView(std::string text,
                    int maxLines,
                    float fontSize,
                    NVGcolor color,
                    float lineHeight = 1.24f)
        : text_(std::move(text)),
          maxLines_(std::max(1, maxLines)),
          fontSize_(fontSize),
          textColor_(color),
          lineHeight_(lineHeight) {
        setFocusable(false);
        setHeight(std::ceil(static_cast<float>(maxLines_) * fontSize_ * lineHeight_));
    }

    void setText(std::string text) {
        if (text_ == text)
            return;
        text_ = std::move(text);
        layoutDirty_ = true;
    }

    void setTextColor(NVGcolor color) {
        textColor_ = color;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        if (text_.empty() || width <= 4.0f)
            return;
        nvgSave(vg);
        nvgIntersectScissor(vg, x, y, width, height);
        nvgFontSize(vg, fontSize_);
        nvgFontFaceId(vg, brls::Application::getDefaultFont());
        nvgTextLineHeight(vg, lineHeight_);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        nvgFillColor(vg, a(textColor_));

        if (layoutDirty_ || std::abs(width - cachedWidth_) > 0.5f) {
            cachedWidth_ = width;
            layoutDirty_ = false;
            lines_.clear();
            lines_.reserve(static_cast<size_t>(maxLines_));

            const int ask = maxLines_ + 1;
            std::vector<NVGtextRow> rows(static_cast<size_t>(ask));
            const int nrows = nvgTextBreakLines(
                vg, text_.c_str(), nullptr, width, rows.data(), ask);
            const int keep = std::min(nrows, maxLines_);
            for (int r = 0; r < keep; ++r) {
                std::string line(rows[static_cast<size_t>(r)].start,
                                 rows[static_cast<size_t>(r)].end);
                // Strip leading spaces/tabs introduced after wrapped line breaks.
                if (r > 0) {
                    size_t lead = 0;
                    while (lead < line.size() &&
                           (line[lead] == ' ' || line[lead] == '\t')) {
                        ++lead;
                    }
                    if (lead > 0)
                        line.erase(0, lead);
                }
                const bool isLast = (r == maxLines_ - 1);
                if (isLast && nrows >= maxLines_) {
                    const char* tail = rows[static_cast<size_t>(r)].end;
                    while (*tail == ' ' || *tail == '\t' ||
                           *tail == '\n' || *tail == '\r') {
                        ++tail;
                    }
                    const bool truncated = (nrows > maxLines_) || (*tail != '\0');
                    if (truncated) {
                        while (!line.empty() &&
                               (line.back() == ' ' || line.back() == '\t' ||
                                line.back() == '\n' || line.back() == '\r')) {
                            line.pop_back();
                        }
                        static constexpr const char* kEllipsis = "\xE2\x80\xA6";
                        std::string candidate = line + kEllipsis;
                        float bounds[4] = {};
                        nvgTextBounds(vg, 0, 0, candidate.c_str(), nullptr, bounds);
                        while (!line.empty() && (bounds[2] - bounds[0]) > width) {
                            do {
                                line.pop_back();
                            } while (!line.empty() &&
                                     (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80);
                            while (!line.empty() && line.back() == ' ')
                                line.pop_back();
                            candidate = line + kEllipsis;
                            nvgTextBounds(vg, 0, 0, candidate.c_str(), nullptr, bounds);
                        }
                        line = std::move(candidate);
                    }
                }
                lines_.push_back(std::move(line));
            }
        }

        const float step = fontSize_ * lineHeight_;
        for (size_t i = 0; i < lines_.size(); ++i) {
            nvgText(vg, x, y + static_cast<float>(i) * step,
                    lines_[i].c_str(), lines_[i].c_str() + lines_[i].size());
        }
        nvgRestore(vg);
    }

private:
    std::string text_;
    int maxLines_ = 2;
    float fontSize_ = 14.5f;
    NVGcolor textColor_ = theme::textSecondary();
    float lineHeight_ = 1.24f;
    std::vector<std::string> lines_;
    float cachedWidth_ = -1.0f;
    bool layoutDirty_ = true;
};

// Hairline-bordered rounded card container for storefront hero/panels.
class BorderedPanel : public brls::Box {
public:
    BorderedPanel(brls::Axis axis, float radius, NVGcolor bgColor, int borderAlpha = 46)
        : brls::Box(axis), radius_(radius), borderAlpha_(borderAlpha) {
        setBackgroundColor(bgColor);
        setCornerRadius(radius);
        setShrink(0.0f);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        brls::Box::draw(vg, x, y, width, height, style, ctx);
        if (y + height < -32.0f || y > 752.0f)
            return;
        nvgSave(vg);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x + 0.5f, y + 0.5f, width - 1.0f, height - 1.0f, radius_);
        nvgStrokeWidth(vg, 1.0f);
        nvgStrokeColor(vg, a(nvgTransRGBA(theme::meterBorder(),
                                          static_cast<unsigned char>(borderAlpha_))));
        nvgStroke(vg);
        nvgRestore(vg);
    }

private:
    float radius_ = 16.0f;
    int borderAlpha_ = 46;
};

// Focusable storefront card with subtle hairline border when unfocused and
// optional focus callback (used to preserve focus across background refreshes).
class StorefrontCard : public brls::Box {
public:
    StorefrontCard(brls::Axis axis,
                   float radius,
                   NVGcolor bgColor,
                   std::function<void()> onClick = {},
                   std::function<void()> onFocus = {})
        : brls::Box(axis),
          radius_(radius), baseColor_(bgColor),
          onClick_(std::move(onClick)),
          onFocus_(std::move(onFocus)) {
        setFocusable(true);
        setBackgroundColor(bgColor);
        setCornerRadius(radius);
        setHighlightCornerRadius(radius);
        setClipsToBounds(false);
        setShrink(0.0f);
        registerClickAction([this](brls::View*) {
            if (onClick_) {
                onClick_();
                return true;
            }
            return false;
        });
        updateActionHint(brls::BUTTON_A, tr("pipensx/catalog/random_open"));
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
    }

    void setCallbacks(std::function<void()> onClick,
                      std::function<void()> onFocus = {}) {
        onClick_ = std::move(onClick);
        onFocus_ = std::move(onFocus);
    }

    void resetFocusVisual() {
        focusAnimFrom_ = 0.0f;
        focusAnimTarget_ = 0.0f;
        focusAnimStartMs_ = 0;
        if (lastAppliedMix_ != 0.0f) {
            lastAppliedMix_ = 0.0f;
            setBackgroundColor(baseColor_);
        }
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        focusAnimFrom_ = currentFocusMix();
        focusAnimTarget_ = 1.0f;
        focusAnimStartMs_ = now_ms();
        lastAppliedMix_ = focusAnimFrom_;
        setBackgroundColor(nvgLerpRGBA(baseColor_, theme::accent(), 0.14f * focusAnimFrom_));
        if (onFocus_)
            onFocus_();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        focusAnimFrom_ = currentFocusMix();
        focusAnimTarget_ = 0.0f;
        focusAnimStartMs_ = now_ms();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        const float mix = currentFocusMix();
        if (focusAnimStartMs_ != 0 && std::abs(mix - focusAnimTarget_) < 0.001f)
            focusAnimStartMs_ = 0;
        if (std::abs(mix - lastAppliedMix_) > 0.001f) {
            lastAppliedMix_ = mix;
            setBackgroundColor(nvgLerpRGBA(baseColor_, theme::accent(), 0.14f * mix));
        }
        brls::Box::draw(vg, x, y, width, height, style, ctx);
        if (y + height < -32.0f || y > 752.0f)
            return;
        nvgSave(vg);
        nvgBeginPath(vg);
        if (mix > 0.02f) {
            nvgRoundedRect(vg, x + 1.0f, y + 1.0f,
                           width - 2.0f, height - 2.0f, radius_);
            nvgStrokeWidth(vg, 2.0f);
            nvgStrokeColor(vg, a(nvgTransRGBA(theme::accent(),
                                 static_cast<unsigned char>(mix * 220.0f))));
        } else {
            nvgRoundedRect(vg, x + 0.5f, y + 0.5f,
                           width - 1.0f, height - 1.0f, radius_);
            nvgStrokeWidth(vg, 1.0f);
            nvgStrokeColor(vg, a(nvgTransRGBA(theme::meterBorder(), 44)));
        }
        nvgStroke(vg);
        nvgRestore(vg);
    }

private:
    static constexpr float kFocusFadeMs = 140.0f;

    float currentFocusMix() const {
        if (focusAnimStartMs_ == 0)
            return focusAnimTarget_;
        const uint64_t now = now_ms();
        if (now < focusAnimStartMs_)
            return focusAnimTarget_;
        const float t = std::clamp(
            static_cast<float>(now - focusAnimStartMs_) / kFocusFadeMs,
            0.0f, 1.0f);
        return focusAnimFrom_ + (focusAnimTarget_ - focusAnimFrom_) * t;
    }

    float radius_ = 16.0f;
    NVGcolor baseColor_;
    std::function<void()> onClick_;
    std::function<void()> onFocus_;
    float focusAnimFrom_ = 0.0f;
    float focusAnimTarget_ = 0.0f;
    float lastAppliedMix_ = 0.0f;
    uint64_t focusAnimStartMs_ = 0;
};

struct ResolvedCover {
    std::string url;
    bool preserveAspect = false;
};

inline std::vector<ResolvedCover> collectResolvedCoversFromIndex(
    const std::vector<std::string>& titleIds,
    const std::shared_ptr<const std::vector<CatalogEntry>>& entriesPtr,
    const std::unordered_map<std::string, size_t>& resolvedIndices,
    GameMetadataService* metadata,
    size_t maxCount = 4) {
    std::vector<ResolvedCover> covers;
    if (!metadata || !entriesPtr || maxCount == 0)
        return covers;
    const auto& entries = *entriesPtr;
    covers.reserve(std::min(maxCount, titleIds.size()));
    std::unordered_set<std::string> seenUrls;
    for (const auto& rawTid : titleIds) {
        if (covers.size() >= maxCount)
            break;
        const std::string tid = UserCollectionsService::normalizeTitleId(rawTid);
        if (tid.empty())
            continue;
        auto it = resolvedIndices.find(tid);
        if (it == resolvedIndices.end() || it->second >= entries.size())
            continue;
        const CatalogEntry& entry = entries[it->second];
        const GameMetadata* meta = metadata->findByInfoHash(
            entry.infoHash, entry.titleId);
        const CatalogRowPresentation rowPres =
            resolveCatalogRow(entry, meta);
        const auto& poster = entry.posterUrl;
        const auto& url = poster.empty() ? rowPres.iconUrl : poster;
        if (url.empty() || !seenUrls.insert(url).second)
            continue;
        covers.push_back({url, !poster.empty() || rowPres.iconPreserveAspect});
    }
    return covers;
}

inline std::vector<ResolvedCover> collectResolvedCovers(
    const std::vector<std::string>& titleIds,
    const std::unordered_map<std::string, CatalogEntry>& resolvedEntries,
    GameMetadataService* metadata,
    size_t maxCount = 4) {
    std::vector<ResolvedCover> covers;
    if (!metadata || maxCount == 0)
        return covers;
    covers.reserve(std::min(maxCount, titleIds.size()));
    std::unordered_set<std::string> seenUrls;
    for (const auto& rawTid : titleIds) {
        if (covers.size() >= maxCount)
            break;
        const std::string tid = UserCollectionsService::normalizeTitleId(rawTid);
        if (tid.empty())
            continue;
        auto it = resolvedEntries.find(tid);
        if (it == resolvedEntries.end())
            continue;
        const GameMetadata* meta = metadata->findByInfoHash(
            it->second.infoHash, it->second.titleId);
        const CatalogRowPresentation rowPres =
            resolveCatalogRow(it->second, meta);
        const auto& poster = it->second.posterUrl;
        const auto& url = poster.empty() ? rowPres.iconUrl : poster;
        if (url.empty() || !seenUrls.insert(url).second)
            continue;
        covers.push_back({url, !poster.empty() || rowPres.iconPreserveAspect});
    }
    return covers;
}

inline brls::Box* makeCoverTile(const ResolvedCover* cover,
                                GameMetadataService* metadata,
                                const std::shared_ptr<ImageRequestState>& imageState,
                                uint64_t imageGen,
                                float radius,
                                bool forceFill,
                                const std::string& overflowBadge = {}) {
    auto* slot = new brls::Box();
    slot->setCornerRadius(radius);
    slot->setBackgroundColor(theme::meterTrack());
    slot->setAlignItems(brls::AlignItems::CENTER);
    slot->setJustifyContent(brls::JustifyContent::CENTER);
    slot->setClipsToBounds(true);

    if (cover && !cover->url.empty() && metadata) {
        auto* img = new AsyncRgbaImage();
        img->setPositionType(brls::PositionType::ABSOLUTE);
        img->setPositionTop(0);
        img->setPositionLeft(0);
        img->setWidthPercentage(100);
        img->setHeightPercentage(100);
        img->setCornerRadius(radius);
        img->setClipsToBounds(true);
        img->setPosterBackdrop(!forceFill);
        img->setScalingType(!forceFill
            ? brls::ImageScalingType::FIT
            : brls::ImageScalingType::FILL);
        loadImageInto(img, metadata, cover->url, imageState, imageGen,
                      GameMetadataService::kImageDimGrid,
                      GameMetadataService::ImagePriority::Visible);
        slot->addView(img);
    }

    if (!overflowBadge.empty()) {
        // Full-tile dimmed scrim with centered +N label (BUG-087 #1).
        auto* scrim = new brls::Box(brls::Axis::ROW);
        scrim->setPositionType(brls::PositionType::ABSOLUTE);
        scrim->setPositionTop(0);
        scrim->setPositionLeft(0);
        scrim->setWidthPercentage(100.0f);
        scrim->setHeightPercentage(100.0f);
        scrim->setCornerRadius(radius);
        scrim->setBackgroundColor(nvgRGBA(14, 16, 22, 175));
        scrim->setAlignItems(brls::AlignItems::CENTER);
        scrim->setJustifyContent(brls::JustifyContent::CENTER);

        auto* lbl = new brls::Label();
        lbl->setText(overflowBadge);
        lbl->setFontSize(18.0f);
        lbl->setTextColor(theme::textPrimary());
        lbl->setSingleLine(true);
        scrim->addView(lbl);
        slot->addView(scrim);
    }
    return slot;
}

inline brls::Box* makeEmptyArtworkPanel(float height, float radius, float starSize) {
    auto* empty = new brls::Box(brls::Axis::ROW);
    empty->setHeight(height);
    empty->setCornerRadius(radius);
    empty->setBackgroundColor(theme::meterTrack());
    empty->setAlignItems(brls::AlignItems::CENTER);
    empty->setJustifyContent(brls::JustifyContent::CENTER);

    auto* star = new brls::Label();
    star->setText("★");
    star->setFontSize(starSize);
    star->setTextColor(nvgTransRGBA(theme::accent(), 105));
    star->setSingleLine(true);
    empty->addView(star);
    return empty;
}

inline void setLockedPercentColumn(brls::View* view, float percent) {
    if (!view)
        return;
    view->setGrow(0.0f);
    view->setShrink(0.0f);
    YGNodeStyleSetFlexBasis(view->getYGNode(), YGUndefined);
    YGNodeStyleSetWidthPercent(view->getYGNode(), percent);
    YGNodeStyleSetMinWidthPercent(view->getYGNode(), percent);
    YGNodeStyleSetMaxWidthPercent(view->getYGNode(), percent);
}

inline size_t countUtf8Codepoints(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80)
            ++n;
    }
    return n;
}

// Precomputed row metadata for CollectionDetailActivity's RecyclerFrame.
struct CollectionGameRowData {
    std::string tid;
    bool resolved = false;
    size_t catalogIndex = 0;
    std::string displayTitle;
    std::string rightMeta;
    std::string subMeta;
    std::string note;
    std::string iconUrl;
    bool iconPreserveAspect = false;
};

inline float estimateCollectionGameRowHeight(const CollectionGameRowData& row) {
    constexpr float kBaseRowHeight = 130.0f;
    if (row.note.empty())
        return kBaseRowHeight;
    size_t lines = 1;
    size_t lineChars = 0;
    for (size_t i = 0; i < row.note.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(row.note[i]);
        if (c == '\n') {
            ++lines;
            lineChars = 0;
            continue;
        }
        if ((c & 0xC0) != 0x80) {
            ++lineChars;
            if (lineChars >= 70) {
                ++lines;
                lineChars = 0;
            }
        }
    }
    lines = std::clamp<size_t>(lines, 1, 5);
    return std::max(kBaseRowHeight, 108.0f + static_cast<float>(lines) * 24.0f);
}

// Recycled game row for CollectionDetailActivity. Keeps a fixed number of
// Deko3D views and GPU textures alive regardless of collection size (15..200+).
class CollectionGameRowCell : public brls::RecyclerCell {
public:
    using RowCallback = std::function<void(const CollectionGameRowData&)>;

    CollectionGameRowCell(bool isCommunity,
                          RowCallback onOpen,
                          RowCallback onEditNote,
                          RowCallback onRemove)
        : onOpen_(std::move(onOpen)),
          onEditNote_(std::move(onEditNote)),
          onRemove_(std::move(onRemove)) {
        setFocusable(false);
        setAxis(brls::Axis::COLUMN);
        // Override RecyclerCell's default fixed height (listItemHeight ~60px)
        // so Yoga measures the full card + optional note height instead of
        // letting card_ overflow onto the next recycled row.
        setHeight(brls::View::AUTO);
        setPadding(0.0f, 18.0f, 10.0f, 4.0f);
        setClipsToBounds(false);
        setLineBottom(0);
        setLineColor(brls::TRANSPARENT);
        registerAction("", brls::BUTTON_A, [](brls::View*) { return false; },
                       /*hidden=*/true);

        card_ = new StorefrontCard(brls::Axis::ROW, 14.0f, theme::surface(),
                                   [this] {
                                       if (hasRow_ && onOpen_)
                                           onOpen_(row_);
                                   });
        card_->setAlignItems(brls::AlignItems::CENTER);
        card_->setPadding(12, 16, 12, 16);
        card_->setWidthPercentage(100.0f);
        card_->setGrow(0.0f);

        if (!isCommunity) {
            card_->registerAction(
                tr("pipensx/collections/note_action"), brls::BUTTON_X,
                [this](brls::View*) {
                    if (hasRow_ && onEditNote_)
                        onEditNote_(row_);
                    return true;
                });
            card_->registerAction(
                tr("pipensx/collections/remove_game_action"), brls::BUTTON_Y,
                [this](brls::View*) {
                    if (hasRow_ && onRemove_)
                        onRemove_(row_);
                    return true;
                });
        }

        auto* coverFrame = new BorderedPanel(
            brls::Axis::COLUMN, 12.0f, theme::meterTrack(), 40);
        coverFrame->setWidth(96.0f);
        coverFrame->setHeight(96.0f);
        coverFrame->setMarginRight(18.0f);
        coverFrame->setAlignItems(brls::AlignItems::CENTER);
        coverFrame->setJustifyContent(brls::JustifyContent::CENTER);
        coverFrame->setClipsToBounds(true);

        cover_ = new AsyncRgbaImage();
        cover_->setWidth(96.0f);
        cover_->setHeight(96.0f);
        cover_->setCornerRadius(11.0f);
        cover_->setClipsToBounds(true);
        coverFrame->addView(cover_);

        starLabel_ = new brls::Label();
        starLabel_->setText("★");
        starLabel_->setFontSize(26.0f);
        starLabel_->setTextColor(nvgTransRGBA(theme::textTertiary(), 120));
        starLabel_->setVisibility(brls::Visibility::GONE);
        coverFrame->addView(starLabel_);
        card_->addView(coverFrame);

        auto* infoCol = new brls::Box(brls::Axis::COLUMN);
        infoCol->setGrow(1.0f);
        infoCol->setShrink(1.0f);
        infoCol->setMinWidth(0.0f);
        infoCol->setJustifyContent(brls::JustifyContent::CENTER);

        auto* topLine = new brls::Box(brls::Axis::ROW);
        topLine->setAlignItems(brls::AlignItems::CENTER);

        titleLabel_ = new brls::Label();
        titleLabel_->setFontSize(22.0f);
        titleLabel_->setTextColor(theme::textPrimary());
        titleLabel_->setSingleLine(true);
        titleLabel_->setGrow(1.0f);
        titleLabel_->setShrink(1.0f);
        titleLabel_->setMarginRight(12);
        topLine->addView(titleLabel_);

        metaPill_ = makePill("", theme::panel(), theme::textSecondary(),
                             &metaLabel_, 13.0f, 0.0f);
        metaPill_->setVisibility(brls::Visibility::GONE);
        topLine->addView(metaPill_);
        infoCol->addView(topLine);

        subLabel_ = new brls::Label();
        subLabel_->setFontSize(14.5f);
        subLabel_->setTextColor(theme::textTertiary());
        subLabel_->setSingleLine(true);
        subLabel_->setMarginTop(4);
        infoCol->addView(subLabel_);

        noteBox_ = new brls::Box(brls::Axis::ROW);
        noteBox_->setAlignItems(brls::AlignItems::CENTER);
        noteBox_->setBackgroundColor(nvgTransRGBA(theme::accent(), 30));
        noteBox_->setCornerRadius(8.0f);
        noteBox_->setPadding(5, 12, 5, 8);
        noteBox_->setMarginTop(8);
        noteBox_->setVisibility(brls::Visibility::GONE);

        auto* bar = new brls::Box();
        bar->setWidth(3.5f);
        bar->setMinHeight(20.0f);
        bar->setCornerRadius(1.75f);
        bar->setBackgroundColor(theme::accent());
        bar->setMarginRight(10);
        bar->setShrink(0.0f);
        YGNodeStyleSetAlignSelf(bar->getYGNode(), YGAlignStretch);
        noteBox_->addView(bar);

        noteLabel_ = new brls::Label();
        noteLabel_->setFontSize(16.0f);
        noteLabel_->setTextColor(theme::accent());
        noteLabel_->setSingleLine(false);
        noteLabel_->setGrow(1.0f);
        noteLabel_->setShrink(1.0f);
        noteBox_->addView(noteLabel_);
        infoCol->addView(noteBox_);

        card_->addView(infoCol);
        addView(card_);
    }

    void setRow(const CollectionGameRowData& row, GameMetadataService* metadata) {
        row_ = row;
        hasRow_ = true;

        setTextIfChanged(titleLabel_, row.displayTitle);
        titleLabel_->setTextColor(row.resolved ? theme::textPrimary()
                                               : theme::textSecondary());

        if (!row.rightMeta.empty()) {
            setTextIfChanged(metaLabel_, row.rightMeta);
            setVisibilityIfChanged(metaPill_, brls::Visibility::VISIBLE);
        } else {
            setVisibilityIfChanged(metaPill_, brls::Visibility::GONE);
        }

        if (!row.subMeta.empty()) {
            setTextIfChanged(subLabel_, row.subMeta);
            setVisibilityIfChanged(subLabel_, brls::Visibility::VISIBLE);
        } else {
            setVisibilityIfChanged(subLabel_, brls::Visibility::GONE);
        }

        if (!row.note.empty()) {
            setTextIfChanged(noteLabel_, std::string("«") + row.note + "»");
            setVisibilityIfChanged(noteBox_, brls::Visibility::VISIBLE);
        } else {
            setVisibilityIfChanged(noteBox_, brls::Visibility::GONE);
        }

        if (row.resolved && metadata && !row.iconUrl.empty()) {
            setVisibilityIfChanged(starLabel_, brls::Visibility::GONE);
            setVisibilityIfChanged(cover_, brls::Visibility::VISIBLE);
            const auto scaling = row.iconPreserveAspect
                ? brls::ImageScalingType::FIT
                : brls::ImageScalingType::FILL;
            if (cover_->getScalingType() != scaling)
                cover_->setScalingType(scaling);
            // Decode at kImageDimGrid (180px) for a 96x96 slot: crisp 1.87x
            // supersampling at 4x less GPU memory than kImageDimCard (360px).
            setArtworkUrl(cover_, metadata, row.iconUrl, currentIconUrl_,
                          imageState_, GameMetadataService::kImageDimGrid,
                          GameMetadataService::ImagePriority::Visible);
        } else {
            resetCover();
            setVisibilityIfChanged(cover_, brls::Visibility::GONE);
            setVisibilityIfChanged(starLabel_, brls::Visibility::VISIBLE);
        }
    }

    void prepareForReuse() override {
        brls::RecyclerCell::prepareForReuse();
        hasRow_ = false;
        card_->resetFocusVisual();
        resetCover();
    }

    brls::View* getDefaultFocus() override { return card_; }

    const std::string& titleId() const { return row_.tid; }

private:
    void resetCover() {
        currentIconUrl_.clear();
        if (imageState_) {
            imageState_->generation.fetch_add(1);
            imageState_->pending = false;
        }
        if (cover_)
            cover_->resetArtwork();
    }

    StorefrontCard* card_ = nullptr;
    AsyncRgbaImage* cover_ = nullptr;
    brls::Label* starLabel_ = nullptr;
    brls::Label* titleLabel_ = nullptr;
    brls::Box* metaPill_ = nullptr;
    brls::Label* metaLabel_ = nullptr;
    brls::Label* subLabel_ = nullptr;
    brls::Box* noteBox_ = nullptr;
    brls::Label* noteLabel_ = nullptr;
    std::string currentIconUrl_;
    std::shared_ptr<ImageRequestState> imageState_ =
        std::make_shared<ImageRequestState>();
    CollectionGameRowData row_;
    bool hasRow_ = false;
    RowCallback onOpen_;
    RowCallback onEditNote_;
    RowCallback onRemove_;
};

// Precomputed card model for CollectionsTabView's 2-column RecyclerFrame.
struct CollectionCardData {
    std::string key;
    bool isCommunity = false;
    std::string id;
    std::string title;
    std::string description;
    bool hasDescription = false;
    std::string summary;
    // Community cards use plain likes text; local cards use a pill badge.
    std::string likesText;
    bool liked = false;
    std::string pillText;
    bool pillSuccess = false;
    std::vector<ResolvedCover> covers;
    std::string overflowBadge;
};

// Recycled storefront card for a single collection in the 2-column grid.
class CollectionCardView : public StorefrontCard {
public:
    static constexpr size_t kCoverSlots = 6;
    static constexpr float kCoverHeight = 125.0f;
    static constexpr float kCardHeight = 254.0f;

    CollectionCardView()
        : StorefrontCard(brls::Axis::COLUMN, 16.0f, theme::surface()) {
        setPadding(12, 14, 11, 14);
        setWidthPercentage(100.0f);
        setHeight(kCardHeight);
        setGrow(0.0f);
        setShrink(0.0f);

        emptyCover_ = makeEmptyArtworkPanel(kCoverHeight, 10.0f, 30.0f);
        emptyCover_->setMarginBottom(8.0f);
        addView(emptyCover_);

        coverStrip_ = new brls::Box(brls::Axis::ROW);
        coverStrip_->setWidthPercentage(100.0f);
        coverStrip_->setHeight(kCoverHeight);
        coverStrip_->setMarginBottom(8.0f);
        coverStrip_->setShrink(0.0f);
        coverStrip_->setVisibility(brls::Visibility::GONE);

        constexpr float kGap = 8.0f;
        for (size_t i = 0; i < kCoverSlots; ++i) {
            auto* cell = new brls::Box(brls::Axis::COLUMN);
            cell->setHeight(kCoverHeight);
            cell->setPadding(0, kGap * (kCoverSlots - 1 - i) / kCoverSlots,
                             0, kGap * i / kCoverSlots);
            setLockedPercentColumn(cell, 100.0f / kCoverSlots);

            auto* slot = new brls::Box();
            slot->setWidthPercentage(100.0f);
            slot->setHeight(kCoverHeight);
            slot->setCornerRadius(8.0f);
            slot->setBackgroundColor(theme::meterTrack());
            slot->setAlignItems(brls::AlignItems::CENTER);
            slot->setJustifyContent(brls::JustifyContent::CENTER);
            slot->setClipsToBounds(true);

            auto* img = new AsyncRgbaImage();
            img->setPositionType(brls::PositionType::ABSOLUTE);
            img->setPositionTop(0);
            img->setPositionLeft(0);
            img->setWidthPercentage(100);
            img->setHeightPercentage(100);
            img->setCornerRadius(8.0f);
            img->setClipsToBounds(true);
            img->setPosterBackdrop(true);
            img->setScalingType(brls::ImageScalingType::FIT);
            slot->addView(img);

            auto* scrim = new brls::Box(brls::Axis::ROW);
            scrim->setPositionType(brls::PositionType::ABSOLUTE);
            scrim->setPositionTop(0);
            scrim->setPositionLeft(0);
            scrim->setWidthPercentage(100.0f);
            scrim->setHeightPercentage(100.0f);
            scrim->setCornerRadius(8.0f);
            scrim->setBackgroundColor(nvgRGBA(14, 16, 22, 175));
            scrim->setAlignItems(brls::AlignItems::CENTER);
            scrim->setJustifyContent(brls::JustifyContent::CENTER);
            scrim->setVisibility(brls::Visibility::GONE);

            auto* scrimLbl = new brls::Label();
            scrimLbl->setFontSize(18.0f);
            scrimLbl->setTextColor(theme::textPrimary());
            scrimLbl->setSingleLine(true);
            scrim->addView(scrimLbl);
            slot->addView(scrim);

            cell->addView(slot);
            coverStrip_->addView(cell);

            slotCells_[i] = cell;
            slotImages_[i] = img;
            slotScrims_[i] = scrim;
            slotScrimLabels_[i] = scrimLbl;
            slotStates_[i] = std::make_shared<ImageRequestState>();
        }
        addView(coverStrip_);

        auto* titleRow = new brls::Box(brls::Axis::ROW);
        titleRow->setAlignItems(brls::AlignItems::CENTER);
        titleRow->setMarginBottom(2.0f);

        titleLabel_ = new brls::Label();
        titleLabel_->setFontSize(22.0f);
        titleLabel_->setTextColor(theme::textPrimary());
        titleLabel_->setSingleLine(true);
        titleLabel_->setGrow(1.0f);
        titleLabel_->setShrink(1.0f);
        titleLabel_->setMinWidth(0.0f);
        titleLabel_->setMarginRight(10.0f);
        titleRow->addView(titleLabel_);

        likesLabel_ = new brls::Label();
        likesLabel_->setFontSize(15.0f);
        likesLabel_->setShrink(0.0f);
        likesLabel_->setVisibility(brls::Visibility::GONE);
        titleRow->addView(likesLabel_);

        badgePill_ = makePill("", theme::panel(), theme::textSecondary(),
                              &badgeLabel_, 12.5f, 0.0f);
        badgePill_->setVisibility(brls::Visibility::GONE);
        titleRow->addView(badgePill_);
        addView(titleRow);

        descView_ = new ClampedTextView(
            "", 2, 16.0f, theme::textSecondary(), 1.20f);
        descView_->setMarginBottom(6.0f);
        addView(descView_);

        summaryLabel_ = new brls::Label();
        summaryLabel_->setFontSize(14.0f);
        summaryLabel_->setTextColor(theme::textSecondary());
        summaryLabel_->setSingleLine(true);
        addView(summaryLabel_);
    }

    void setCard(const CollectionCardData& data,
                 GameMetadataService* metadata,
                 std::function<void()> onClick,
                 std::function<void()> onFocus) {
        if (getVisibility() != brls::Visibility::VISIBLE)
            setVisibility(brls::Visibility::VISIBLE);
        if (!isFocusable())
            setFocusable(true);
        setCallbacks(std::move(onClick), std::move(onFocus));

        setTextIfChanged(titleLabel_, data.title);
        if (!data.likesText.empty()) {
            setTextIfChanged(likesLabel_, data.likesText);
            likesLabel_->setTextColor(data.liked ? theme::accent()
                                                 : theme::textSecondary());
            setVisibilityIfChanged(likesLabel_, brls::Visibility::VISIBLE);
        } else {
            setVisibilityIfChanged(likesLabel_, brls::Visibility::GONE);
        }

        if (!data.pillText.empty()) {
            setTextIfChanged(badgeLabel_, data.pillText);
            badgePill_->setBackgroundColor(
                data.pillSuccess ? nvgTransRGBA(theme::success(), 28)
                                 : theme::panel());
            badgeLabel_->setTextColor(data.pillSuccess ? theme::success()
                                                       : theme::textSecondary());
            setVisibilityIfChanged(badgePill_, brls::Visibility::VISIBLE);
        } else {
            setVisibilityIfChanged(badgePill_, brls::Visibility::GONE);
        }

        descView_->setText(data.description);
        descView_->setTextColor(data.hasDescription ? theme::textSecondary()
                                                    : theme::textTertiary());
        setTextIfChanged(summaryLabel_, data.summary);

        if (data.covers.empty() || !metadata) {
            setVisibilityIfChanged(emptyCover_, brls::Visibility::VISIBLE);
            setVisibilityIfChanged(coverStrip_, brls::Visibility::GONE);
            resetImages();
            return;
        }

        setVisibilityIfChanged(emptyCover_, brls::Visibility::GONE);
        setVisibilityIfChanged(coverStrip_, brls::Visibility::VISIBLE);
        const size_t count = std::min(data.covers.size(), kCoverSlots);
        for (size_t i = 0; i < kCoverSlots; ++i) {
            if (i < count) {
                setVisibilityIfChanged(slotCells_[i], brls::Visibility::VISIBLE);
                setArtworkUrl(slotImages_[i], metadata, data.covers[i].url,
                              slotUrls_[i], slotStates_[i],
                              GameMetadataService::kImageDimGrid,
                              GameMetadataService::ImagePriority::Visible);
                const bool showOverflow =
                    (i + 1 == count) && !data.overflowBadge.empty();
                if (showOverflow) {
                    setTextIfChanged(slotScrimLabels_[i], data.overflowBadge);
                    setVisibilityIfChanged(slotScrims_[i], brls::Visibility::VISIBLE);
                } else {
                    setVisibilityIfChanged(slotScrims_[i], brls::Visibility::GONE);
                }
            } else {
                setVisibilityIfChanged(slotCells_[i], brls::Visibility::GONE);
                setVisibilityIfChanged(slotScrims_[i], brls::Visibility::GONE);
                resetSlot(i);
            }
        }
    }

    void setEmpty() {
        if (getVisibility() != brls::Visibility::INVISIBLE)
            setVisibility(brls::Visibility::INVISIBLE);
        if (isFocusable())
            setFocusable(false);
        setCallbacks({}, {});
        resetFocusVisual();
        resetImages();
    }

    void resetImages() {
        for (size_t i = 0; i < kCoverSlots; ++i)
            resetSlot(i);
    }

private:
    void resetSlot(size_t i) {
        slotUrls_[i].clear();
        if (slotStates_[i]) {
            slotStates_[i]->generation.fetch_add(1);
            slotStates_[i]->pending = false;
        }
        if (slotImages_[i])
            slotImages_[i]->resetArtwork();
    }

    brls::Box* emptyCover_ = nullptr;
    brls::Box* coverStrip_ = nullptr;
    brls::Box* slotCells_[kCoverSlots] = {};
    AsyncRgbaImage* slotImages_[kCoverSlots] = {};
    brls::Box* slotScrims_[kCoverSlots] = {};
    brls::Label* slotScrimLabels_[kCoverSlots] = {};
    std::string slotUrls_[kCoverSlots];
    std::shared_ptr<ImageRequestState> slotStates_[kCoverSlots];
    brls::Label* titleLabel_ = nullptr;
    brls::Label* likesLabel_ = nullptr;
    brls::Box* badgePill_ = nullptr;
    brls::Label* badgeLabel_ = nullptr;
    ClampedTextView* descView_ = nullptr;
    brls::Label* summaryLabel_ = nullptr;
};

// One recycled 2-column row of CollectionCardView tiles. Mirrors GridRowCell
// from catalog_grid.hpp so UP/DOWN preserves the active column seamlessly.
class CollectionGridRowCell : public brls::RecyclerCell {
public:
    static constexpr float kRowHeight = CollectionCardView::kCardHeight + 12.0f;

    explicit CollectionGridRowCell(std::shared_ptr<int> focusColumn)
        : focusColumn_(std::move(focusColumn)) {
        setFocusable(false);
        setAxis(brls::Axis::ROW);
        setHeight(kRowHeight);
        setPadding(0.0f, 0.0f, 12.0f, 0.0f);
        setClipsToBounds(false);
        setLineBottom(0);
        setLineColor(brls::TRANSPARENT);
        registerAction("", brls::BUTTON_A, [](brls::View*) { return false; },
                       /*hidden=*/true);

        auto* leftCell = new brls::Box(brls::Axis::COLUMN);
        leftCell->setFocusable(false);
        leftCell->setClipsToBounds(false);
        leftCell->setPadding(0.0f, 9.0f, 0.0f, 0.0f);
        setLockedPercentColumn(leftCell, 50.0f);
        cards_[0] = new CollectionCardView();
        leftCell->addView(cards_[0]);
        addView(leftCell);

        auto* rightCell = new brls::Box(brls::Axis::COLUMN);
        rightCell->setFocusable(false);
        rightCell->setClipsToBounds(false);
        rightCell->setPadding(0.0f, 0.0f, 0.0f, 9.0f);
        setLockedPercentColumn(rightCell, 50.0f);
        cards_[1] = new CollectionCardView();
        rightCell->addView(cards_[1]);
        addView(rightCell);
    }

    void setRow(const CollectionCardData* left,
                const CollectionCardData* right,
                GameMetadataService* metadata,
                const std::function<void(const CollectionCardData&)>& onOpen,
                const std::function<void(const std::string&)>& onFocusKey) {
        activeCards_ = 0;
        const CollectionCardData* items[2] = {left, right};
        for (int i = 0; i < 2; ++i) {
            if (items[i]) {
                ++activeCards_;
                const CollectionCardData item = *items[i];
                std::shared_ptr<int> column = focusColumn_;
                cards_[i]->setCard(
                    item, metadata,
                    [onOpen, item] {
                        if (onOpen)
                            onOpen(item);
                    },
                    [column, i, onFocusKey, key = item.key] {
                        if (column)
                            *column = i;
                        if (onFocusKey)
                            onFocusKey(key);
                    });
            } else {
                cards_[i]->setEmpty();
            }
        }
    }

    void prepareForReuse() override {
        brls::RecyclerCell::prepareForReuse();
        cards_[0]->resetFocusVisual();
        cards_[0]->resetImages();
        cards_[1]->resetFocusVisual();
        cards_[1]->resetImages();
    }

    brls::View* getDefaultFocus() override {
        if (getVisibility() != brls::Visibility::VISIBLE || activeCards_ <= 0)
            return brls::Box::getDefaultFocus();
        const int col = focusColumn_ ? std::clamp(*focusColumn_, 0, activeCards_ - 1) : 0;
        return cards_[col];
    }

    CollectionCardView* cardAt(int col) const {
        return (col >= 0 && col < activeCards_) ? cards_[col] : nullptr;
    }

private:
    std::shared_ptr<int> focusColumn_;
    CollectionCardView* cards_[2] = {};
    int activeCards_ = 0;
};

} // namespace collections_detail

// Full-screen collection detail page with a storefront hero header, 2x2 cover
// mosaic preview, spacious large-cover game cards, and accent note callouts.
// Performs zero SD or network I/O in its constructor; loads lazily in willAppear().
class CollectionDetailActivity : public brls::Activity {
public:
    CollectionDetailActivity(CollectionUiContext ctx,
                             bool isCommunity,
                             std::string collectionId,
                             std::function<void()> onChanged = {})
        : ctx_(std::move(ctx)),
          isCommunity_(isCommunity),
          collectionId_(std::move(collectionId)),
          onChanged_(std::move(onChanged)),
          alive_(std::make_shared<std::atomic<bool>>(true)),
          imageState_(std::make_shared<ImageRequestState>()) {}

    ~CollectionDetailActivity() override {
        alive_->store(false);
        if (imageState_)
            imageState_->generation.fetch_add(1);
    }

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setPadding(14, 36, 12, 36);
        root->setGrow(1.0f);
        root_ = root;

        // Storefront Hero Header Card.
        auto* headerCard = new collections_detail::BorderedPanel(
            brls::Axis::ROW, 16.0f, theme::panel(), 52);
        headerCard->setPadding(16, 20, 16, 20);
        headerCard->setMarginBottom(14);
        headerCard->setMarginRight(18);
        headerCard->setAlignItems(brls::AlignItems::CENTER);

        // Left: 176x176 2x2 cover mosaic preview.
        mosaicBox_ = new brls::Box(brls::Axis::COLUMN);
        mosaicBox_->setWidth(176.0f);
        mosaicBox_->setHeight(176.0f);
        mosaicBox_->setShrink(0.0f);
        mosaicBox_->setMarginRight(22.0f);
        headerCard->addView(mosaicBox_);

        // Right: pills, hero title, description, and action buttons.
        auto* heroInfo = new brls::Box(brls::Axis::COLUMN);
        heroInfo->setGrow(1.0f);
        heroInfo->setShrink(1.0f);
        heroInfo->setMinWidth(0.0f);
        heroInfo->setJustifyContent(brls::JustifyContent::CENTER);

        auto* metaRow = new brls::Box(brls::Axis::ROW);
        metaRow->setAlignItems(brls::AlignItems::CENTER);
        metaRow->setMarginBottom(6);

        badgePill_ = collections_detail::makePill(
            "", theme::surface(), theme::textSecondary(), &badgeLabel_, 13.0f, 8.0f);
        badgePill_->setVisibility(brls::Visibility::GONE);
        metaRow->addView(badgePill_);

        authorLabel_ = new brls::Label();
        authorLabel_->setFontSize(14.0f);
        authorLabel_->setTextColor(theme::textSecondary());
        authorLabel_->setMarginRight(10);
        authorLabel_->setSingleLine(true);
        metaRow->addView(authorLabel_);

        countPill_ = collections_detail::makePill(
            "", theme::surface(), theme::textSecondary(), &countLabel_, 13.0f, 6.0f);
        countPill_->setVisibility(brls::Visibility::GONE);
        metaRow->addView(countPill_);

        notesPill_ = collections_detail::makePill(
            "", nvgTransRGBA(theme::accent(), 30), theme::accent(),
            &notesLabel_, 13.0f, 6.0f);
        notesPill_->setVisibility(brls::Visibility::GONE);
        metaRow->addView(notesPill_);

        likesPill_ = collections_detail::makePill(
            "", theme::surface(), theme::textSecondary(), &likesLabel_, 13.0f, 6.0f);
        likesPill_->setVisibility(brls::Visibility::GONE);
        metaRow->addView(likesPill_);

        auto* metaSpacer = new brls::Box();
        metaSpacer->setGrow(1.0f);
        metaSpacer->setShrink(1.0f);
        metaRow->addView(metaSpacer);

        statusLabel_ = new brls::Label();
        statusLabel_->setFontSize(13.0f);
        statusLabel_->setTextColor(theme::textTertiary());
        statusLabel_->setSingleLine(true);
        metaRow->addView(statusLabel_);

        heroInfo->addView(metaRow);

        heroTitleLabel_ = new brls::Label();
        heroTitleLabel_->setFontSize(26.0f);
        heroTitleLabel_->setTextColor(theme::textPrimary());
        heroTitleLabel_->setSingleLine(true);
        heroTitleLabel_->setMarginBottom(6);
        heroInfo->addView(heroTitleLabel_);

        descLabel_ = new brls::Label();
        descLabel_->setFontSize(16.0f);
        descLabel_->setTextColor(theme::textSecondary());
        descLabel_->setSingleLine(false);
        descLabel_->setMarginBottom(14);
        heroInfo->addView(descLabel_);

        // Action buttons row.
        auto* actionsRow = new brls::Box(brls::Axis::ROW);
        actionsRow->setAlignItems(brls::AlignItems::CENTER);
        actionsRow->setShrink(0.0f);

        if (isCommunity_) {
            likeBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/action_like"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { toggleLikeAsync(); });
            actionsRow->addView(likeBtn_);
            actionButtons_.push_back(likeBtn_);

            copyBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/action_save_local"),
                &brls::BUTTONSTYLE_PRIMARY,
                [this] { saveCopyLocally(); });
            actionsRow->addView(copyBtn_);
            actionButtons_.push_back(copyBtn_);

            qrBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/qr_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { showQr(); });
            actionsRow->addView(qrBtn_);
            actionButtons_.push_back(qrBtn_);

            reportBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/report_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { openReportSheet(); });
            actionsRow->addView(reportBtn_);
            actionButtons_.push_back(reportBtn_);
        } else {
            editBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/edit_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { openEditDropdown(); });
            actionsRow->addView(editBtn_);
            actionButtons_.push_back(editBtn_);

            publishBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/publish_short"),
                &brls::BUTTONSTYLE_PRIMARY,
                [this] { publishAsync(); });
            actionsRow->addView(publishBtn_);
            actionButtons_.push_back(publishBtn_);

            unpublishBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/unpublish_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { unpublishAsync(); });
            actionsRow->addView(unpublishBtn_);
            actionButtons_.push_back(unpublishBtn_);

            qrBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/qr_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { showQr(); });
            actionsRow->addView(qrBtn_);
            actionButtons_.push_back(qrBtn_);

            reportBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/report_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { openReportSheet(); });
            actionsRow->addView(reportBtn_);
            actionButtons_.push_back(reportBtn_);

            exportBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/export_sd_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { exportToSd(); });
            actionsRow->addView(exportBtn_);
            actionButtons_.push_back(exportBtn_);

            deleteBtn_ = collections_detail::makeCompactButton(
                tr("pipensx/collections/delete_short"),
                &brls::BUTTONSTYLE_DEFAULT,
                [this] { confirmDelete(); });
            actionsRow->addView(deleteBtn_);
            actionButtons_.push_back(deleteBtn_);
        }

        heroInfo->addView(actionsRow);
        headerCard->addView(heroInfo);
        root->addView(headerCard);

        // Recycled games list (prevents Deko3D command-buffer overflow on 15+ game collections).
        recycler_ = new SmoothRecyclerFrame();
        recycler_->setGrow(1.0f);
        recycler_->estimatedRowHeight = 130.0f;
        recycler_->setPadding(4, 0, 24, 0);
        const bool communityMode = isCommunity_;
        recycler_->registerCell("game", [this, communityMode]() {
            return new collections_detail::CollectionGameRowCell(
                communityMode,
                [this](const collections_detail::CollectionGameRowData& row) {
                    openGameRow(row);
                },
                [this](const collections_detail::CollectionGameRowData& row) {
                    editGameNote(row.tid, row.displayTitle);
                },
                [this](const collections_detail::CollectionGameRowData& row) {
                    removeGameFromCollection(row.tid);
                });
        });
        gamesDataSource_ = new GamesDataSource(this);
        recycler_->setDataSource(gamesDataSource_, /*deleteDataSource=*/true);
        recycler_->setDefaultCellFocus(brls::IndexPath(0, 0));

        recyclerHost_ = recyclerHost(recycler_);
        recyclerHost_->setShrink(1.0f);
        root->addView(recyclerHost_);

        emptyLabel_ = new brls::Label();
        emptyLabel_->setText(tr("pipensx/collections/detail_empty_games"));
        emptyLabel_->setFontSize(theme::kFontSmall);
        emptyLabel_->setTextColor(theme::textTertiary());
        emptyLabel_->setSingleLine(false);
        emptyLabel_->setMarginTop(18);
        emptyLabel_->setMarginLeft(8);
        emptyLabel_->setVisibility(brls::Visibility::GONE);
        root->addView(emptyLabel_);

        auto* frame = new brls::AppletFrame(root);
        frame->setTitle(tr("pipensx/collections/detail_title"));
        frame_ = frame;
        return frame;
    }

    void willAppear(bool resetState) override {
        brls::Activity::willAppear(resetState);
        ensureCollectionsLoadedLazy(ctx_.userCollections, loaded_);
        std::string refocus = std::move(pendingRefocusTid_);
        pendingRefocusTid_.clear();
        pendingRefresh_ = false;
        refreshView(refocus);
    }

    void onContentAvailable() override {
        if (brls::View* first = firstVisibleActionButton())
            brls::Application::giveFocus(first);
    }

private:
    class GamesDataSource : public brls::RecyclerDataSource {
    public:
        explicit GamesDataSource(CollectionDetailActivity* owner)
            : owner_(owner) {}

        int numberOfSections(brls::RecyclerFrame*) override { return 1; }

        int numberOfRows(brls::RecyclerFrame*, int) override {
            return static_cast<int>(owner_->rows_.size());
        }

        brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                       brls::IndexPath index) override {
            auto* cell = static_cast<collections_detail::CollectionGameRowCell*>(
                recycler->dequeueReusableCell("game"));
            const size_t i = static_cast<size_t>(index.row);
            if (i < owner_->rows_.size())
                cell->setRow(owner_->rows_[i], owner_->ctx_.metadata);
            return cell;
        }

        float heightForRow(brls::RecyclerFrame*, brls::IndexPath index) override {
            const size_t i = static_cast<size_t>(index.row);
            if (i < owner_->rows_.size())
                return collections_detail::estimateCollectionGameRowHeight(owner_->rows_[i]);
            return 130.0f;
        }

    private:
        CollectionDetailActivity* owner_ = nullptr;
    };
    brls::Button* firstVisibleActionButton() const {
        for (brls::Button* btn : actionButtons_) {
            if (btn && btn->getVisibility() != brls::Visibility::GONE &&
                btn->isFocusable())
                return btn;
        }
        return nullptr;
    }

    std::string currentProxyUrl() const {
        return ctx_.settings ? ctx_.settings->get().proxyUrl : std::string();
    }

    void notifyChanged() {
        if (onChanged_)
            onChanged_();
    }

    void setBusy(bool busy, const std::string& status = {}) {
        networkBusy_ = busy;
        lastStatus_ = status;
        if (likeBtn_) {
            likeBtn_->setState(busy ? brls::ButtonState::DISABLED
                                    : brls::ButtonState::ENABLED);
        }
        if (reportBtn_) {
            reportBtn_->setState(busy ? brls::ButtonState::DISABLED
                                      : brls::ButtonState::ENABLED);
        }
        if (publishBtn_) {
            publishBtn_->setState(busy ? brls::ButtonState::DISABLED
                                       : brls::ButtonState::ENABLED);
        }
        if (unpublishBtn_) {
            unpublishBtn_->setState(busy ? brls::ButtonState::DISABLED
                                         : brls::ButtonState::ENABLED);
        }
        if (statusLabel_) {
            if (busy) {
                statusLabel_->setText(status.empty()
                    ? tr("pipensx/collections/working") : status);
                statusLabel_->setTextColor(theme::warning());
            } else {
                statusLabel_->setText(lastStatus_);
                statusLabel_->setTextColor(theme::textTertiary());
            }
        }
    }

    void ensureCatalogCache(const std::vector<std::string>& titleIds) {
        const uint64_t catGen = ctx_.catalog ? ctx_.catalog->generation() : 0;
        if (cacheValid_ && cacheCatalogGen_ == catGen &&
            cachedTitleIds_ == titleIds) {
            return;
        }
        resolvedEntryIndices_ = collections_detail::buildTitleIdIndexLookup(
            ctx_.catalog, titleIds, cachedCatalogEntries_);
        cachedTitleIds_ = titleIds;
        cacheCatalogGen_ = catGen;
        cacheValid_ = true;
    }

    void rebuildHeroMosaic(const std::vector<collections_detail::ResolvedCover>& covers,
                           uint64_t imageGen) {
        if (!mosaicBox_)
            return;
        mosaicBox_->clearViews();

        if (covers.empty()) {
            auto* empty = collections_detail::makeEmptyArtworkPanel(176.0f, 12.0f, 44.0f);
            empty->setWidth(176.0f);
            mosaicBox_->addView(empty);
            return;
        }

        if (covers.size() == 1) {
            auto* single = collections_detail::makeCoverTile(
                &covers[0], ctx_.metadata, imageState_, imageGen, 12.0f,
                /*forceFill=*/!covers[0].preserveAspect);
            single->setWidth(176.0f);
            single->setHeight(176.0f);
            mosaicBox_->addView(single);
            return;
        }

        // 2x2 mosaic of 84x84 rounded tiles with 8px gap (84 + 8 + 84 = 176px).
        for (int row = 0; row < 2; ++row) {
            auto* r = new brls::Box(brls::Axis::ROW);
            r->setHeight(84.0f);
            if (row == 0)
                r->setMarginBottom(8.0f);
            for (int col = 0; col < 2; ++col) {
                const size_t idx = static_cast<size_t>(row * 2 + col);
                const collections_detail::ResolvedCover* cov =
                    idx < covers.size() ? &covers[idx] : nullptr;
                auto* tile = collections_detail::makeCoverTile(
                    cov, ctx_.metadata, imageState_, imageGen, 10.0f,
                    /*forceFill=*/true);
                tile->setWidth(84.0f);
                tile->setHeight(84.0f);
                tile->setShrink(0.0f);
                if (col == 0)
                    tile->setMarginRight(8.0f);
                r->addView(tile);
            }
            mosaicBox_->addView(r);
        }
    }

    void refreshView(const std::string& refocusTitleId = {}) {
        if (!ctx_.userCollections || !recycler_)
            return;
        if (activityStackHasOverlay(root_)) {
            pendingRefresh_ = true;
            if (!refocusTitleId.empty())
                pendingRefocusTid_ = refocusTitleId;
            return;
        }

        std::string title;
        std::string description;
        std::string author;
        std::vector<std::string> titleIds;
        std::unordered_map<std::string, std::string> notes;
        bool published = false;
        int64_t likes = 0;
        bool liked = false;
        bool found = false;

        if (isCommunity_) {
            if (auto col = ctx_.userCollections->findCommunity(collectionId_)) {
                found = true;
                title = col->title;
                description = col->description;
                author = col->author;
                titleIds = col->titleIds;
                notes = col->notes;
                likes = col->likes;
                liked = ctx_.userCollections->isLiked(col->id);
            }
        } else {
            if (auto col = ctx_.userCollections->findLocal(collectionId_)) {
                found = true;
                title = col->title;
                description = col->description;
                author = col->author;
                titleIds = col->titleIds;
                notes = col->notes;
                published = col->published;
                likes = col->remoteLikes;
            }
        }

        if (frame_) {
            frame_->setTitle(tr("pipensx/collections/detail_title"));
        }

        const uint64_t imageGen = imageState_->generation.fetch_add(1) + 1;

        if (!found) {
            if (badgeLabel_ && badgePill_) {
                badgeLabel_->setText(tr("pipensx/collections/badge_missing"));
                badgePill_->setVisibility(brls::Visibility::VISIBLE);
            }
            if (authorLabel_)
                authorLabel_->setText("");
            if (countPill_)
                countPill_->setVisibility(brls::Visibility::GONE);
            if (notesPill_)
                notesPill_->setVisibility(brls::Visibility::GONE);
            if (likesPill_)
                likesPill_->setVisibility(brls::Visibility::GONE);
            if (heroTitleLabel_)
                heroTitleLabel_->setText(tr("pipensx/collections/not_found"));
            if (descLabel_)
                descLabel_->setText("");
            rebuildHeroMosaic({}, imageGen);
            collections_detail::safeMoveFocusOutOf(
                recyclerHost_, firstVisibleActionButton());
            rows_.clear();
            setVisibilityIfChanged(recyclerHost_, brls::Visibility::GONE);
            setVisibilityIfChanged(emptyLabel_, brls::Visibility::GONE);
            recycler_->reloadData();
            wireActionButtonNavigation(false);
            return;
        }

        // Header badge & metadata pills.
        if (badgeLabel_ && badgePill_) {
            if (isCommunity_) {
                badgeLabel_->setText(tr("pipensx/collections/badge_community"));
                badgeLabel_->setTextColor(theme::accent());
                badgePill_->setBackgroundColor(nvgTransRGBA(theme::accent(), 34));
            } else if (published) {
                badgeLabel_->setText(tr("pipensx/collections/badge_published"));
                badgeLabel_->setTextColor(theme::success());
                badgePill_->setBackgroundColor(nvgTransRGBA(theme::success(), 30));
            } else {
                badgeLabel_->setText(tr("pipensx/collections/badge_local"));
                badgeLabel_->setTextColor(theme::textSecondary());
                badgePill_->setBackgroundColor(theme::surface());
            }
            badgePill_->setVisibility(brls::Visibility::VISIBLE);
        }
        if (authorLabel_) {
            authorLabel_->setText(author.empty()
                ? std::string()
                : tr("pipensx/collections/by_author", author));
            authorLabel_->setVisibility(author.empty()
                ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
        }
        if (countLabel_ && countPill_) {
            countLabel_->setText(
                tr("pipensx/collections/games_count", titleIds.size()));
            countPill_->setVisibility(brls::Visibility::VISIBLE);
        }
        if (notesLabel_ && notesPill_) {
            if (!notes.empty()) {
                notesLabel_->setText(
                    tr("pipensx/collections/notes_count", notes.size()));
                notesPill_->setVisibility(brls::Visibility::VISIBLE);
            } else {
                notesPill_->setVisibility(brls::Visibility::GONE);
            }
        }
        if (likesLabel_ && likesPill_) {
            if ((isCommunity_ || published) && likes > 0) {
                likesLabel_->setText("♥ " + std::to_string(likes));
                const bool accentLike = isCommunity_ && liked;
                likesLabel_->setTextColor(
                    accentLike ? theme::accent() : theme::textSecondary());
                likesPill_->setBackgroundColor(
                    accentLike ? nvgTransRGBA(theme::accent(), 36) : theme::surface());
                likesPill_->setVisibility(brls::Visibility::VISIBLE);
            } else {
                likesPill_->setVisibility(brls::Visibility::GONE);
            }
        }
        if (heroTitleLabel_)
            heroTitleLabel_->setText(title);
        if (descLabel_) {
            if (description.empty()) {
                descLabel_->setText(tr("pipensx/collections/no_description"));
                descLabel_->setTextColor(theme::textTertiary());
            } else {
                descLabel_->setText(description);
                descLabel_->setTextColor(theme::textSecondary());
            }
        }

        // Action button states.
        if (isCommunity_ && likeBtn_) {
            likeBtn_->setText(std::string("♥ ") + tr(
                liked ? "pipensx/collections/liked_short"
                      : "pipensx/collections/like_short"));
            likeBtn_->setStyle(liked ? &brls::BUTTONSTYLE_PRIMARY
                                     : &brls::BUTTONSTYLE_DEFAULT);
        }
        if (!isCommunity_) {
            if (publishBtn_) {
                publishBtn_->setText(tr(published
                    ? "pipensx/collections/update_remote_short"
                    : "pipensx/collections/publish_short"));
            }
            if (unpublishBtn_) {
                if (!published && collections_detail::isFocusInside(unpublishBtn_)) {
                    brls::Application::giveFocus(
                        publishBtn_ ? static_cast<brls::View*>(publishBtn_)
                                    : static_cast<brls::View*>(editBtn_));
                }
                unpublishBtn_->setVisibility(published
                    ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
                unpublishBtn_->setFocusable(published);
            }
        }

        const bool hadFocusInList =
            collections_detail::isFocusInside(recyclerHost_);
        if (hadFocusInList) {
            collections_detail::safeMoveFocusOutOf(
                recyclerHost_, firstVisibleActionButton());
        }

        ensureCatalogCache(titleIds);

        // Populate hero 2x2 cover mosaic from resolved catalog entries.
        const auto heroCovers = collections_detail::collectResolvedCoversFromIndex(
            titleIds, cachedCatalogEntries_, resolvedEntryIndices_,
            ctx_.metadata, 4);
        rebuildHeroMosaic(heroCovers, imageGen);

        rows_.clear();
        rows_.reserve(titleIds.size());
        int refocusRowIdx = -1;
        const std::string locale = brls::Application::getLocale();
        const TextPreference pref = catalogTextPreference();

        for (const std::string& rawTid : titleIds) {
            const std::string tid =
                UserCollectionsService::normalizeTitleId(rawTid);
            if (tid.empty())
                continue;

            collections_detail::CollectionGameRowData row;
            row.tid = tid;
            row.note = UserCollectionsService::noteForTitle(notes, tid);

            const auto it = resolvedEntryIndices_.find(tid);
            const bool resolved =
                (it != resolvedEntryIndices_.end()) &&
                cachedCatalogEntries_ &&
                it->second < cachedCatalogEntries_->size();
            row.resolved = resolved;

            if (resolved) {
                row.catalogIndex = it->second;
                const CatalogEntry& entry = (*cachedCatalogEntries_)[it->second];
                const GameMetadata* meta = ctx_.metadata
                    ? ctx_.metadata->findByInfoHash(
                          entry.infoHash, entry.titleId)
                    : nullptr;
                const CatalogRowPresentation rowPres =
                    resolveCatalogRow(entry, meta);
                row.iconUrl = rowPres.iconUrl;
                row.iconPreserveAspect = rowPres.iconPreserveAspect;

                const CatalogPresentation pres = resolveCatalogPresentation(
                    entry, meta, pref, locale);
                const std::string rawTitle =
                    pres.title.empty() ? entry.title : pres.title;
                row.displayTitle =
                    storefront::cleanStorefrontGameTitle(rawTitle);

                if (entry.size > 0)
                    row.rightMeta = formatBytesShort(entry.size);
                const std::string langTag =
                    collections_detail::compactLanguageTag(entry);
                if (!langTag.empty()) {
                    if (!row.rightMeta.empty())
                        row.rightMeta += " · ";
                    row.rightMeta += langTag;
                }

                if (!pres.genre.empty())
                    row.subMeta = pres.genre;
                if (!pres.releaseDate.empty()) {
                    if (!row.subMeta.empty())
                        row.subMeta += " · ";
                    row.subMeta += pres.releaseDate;
                }
                if (row.subMeta.empty())
                    row.subMeta = collections_detail::upperHex(tid);
            } else {
                row.displayTitle = "Title ID: " + collections_detail::upperHex(tid);
                row.subMeta = tr("pipensx/collections/game_not_in_catalog");
            }

            if (!refocusTitleId.empty() && tid == refocusTitleId)
                refocusRowIdx = static_cast<int>(rows_.size());
            rows_.push_back(std::move(row));
        }

        const bool empty = rows_.empty();
        setVisibilityIfChanged(recyclerHost_, empty ? brls::Visibility::GONE
                                                    : brls::Visibility::VISIBLE);
        setVisibilityIfChanged(emptyLabel_, empty ? brls::Visibility::VISIBLE
                                                  : brls::Visibility::GONE);
        wireActionButtonNavigation(!empty);

        const int targetRow = refocusRowIdx >= 0 ? refocusRowIdx : 0;
        recycler_->setDefaultCellFocus(brls::IndexPath(0, targetRow));
        recycler_->reloadData();

        if (!empty && (refocusRowIdx >= 0 || hadFocusInList)) {
            auto alive = alive_;
            brls::sync([this, alive, targetRow] {
                if (!alive->load() || !recycler_ ||
                    activityStackHasOverlay(root_) ||
                    targetRow < 0 ||
                    static_cast<size_t>(targetRow) >= rows_.size()) {
                    return;
                }
                recycler_->selectRowAt(brls::IndexPath(0, targetRow), false);
                for (auto* cell :
                     visibleCells<collections_detail::CollectionGameRowCell>(recycler_)) {
                    if (cell->getIndexPath().row == targetRow) {
                        if (brls::View* def = cell->getDefaultFocus())
                            brls::Application::giveFocus(def);
                        return;
                    }
                }
            });
        }
    }

    void wireActionButtonNavigation(bool hasRows) {
        for (brls::Button* btn : actionButtons_) {
            if (!btn || !btn->isFocusable())
                continue;
            btn->setCustomNavigationRoute(
                brls::FocusDirection::DOWN,
                hasRows ? static_cast<brls::View*>(recycler_)
                        : static_cast<brls::View*>(btn));
        }
    }

    void openGameRow(const collections_detail::CollectionGameRowData& row) {
        if (!row.resolved || !cachedCatalogEntries_ ||
            row.catalogIndex >= cachedCatalogEntries_->size()) {
            brls::Application::notify(
                tr("pipensx/collections/game_not_in_catalog"));
            return;
        }
        CatalogEntry entryCopy = (*cachedCatalogEntries_)[row.catalogIndex];
        openGameDetail(std::move(entryCopy), row.tid);
    }

    void openGameDetail(CatalogEntry entry, const std::string& tid) {
        auto alive = alive_;
        auto onClose = [this, alive, tid] {
            if (!alive->load())
                return;
            // Defer the single reload until willAppear() once the child
            // activity is off the stack (prevents focusStack UAF & double rebuild).
            pendingRefresh_ = true;
            pendingRefocusTid_ = tid;
            notifyChanged();
        };
        brls::Application::pushActivity(new GameDetailActivity(
            std::move(entry), /*lastFailure=*/{}, ctx_.manager, ctx_.metadata,
            ctx_.installed, ctx_.settings,
            /*onFailure=*/[](const std::string&, const std::string&) {},
            /*onChange=*/[this, alive] {
                if (!alive->load())
                    return;
                notifyChanged();
            },
            std::move(onClose), ctx_.favorites, ctx_.deploy,
            /*autoInstall=*/false, /*portInstall=*/false, ctx_.autorun,
            ctx_.portUninstall, /*allowUninstall=*/false, ctx_.ultraNxIndex,
            ctx_.userCollections, ctx_.identity));
    }

    void editGameNote(const std::string& tid, const std::string& displayTitle) {
        auto alive = alive_;
        openEditTitleNoteIme(
            ctx_.userCollections, collectionId_, tid, displayTitle,
            [this, alive, tid] {
                if (!alive->load())
                    return;
                refreshView(tid);
                notifyChanged();
            });
    }

    // Invoked from the row's own Y action: defer the rebuild so the row (and
    // the action lambda currently executing) is not freed mid-call.
    void removeGameFromCollection(const std::string& tid) {
        if (!ctx_.userCollections || isCommunity_)
            return;
        brls::sync([this, alive = alive_, tid] {
            if (!alive->load() || !ctx_.userCollections)
                return;
            std::string neighbour;
            if (auto col = ctx_.userCollections->findLocal(collectionId_)) {
                const auto& ids = col->titleIds;
                auto it = std::find(ids.begin(), ids.end(), tid);
                if (it != ids.end()) {
                    if (it + 1 != ids.end())
                        neighbour = *(it + 1);
                    else if (it != ids.begin())
                        neighbour = *(it - 1);
                }
            }
            collections_detail::safeMoveFocusOutOf(
                recyclerHost_, firstVisibleActionButton());
            std::string err;
            if (!ctx_.userCollections->removeTitle(collectionId_, tid, err)) {
                brls::Application::notify(
                    tr("pipensx/collections/action_failed",
                       formatCollectionError(err)));
                return;
            }
            brls::Application::notify(tr("pipensx/collections/game_removed"));
            refreshView(UserCollectionsService::normalizeTitleId(neighbour));
            notifyChanged();
        });
    }

    void toggleLikeAsync() {
        if (!ctx_.userCollections || !isCommunity_ || networkBusy_)
            return;
        const bool nextLike = !ctx_.userCollections->isLiked(collectionId_);
        setBusy(true, tr("pipensx/collections/working"));
        const std::string proxy = currentProxyUrl();
        const std::string id = collectionId_;
        UserCollectionsService* cols = ctx_.userCollections;
        auto alive = alive_;
        brls::async([this, alive, cols, id, nextLike, proxy] {
            std::string err;
            const bool ok = cols->setCommunityLike(id, nextLike, proxy, err);
            brls::sync([this, alive, ok, nextLike, err] {
                if (!alive->load())
                    return;
                setBusy(false, ok ? "" : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr(nextLike ? "pipensx/collections/liked"
                                     : "pipensx/collections/unliked")
                       : tr("pipensx/collections/action_failed",
                            formatCollectionError(err)));
                refreshView();
                notifyChanged();
            });
        });
    }

    void saveCopyLocally() {
        if (!ctx_.userCollections || !isCommunity_)
            return;
        std::string err;
        auto created =
            ctx_.userCollections->copyCommunityToLocal(collectionId_, err);
        if (!created) {
            brls::Application::notify(
                tr("pipensx/collections/action_failed",
                   formatCollectionError(err)));
            return;
        }
        brls::Application::notify(
            tr("pipensx/collections/saved_local", created->title));
        notifyChanged();
    }

    void openReportSheet() {
        if (!ctx_.userCollections || !isCommunity_ || networkBusy_)
            return;
        const std::vector<std::string> reasons = {
            "spam", "offensive", "links", "broken"
        };
        const std::vector<std::string> labels = {
            tr("pipensx/collections/report_reason_spam"),
            tr("pipensx/collections/report_reason_offensive"),
            tr("pipensx/collections/report_reason_links"),
            tr("pipensx/collections/report_reason_broken"),
        };
        auto* sheet = new collections_detail::ActionSheetActivity(
            tr("pipensx/collections/report_title"), labels,
            [this, alive = alive_, reasons](int index) {
                if (!alive->load() || index < 0 ||
                    static_cast<size_t>(index) >= reasons.size()) {
                    return;
                }
                reportAsync(reasons[static_cast<size_t>(index)]);
            });
        brls::Application::pushActivity(sheet);
    }

    void reportAsync(const std::string& reason) {
        if (!ctx_.userCollections || !isCommunity_ || networkBusy_)
            return;
        setBusy(true, tr("pipensx/collections/reporting"));
        const std::string proxy = currentProxyUrl();
        const std::string id = collectionId_;
        UserCollectionsService* cols = ctx_.userCollections;
        auto alive = alive_;
        brls::async([this, alive, cols, id, reason, proxy] {
            std::string err;
            bool alreadyReported = false;
            const bool ok = cols->reportCommunityCollection(
                id, reason, proxy, err, &alreadyReported);
            brls::sync([this, alive, ok, alreadyReported, err] {
                if (!alive->load())
                    return;
                setBusy(false, ok ? "" : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr(alreadyReported
                                ? "pipensx/collections/report_already"
                                : "pipensx/collections/report_sent")
                       : tr("pipensx/collections/action_failed",
                            formatCollectionError(err)));
            });
        });
    }

    void showQr() {
        if (!ctx_.userCollections)
            return;
        std::string title = collectionId_;
        bool isRemote = isCommunity_;
        if (isCommunity_) {
            if (auto col = ctx_.userCollections->findCommunity(collectionId_))
                title = col->title;
        } else {
            if (auto col = ctx_.userCollections->findLocal(collectionId_)) {
                title = col->title;
                isRemote = col->published;
            }
        }
        const std::string url = ctx_.userCollections->buildShareUrl(collectionId_);
        showCollectionQrDialog(
            title, url,
            tr(isRemote ? "pipensx/collections/share_hint_remote"
                        : "pipensx/collections/share_hint_local",
               collectionId_));
    }

    void openEditDropdown() {
        if (!ctx_.userCollections || isCommunity_)
            return;
        auto colOpt = ctx_.userCollections->findLocal(collectionId_);
        if (!colOpt)
            return;
        const UserCollection col = *colOpt;
        std::vector<std::string> labels = {
            tr("pipensx/collections/action_edit_title"),
            tr("pipensx/collections/action_edit_desc"),
            tr("pipensx/collections/action_edit_author"),
        };
        auto* sheet = new collections_detail::ActionSheetActivity(
            col.title, labels,
            [this, alive = alive_, col](int index) {
                if (!alive->load() || !ctx_.userCollections)
                    return;
                if (index == 0) {
                    brls::Application::getImeManager()->openForText(
                        [this, alive](std::string text) {
                            brls::sync([this, alive, text = std::move(text)]() mutable {
                                if (!alive->load() || !ctx_.userCollections || text.empty())
                                    return;
                                auto cur = ctx_.userCollections->findLocal(collectionId_);
                                if (!cur)
                                    return;
                                std::string err;
                                if (!ctx_.userCollections->updateLocal(
                                        collectionId_, text, cur->description,
                                        cur->author, cur->titleIds, err)) {
                                    brls::Application::notify(
                                        tr("pipensx/collections/action_failed",
                                           formatCollectionError(err)));
                                    return;
                                }
                                refreshView();
                                notifyChanged();
                            });
                        },
                        tr("pipensx/collections/action_edit_title"), "", 64,
                        col.title, brls::KEYBOARD_DISABLE_NONE);
                } else if (index == 1) {
                    brls::Application::getImeManager()->openForText(
                        [this, alive](std::string text) {
                            brls::sync([this, alive, text = std::move(text)]() mutable {
                                if (!alive->load() || !ctx_.userCollections)
                                    return;
                                auto cur = ctx_.userCollections->findLocal(collectionId_);
                                if (!cur)
                                    return;
                                std::string err;
                                if (!ctx_.userCollections->updateLocal(
                                        collectionId_, cur->title, text,
                                        cur->author, cur->titleIds, err)) {
                                    brls::Application::notify(
                                        tr("pipensx/collections/action_failed",
                                           formatCollectionError(err)));
                                    return;
                                }
                                refreshView();
                                notifyChanged();
                            });
                        },
                        tr("pipensx/collections/action_edit_desc"), "", 280,
                        col.description, brls::KEYBOARD_DISABLE_NONE);
                } else if (index == 2) {
                    brls::Application::getImeManager()->openForText(
                        [this, alive](std::string text) {
                            brls::sync([this, alive, text = std::move(text)]() mutable {
                                if (!alive->load() || !ctx_.userCollections || text.empty())
                                    return;
                                auto cur = ctx_.userCollections->findLocal(collectionId_);
                                if (!cur)
                                    return;
                                std::string err;
                                if (!ctx_.userCollections->updateLocal(
                                        collectionId_, cur->title,
                                        cur->description, text, cur->titleIds,
                                        err)) {
                                    brls::Application::notify(
                                        tr("pipensx/collections/action_failed",
                                           formatCollectionError(err)));
                                    return;
                                }
                                if (ctx_.identity) {
                                    std::string idErr;
                                    ctx_.identity->setAuthor(text, idErr);
                                }
                                refreshView();
                                notifyChanged();
                            });
                        },
                        tr("pipensx/collections/action_edit_author"), "", 32,
                        col.author, brls::KEYBOARD_DISABLE_NONE);
                }
            });
        brls::Application::pushActivity(sheet);
    }

    void publishAsync() {
        if (!ctx_.userCollections || isCommunity_ || networkBusy_)
            return;
        setBusy(true, tr("pipensx/collections/publishing"));
        const std::string proxy = currentProxyUrl();
        const std::string id = collectionId_;
        UserCollectionsService* cols = ctx_.userCollections;
        auto alive = alive_;
        brls::async([this, alive, cols, id, proxy] {
            std::string err;
            const bool ok = cols->publishCollection(id, proxy, err);
            brls::sync([this, alive, ok, err] {
                if (!alive->load())
                    return;
                setBusy(false, ok ? tr("pipensx/collections/published_sync_note")
                                  : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr("pipensx/collections/published_sync_note")
                       : tr("pipensx/collections/action_failed",
                            formatCollectionError(err)));
                refreshView();
                notifyChanged();
            });
        });
    }

    void unpublishAsync() {
        if (!ctx_.userCollections || isCommunity_ || networkBusy_)
            return;
        setBusy(true, tr("pipensx/collections/unpublishing"));
        const std::string proxy = currentProxyUrl();
        const std::string id = collectionId_;
        UserCollectionsService* cols = ctx_.userCollections;
        auto alive = alive_;
        brls::async([this, alive, cols, id, proxy] {
            std::string err;
            const bool ok = cols->unpublishCollection(id, proxy, err);
            brls::sync([this, alive, ok, err] {
                if (!alive->load())
                    return;
                setBusy(false, ok ? tr("pipensx/collections/unpublished_ok")
                                  : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr("pipensx/collections/unpublished_ok")
                       : tr("pipensx/collections/action_failed",
                            formatCollectionError(err)));
                refreshView();
                notifyChanged();
            });
        });
    }

    void exportToSd() {
        if (!ctx_.userCollections || isCommunity_)
            return;
        std::string outPath;
        std::string err;
        if (!ctx_.userCollections->exportCollectionToFile(
                collectionId_, outPath, err)) {
            brls::Application::notify(
                tr("pipensx/collections/action_failed",
                   formatCollectionError(err)));
            return;
        }
        brls::Application::notify(
            tr("pipensx/collections/exported_file", outPath));
    }

    void confirmDelete() {
        if (!ctx_.userCollections || isCommunity_)
            return;
        auto colOpt = ctx_.userCollections->findLocal(collectionId_);
        if (!colOpt)
            return;
        std::string prompt = tr("pipensx/collections/delete_confirm", colOpt->title);
        if (colOpt->published) {
            prompt += "\n(" + tr("pipensx/collections/action_unpublish") + ")";
        }
        auto* dialog = new brls::Dialog(prompt);
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        if (colOpt->published) {
            dialog->addButton(
                tr("pipensx/collections/unpublish_short"),
                [this, alive = alive_] {
                    if (!alive->load())
                        return;
                    unpublishAsync();
                });
        }
        dialog->addButton(
            tr("pipensx/common/remove"),
            [this, alive = alive_] {
                if (!alive->load() || !ctx_.userCollections)
                    return;
                std::string err;
                if (!ctx_.userCollections->deleteLocal(collectionId_, err)) {
                    brls::Application::notify(
                        tr("pipensx/collections/action_failed",
                           formatCollectionError(err)));
                    return;
                }
                brls::Application::notify(tr("pipensx/collections/deleted"));
                auto cb = onChanged_;
                brls::Application::popActivity();
                brls::sync([cb] {
                    if (cb)
                        cb();
                });
            });
        dialog->open();
    }

    CollectionUiContext ctx_;
    bool isCommunity_ = false;
    std::string collectionId_;
    std::function<void()> onChanged_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::shared_ptr<ImageRequestState> imageState_;

    brls::AppletFrame* frame_ = nullptr;
    brls::Box* root_ = nullptr;
    brls::Box* mosaicBox_ = nullptr;
    brls::Box* badgePill_ = nullptr;
    brls::Label* badgeLabel_ = nullptr;
    brls::Label* authorLabel_ = nullptr;
    brls::Box* countPill_ = nullptr;
    brls::Label* countLabel_ = nullptr;
    brls::Box* notesPill_ = nullptr;
    brls::Label* notesLabel_ = nullptr;
    brls::Box* likesPill_ = nullptr;
    brls::Label* likesLabel_ = nullptr;
    brls::Label* statusLabel_ = nullptr;
    brls::Label* heroTitleLabel_ = nullptr;
    brls::Label* descLabel_ = nullptr;
    brls::Button* likeBtn_ = nullptr;
    brls::Button* copyBtn_ = nullptr;
    brls::Button* editBtn_ = nullptr;
    brls::Button* publishBtn_ = nullptr;
    brls::Button* unpublishBtn_ = nullptr;
    brls::Button* qrBtn_ = nullptr;
    brls::Button* reportBtn_ = nullptr;
    brls::Button* exportBtn_ = nullptr;
    brls::Button* deleteBtn_ = nullptr;
    std::vector<brls::Button*> actionButtons_;
    SmoothRecyclerFrame* recycler_ = nullptr;
    brls::Box* recyclerHost_ = nullptr;
    GamesDataSource* gamesDataSource_ = nullptr;
    brls::Label* emptyLabel_ = nullptr;
    std::vector<collections_detail::CollectionGameRowData> rows_;

    bool loaded_ = false;
    bool networkBusy_ = false;
    bool pendingRefresh_ = false;
    std::string pendingRefocusTid_;
    std::string lastStatus_;
    bool cacheValid_ = false;
    uint64_t cacheCatalogGen_ = 0;
    std::vector<std::string> cachedTitleIds_;
    std::shared_ptr<const std::vector<CatalogEntry>> cachedCatalogEntries_;
    std::unordered_map<std::string, size_t> resolvedEntryIndices_;
};

// Thin 3px horizontal progress bar for community catalog refreshes.
// Draws a sliding indeterminate indicator when progress < 0, or a filled
// percentage bar when progress is in [0, 1].
class RefreshProgressBar : public brls::View {
public:
    RefreshProgressBar() {
        setHeight(3.0f);
        setWidthPercentage(100.0f);
        setFocusable(false);
        setShrink(0.0f);
    }

    void setProgress(float p) {
        progress_ = p;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        if (width <= 0.0f || height <= 0.0f)
            return;
        const float r = height * 0.5f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, r);
        nvgFillColor(vg, nvgTransRGBA(theme::meterBorder(), 96));
        nvgFill(vg);

        if (progress_ >= 0.0f) {
            const float clamped = std::clamp(progress_, 0.0f, 1.0f);
            const float fillW = std::max(height, width * clamped);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x, y, fillW, height, r);
            nvgFillColor(vg, theme::accent());
            nvgFill(vg);
        } else {
            const float segW = std::max(32.0f, width * 0.28f);
            const float cycle = std::fmod(static_cast<float>(now_ms()) / 950.0f, 1.0f);
            const float offset = (width + segW) * cycle - segW;
            const float drawX = std::max(x, x + offset);
            const float drawEnd = std::min(x + width, x + offset + segW);
            if (drawEnd > drawX) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, drawX, y, drawEnd - drawX, height, r);
                nvgFillColor(vg, theme::accent());
                nvgFill(vg);
            }
        }
    }

private:
    float progress_ = -1.0f;
};

// Dedicated top-level Collections tab styled as a 2-column storefront gallery
// with 4-tile cover collage previews and focus preservation across refreshes.
// Performs zero SD or network I/O in its constructor.
class CollectionsTabView : public brls::Box {
public:
    explicit CollectionsTabView(CollectionUiContext ctx)
        : brls::Box(brls::Axis::COLUMN),
          ctx_(std::move(ctx)),
          alive_(std::make_shared<std::atomic<bool>>(true)),
          imageState_(std::make_shared<ImageRequestState>()) {
        constexpr float gridLeft = 8;
        constexpr float gridRight = 30;
        constexpr float gridTop = 8;
        constexpr float toolbarGap = 11;
        setPadding(toolbarGap, 22, 6, 32);
        setGrow(1.0f);

        auto* topBar = new brls::Box(brls::Axis::ROW);
        topBar->setAlignItems(brls::AlignItems::CENTER);
        topBar->setMarginBottom(toolbarGap - gridTop);
        topBar->setMarginLeft(gridLeft);
        topBar->setMarginRight(gridRight);
        topBar->setShrink(0.0f);

        auto addButton = [&](const std::string& text, std::function<void()> action) {
            auto* button = collections_detail::makeCompactButton(
                text, &brls::BUTTONSTYLE_DEFAULT, std::move(action));
            topBar->addView(button);
            topButtons_.push_back(button);
            return button;
        };
        communityBtn_ = addButton(tr("pipensx/collections/community_section"),
            [this] { showSection(false); });
        localBtn_ = addButton(tr("pipensx/collections/my_section"),
            [this] { showSection(true); });

        // Visual divider separating navigation tabs from action/filter controls (matches Games tab).
        auto* divider = new brls::Box();
        divider->setFocusable(false);
        divider->setWidth(1.0f);
        divider->setHeight(24.0f);
        divider->setMarginLeft(6.0f);
        divider->setMarginRight(14.0f);
        divider->setShrink(0.0f);
        divider->setBackgroundColor(nvgTransRGBA(theme::meterBorder(), 88));
        topBar->addView(divider);

        sortBtn_ = addButton(tr("pipensx/catalog/sort_popular") + " ↓",
            [this] { toggleSort(); });
        createBtn_ = addButton(tr("pipensx/collections/new_short"),
            [this] { openCreateCollectionIme(); });
        addButton(tr("pipensx/common/more"), [this] { openMore(); });

        auto* spacer = new brls::Box();
        spacer->setGrow(1.0f);
        spacer->setShrink(1.0f);
        topBar->addView(spacer);

        statusLabel_ = new brls::Label();
        statusLabel_->setFontSize(14.5f);
        statusLabel_->setTextColor(theme::textTertiary());
        statusLabel_->setSingleLine(true);
        statusLabel_->setShrink(1.0f);
        topBar->addView(statusLabel_);

        addView(topBar);

        progressBar_ = new RefreshProgressBar();
        progressBar_->setMarginLeft(gridLeft);
        progressBar_->setMarginRight(gridRight);
        progressBar_->setMarginBottom(4.0f);
        progressBar_->setVisibility(brls::Visibility::GONE);
        addView(progressBar_);

        recycler_ = new SmoothRecyclerFrame();
        recycler_->setGrow(1.0f);
        recycler_->estimatedRowHeight =
            collections_detail::CollectionGridRowCell::kRowHeight;
        recycler_->setPadding(gridTop, gridRight, 18, gridLeft);
        recycler_->registerCell("gridRow", [this]() {
            return new collections_detail::CollectionGridRowCell(focusColumn_);
        });
        gridDataSource_ = new GridDataSource(this);
        recycler_->setDataSource(gridDataSource_, /*deleteDataSource=*/true);
        recycler_->setDefaultCellFocus(brls::IndexPath(0, 0));

        recyclerHost_ = recyclerHost(recycler_);
        recyclerHost_->setShrink(1.0f);
        addView(recyclerHost_);

        emptyBox_ = new brls::Box(brls::Axis::COLUMN);
        emptyBox_->setPadding(gridTop, gridRight, 18, gridLeft + 6.0f);
        emptyBox_->setGrow(1.0f);
        emptyBox_->setShrink(1.0f);
        emptyBox_->setVisibility(brls::Visibility::GONE);

        emptyHintLabel_ = new brls::Label();
        emptyHintLabel_->setFontSize(theme::kFontSmall);
        emptyHintLabel_->setTextColor(theme::textTertiary());
        emptyHintLabel_->setSingleLine(false);
        emptyHintLabel_->setMarginBottom(12);
        emptyBox_->addView(emptyHintLabel_);

        auto* emptyCtaRow = new brls::Box(brls::Axis::ROW);
        emptyCtaBtn_ = collections_detail::makeCompactButton(
            "", &brls::BUTTONSTYLE_PRIMARY,
            [this] {
                if (emptyCtaAction_)
                    emptyCtaAction_();
            });
        emptyCtaRow->addView(emptyCtaBtn_);
        emptyBox_->addView(emptyCtaRow);
        addView(emptyBox_);

        registerAction(tr("pipensx/common/search"), brls::BUTTON_Y,
                       [this](brls::View*) {
                           openSearchIme();
                           return true;
                       });
        registerAction(tr("pipensx/collections/refresh_community"), brls::BUTTON_X,
                       [this](brls::View*) {
                           refreshCommunityAsync(/*silent=*/false);
                           return true;
                       });
    }

    ~CollectionsTabView() override {
        alive_->store(false);
        if (imageState_)
            imageState_->generation.fetch_add(1);
    }

    brls::View* getDefaultFocus() override {
        if (communityBtn_)
            return showLocal_ ? localBtn_ : communityBtn_;
        return brls::Box::getDefaultFocus();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        ensureCollectionsLoadedLazy(ctx_.userCollections, loaded_);
        rebuildList();
        if (resetState && recycler_)
            recycler_->setContentOffsetY(0.0f, false);
        if (!initialAutoRefreshStarted_ && ctx_.userCollections) {
            initialAutoRefreshStarted_ = true;
            const uint64_t lastWall =
                ctx_.settings ? ctx_.settings->get().lastCollectionsRefreshWallSec : 0;
            if (lastWall == 0 || !isLocalToday(static_cast<int64_t>(lastWall)))
                refreshCommunityAsync(/*silent=*/true);
        }
    }

    void willDisappear(bool resetState) override {
        brls::Box::willDisappear(resetState);
        if (imageState_)
            imageState_->generation.fetch_add(1);
    }

    void refreshIfStale() {
        if (!loaded_ || !ctx_.userCollections)
            return;
        const uint64_t catGen = ctx_.catalog ? ctx_.catalog->generation() : 0;
        if (pendingRebuild_ ||
            ctx_.userCollections->generation() != observedGeneration_ ||
            catGen != cacheCatalogGen_) {
            rebuildList();
        }
    }

private:
    class GridDataSource : public brls::RecyclerDataSource {
    public:
        explicit GridDataSource(CollectionsTabView* owner) : owner_(owner) {}

        int numberOfSections(brls::RecyclerFrame*) override { return 1; }

        int numberOfRows(brls::RecyclerFrame*, int) override {
            return static_cast<int>((owner_->cards_.size() + 1) / 2);
        }

        brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                       brls::IndexPath index) override {
            auto* cell = static_cast<collections_detail::CollectionGridRowCell*>(
                recycler->dequeueReusableCell("gridRow"));
            const size_t base = static_cast<size_t>(index.row) * 2;
            const collections_detail::CollectionCardData* left =
                base < owner_->cards_.size() ? &owner_->cards_[base] : nullptr;
            const collections_detail::CollectionCardData* right =
                base + 1 < owner_->cards_.size() ? &owner_->cards_[base + 1] : nullptr;
            cell->setRow(
                left, right, owner_->ctx_.metadata,
                [owner = owner_](const collections_detail::CollectionCardData& item) {
                    owner->openDetail(item.isCommunity, item.id);
                },
                [owner = owner_](const std::string& key) {
                    owner->focusedKey_ = key;
                });
            return cell;
        }

        float heightForRow(brls::RecyclerFrame*, brls::IndexPath) override {
            return collections_detail::CollectionGridRowCell::kRowHeight;
        }

    private:
        CollectionsTabView* owner_ = nullptr;
    };
    std::string currentProxyUrl() const {
        return ctx_.settings ? ctx_.settings->get().proxyUrl : std::string();
    }

    std::string defaultAuthor() const {
        if (ctx_.identity) {
            const std::string author = ctx_.identity->author();
            if (!author.empty())
                return author;
        }
        return "Player";
    }

    void updateStatusLabel() {
        if (!statusLabel_)
            return;
        if (networkBusy_) {
            statusLabel_->setText(lastStatus_.empty()
                ? tr("pipensx/collections/refreshing") : lastStatus_);
            statusLabel_->setTextColor(theme::warning());
            return;
        }
        if (!lastStatus_.empty()) {
            statusLabel_->setText(lastStatus_);
            statusLabel_->setTextColor(theme::textSecondary());
            return;
        }
        if (!searchQuery_.empty()) {
            statusLabel_->setText(tr("pipensx/common/search") + ": «" + searchQuery_ + "»");
            statusLabel_->setTextColor(theme::accent());
            return;
        }
        if (!showLocal_ && ctx_.userCollections &&
            ctx_.userCollections->lastRefreshUsedFallback()) {
            statusLabel_->setText(tr("pipensx/collections/mirror_fallback_hint"));
            statusLabel_->setTextColor(theme::warning());
            return;
        }
        if (ctx_.identity && ctx_.identity->hasIdentity()) {
            const std::string pk = ctx_.identity->pubkey();
            const std::string shortPk = pk.size() > 8 ? pk.substr(0, 8) : pk;
            statusLabel_->setText(defaultAuthor() + " · " + shortPk);
            statusLabel_->setTextColor(theme::textTertiary());
            return;
        }
        // Only show "local mode" hint on the "My collections" tab to avoid implying
        // that Community collections are offline.
        statusLabel_->setText(showLocal_ ? tr("pipensx/collections/local_only_hint")
                                         : std::string());
        statusLabel_->setTextColor(theme::textTertiary());
    }

    void setNetworkBusy(bool busy, const std::string& status = {}) {
        networkBusy_ = busy;
        lastStatus_ = status;
        if (progressBar_) {
            if (busy)
                progressBar_->setProgress(-1.0f);
            progressBar_->setVisibility(
                busy ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        }
        updateStatusLabel();
    }

    void ensureVisibleCatalogCache(const std::vector<std::string>& wantedTitleIds) {
        const uint64_t catGen = ctx_.catalog ? ctx_.catalog->generation() : 0;
        const uint64_t colGen = ctx_.userCollections ? ctx_.userCollections->generation() : 0;
        if (cacheValid_ && cacheCatalogGen_ == catGen && cacheColGen_ == colGen &&
            cachedWantedTitleIds_ == wantedTitleIds) {
            return;
        }
        resolvedEntryIndices_ = collections_detail::buildTitleIdIndexLookup(
            ctx_.catalog, wantedTitleIds, cachedCatalogEntries_);
        cachedWantedTitleIds_ = wantedTitleIds;
        cacheCatalogGen_ = catGen;
        cacheColGen_ = colGen;
        cacheValid_ = true;
    }

    void showSection(bool local) {
        showLocal_ = local;
        if (recycler_)
            recycler_->setContentOffsetY(0.0f, false);
        rebuildList();
    }

    void toggleSort() {
        sortNewest_ = !sortNewest_;
        if (recycler_)
            recycler_->setContentOffsetY(0.0f, false);
        rebuildList();
    }

    void openSearchIme() {
        brls::Application::getImeManager()->openForText(
            [this, alive = alive_](std::string query) {
                brls::sync([this, alive, query = std::move(query)]() mutable {
                    if (!alive->load())
                        return;
                    searchQuery_ = std::move(query);
                    if (recycler_)
                        recycler_->setContentOffsetY(0.0f, false);
                    rebuildList();
                });
            },
            tr("pipensx/common/search"), "", 64, searchQuery_,
            brls::KEYBOARD_DISABLE_NONE);
    }

    void openMore() {
        const bool canExport = ctx_.favorites && ctx_.catalog;
        const bool hasSearch = !searchQuery_.empty();
        std::vector<std::string> labels{
            tr("pipensx/collections/refresh_community"),
            tr("pipensx/collections/import_sd")};
        if (canExport)
            labels.push_back(tr("pipensx/collections/export_favorites"));
        if (hasSearch)
            labels.push_back(tr("pipensx/common/clear") + " — " + tr("pipensx/common/search"));
        auto* sheet = new collections_detail::ActionSheetActivity(
            tr("pipensx/common/more"), labels,
            [this, alive = alive_, canExport, hasSearch](int index) {
                if (!alive->load())
                    return;
                if (index == 0) {
                    refreshCommunityAsync(false);
                } else if (index == 1) {
                    importFromSdFlow();
                } else if (index == 2 && canExport) {
                    exportFavoritesFlow();
                } else if (hasSearch && index == (canExport ? 3 : 2)) {
                    searchQuery_.clear();
                    if (recycler_)
                        recycler_->setContentOffsetY(0.0f, false);
                    rebuildList();
                }
            });
        brls::Application::pushActivity(sheet);
    }

    static std::string collectionSummaryText(const std::string& author,
                                             size_t games, size_t notes) {
        std::string text = tr("pipensx/collections/games_count", games);
        if (notes)
            text += " · " + tr("pipensx/collections/notes_count", notes);
        if (!author.empty())
            text += " · " + tr("pipensx/collections/by_author", author);
        return text;
    }

    void fillCoversForCard(const std::vector<std::string>& titleIds,
                           collections_detail::CollectionCardData& out) {
        constexpr size_t kColumns = collections_detail::CollectionCardView::kCoverSlots;
        out.covers = collections_detail::collectResolvedCoversFromIndex(
            titleIds, cachedCatalogEntries_, resolvedEntryIndices_,
            ctx_.metadata, kColumns);
        if (!out.covers.empty() && titleIds.size() > out.covers.size()) {
            out.overflowBadge =
                "+" + std::to_string(titleIds.size() - out.covers.size());
        }
    }

    collections_detail::CollectionCardData makeCommunityCardData(
        const CommunityCollection& col, bool liked) {
        collections_detail::CollectionCardData data;
        data.key = "comm:" + col.id;
        data.isCommunity = true;
        data.id = col.id;
        data.title = col.title;
        data.hasDescription = !col.description.empty();
        data.description = data.hasDescription
            ? col.description
            : tr("pipensx/collections/no_description");
        data.summary = collectionSummaryText(
            col.author, col.titleIds.size(), col.notes.size());
        if (col.likes > 0) {
            data.likesText = "♥ " + std::to_string(col.likes);
            data.liked = liked;
        }
        fillCoversForCard(col.titleIds, data);
        return data;
    }

    collections_detail::CollectionCardData makeLocalCardData(
        const UserCollection& col) {
        collections_detail::CollectionCardData data;
        data.key = "user:" + col.id;
        data.isCommunity = false;
        data.id = col.id;
        data.title = std::string("★ ") + col.title;
        data.hasDescription = !col.description.empty();
        data.description = data.hasDescription
            ? col.description
            : tr("pipensx/collections/no_description");
        data.summary = collectionSummaryText(
            col.author, col.titleIds.size(), col.notes.size());
        if (col.published && col.remoteLikes > 0) {
            data.pillText = std::string("♥ ") + std::to_string(col.remoteLikes);
            data.pillSuccess = false;
        } else {
            data.pillText = tr(col.published
                ? "pipensx/collections/badge_published"
                : "pipensx/collections/badge_local");
            data.pillSuccess = col.published;
        }
        fillCoversForCard(col.titleIds, data);
        return data;
    }

    void wireTopBarNavigation(brls::View* downTarget) {
        brls::View* upTarget = showLocal_
            ? static_cast<brls::View*>(localBtn_)
            : static_cast<brls::View*>(communityBtn_);
        for (brls::Button* btn : topButtons_) {
            if (!btn || btn->getVisibility() == brls::Visibility::GONE ||
                !btn->isFocusable()) {
                continue;
            }
            btn->setCustomNavigationRoute(
                brls::FocusDirection::DOWN,
                downTarget ? downTarget : static_cast<brls::View*>(btn));
        }
        if (emptyCtaBtn_) {
            emptyCtaBtn_->setCustomNavigationRoute(
                brls::FocusDirection::UP,
                upTarget ? upTarget : static_cast<brls::View*>(emptyCtaBtn_));
        }
    }

    void setEmptyState(const std::string& text,
                       const std::string& ctaLabel,
                       std::function<void()> onCta) {
        setTextIfChanged(emptyHintLabel_, text);
        emptyCtaAction_ = std::move(onCta);
        const bool hasCta = !ctaLabel.empty() && static_cast<bool>(emptyCtaAction_);
        if (emptyCtaBtn_) {
            if (hasCta) {
                emptyCtaBtn_->setText(ctaLabel);
                setVisibilityIfChanged(emptyCtaBtn_, brls::Visibility::VISIBLE);
                emptyCtaBtn_->setFocusable(true);
            } else {
                setVisibilityIfChanged(emptyCtaBtn_, brls::Visibility::GONE);
                emptyCtaBtn_->setFocusable(false);
            }
        }
    }

    static bool matchesSearchQuery(const std::string& queryLower,
                                   const std::string& title,
                                   const std::string& desc,
                                   const std::string& author) {
        if (queryLower.empty())
            return true;
        return collections_detail::lowerUtf8Basic(title).find(queryLower) != std::string::npos ||
               collections_detail::lowerUtf8Basic(desc).find(queryLower) != std::string::npos ||
               collections_detail::lowerUtf8Basic(author).find(queryLower) != std::string::npos;
    }

    void rebuildList() {
        if (!recycler_ || !ctx_.userCollections)
            return;
        if (activityStackHasOverlay(this)) {
            pendingRebuild_ = true;
            return;
        }
        pendingRebuild_ = false;

        const bool hadFocusInList =
            collections_detail::isFocusInside(recyclerHost_) ||
            collections_detail::isFocusInside(emptyBox_);
        const std::string prevFocusedKey = focusedKey_;

        if (hadFocusInList) {
            brls::View* fallback = createBtn_
                ? static_cast<brls::View*>(createBtn_)
                : static_cast<brls::View*>(showLocal_ ? localBtn_ : communityBtn_);
            if (fallback)
                brls::Application::giveFocus(fallback);
        }

        imageState_->generation.fetch_add(1);
        updateStatusLabel();

        auto communities = ctx_.userCollections->listCommunity();
        auto locals = ctx_.userCollections->listLocal();
        observedGeneration_ = ctx_.userCollections->generation();

        if (sortBtn_) {
            sortBtn_->setText(
                tr(sortNewest_ ? "pipensx/catalog/sort_latest"
                               : "pipensx/catalog/sort_popular") + " ↓");
            const bool showSort = !showLocal_;
            if (!showSort && collections_detail::isFocusInside(sortBtn_))
                brls::Application::giveFocus(localBtn_);
            sortBtn_->setVisibility(showSort ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
            sortBtn_->setFocusable(showSort);
        }

        communityBtn_->setText(tr("pipensx/collections/community_section") +
                               " (" + std::to_string(communities.size()) + ")");
        localBtn_->setText(tr("pipensx/collections/my_section") +
                           " (" + std::to_string(locals.size()) + ")");
        communityBtn_->setStyle(showLocal_ ? &brls::BUTTONSTYLE_DEFAULT : &brls::BUTTONSTYLE_PRIMARY);
        localBtn_->setStyle(showLocal_ ? &brls::BUTTONSTYLE_PRIMARY : &brls::BUTTONSTYLE_DEFAULT);

        const std::string queryLower = collections_detail::lowerUtf8Basic(searchQuery_);
        cards_.clear();

        constexpr size_t kMaxCoverScanPerCard = 16;
        if (!showLocal_) {
            if (sortNewest_) {
                std::sort(communities.begin(), communities.end(),
                          [](const CommunityCollection& a, const CommunityCollection& b) {
                              if (a.updatedAt != b.updatedAt)
                                  return a.updatedAt > b.updatedAt;
                              if (a.likes != b.likes)
                                  return a.likes > b.likes;
                              return a.id < b.id;
                          });
            }
            std::vector<CommunityCollection> filtered;
            filtered.reserve(communities.size());
            for (const auto& col : communities) {
                if (matchesSearchQuery(queryLower, col.title, col.description, col.author))
                    filtered.push_back(col);
            }
            if (filtered.empty()) {
                if (!searchQuery_.empty()) {
                    setEmptyState(
                        tr("pipensx/common/search") + ": «" + searchQuery_ + "» — 0",
                        tr("pipensx/common/clear"),
                        [this] {
                            searchQuery_.clear();
                            if (recycler_)
                                recycler_->setContentOffsetY(0.0f, false);
                            rebuildList();
                        });
                } else {
                    setEmptyState(
                        tr("pipensx/collections/community_empty"),
                        tr("pipensx/collections/refresh_community"),
                        [this] { refreshCommunityAsync(false); });
                }
            } else {
                std::vector<std::string> visibleWanted;
                visibleWanted.reserve(filtered.size() * 8);
                for (const auto& col : filtered) {
                    const size_t take = std::min(col.titleIds.size(), kMaxCoverScanPerCard);
                    visibleWanted.insert(visibleWanted.end(),
                                         col.titleIds.begin(),
                                         col.titleIds.begin() + take);
                }
                ensureVisibleCatalogCache(visibleWanted);

                cards_.reserve(filtered.size());
                for (const auto& col : filtered) {
                    cards_.push_back(makeCommunityCardData(
                        col, ctx_.userCollections->isLiked(col.id)));
                }
            }
        } else {
            std::vector<UserCollection> filtered;
            filtered.reserve(locals.size());
            for (const auto& col : locals) {
                if (matchesSearchQuery(queryLower, col.title, col.description, col.author))
                    filtered.push_back(col);
            }
            if (filtered.empty()) {
                if (!searchQuery_.empty()) {
                    setEmptyState(
                        tr("pipensx/common/search") + ": «" + searchQuery_ + "» — 0",
                        tr("pipensx/common/clear"),
                        [this] {
                            searchQuery_.clear();
                            if (recycler_)
                                recycler_->setContentOffsetY(0.0f, false);
                            rebuildList();
                        });
                } else {
                    setEmptyState(
                        tr("pipensx/collections/my_empty"),
                        tr("pipensx/collections/new_short"),
                        [this] { openCreateCollectionIme(); });
                }
            } else {
                std::vector<std::string> visibleWanted;
                visibleWanted.reserve(filtered.size() * 8);
                for (const auto& col : filtered) {
                    const size_t take = std::min(col.titleIds.size(), kMaxCoverScanPerCard);
                    visibleWanted.insert(visibleWanted.end(),
                                         col.titleIds.begin(),
                                         col.titleIds.begin() + take);
                }
                ensureVisibleCatalogCache(visibleWanted);

                cards_.reserve(filtered.size());
                for (const auto& col : filtered)
                    cards_.push_back(makeLocalCardData(col));
            }
        }

        const bool empty = cards_.empty();
        setVisibilityIfChanged(recyclerHost_, empty ? brls::Visibility::GONE
                                                    : brls::Visibility::VISIBLE);
        setVisibilityIfChanged(emptyBox_, empty ? brls::Visibility::VISIBLE
                                                : brls::Visibility::GONE);

        if (empty) {
            wireTopBarNavigation(emptyCtaBtn_ && emptyCtaBtn_->isFocusable()
                ? static_cast<brls::View*>(emptyCtaBtn_)
                : nullptr);
            recycler_->reloadData();
            if (hadFocusInList && emptyCtaBtn_ && emptyCtaBtn_->isFocusable())
                brls::Application::giveFocus(emptyCtaBtn_);
            return;
        }

        wireTopBarNavigation(recycler_);

        int restoreRow = 0;
        int restoreCol = 0;
        if (!prevFocusedKey.empty()) {
            for (size_t i = 0; i < cards_.size(); ++i) {
                if (cards_[i].key == prevFocusedKey) {
                    restoreRow = static_cast<int>(i / 2);
                    restoreCol = static_cast<int>(i % 2);
                    break;
                }
            }
        }
        if (focusColumn_)
            *focusColumn_ = restoreCol;
        recycler_->setDefaultCellFocus(brls::IndexPath(0, restoreRow));
        recycler_->reloadData();

        if (hadFocusInList) {
            auto alive = alive_;
            brls::sync([this, alive, restoreRow, restoreCol] {
                if (!alive->load() || !recycler_ ||
                    activityStackHasOverlay(this) || cards_.empty()) {
                    return;
                }
                recycler_->selectRowAt(brls::IndexPath(0, restoreRow), false);
                for (auto* cell :
                     visibleCells<collections_detail::CollectionGridRowCell>(recycler_)) {
                    if (cell->getIndexPath().row == restoreRow) {
                        if (brls::View* card = cell->cardAt(restoreCol))
                            brls::Application::giveFocus(card);
                        else if (brls::View* def = cell->getDefaultFocus())
                            brls::Application::giveFocus(def);
                        return;
                    }
                }
            });
        }
    }

    void openDetail(bool isCommunity, const std::string& id) {
        focusedKey_ = (isCommunity ? "comm:" : "user:") + id;
        auto alive = alive_;
        brls::Application::pushActivity(new CollectionDetailActivity(
            ctx_, isCommunity, id, [this, alive] {
                if (!alive->load())
                    return;
                rebuildList();
            }));
    }

    void openCreateCollectionIme() {
        if (!ctx_.userCollections)
            return;
        brls::Application::getImeManager()->openForText(
            [this, alive = alive_](std::string title) {
                brls::sync([this, alive, title = std::move(title)]() mutable {
                    if (!alive->load() || !ctx_.userCollections || title.empty())
                        return;
                    std::string err;
                    auto created = ctx_.userCollections->createLocal(
                        title, "", defaultAuthor(), {}, err);
                    if (!created) {
                        brls::Application::notify(
                            tr("pipensx/collections/action_failed",
                               formatCollectionError(err)));
                        return;
                    }
                    brls::Application::notify(
                        tr("pipensx/collections/created", created->title));
                    showSection(true);
                });
            },
            tr("pipensx/collections/create_title"), "", 64, "",
            brls::KEYBOARD_DISABLE_NONE);
    }

    void exportFavoritesFlow() {
        if (!ctx_.userCollections || !ctx_.favorites || !ctx_.catalog)
            return;
        brls::Application::getImeManager()->openForText(
            [this, alive = alive_](std::string title) {
                brls::sync([this, alive, title = std::move(title)]() mutable {
                    if (!alive->load() || !ctx_.userCollections ||
                        !ctx_.favorites || !ctx_.catalog) {
                        return;
                    }
                    const std::string finalTitle = title.empty()
                        ? tr("pipensx/collections/default_favorites_title")
                        : title;
                    std::string err;
                    auto created = ctx_.userCollections->exportFavorites(
                        *ctx_.favorites, *ctx_.catalog, finalTitle, "",
                        defaultAuthor(), err);
                    if (!created) {
                        brls::Application::notify(
                            tr("pipensx/collections/action_failed",
                               formatCollectionError(err)));
                        return;
                    }
                    brls::Application::notify(
                        tr("pipensx/collections/exported_favorites",
                           created->title, created->titleIds.size()));
                    showSection(true);
                });
            },
            tr("pipensx/collections/export_favorites_prompt"), "", 64,
            tr("pipensx/collections/default_favorites_title"),
            brls::KEYBOARD_DISABLE_NONE);
    }

    void importFromSdFlow() {
        if (!ctx_.userCollections)
            return;
        std::string err;
        const size_t count =
            ctx_.userCollections->importCollectionsFromDirectory(err);
        if (count == 0) {
            brls::Application::notify(
                err.empty()
                    ? tr("pipensx/collections/import_sd_none")
                    : tr("pipensx/collections/action_failed",
                         formatCollectionError(err)));
            return;
        }
        brls::Application::notify(
            tr("pipensx/collections/import_sd_done", count));
        showSection(true);
    }

    void refreshCommunityAsync(bool silent) {
        if (!ctx_.userCollections || networkBusy_)
            return;
        setNetworkBusy(true, tr("pipensx/collections/refreshing"));
        const std::string proxy = currentProxyUrl();
        UserCollectionsService* cols = ctx_.userCollections;
        AppSettings* settings = ctx_.settings;
        const bool preferRu =
            settings ? shouldPreferRuCollectionsMirror(
                           settings->get(), brls::Application::getLocale())
                     : false;
        auto alive = alive_;
        brls::async([this, alive, cols, settings, proxy, preferRu, silent] {
            cols->setPreferRuMirror(preferRu);
            std::string err;
            auto onProgress = [this, alive](float p) {
                brls::sync([this, alive, p] {
                    if (!alive->load() || !networkBusy_)
                        return;
                    if (progressBar_)
                        progressBar_->setProgress(p);
                    if (p >= 0.0f && statusLabel_) {
                        const int pct = static_cast<int>(std::clamp(p, 0.0f, 1.0f) * 100.0f);
                        statusLabel_->setText(
                            tr("pipensx/collections/refreshing") + " " +
                            std::to_string(pct) + "%");
                    }
                });
            };
            const bool ok = cols->refreshCommunityIndex(proxy, err, onProgress);
            const auto source = cols->lastRefreshSource();
            const bool usedFallback = cols->lastRefreshUsedFallback();
            brls::sync([this, alive, settings, ok, source, usedFallback, err, silent] {
                if (!alive->load())
                    return;
                const bool fetchedFresh =
                    ok && source != CommunityRefreshSource::CacheOnly &&
                    source != CommunityRefreshSource::None;
                if (fetchedFresh && settings) {
                    AppSettingsData values = settings->get();
                    values.lastCollectionsRefreshWallSec =
                        static_cast<uint64_t>(time(nullptr));
                    std::string saveErr;
                    settings->update(values, saveErr);
                }
                setNetworkBusy(false, ok || silent ? std::string() : formatCollectionError(err));
                if (!silent) {
                    brls::Application::notify(
                        ok ? tr(usedFallback
                                    ? "pipensx/collections/refreshed_mirror"
                                    : "pipensx/collections/refreshed_ok")
                           : tr("pipensx/collections/action_failed",
                                formatCollectionError(err)));
                }
                rebuildList();
            });
        });
    }

    CollectionUiContext ctx_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::shared_ptr<ImageRequestState> imageState_;
    std::shared_ptr<int> focusColumn_ = std::make_shared<int>(0);

    brls::Button* createBtn_ = nullptr;
    brls::Button* communityBtn_ = nullptr;
    brls::Button* localBtn_ = nullptr;
    brls::Button* sortBtn_ = nullptr;
    bool showLocal_ = false;
    bool sortNewest_ = false;
    std::string searchQuery_;
    std::vector<brls::Button*> topButtons_;
    brls::Label* statusLabel_ = nullptr;
    RefreshProgressBar* progressBar_ = nullptr;
    SmoothRecyclerFrame* recycler_ = nullptr;
    brls::Box* recyclerHost_ = nullptr;
    GridDataSource* gridDataSource_ = nullptr;
    brls::Box* emptyBox_ = nullptr;
    brls::Label* emptyHintLabel_ = nullptr;
    brls::Button* emptyCtaBtn_ = nullptr;
    std::function<void()> emptyCtaAction_;
    std::vector<collections_detail::CollectionCardData> cards_;

    bool loaded_ = false;
    bool pendingRebuild_ = false;
    bool initialAutoRefreshStarted_ = false;
    bool networkBusy_ = false;
    uint64_t observedGeneration_ = 0;
    std::string lastStatus_;
    std::string focusedKey_;

    bool cacheValid_ = false;
    uint64_t cacheCatalogGen_ = 0;
    uint64_t cacheColGen_ = 0;
    std::vector<std::string> cachedWantedTitleIds_;
    std::shared_ptr<const std::vector<CatalogEntry>> cachedCatalogEntries_;
    std::unordered_map<std::string, size_t> resolvedEntryIndices_;
};

} // namespace pipensx::ui
