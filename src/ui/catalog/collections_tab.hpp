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
#include "ui/common/stick_scrolling_frame.hpp"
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

inline std::string lowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

inline std::string trimSpaces(const std::string& s) {
    size_t start = 0;
    while (start < s.size() &&
           std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

inline bool isAllUpperAcronym(const std::string& s) {
    if (s.size() < 2 || s.size() > 6)
        return false;
    bool hasAlpha = false;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') {
            hasAlpha = true;
        } else if (c >= '0' && c <= '9') {
            continue;
        } else {
            return false;
        }
    }
    return hasAlpha;
}

inline bool isNoisePlusSuffix(const std::string& suffix) {
    const std::string low = lowerAscii(trimSpaces(suffix));
    if (low.empty())
        return false;
    if (low[0] == '[' || low[0] == '(')
        return true;
    static const char* const kPrefixes[] = {
        "update",
        "upd",
        "dlc",
        "patch",
        "expansion",
        "season pass",
        "booster course",
        "all dlc",
        "bonus",
        "the master trials",
        "champions ballad",
        "the champions",
        "bundle",
        "pack",
        "build ",
        "ver.",
        "ver ",
    };
    for (const char* prefix : kPrefixes) {
        if (low.rfind(prefix, 0) == 0)
            return true;
    }
    if (low.size() >= 2 && low[0] == 'v' &&
        std::isdigit(static_cast<unsigned char>(low[1]))) {
        return true;
    }
    return false;
}

// Strips noisy release tags such as [NSP], [NSZ], [RUS/Multi10], short
// acronym parens like (BOTW)/(EUR), and trailing DLC/update bundles while
// preserving legitimate titles such as "Super Mario 3D World + Bowser's Fury".
inline std::string cleanStorefrontGameTitle(const std::string& raw) {
    if (raw.empty())
        return raw;

    std::string out;
    out.reserve(raw.size());

    size_t i = 0;
    while (i < raw.size()) {
        const char c = raw[i];
        if (c == '[') {
            const size_t close = raw.find(']', i + 1);
            if (close != std::string::npos) {
                i = close + 1;
                if (!out.empty() && out.back() != ' ')
                    out.push_back(' ');
                continue;
            }
        }
        if (c == '(') {
            const size_t close = raw.find(')', i + 1);
            if (close != std::string::npos) {
                const std::string inside = raw.substr(i + 1, close - i - 1);
                if (isAllUpperAcronym(trimSpaces(inside))) {
                    i = close + 1;
                    if (!out.empty() && out.back() != ' ')
                        out.push_back(' ');
                    continue;
                }
            }
        }
        out.push_back(c);
        ++i;
    }

    // Collapse repeated spaces and trim before checking trailing " + " suffixes.
    std::string collapsed;
    collapsed.reserve(out.size());
    bool prevSpace = false;
    for (char ch : out) {
        const bool isSp = std::isspace(static_cast<unsigned char>(ch)) != 0;
        if (isSp) {
            if (!collapsed.empty() && !prevSpace)
                collapsed.push_back(' ');
        } else {
            collapsed.push_back(ch);
        }
        prevSpace = isSp;
    }
    collapsed = trimSpaces(collapsed);

    size_t plusPos = collapsed.find(" + ");
    while (plusPos != std::string::npos) {
        const std::string suffix = collapsed.substr(plusPos + 3);
        if (plusPos > 0 && isNoisePlusSuffix(suffix)) {
            collapsed = trimSpaces(collapsed.substr(0, plusPos));
            break;
        }
        plusPos = collapsed.find(" + ", plusPos + 3);
    }

    while (!collapsed.empty() &&
           (collapsed.back() == '-' || collapsed.back() == '/' ||
            collapsed.back() == ':' || collapsed.back() == ',' ||
            std::isspace(static_cast<unsigned char>(collapsed.back())))) {
        collapsed.pop_back();
    }

    return collapsed.empty() ? raw : collapsed;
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
        const std::string lower = lowerAscii(lang);
        if (lower.find("ru") != std::string::npos ||
            lower.find("rus") != std::string::npos) {
            hasRu = true;
        } else if (lower.find("en") != std::string::npos) {
            hasEn = true;
        }
    }
    if (!hasRu && !entry.interfaceLang.empty()) {
        const std::string lower = lowerAscii(entry.interfaceLang);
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
                   std::function<void()> onClick,
                   std::function<void()> onFocus = {})
        : brls::Box(axis),
          radius_(radius),
          onFocus_(std::move(onFocus)) {
        setFocusable(true);
        setBackgroundColor(bgColor);
        setCornerRadius(radius);
        setHighlightCornerRadius(radius);
        setClipsToBounds(false);
        setShrink(0.0f);
        if (onClick) {
            registerClickAction([onClick = std::move(onClick)](brls::View*) {
                onClick();
                return true;
            });
        }
        addGestureRecognizer(new brls::TapGestureRecognizer(this));
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        if (onFocus_)
            onFocus_();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        brls::Box::draw(vg, x, y, width, height, style, ctx);
        if (!isFocused()) {
            nvgSave(vg);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x + 0.5f, y + 0.5f,
                           width - 1.0f, height - 1.0f, radius_);
            nvgStrokeWidth(vg, 1.0f);
            nvgStrokeColor(vg, a(nvgTransRGBA(theme::meterBorder(), 44)));
            nvgStroke(vg);
            nvgRestore(vg);
        }
    }

private:
    float radius_ = 16.0f;
    std::function<void()> onFocus_;
};

struct ResolvedCover {
    std::string url;
    bool preserveAspect = false;
};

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
        if (rowPres.iconUrl.empty())
            continue;
        if (!seenUrls.insert(rowPres.iconUrl).second)
            continue;
        covers.push_back({rowPres.iconUrl, rowPres.iconPreserveAspect});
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
        img->setScalingType((!forceFill && cover->preserveAspect)
            ? brls::ImageScalingType::FIT
            : brls::ImageScalingType::FILL);
        loadImageInto(img, metadata, cover->url, imageState, imageGen,
                      GameMetadataService::kImageDimCard,
                      GameMetadataService::ImagePriority::Visible);
        slot->addView(img);
    }

    if (!overflowBadge.empty()) {
        auto* badge = new brls::Box(brls::Axis::ROW);
        badge->setPositionType(brls::PositionType::ABSOLUTE);
        badge->setPositionBottom(6);
        badge->setPositionRight(6);
        badge->setPadding(3, 8, 3, 8);
        badge->setCornerRadius(8.0f);
        badge->setBackgroundColor(nvgTransRGBA(theme::meterTrack(), 220));
        badge->setAlignItems(brls::AlignItems::CENTER);

        auto* lbl = new brls::Label();
        lbl->setText(overflowBadge);
        lbl->setFontSize(13.0f);
        lbl->setTextColor(theme::textPrimary());
        lbl->setSingleLine(true);
        badge->addView(lbl);
        slot->addView(badge);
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
        metaRow->addView(badgePill_);

        authorLabel_ = new brls::Label();
        authorLabel_->setFontSize(14.0f);
        authorLabel_->setTextColor(theme::textSecondary());
        authorLabel_->setMarginRight(10);
        authorLabel_->setSingleLine(true);
        metaRow->addView(authorLabel_);

        countPill_ = collections_detail::makePill(
            "", theme::surface(), theme::textSecondary(), &countLabel_, 13.0f, 6.0f);
        metaRow->addView(countPill_);

        notesPill_ = collections_detail::makePill(
            "", nvgTransRGBA(theme::accent(), 30), theme::accent(),
            &notesLabel_, 13.0f, 6.0f);
        metaRow->addView(notesPill_);

        likesPill_ = collections_detail::makePill(
            "", theme::surface(), theme::textSecondary(), &likesLabel_, 13.0f, 6.0f);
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
        descLabel_->setFontSize(15.5f);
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

        // Scrollable games list.
        scroll_ = new StickScrollingFrame();
        scroll_->setGrow(1.0f);
        scroll_->setShrink(1.0f);

        listBox_ = new brls::Box(brls::Axis::COLUMN);
        listBox_->setPadding(4, 18, 24, 4);
        scroll_->setContentView(listBox_);
        root->addView(scroll_);

        auto* frame = new brls::AppletFrame(root);
        frame->setTitle(tr("pipensx/collections/detail_title"));
        frame_ = frame;
        return frame;
    }

    void willAppear(bool resetState) override {
        brls::Activity::willAppear(resetState);
        ensureCollectionsLoadedLazy(ctx_.userCollections, loaded_);
        refreshView();
    }

    void onContentAvailable() override {
        if (brls::View* first = firstVisibleActionButton())
            brls::Application::giveFocus(first);
    }

private:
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
        resolvedEntries_ = collections_detail::buildTitleIdLookup(
            ctx_.catalog, titleIds);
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
        if (!ctx_.userCollections || !listBox_)
            return;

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
            if (badgeLabel_)
                badgeLabel_->setText(tr("pipensx/collections/badge_missing"));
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
                listBox_, firstVisibleActionButton());
            listBox_->clearViews();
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
            if (isCommunity_ || published) {
                likesLabel_->setText(std::string("♥ ") + std::to_string(likes));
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

        // Rebuild games list safely.
        collections_detail::safeMoveFocusOutOf(
            listBox_, firstVisibleActionButton());
        listBox_->clearViews();

        ensureCatalogCache(titleIds);

        // Populate hero 2x2 cover mosaic from resolved catalog entries.
        const auto heroCovers = collections_detail::collectResolvedCovers(
            titleIds, resolvedEntries_, ctx_.metadata, 4);
        rebuildHeroMosaic(heroCovers, imageGen);

        if (titleIds.empty()) {
            auto* empty = new brls::Label();
            empty->setText(tr("pipensx/collections/detail_empty_games"));
            empty->setFontSize(theme::kFontSmall);
            empty->setTextColor(theme::textTertiary());
            empty->setSingleLine(false);
            empty->setMarginTop(18);
            empty->setMarginLeft(8);
            listBox_->addView(empty);
            wireActionButtonNavigation(nullptr, nullptr);
            return;
        }

        std::vector<brls::View*> rows;
        rows.reserve(titleIds.size());
        brls::View* refocusTarget = nullptr;
        const std::string locale = brls::Application::getLocale();
        const TextPreference pref = catalogTextPreference();

        for (const std::string& rawTid : titleIds) {
            const std::string tid =
                UserCollectionsService::normalizeTitleId(rawTid);
            if (tid.empty())
                continue;
            const std::string note =
                UserCollectionsService::noteForTitle(notes, tid);
            const auto it = resolvedEntries_.find(tid);
            const bool resolved = (it != resolvedEntries_.end());

            collections_detail::StorefrontCard* rowCard = nullptr;
            if (resolved) {
                const CatalogEntry entryCopy = it->second;
                rowCard = new collections_detail::StorefrontCard(
                    brls::Axis::ROW, 14.0f, theme::surface(),
                    [this, entryCopy, tid] { openGameDetail(entryCopy, tid); });
            } else {
                rowCard = new collections_detail::StorefrontCard(
                    brls::Axis::ROW, 14.0f, theme::surface(),
                    [] {
                        brls::Application::notify(
                            tr("pipensx/collections/game_not_in_catalog"));
                    });
            }
            rowCard->setAlignItems(brls::AlignItems::CENTER);
            rowCard->setPadding(12, 16, 12, 16);
            rowCard->setMarginBottom(10);

            // Large 96x96 cover art frame on the left.
            auto* coverFrame = new collections_detail::BorderedPanel(
                brls::Axis::COLUMN, 12.0f, theme::meterTrack(), 40);
            coverFrame->setWidth(96.0f);
            coverFrame->setHeight(96.0f);
            coverFrame->setMarginRight(18.0f);
            coverFrame->setAlignItems(brls::AlignItems::CENTER);
            coverFrame->setJustifyContent(brls::JustifyContent::CENTER);
            coverFrame->setClipsToBounds(true);

            if (resolved && ctx_.metadata) {
                const GameMetadata* meta = ctx_.metadata->findByInfoHash(
                    it->second.infoHash, it->second.titleId);
                const CatalogRowPresentation rowPres =
                    resolveCatalogRow(it->second, meta);
                auto* cover = new AsyncRgbaImage();
                cover->setWidth(96.0f);
                cover->setHeight(96.0f);
                cover->setCornerRadius(11.0f);
                cover->setClipsToBounds(true);
                cover->setScalingType(rowPres.iconPreserveAspect
                    ? brls::ImageScalingType::FIT
                    : brls::ImageScalingType::FILL);
                loadImageInto(cover, ctx_.metadata, rowPres.iconUrl,
                              imageState_, imageGen,
                              GameMetadataService::kImageDimCard,
                              GameMetadataService::ImagePriority::Visible);
                coverFrame->addView(cover);
            } else {
                auto* star = new brls::Label();
                star->setText("★");
                star->setFontSize(26.0f);
                star->setTextColor(nvgTransRGBA(theme::textTertiary(), 120));
                coverFrame->addView(star);
            }
            rowCard->addView(coverFrame);

            auto* infoCol = new brls::Box(brls::Axis::COLUMN);
            infoCol->setGrow(1.0f);
            infoCol->setShrink(1.0f);
            infoCol->setMinWidth(0.0f);
            infoCol->setJustifyContent(brls::JustifyContent::CENTER);

            auto* topLine = new brls::Box(brls::Axis::ROW);
            topLine->setAlignItems(brls::AlignItems::CENTER);

            std::string displayTitle;
            std::string rightMeta;
            std::string subMeta;

            if (resolved) {
                const GameMetadata* meta = ctx_.metadata
                    ? ctx_.metadata->findByInfoHash(
                          it->second.infoHash, it->second.titleId)
                    : nullptr;
                const CatalogPresentation pres = resolveCatalogPresentation(
                    it->second, meta, pref, locale);
                const std::string rawTitle =
                    pres.title.empty() ? it->second.title : pres.title;
                displayTitle =
                    collections_detail::cleanStorefrontGameTitle(rawTitle);

                if (it->second.size > 0)
                    rightMeta = formatBytesShort(it->second.size);
                const std::string langTag =
                    collections_detail::compactLanguageTag(it->second);
                if (!langTag.empty()) {
                    if (!rightMeta.empty())
                        rightMeta += " · ";
                    rightMeta += langTag;
                }

                if (!pres.genre.empty())
                    subMeta = pres.genre;
                if (!pres.releaseDate.empty()) {
                    if (!subMeta.empty())
                        subMeta += " · ";
                    subMeta += pres.releaseDate;
                }
                if (subMeta.empty())
                    subMeta = collections_detail::upperHex(tid);
            } else {
                displayTitle = "Title ID: " + collections_detail::upperHex(tid);
                subMeta = tr("pipensx/collections/game_not_in_catalog");
            }

            auto* titleLabel = new brls::Label();
            titleLabel->setText(displayTitle);
            titleLabel->setFontSize(20.5f);
            titleLabel->setTextColor(resolved ? theme::textPrimary()
                                              : theme::textSecondary());
            titleLabel->setSingleLine(true);
            titleLabel->setGrow(1.0f);
            titleLabel->setShrink(1.0f);
            titleLabel->setMarginRight(12);
            topLine->addView(titleLabel);

            if (!rightMeta.empty()) {
                auto* metaPill = collections_detail::makePill(
                    rightMeta, theme::panel(), theme::textSecondary(),
                    nullptr, 13.0f, 0.0f);
                topLine->addView(metaPill);
            }

            infoCol->addView(topLine);

            if (!subMeta.empty()) {
                auto* subLabel = new brls::Label();
                subLabel->setText(subMeta);
                subLabel->setFontSize(14.5f);
                subLabel->setTextColor(theme::textTertiary());
                subLabel->setSingleLine(true);
                subLabel->setMarginTop(4);
                infoCol->addView(subLabel);
            }

            if (!note.empty()) {
                auto* noteBox = new brls::Box(brls::Axis::ROW);
                noteBox->setAlignItems(brls::AlignItems::CENTER);
                noteBox->setBackgroundColor(nvgTransRGBA(theme::accent(), 30));
                noteBox->setCornerRadius(8.0f);
                noteBox->setPadding(5, 12, 5, 8);
                noteBox->setMarginTop(8);

                auto* bar = new brls::Box();
                bar->setWidth(3.5f);
                bar->setMinHeight(20.0f);
                bar->setCornerRadius(1.75f);
                bar->setBackgroundColor(theme::accent());
                bar->setMarginRight(10);
                bar->setShrink(0.0f);
                YGNodeStyleSetAlignSelf(bar->getYGNode(), YGAlignStretch);
                noteBox->addView(bar);

                auto* noteLabel = new brls::Label();
                noteLabel->setText(std::string("«") + note + "»");
                noteLabel->setFontSize(15.5f);
                noteLabel->setTextColor(theme::accent());
                noteLabel->setSingleLine(false);
                noteLabel->setGrow(1.0f);
                noteLabel->setShrink(1.0f);
                noteBox->addView(noteLabel);

                infoCol->addView(noteBox);
            }

            rowCard->addView(infoCol);

            if (!isCommunity_) {
                rowCard->registerAction(
                    tr("pipensx/collections/note_action"), brls::BUTTON_X,
                    [this, tid, displayTitle](brls::View*) {
                        editGameNote(tid, displayTitle);
                        return true;
                    });
                rowCard->registerAction(
                    tr("pipensx/collections/remove_game_action"), brls::BUTTON_Y,
                    [this, tid](brls::View*) {
                        removeGameFromCollection(tid);
                        return true;
                    });
            }

            listBox_->addView(rowCard);
            rows.push_back(rowCard);
            if (!refocusTitleId.empty() && tid == refocusTitleId)
                refocusTarget = rowCard;
        }

        if (!rows.empty()) {
            wireActionButtonNavigation(rows.front(), rows.back());
            if (refocusTarget)
                brls::Application::giveFocus(refocusTarget);
        } else {
            wireActionButtonNavigation(nullptr, nullptr);
        }
    }

    void wireActionButtonNavigation(brls::View* firstRow, brls::View* lastRow) {
        brls::Button* firstBtn = firstVisibleActionButton();
        for (brls::Button* btn : actionButtons_) {
            if (!btn || !btn->isFocusable())
                continue;
            btn->setCustomNavigationRoute(
                brls::FocusDirection::DOWN,
                firstRow ? firstRow : static_cast<brls::View*>(btn));
        }
        if (firstRow && firstBtn)
            firstRow->setCustomNavigationRoute(brls::FocusDirection::UP, firstBtn);
        if (lastRow)
            lastRow->setCustomNavigationRoute(brls::FocusDirection::DOWN, lastRow);
    }

    void openGameDetail(CatalogEntry entry, const std::string& tid) {
        auto alive = alive_;
        auto onClose = [this, alive, tid] {
            if (!alive->load())
                return;
            refreshView(tid);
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
                listBox_, firstVisibleActionButton());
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
        auto* menu = new brls::Dropdown(
            col.title, labels, [](int) {}, 0,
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
        brls::Application::pushActivity(new brls::Activity(menu));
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
                setBusy(false, ok ? tr("pipensx/collections/published_ok")
                                  : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr("pipensx/collections/published_ok")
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
        auto* dialog = new brls::Dialog(
            tr("pipensx/collections/delete_confirm", colOpt->title));
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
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
    brls::Button* exportBtn_ = nullptr;
    brls::Button* deleteBtn_ = nullptr;
    std::vector<brls::Button*> actionButtons_;
    StickScrollingFrame* scroll_ = nullptr;
    brls::Box* listBox_ = nullptr;

    bool loaded_ = false;
    bool networkBusy_ = false;
    std::string lastStatus_;
    bool cacheValid_ = false;
    uint64_t cacheCatalogGen_ = 0;
    std::vector<std::string> cachedTitleIds_;
    std::unordered_map<std::string, CatalogEntry> resolvedEntries_;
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
        setPadding(10, 22, 6, 32);
        setGrow(1.0f);

        auto* topBar = new brls::Box(brls::Axis::ROW);
        topBar->setAlignItems(brls::AlignItems::CENTER);
        topBar->setMarginBottom(6);
        topBar->setMarginRight(18);
        topBar->setShrink(0.0f);

        createBtn_ = collections_detail::makeCompactButton(
            tr("pipensx/collections/new_short"),
            &brls::BUTTONSTYLE_PRIMARY,
            [this] { openCreateCollectionIme(); });
        topBar->addView(createBtn_);
        topButtons_.push_back(createBtn_);

        exportFavBtn_ = collections_detail::makeCompactButton(
            tr("pipensx/collections/export_favorites"),
            &brls::BUTTONSTYLE_DEFAULT,
            [this] { exportFavoritesFlow(); });
        if (!ctx_.favorites || !ctx_.catalog) {
            exportFavBtn_->setVisibility(brls::Visibility::GONE);
            exportFavBtn_->setFocusable(false);
        }
        topBar->addView(exportFavBtn_);
        topButtons_.push_back(exportFavBtn_);

        importBtn_ = collections_detail::makeCompactButton(
            tr("pipensx/collections/import_sd"),
            &brls::BUTTONSTYLE_DEFAULT,
            [this] { importFromSdFlow(); });
        topBar->addView(importBtn_);
        topButtons_.push_back(importBtn_);

        refreshBtn_ = collections_detail::makeCompactButton(
            tr("pipensx/collections/refresh_community"),
            &brls::BUTTONSTYLE_DEFAULT,
            [this] { refreshCommunityAsync(/*silent=*/false); });
        topBar->addView(refreshBtn_);
        topButtons_.push_back(refreshBtn_);

        auto* spacer = new brls::Box();
        spacer->setGrow(1.0f);
        spacer->setShrink(1.0f);
        topBar->addView(spacer);

        statusLabel_ = new brls::Label();
        statusLabel_->setFontSize(13.5f);
        statusLabel_->setTextColor(theme::textTertiary());
        statusLabel_->setSingleLine(true);
        statusLabel_->setShrink(0.0f);
        topBar->addView(statusLabel_);

        addView(topBar);

        scroll_ = new StickScrollingFrame();
        scroll_->setGrow(1.0f);
        scroll_->setShrink(1.0f);

        listBox_ = new brls::Box(brls::Axis::COLUMN);
        listBox_->setPadding(4, 18, 24, 4);
        scroll_->setContentView(listBox_);
        addView(scroll_);
    }

    ~CollectionsTabView() override {
        alive_->store(false);
        if (imageState_)
            imageState_->generation.fetch_add(1);
    }

    brls::View* getDefaultFocus() override {
        if (createBtn_)
            return createBtn_;
        return brls::Box::getDefaultFocus();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        ensureCollectionsLoadedLazy(ctx_.userCollections, loaded_);
        rebuildList();
        if (resetState && scroll_)
            scroll_->setContentOffsetY(0.0f, false);
        if (!initialAutoRefreshStarted_ && ctx_.userCollections) {
            initialAutoRefreshStarted_ = true;
            refreshCommunityAsync(/*silent=*/true);
        }
    }

    void refreshIfStale() {
        if (!loaded_ || !ctx_.userCollections)
            return;
        const uint64_t catGen = ctx_.catalog ? ctx_.catalog->generation() : 0;
        if (ctx_.userCollections->generation() != observedGeneration_ ||
            catGen != cacheCatalogGen_) {
            rebuildList();
        }
    }

private:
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
        if (ctx_.identity && ctx_.identity->hasIdentity()) {
            const std::string pk = ctx_.identity->pubkey();
            const std::string shortPk = pk.size() > 8 ? pk.substr(0, 8) : pk;
            statusLabel_->setText(defaultAuthor() + " · " + shortPk);
            statusLabel_->setTextColor(theme::textTertiary());
            return;
        }
        statusLabel_->setText(tr("pipensx/collections/local_only_hint"));
        statusLabel_->setTextColor(theme::textTertiary());
    }

    void setNetworkBusy(bool busy, const std::string& status = {}) {
        networkBusy_ = busy;
        lastStatus_ = status;
        if (refreshBtn_) {
            refreshBtn_->setState(busy ? brls::ButtonState::DISABLED
                                       : brls::ButtonState::ENABLED);
        }
        updateStatusLabel();
    }

    void ensureTabCatalogCache(const std::vector<CommunityCollection>& communities,
                               const std::vector<UserCollection>& locals) {
        const uint64_t catGen = ctx_.catalog ? ctx_.catalog->generation() : 0;
        const uint64_t colGen = ctx_.userCollections ? ctx_.userCollections->generation() : 0;
        if (cacheValid_ && cacheCatalogGen_ == catGen && cacheColGen_ == colGen)
            return;

        std::vector<std::string> allWanted;
        for (const auto& c : communities)
            allWanted.insert(allWanted.end(), c.titleIds.begin(), c.titleIds.end());
        for (const auto& c : locals)
            allWanted.insert(allWanted.end(), c.titleIds.begin(), c.titleIds.end());
        resolvedEntries_ = collections_detail::buildTitleIdLookup(
            ctx_.catalog, allWanted);
        cacheCatalogGen_ = catGen;
        cacheColGen_ = colGen;
        cacheValid_ = true;
    }

    void addSectionHeader(const std::string& text, bool firstSection) {
        auto* label = new brls::Label();
        label->setText(text);
        label->setFontSize(18.0f);
        label->setTextColor(theme::accent());
        label->setMarginTop(firstSection ? 0.0f : 14.0f);
        label->setMarginBottom(6.0f);
        label->setMarginLeft(4.0f);
        listBox_->addView(label);
    }

    void addEmptyHint(const std::string& text) {
        auto* hint = new brls::Label();
        hint->setText(text);
        hint->setFontSize(theme::kFontSmall);
        hint->setTextColor(theme::textTertiary());
        hint->setSingleLine(false);
        hint->setMarginBottom(10);
        hint->setMarginLeft(6);
        listBox_->addView(hint);
    }

    brls::Box* buildCoverStrip(const std::vector<std::string>& titleIds,
                               uint64_t imageGen) {
        const auto covers = collections_detail::collectResolvedCovers(
            titleIds, resolvedEntries_, ctx_.metadata, 4);

        if (covers.empty()) {
            auto* empty = collections_detail::makeEmptyArtworkPanel(106.0f, 10.0f, 32.0f);
            empty->setMarginBottom(7.0f);
            return empty;
        }

        auto* strip = new brls::Box(brls::Axis::ROW);
        strip->setWidthPercentage(100.0f);
        strip->setHeight(106.0f);
        strip->setMarginBottom(7.0f);
        strip->setShrink(0.0f);

        const size_t totalGames = titleIds.size();
        static constexpr float kPadRight[4] = {6.0f, 4.0f, 2.0f, 0.0f};
        static constexpr float kPadLeft[4]  = {0.0f, 2.0f, 4.0f, 6.0f};
        for (size_t i = 0; i < 4; ++i) {
            auto* cell = new brls::Box(brls::Axis::COLUMN);
            cell->setFocusable(false);
            cell->setHeight(106.0f);
            cell->setPadding(0.0f, kPadRight[i], 0.0f, kPadLeft[i]);
            collections_detail::setLockedPercentColumn(cell, 25.0f);

            const collections_detail::ResolvedCover* cov =
                i < covers.size() ? &covers[i] : nullptr;
            std::string overflow;
            if (i == 3 && totalGames > 4)
                overflow = "+" + std::to_string(totalGames - 4);
            auto* tile = collections_detail::makeCoverTile(
                cov, ctx_.metadata, imageState_, imageGen, 10.0f,
                /*forceFill=*/true, overflow);
            tile->setWidthPercentage(100.0f);
            tile->setHeight(106.0f);
            cell->addView(tile);
            strip->addView(cell);
        }
        return strip;
    }

    collections_detail::StorefrontCard* buildCommunityCard(
        const CommunityCollection& col,
        bool liked,
        uint64_t imageGen,
        const std::string& cardKey) {
        const std::string id = col.id;
        auto* card = new collections_detail::StorefrontCard(
            brls::Axis::COLUMN, 16.0f, theme::surface(),
            [this, id] { openDetail(true, id); },
            [this, cardKey] { focusedKey_ = cardKey; });
        card->setPadding(10, 13, 10, 13);
        card->setWidthPercentage(100.0f);
        card->setGrow(0.0f);
        card->setShrink(0.0f);

        // Top 4-tile cover collage strip.
        card->addView(buildCoverStrip(col.titleIds, imageGen));

        // Row 1: bold title + likes pill.
        auto* titleRow = new brls::Box(brls::Axis::ROW);
        titleRow->setAlignItems(brls::AlignItems::CENTER);
        titleRow->setMarginBottom(3.0f);

        auto* titleLabel = new brls::Label();
        titleLabel->setText(col.title);
        titleLabel->setFontSize(19.5f);
        titleLabel->setTextColor(theme::textPrimary());
        titleLabel->setSingleLine(true);
        titleLabel->setGrow(1.0f);
        titleLabel->setShrink(1.0f);
        titleLabel->setMinWidth(0.0f);
        titleLabel->setMarginRight(10.0f);
        titleRow->addView(titleLabel);

        auto* likesPill = collections_detail::makePill(
            std::string("♥ ") + std::to_string(col.likes),
            liked ? nvgTransRGBA(theme::accent(), 42) : theme::panel(),
            liked ? theme::accent() : theme::textSecondary(),
            nullptr, 13.0f, 0.0f);
        titleRow->addView(likesPill);

        card->addView(titleRow);

        // Row 2: clamped 2-line description.
        auto* desc = new collections_detail::ClampedTextView(
            col.description.empty()
                ? tr("pipensx/collections/no_description")
                : col.description,
            2, 14.0f,
            col.description.empty() ? theme::textTertiary() : theme::textSecondary(),
            1.22f);
        desc->setMarginBottom(6.0f);
        card->addView(desc);

        // Row 3: author left + count/notes pills right.
        auto* metaRow = new brls::Box(brls::Axis::ROW);
        metaRow->setAlignItems(brls::AlignItems::CENTER);

        auto* authorLabel = new brls::Label();
        authorLabel->setText(tr("pipensx/collections/by_author", col.author));
        authorLabel->setFontSize(13.0f);
        authorLabel->setTextColor(theme::textTertiary());
        authorLabel->setSingleLine(true);
        authorLabel->setGrow(1.0f);
        authorLabel->setShrink(1.0f);
        authorLabel->setMinWidth(0.0f);
        metaRow->addView(authorLabel);

        if (!col.notes.empty()) {
            metaRow->addView(collections_detail::makePill(
                tr("pipensx/collections/notes_count", col.notes.size()),
                nvgTransRGBA(theme::accent(), 26), theme::accent(),
                nullptr, 12.5f, 6.0f));
        }

        metaRow->addView(collections_detail::makePill(
            tr("pipensx/collections/games_count", col.titleIds.size()),
            theme::panel(), theme::textSecondary(),
            nullptr, 12.5f, 0.0f));

        card->addView(metaRow);
        return card;
    }

    collections_detail::StorefrontCard* buildLocalCard(
        const UserCollection& col,
        uint64_t imageGen,
        const std::string& cardKey) {
        const std::string id = col.id;
        auto* card = new collections_detail::StorefrontCard(
            brls::Axis::COLUMN, 16.0f, theme::surface(),
            [this, id] { openDetail(false, id); },
            [this, cardKey] { focusedKey_ = cardKey; });
        card->setPadding(10, 13, 10, 13);
        card->setWidthPercentage(100.0f);
        card->setGrow(0.0f);
        card->setShrink(0.0f);

        // Top 4-tile cover collage strip.
        card->addView(buildCoverStrip(col.titleIds, imageGen));

        // Row 1: bold title + likes or local/published pill.
        auto* titleRow = new brls::Box(brls::Axis::ROW);
        titleRow->setAlignItems(brls::AlignItems::CENTER);
        titleRow->setMarginBottom(3.0f);

        auto* titleLabel = new brls::Label();
        titleLabel->setText(std::string("★ ") + col.title);
        titleLabel->setFontSize(19.5f);
        titleLabel->setTextColor(theme::textPrimary());
        titleLabel->setSingleLine(true);
        titleLabel->setGrow(1.0f);
        titleLabel->setShrink(1.0f);
        titleLabel->setMinWidth(0.0f);
        titleLabel->setMarginRight(10.0f);
        titleRow->addView(titleLabel);

        if (col.published && col.remoteLikes > 0) {
            titleRow->addView(collections_detail::makePill(
                std::string("♥ ") + std::to_string(col.remoteLikes),
                theme::panel(), theme::textSecondary(),
                nullptr, 13.0f, 0.0f));
        } else {
            titleRow->addView(collections_detail::makePill(
                tr(col.published ? "pipensx/collections/badge_published"
                                 : "pipensx/collections/badge_local"),
                col.published ? nvgTransRGBA(theme::success(), 28) : theme::panel(),
                col.published ? theme::success() : theme::textSecondary(),
                nullptr, 12.5f, 0.0f));
        }

        card->addView(titleRow);

        // Row 2: clamped 2-line description.
        auto* desc = new collections_detail::ClampedTextView(
            col.description.empty()
                ? tr("pipensx/collections/no_description")
                : col.description,
            2, 14.0f,
            col.description.empty() ? theme::textTertiary() : theme::textSecondary(),
            1.22f);
        desc->setMarginBottom(6.0f);
        card->addView(desc);

        // Row 3: status/author left + notes/count pills right.
        auto* metaRow = new brls::Box(brls::Axis::ROW);
        metaRow->setAlignItems(brls::AlignItems::CENTER);

        auto* authorLabel = new brls::Label();
        authorLabel->setText(col.author.empty()
            ? tr("pipensx/collections/badge_local")
            : tr("pipensx/collections/by_author", col.author));
        authorLabel->setFontSize(13.0f);
        authorLabel->setTextColor(theme::textTertiary());
        authorLabel->setSingleLine(true);
        authorLabel->setGrow(1.0f);
        authorLabel->setShrink(1.0f);
        authorLabel->setMinWidth(0.0f);
        metaRow->addView(authorLabel);

        if (!col.notes.empty()) {
            metaRow->addView(collections_detail::makePill(
                tr("pipensx/collections/notes_count", col.notes.size()),
                nvgTransRGBA(theme::accent(), 26), theme::accent(),
                nullptr, 12.5f, 6.0f));
        }

        metaRow->addView(collections_detail::makePill(
            tr("pipensx/collections/games_count", col.titleIds.size()),
            theme::panel(), theme::textSecondary(),
            nullptr, 12.5f, 0.0f));

        card->addView(metaRow);
        return card;
    }

    void appendGridSection(
        const std::vector<std::pair<std::string, collections_detail::StorefrontCard*>>& items,
        std::vector<std::pair<brls::View*, brls::View*>>& gridRows,
        std::unordered_map<std::string, brls::View*>& keyToView) {
        for (size_t i = 0; i < items.size(); i += 2) {
            auto* row = new brls::Box(brls::Axis::ROW);
            row->setWidthPercentage(100.0f);
            row->setMarginBottom(10.0f);
            row->setShrink(0.0f);
            row->setClipsToBounds(false);

            auto* leftCell = new brls::Box(brls::Axis::COLUMN);
            leftCell->setFocusable(false);
            leftCell->setClipsToBounds(false);
            leftCell->setPadding(0.0f, 9.0f, 0.0f, 0.0f);
            collections_detail::setLockedPercentColumn(leftCell, 50.0f);

            auto* left = items[i].second;
            leftCell->addView(left);
            row->addView(leftCell);
            keyToView[items[i].first] = left;

            auto* rightCell = new brls::Box(brls::Axis::COLUMN);
            rightCell->setFocusable(false);
            rightCell->setClipsToBounds(false);
            rightCell->setPadding(0.0f, 0.0f, 0.0f, 9.0f);
            collections_detail::setLockedPercentColumn(rightCell, 50.0f);

            brls::View* rightView = nullptr;
            if (i + 1 < items.size()) {
                auto* right = items[i + 1].second;
                rightCell->addView(right);
                keyToView[items[i + 1].first] = right;
                rightView = right;
            }
            row->addView(rightCell);

            listBox_->addView(row);
            gridRows.emplace_back(left, rightView);
        }
    }

    void wireGridNavigation(
        const std::vector<std::pair<brls::View*, brls::View*>>& gridRows) {
        std::vector<brls::Button*> visibleTop;
        for (brls::Button* btn : topButtons_) {
            if (btn && btn->getVisibility() != brls::Visibility::GONE &&
                btn->isFocusable()) {
                visibleTop.push_back(btn);
            }
        }

        brls::View* firstLeft = gridRows.empty() ? nullptr : gridRows.front().first;
        brls::View* firstRight = gridRows.empty() ? nullptr : gridRows.front().second;
        brls::View* upLeft = visibleTop.empty() ? nullptr : static_cast<brls::View*>(visibleTop.front());
        brls::View* upRight = visibleTop.size() >= 3
            ? static_cast<brls::View*>(visibleTop[2])
            : (visibleTop.size() >= 2 ? static_cast<brls::View*>(visibleTop[1]) : upLeft);

        for (size_t i = 0; i < visibleTop.size(); ++i) {
            brls::Button* btn = visibleTop[i];
            brls::View* target = firstLeft;
            if (firstRight && i >= 2)
                target = firstRight;
            btn->setCustomNavigationRoute(
                brls::FocusDirection::DOWN,
                target ? target : static_cast<brls::View*>(btn));
        }

        for (size_t r = 0; r < gridRows.size(); ++r) {
            brls::View* left = gridRows[r].first;
            brls::View* right = gridRows[r].second;

            if (right) {
                left->setCustomNavigationRoute(brls::FocusDirection::RIGHT, right);
                left->setCustomNavigationRoute(brls::FocusDirection::LEFT, left);
                right->setCustomNavigationRoute(brls::FocusDirection::LEFT, left);
                right->setCustomNavigationRoute(brls::FocusDirection::RIGHT, right);
            } else {
                left->setCustomNavigationRoute(brls::FocusDirection::LEFT, left);
                left->setCustomNavigationRoute(brls::FocusDirection::RIGHT, left);
            }

            if (r == 0) {
                if (upLeft)
                    left->setCustomNavigationRoute(brls::FocusDirection::UP, upLeft);
                if (right && upRight)
                    right->setCustomNavigationRoute(brls::FocusDirection::UP, upRight);
            } else {
                brls::View* prevLeft = gridRows[r - 1].first;
                brls::View* prevRight = gridRows[r - 1].second
                    ? gridRows[r - 1].second : prevLeft;
                left->setCustomNavigationRoute(brls::FocusDirection::UP, prevLeft);
                if (right)
                    right->setCustomNavigationRoute(brls::FocusDirection::UP, prevRight);
            }

            if (r + 1 < gridRows.size()) {
                brls::View* nextLeft = gridRows[r + 1].first;
                brls::View* nextRight = gridRows[r + 1].second
                    ? gridRows[r + 1].second : nextLeft;
                left->setCustomNavigationRoute(brls::FocusDirection::DOWN, nextLeft);
                if (right)
                    right->setCustomNavigationRoute(brls::FocusDirection::DOWN, nextRight);
            } else {
                left->setCustomNavigationRoute(brls::FocusDirection::DOWN, left);
                if (right)
                    right->setCustomNavigationRoute(brls::FocusDirection::DOWN, right);
            }
        }
    }

    void rebuildList() {
        if (!listBox_ || !ctx_.userCollections)
            return;

        const bool hadFocusInList = collections_detail::isFocusInside(listBox_);
        const std::string prevFocusedKey = focusedKey_;
        const bool canRestoreFocus = hadFocusInList && !activityStackHasOverlay(this);

        if (hadFocusInList)
            collections_detail::safeMoveFocusOutOf(listBox_, createBtn_);

        const uint64_t imageGen = imageState_->generation.fetch_add(1) + 1;
        listBox_->clearViews();
        updateStatusLabel();

        const auto communities = ctx_.userCollections->listCommunity();
        const auto locals = ctx_.userCollections->listLocal();
        observedGeneration_ = ctx_.userCollections->generation();
        ensureTabCatalogCache(communities, locals);

        std::vector<std::pair<brls::View*, brls::View*>> gridRows;
        std::unordered_map<std::string, brls::View*> keyToView;

        addSectionHeader(tr("pipensx/collections/community_section") +
                         " (" + std::to_string(communities.size()) + ")",
                         /*firstSection=*/true);
        if (communities.empty()) {
            addEmptyHint(tr("pipensx/collections/community_empty"));
        } else {
            std::vector<std::pair<std::string, collections_detail::StorefrontCard*>> items;
            items.reserve(communities.size());
            for (const auto& col : communities) {
                const std::string key = "comm:" + col.id;
                items.emplace_back(
                    key,
                    buildCommunityCard(col, ctx_.userCollections->isLiked(col.id),
                                       imageGen, key));
            }
            appendGridSection(items, gridRows, keyToView);
        }

        addSectionHeader(tr("pipensx/collections/my_section") +
                         " (" + std::to_string(locals.size()) + ")",
                         /*firstSection=*/false);
        if (locals.empty()) {
            addEmptyHint(tr("pipensx/collections/my_empty"));
        } else {
            std::vector<std::pair<std::string, collections_detail::StorefrontCard*>> items;
            items.reserve(locals.size());
            for (const auto& col : locals) {
                const std::string key = "user:" + col.id;
                items.emplace_back(key, buildLocalCard(col, imageGen, key));
            }
            appendGridSection(items, gridRows, keyToView);
        }

        wireGridNavigation(gridRows);

        if (canRestoreFocus) {
            auto it = keyToView.find(prevFocusedKey);
            if (it != keyToView.end()) {
                brls::Application::giveFocus(it->second);
            } else if (!gridRows.empty()) {
                brls::Application::giveFocus(gridRows.front().first);
            } else if (createBtn_) {
                brls::Application::giveFocus(createBtn_);
            }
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
                    rebuildList();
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
                    rebuildList();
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
        rebuildList();
    }

    void refreshCommunityAsync(bool silent) {
        if (!ctx_.userCollections || networkBusy_)
            return;
        setNetworkBusy(true, tr("pipensx/collections/refreshing"));
        const std::string proxy = currentProxyUrl();
        UserCollectionsService* cols = ctx_.userCollections;
        auto alive = alive_;
        brls::async([this, alive, cols, proxy, silent] {
            std::string err;
            const bool ok = cols->refreshCommunityIndex(proxy, err);
            brls::sync([this, alive, ok, err, silent] {
                if (!alive->load())
                    return;
                setNetworkBusy(false, ok
                    ? tr("pipensx/collections/refreshed_ok")
                    : (silent ? std::string() : formatCollectionError(err)));
                if (!silent) {
                    brls::Application::notify(
                        ok ? tr("pipensx/collections/refreshed_ok")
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

    brls::Button* createBtn_ = nullptr;
    brls::Button* exportFavBtn_ = nullptr;
    brls::Button* importBtn_ = nullptr;
    brls::Button* refreshBtn_ = nullptr;
    std::vector<brls::Button*> topButtons_;
    brls::Label* statusLabel_ = nullptr;
    StickScrollingFrame* scroll_ = nullptr;
    brls::Box* listBox_ = nullptr;

    bool loaded_ = false;
    bool initialAutoRefreshStarted_ = false;
    bool networkBusy_ = false;
    uint64_t observedGeneration_ = 0;
    std::string lastStatus_;
    std::string focusedKey_;

    bool cacheValid_ = false;
    uint64_t cacheCatalogGen_ = 0;
    uint64_t cacheColGen_ = 0;
    std::unordered_map<std::string, CatalogEntry> resolvedEntries_;
};

} // namespace pipensx::ui
