#pragma once

#include <algorithm>
#include <cctype>
#include <ctime>
#include <numeric>
#include <string>
#include <vector>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/catalog_presentation.hpp"
#include "app/catalog_service.hpp"
#include "app/curl_https.hpp"
#include "ui/i18n.hpp"
#include "app/game_metadata_service.hpp"
#include "ui/common/async_image.hpp"
#include "ui/common/busy_pulse.hpp"
#include "ui/common/progress_bar.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

// ---------------------------------------------------------------------------
// Shared catalog helpers (used by both the list and the detail page)
// ---------------------------------------------------------------------------

inline std::string catalogLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return value;
}

inline std::string formatCatalogRefreshError(const std::string& error) {
    if (isCatalogTlsCertificateError(error))
        return tr("pipensx/catalog/tls_cert_hint");
    if (error.rfind("All catalog mirrors failed.", 0) == 0)
        return tr("pipensx/catalog/mirrors_unavailable");
    return error;
}

inline std::string classifyResolveFailure(const std::string& error) {
    std::string lower = catalogLower(error);
    if (lower.find("not registered") != std::string::npos ||
        lower.find("stale") != std::string::npos)
        return tr("pipensx/health/stale");
    // Reachable-peer failures come before the metadata one: not getting a
    // connection open is a network problem, and "no metadata" would send the
    // reporter after the catalog entry instead of their Wi-Fi.
    if (lower.find("could not connect") != std::string::npos)
        return tr("pipensx/health/network_blocked");
    if (lower.find("metadata") != std::string::npos)
        return tr("pipensx/health/no_metadata");
    if (lower.find("no usable peers") != std::string::npos ||
        lower.find("no peers") != std::string::npos)
        return tr("pipensx/health/no_peers");
    return tr("pipensx/health/resolve_failed");
}

inline std::string badgeForCatalogHealth(const CatalogEntry& entry) {
    switch (entry.health) {
        case pipensx::CatalogHealth::Ok:
            return entry.metadataOk ? tr("pipensx/health/fresh")
                                    : tr("pipensx/health/checked");
        case pipensx::CatalogHealth::NoPeers:
            return tr("pipensx/health/no_peers");
        case pipensx::CatalogHealth::MetadataTimeout:
            return tr("pipensx/health/no_metadata");
        case pipensx::CatalogHealth::TrackerNotRegistered:
        case pipensx::CatalogHealth::Dead:
            return tr("pipensx/health/dead");
        case pipensx::CatalogHealth::Replaced:
            return tr("pipensx/health/replaced");
        case pipensx::CatalogHealth::Unknown:
            break;
    }
    return entry.catalogGeneratedAt || entry.sourceUpdatedAt
         ? tr("pipensx/health/unchecked") : std::string();
}

inline std::string joinStrings(const std::vector<std::string>& values,
                        const char* separator) {
    std::string out;
    for (const std::string& value : values) {
        if (value.empty())
            continue;
        if (!out.empty())
            out += separator;
        out += value;
    }
    return out;
}

// Menu order of the player-mode filter; PlayerFilter::Any is offered
// unconditionally and lives outside this table.
struct PlayerModeOption {
    PlayerFilter filter;
    uint8_t bit;
    const char* key;
};

inline const std::vector<PlayerModeOption>& playerModeOptions() {
    static const std::vector<PlayerModeOption> options = {
        {PlayerFilter::Splitscreen, kPlayerModeSplit,
         "pipensx/catalog/players_split"},
        {PlayerFilter::LocalCoop, kPlayerModeCoop,
         "pipensx/catalog/players_coop"},
        {PlayerFilter::Lan, kPlayerModeLan, "pipensx/catalog/players_lan"},
        {PlayerFilter::Online, kPlayerModeOnline,
         "pipensx/catalog/players_online"},
    };
    return options;
}

inline std::string playerFilterLabel(PlayerFilter filter) {
    if (filter == PlayerFilter::Any)
        return tr("pipensx/catalog/players_any");
    for (const PlayerModeOption& option : playerModeOptions())
        if (option.filter == filter)
            return tr(option.key);
    return {};
}

inline std::string languageCodeUpper(const std::string& code) {
    std::string out = code;
    for (char& c : out) {
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - ('a' - 'A'));
    }
    return out;
}

inline std::string languageCodeLabel(const std::string& code) {
    if (code == "en") return tr("pipensx/catalog/lang_en");
    if (code == "ru") return tr("pipensx/catalog/lang_ru");
    if (code == "ja") return tr("pipensx/catalog/lang_ja");
    if (code == "es") return tr("pipensx/catalog/lang_es");
    if (code == "fr") return tr("pipensx/catalog/lang_fr");
    if (code == "de") return tr("pipensx/catalog/lang_de");
    if (code == "it") return tr("pipensx/catalog/lang_it");
    if (code == "pt") return tr("pipensx/catalog/lang_pt");
    if (code == "zh") return tr("pipensx/catalog/lang_zh");
    if (code == "ko") return tr("pipensx/catalog/lang_ko");
    return languageCodeUpper(code);
}

inline std::string languageScopeLabel(LanguageFilterScope scope) {
    switch (scope) {
        case LanguageFilterScope::Any:
            return tr("pipensx/catalog/lang_scope_any");
        case LanguageFilterScope::Text:
            return tr("pipensx/catalog/lang_scope_text");
        case LanguageFilterScope::Voice:
            return tr("pipensx/catalog/lang_scope_voice");
    }
    return tr("pipensx/catalog/lang_scope_any");
}

inline std::string languageFilterChipLabel(
    const CatalogLanguageFilter& filter) {
    if (!filter.active())
        return tr("pipensx/catalog/filter_language");
    const std::string upper = languageCodeUpper(filter.code);
    switch (filter.scope) {
        case LanguageFilterScope::Text:
            return tr("pipensx/catalog/lang_chip_text", upper);
        case LanguageFilterScope::Voice:
            return tr("pipensx/catalog/lang_chip_voice", upper);
        case LanguageFilterScope::Any:
            break;
    }
    return upper;
}

inline std::string catalogGenreLabel(const std::string& genre) {
    if (genre == catalog_genres::kAction)
        return tr("pipensx/catalog/genre_action");
    if (genre == catalog_genres::kAdventure)
        return tr("pipensx/catalog/genre_adventure");
    if (genre == catalog_genres::kArcade)
        return tr("pipensx/catalog/genre_arcade");
    if (genre == catalog_genres::kBoardCard)
        return tr("pipensx/catalog/genre_board_card");
    if (genre == catalog_genres::kFighting)
        return tr("pipensx/catalog/genre_fighting");
    if (genre == catalog_genres::kHorror)
        return tr("pipensx/catalog/genre_horror");
    if (genre == catalog_genres::kMetroidvania)
        return tr("pipensx/catalog/genre_metroidvania");
    if (genre == catalog_genres::kMultiplayer)
        return tr("pipensx/catalog/genre_multiplayer");
    if (genre == catalog_genres::kMusicRhythm)
        return tr("pipensx/catalog/genre_music_rhythm");
    if (genre == catalog_genres::kParty)
        return tr("pipensx/catalog/genre_party");
    if (genre == catalog_genres::kPlatformer)
        return tr("pipensx/catalog/genre_platformer");
    if (genre == catalog_genres::kPointClick)
        return tr("pipensx/catalog/genre_point_click");
    if (genre == catalog_genres::kPuzzle)
        return tr("pipensx/catalog/genre_puzzle");
    if (genre == catalog_genres::kRacing)
        return tr("pipensx/catalog/genre_racing");
    if (genre == catalog_genres::kRoguelike)
        return tr("pipensx/catalog/genre_roguelike");
    if (genre == catalog_genres::kRpg)
        return tr("pipensx/catalog/genre_rpg");
    if (genre == catalog_genres::kShooter)
        return tr("pipensx/catalog/genre_shooter");
    if (genre == catalog_genres::kSimulation)
        return tr("pipensx/catalog/genre_simulation");
    if (genre == catalog_genres::kSports)
        return tr("pipensx/catalog/genre_sports");
    if (genre == catalog_genres::kStrategy)
        return tr("pipensx/catalog/genre_strategy");
    if (genre == catalog_genres::kUtility)
        return tr("pipensx/catalog/genre_utility");
    if (genre == catalog_genres::kVisualNovel)
        return tr("pipensx/catalog/genre_visual_novel");
    return genre;
}

// Detail-page fact: "up to 4 - split screen, local co-op". Empty when the
// index knows neither a player count nor a mode, so the row disappears.
inline std::string playersFact(const GameMetadata* metadata) {    if (!metadata)
        return {};
    std::string count;
    if (metadata->players >= 2)
        count = tr("pipensx/detail/players_up_to",
                   std::to_string(metadata->players));
    else if (metadata->players == 1)
        count = tr("pipensx/detail/players_single");
    std::vector<std::string> modes;
    for (const PlayerModeOption& option : playerModeOptions())
        if (metadata->modes & option.bit)
            modes.push_back(tr(option.key));
    const std::string joined = joinStrings(modes, ", ");
    if (count.empty())
        return joined;
    if (joined.empty())
        return count;
    return count + " • " + joined;
}

// Structured player fact from the catalogue entry itself ("up to 4 •
// Online"). Fallback for releases the metadata index does not cover; empty
// when the entry carries no player data, so the row disappears.
inline std::string catalogPlayersFact(const CatalogEntry& entry) {
    if (entry.playersMax == 0)
        return {};
    std::string count;
    if (entry.playersMax >= 2)
        count = tr("pipensx/detail/players_up_to",
                   std::to_string(entry.playersMax));
    else
        count = tr("pipensx/detail/players_single");
    if (entry.playersOnline)
        count += " • " + tr("pipensx/catalog/players_online");
    return count;
}

// BCP-47 codes as a display list ("EN, RU"). Locale-neutral join, so the
// presentation layer stays free of translation calls.
inline std::string joinLanguageCodes(const std::vector<std::string>& codes) {
    std::string out;
    for (const std::string& code : codes) {
        if (code.empty())
            continue;
        if (!out.empty())
            out += ", ";
        for (char c : code)
            out += static_cast<char>(
                (c >= 'a' && c <= 'z') ? c - ('a' - 'A') : c);
    }
    return out;
}

inline std::string formatEpochDateUtc(int64_t epochSec) {
    if (epochSec <= 0)
        return {};
    const time_t raw = static_cast<time_t>(epochSec);
    std::tm tm {};
#if defined(_WIN32)
    if (gmtime_s(&tm, &raw) != 0)
        return {};
#else
    if (!gmtime_r(&raw, &tm))
        return {};
#endif
    char buf[16];
    if (strftime(buf, sizeof(buf), "%Y-%m-%d", &tm) == 0)
        return {};
    return buf;
}

// Append a freshly created async image to a box (banner / screenshot on the
// detail page). Reuses loadImageInto for the disk-cached fetch.
inline void appendAsyncImage(brls::Box* parent, GameMetadataService* service,
                      const std::string& url, float height) {
    if (!service || url.empty())
        return;
    auto* image = new AsyncRgbaImage();
    image->setHeight(height);
    image->setMarginBottom(12);
    image->setAlignSelf(brls::AlignSelf::CENTER);
    image->setScalingType(brls::ImageScalingType::FIT);
    image->setClipsToBounds(false);  // no letterbox edge bands
    loadImageInto(image, service, url);
    parent->addView(image);
}

// Popularity ranking used by the catalog Popular sort.
// Indices are into `visible` (itself a list of snapshot indices). Peer count
// wins; with no peers at all, a freshness+size rank sum is the fallback.
inline std::vector<int> catalogPopularityOrder(
    const std::vector<CatalogEntry>& all, const std::vector<int>& visible,
    bool& usedFallback) {
    std::vector<int> order(visible.size());
    std::iota(order.begin(), order.end(), 0);
    auto entry = [&](int visIndex) -> const CatalogEntry& {
        return all[static_cast<size_t>(
            visible[static_cast<size_t>(visIndex)])];
    };
    usedFallback = std::none_of(visible.begin(), visible.end(),
        [&all](int snapshotIndex) {
            return all[static_cast<size_t>(snapshotIndex)].peerCount > 0;
        });
    if (!usedFallback) {
        std::stable_sort(order.begin(), order.end(),
            [&](int left, int right) {
                const auto& l = entry(left);
                const auto& r = entry(right);
                if (l.peerCount != r.peerCount)
                    return l.peerCount > r.peerCount;
                if (l.publishedAt != r.publishedAt)
                    return l.publishedAt > r.publishedAt;
                if (l.topicId != r.topicId)
                    return l.topicId > r.topicId;
                return false;
            });
        return order;
    }
    std::vector<size_t> score(visible.size(), 0);
    std::vector<int> ranked = order;
    std::stable_sort(ranked.begin(), ranked.end(),
        [&](int left, int right) {
            const auto& l = entry(left);
            const auto& r = entry(right);
            if (l.publishedAt != r.publishedAt)
                return l.publishedAt > r.publishedAt;
            if (l.topicId != r.topicId)
                return l.topicId > r.topicId;
            return false;
        });
    for (size_t pos = 0; pos < ranked.size(); ++pos)
        score[static_cast<size_t>(ranked[pos])] += pos;
    std::stable_sort(ranked.begin(), ranked.end(),
        [&](int left, int right) {
            return entry(left).size > entry(right).size;
        });
    for (size_t pos = 0; pos < ranked.size(); ++pos)
        score[static_cast<size_t>(ranked[pos])] += pos;
    std::stable_sort(order.begin(), order.end(),
        [&](int left, int right) {
            if (score[static_cast<size_t>(left)] !=
                score[static_cast<size_t>(right)])
                return score[static_cast<size_t>(left)] <
                       score[static_cast<size_t>(right)];
            const auto& l = entry(left);
            const auto& r = entry(right);
            if (l.publishedAt != r.publishedAt)
                return l.publishedAt > r.publishedAt;
            if (l.topicId != r.topicId)
                return l.topicId > r.topicId;
            return false;
        });
    return order;
}

inline std::string catalogFeaturedImageUrl(const CatalogEntry& entry,
                                           const GameMetadata* metadata) {
    if (metadata && !metadata->bannerUrl.empty())
        return metadata->bannerUrl;
    if (metadata && !metadata->screenshots.empty())
        return metadata->screenshots.front();
    if (!entry.screenshots.empty())
        return entry.screenshots.front();
    return {};
}

// Catalog refresh freshness badge (catalog header, left of the release count).
class CatalogFreshnessBadge : public brls::Box {
public:
    CatalogFreshnessBadge() : brls::Box(brls::Axis::ROW) {
        setFocusable(false);
        setAlignItems(brls::AlignItems::CENTER);
        setShrink(0.0f);
        busyDot_ = new brls::Label();
        busyDot_->setText("●");
        busyDot_->setFontSize(theme::kFontCaption);
        busyDot_->setTextColor(theme::warning());
        busyDot_->setMarginRight(6);
        busyDot_->setFocusable(false);
        busyDot_->setShrink(0.0f);
        busyDot_->setVisibility(brls::Visibility::GONE);
        addView(busyDot_);
        label_ = new brls::Label();
        label_->setFontSize(theme::kFontCaption);
        label_->setSingleLine(true);
        label_->setFocusable(false);
        label_->setShrink(0.0f);
        addView(label_);

        progressBar_ = new ProgressBar();
        progressBar_->setWidth(70);
        progressBar_->setHeight(6);
        progressBar_->setCornerRadius(3.0f);
        progressBar_->setMarginLeft(8);
        progressBar_->setFocusable(false);
        progressBar_->setVisibility(brls::Visibility::GONE);
        addView(progressBar_);

        percentLabel_ = new brls::Label();
        percentLabel_->setFontSize(theme::kFontCaption);
        percentLabel_->setTextColor(theme::textSecondary());
        percentLabel_->setMarginLeft(5);
        percentLabel_->setSingleLine(true);
        percentLabel_->setFocusable(false);
        percentLabel_->setShrink(0.0f);
        percentLabel_->setVisibility(brls::Visibility::GONE);
        addView(percentLabel_);
    }

    void setStage(std::string label, float fraction = -1.0f) {
        phaseLabel_ = std::move(label);
        label_->setText(phaseLabel_);
        const bool measured = fraction >= 0.0f && fraction < 1.0f;
        const auto visibility = measured ? brls::Visibility::VISIBLE
                                         : brls::Visibility::GONE;
        progressBar_->setVisibility(visibility);
        percentLabel_->setVisibility(visibility);
        if (measured) {
            progressBar_->setProgress(fraction);
            const int percent = std::min(99, static_cast<int>(fraction * 100.0f));
            percentLabel_->setText(std::to_string(percent) + "%");
        }
    }

    void update(bool busy, bool refreshInFlight, AppSettings* settings,
                CatalogService* catalog) {
        const uint64_t wallSec =
            settings ? settings->get().lastCatalogRefreshWallSec : 0;
        const int64_t snapshot = catalog ? catalog->snapshotEpochSec() : 0;
        const bool hasEntries = catalog && !catalog->entries().empty();
        const bool cached = catalog && catalog->snapshotFromCache();
        const bool isToday =
            wallSec != 0
                ? isLocalToday(static_cast<int64_t>(wallSec))
                : (cached && snapshot > 0 && isLocalToday(snapshot));
        const CatalogFreshness state = resolveCatalogFreshness(
            busy || refreshInFlight, wallSec, snapshot, hasEntries, isToday);
        if (state.kind != CatalogFreshness::Kind::Updating) {
            progressBar_->setVisibility(brls::Visibility::GONE);
            percentLabel_->setVisibility(brls::Visibility::GONE);
        }
        switch (state.kind) {
            case CatalogFreshness::Kind::Updating:
                label_->setText(phaseLabel_.empty()
                    ? tr("pipensx/catalog/freshness_updating") : phaseLabel_);
                label_->setTextColor(theme::warning());
                return;
            case CatalogFreshness::Kind::Never:
                label_->setText(tr("pipensx/catalog/freshness_never"));
                label_->setTextColor(theme::error());
                return;
            case CatalogFreshness::Kind::Ok:
                label_->setText("");
                return;
            case CatalogFreshness::Kind::Stale:
                label_->setText(tr("pipensx/catalog/freshness_stale",
                                    formatEpochDateUtc(state.epochSec)));
                label_->setTextColor(theme::error());
                return;
        }
    }

    void setBusy(bool busy) {
        if (busy == busy_)
            return;
        busy_ = busy;
        if (busy) {
            busyDot_->setVisibility(brls::Visibility::VISIBLE);
            startBusyPulse(busyDot_);
        } else {
            phaseLabel_.clear();
            stopBusyPulse(busyDot_);
            busyDot_->setVisibility(brls::Visibility::GONE);
            progressBar_->setVisibility(brls::Visibility::GONE);
            percentLabel_->setVisibility(brls::Visibility::GONE);
            progressBar_->setProgress(0.0f);
            percentLabel_->setText("");
        }
    }

private:
    bool busy_ = false;
    std::string phaseLabel_;
    brls::Label* busyDot_ = nullptr;
    brls::Label* label_ = nullptr;
    ProgressBar* progressBar_ = nullptr;
    brls::Label* percentLabel_ = nullptr;
};

}  // namespace pipensx::ui
