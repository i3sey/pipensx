#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/catalog_service.hpp"
#include "app/favorites_service.hpp"
#include "app/identity_service.hpp"
#include "app/user_collections_service.hpp"
#include "ui/common/qr_view.hpp"
#include "ui/common/stick_scrolling_frame.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

// Returns the first valid lowercase 16-hex Title ID on a catalog entry
// (checking entry.titleId first, then entry.titles[]).
inline std::string primaryCatalogTitleId(const CatalogEntry& entry) {
    std::string norm = UserCollectionsService::normalizeTitleId(entry.titleId);
    if (!norm.empty())
        return norm;
    for (const auto& t : entry.titles) {
        norm = UserCollectionsService::normalizeTitleId(t.titleId);
        if (!norm.empty())
            return norm;
    }
    return {};
}

// Collects all valid unique lowercase 16-hex Title IDs from a catalog entry.
inline std::vector<std::string> allCatalogTitleIds(const CatalogEntry& entry) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    auto push = [&](const std::string& raw) {
        std::string norm = UserCollectionsService::normalizeTitleId(raw);
        if (!norm.empty() && seen.insert(norm).second)
            out.push_back(std::move(norm));
    };
    push(entry.titleId);
    for (const auto& t : entry.titles)
        push(t.titleId);
    return out;
}

inline std::string collectionFilterKeyUser(const std::string& id) {
    return std::string(UserCollectionsService::kUserCollectionPrefix) + id;
}

inline std::string collectionFilterKeyCommunity(const std::string& id) {
    return std::string(UserCollectionsService::kCommunityCollectionPrefix) + id;
}

inline bool isCommunityCollectionKey(const std::string& key) {
    const std::string prefix = UserCollectionsService::kCommunityCollectionPrefix;
    return key.rfind(prefix, 0) == 0;
}

inline bool isUserCollectionKey(const std::string& key) {
    const std::string prefix = UserCollectionsService::kUserCollectionPrefix;
    return key.rfind(prefix, 0) == 0;
}

inline std::string stripCollectionKeyPrefix(const std::string& key) {
    if (isUserCollectionKey(key))
        return key.substr(std::string(UserCollectionsService::kUserCollectionPrefix).size());
    if (isCommunityCollectionKey(key))
        return key.substr(std::string(UserCollectionsService::kCommunityCollectionPrefix).size());
    return key;
}

inline std::string formatCollectionError(const std::string& err) {
    if (err.empty())
        return tr("pipensx/common/error");
    return err;
}

inline void ensureCollectionsLoadedLazy(UserCollectionsService* collections,
                                        bool& loadedFlag) {
    if (!collections || loadedFlag)
        return;
    loadedFlag = true;
    std::string err;
    collections->load(err);
    std::string commErr;
    collections->loadCachedCommunityIndex(commErr);
}

// Clean high-contrast QR share dialog backed by ui::QrCodeView.
inline void showCollectionQrDialog(const std::string& title,
                                   const std::string& url,
                                   const std::string& subtitle = {}) {
    auto* box = new brls::Box(brls::Axis::COLUMN);
    box->setAlignItems(brls::AlignItems::CENTER);
    box->setPadding(24, 28, 24, 28);

    auto* heading = new brls::Label();
    heading->setText(title.empty() ? tr("pipensx/collections/share_title") : title);
    heading->setFontSize(theme::kFontHeading);
    heading->setMarginBottom(14);
    heading->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    heading->setSingleLine(false);
    box->addView(heading);

    if (!url.empty()) {
        auto* qr = new QrCodeView(url, /*highContrast=*/true);
        qr->setWidth(240);
        qr->setHeight(240);
        qr->setShrink(0);
        qr->setMarginBottom(14);
        box->addView(qr);

        auto* urlLabel = new brls::Label();
        urlLabel->setText(url);
        urlLabel->setFontSize(theme::kFontCaption);
        urlLabel->setTextColor(theme::textSecondary());
        urlLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        urlLabel->setSingleLine(false);
        box->addView(urlLabel);
    }

    if (!subtitle.empty()) {
        auto* hint = new brls::Label();
        hint->setText(subtitle);
        hint->setFontSize(theme::kFontCaption);
        hint->setTextColor(theme::textTertiary());
        hint->setMarginTop(8);
        hint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        hint->setSingleLine(false);
        box->addView(hint);
    }

    auto* dialog = new brls::Dialog(box);
    dialog->addButton(tr("pipensx/common/close"), [] {});
    dialog->open();
}

inline std::string truncateUtf8(const std::string& input, size_t maxCp) {
    if (maxCp == 0 || input.empty())
        return {};
    size_t cp = 0;
    size_t i = 0;
    while (i < input.size()) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (cp + 1 > maxCp)
            return input.substr(0, i) + "…";
        i += std::min(len, input.size() - i);
        ++cp;
    }
    return input;
}

inline void openEditTitleNoteIme(
    UserCollectionsService* collections,
    const std::string& collectionId,
    const std::string& titleId,
    const std::string& gameTitle,
    std::function<void()> onChanged = {}) {
    if (!collections || collectionId.empty() || titleId.empty())
        return;
    const std::string currentNote =
        collections->getTitleNote(collectionId, titleId);
    const std::string header = gameTitle.empty()
        ? tr("pipensx/collections/note_prompt")
        : tr("pipensx/collections/note_prompt_for", gameTitle);
    brls::Application::getImeManager()->openForText(
        [collections, collectionId, titleId,
         onChanged = std::move(onChanged)](std::string note) {
            brls::sync([collections, collectionId, titleId,
                        note = std::move(note),
                        onChanged = std::move(onChanged)]() mutable {
                std::string err;
                if (!collections->setTitleNote(collectionId, titleId, note, err)) {
                    brls::Application::notify(
                        tr("pipensx/collections/action_failed",
                           formatCollectionError(err)));
                    return;
                }
                brls::Application::notify(
                    tr(note.empty() ? "pipensx/collections/note_cleared"
                                    : "pipensx/collections/note_saved"));
                if (onChanged)
                    onChanged();
            });
        },
        header, tr("pipensx/collections/note_hint"),
        static_cast<int>(UserCollectionsService::kMaxNoteChars),
        currentNote, brls::KEYBOARD_DISABLE_NONE);
}

// Opens a dropdown to toggle a catalog entry inside any local collection,
// edit per-game recommendation notes for collections it belongs to, or
// create a brand-new collection seeded with this game's Title ID.
inline void openAddToCollectionSheet(
    const CatalogEntry& entry,
    const std::string& displayTitle,
    UserCollectionsService* collections,
    IdentityService* identity = nullptr,
    std::function<void()> onChanged = {}) {
    if (!collections)
        return;

    const std::string primaryId = primaryCatalogTitleId(entry);
    if (primaryId.empty()) {
        brls::Application::notify(tr("pipensx/collections/no_title_id"));
        return;
    }

    std::string loadErr;
    collections->load(loadErr);

    const std::vector<UserCollection> locals = collections->listLocal();
    const std::vector<std::string> memberIds =
        collections->collectionsContainingTitle(primaryId);
    std::unordered_set<std::string> memberSet(memberIds.begin(), memberIds.end());

    std::vector<std::string> ids;
    std::vector<std::string> labels;
    std::vector<UserCollection> memberCols;
    ids.reserve(locals.size() + 2);
    labels.reserve(locals.size() + 2);

    for (const auto& col : locals) {
        const bool inCol = memberSet.count(col.id) != 0;
        ids.push_back(col.id);
        std::string label =
            std::string(inCol ? "★ " : "· ") + col.title +
            " (" + std::to_string(col.titleIds.size()) + ")";
        if (inCol) {
            memberCols.push_back(col);
            const std::string note =
                UserCollectionsService::noteForTitle(col.notes, primaryId);
            if (!note.empty()) {
                label += " — «" + truncateUtf8(note, 28) + "»";
            }
        }
        labels.push_back(std::move(label));
    }

    const int editNoteIndex = memberCols.empty()
        ? -1
        : static_cast<int>(labels.size());
    if (!memberCols.empty())
        labels.push_back(tr("pipensx/collections/edit_note_action"));

    const int newIndex = static_cast<int>(labels.size());
    labels.push_back(tr("pipensx/collections/new_action"));

    const std::string gameTitle = displayTitle.empty() ? entry.title : displayTitle;
    auto* menu = new brls::Dropdown(
        tr("pipensx/collections/add_to_title"), labels, [](int) {}, 0,
        [collections, identity, ids, memberCols, editNoteIndex, newIndex,
         primaryId, gameTitle,
         onChanged = std::move(onChanged)](int index) mutable {
            if (index < 0 || index > newIndex)
                return;
            if (index == editNoteIndex) {
                if (memberCols.size() == 1) {
                    openEditTitleNoteIme(collections, memberCols[0].id,
                                         primaryId, gameTitle,
                                         std::move(onChanged));
                    return;
                }
                std::vector<std::string> colLabels;
                colLabels.reserve(memberCols.size());
                for (const auto& col : memberCols) {
                    const std::string note =
                        UserCollectionsService::noteForTitle(col.notes, primaryId);
                    std::string label = col.title;
                    if (!note.empty()) {
                        label += " — «" + truncateUtf8(note, 32) + "»";
                    }
                    colLabels.push_back(std::move(label));
                }
                auto* picker = new brls::Dropdown(
                    tr("pipensx/collections/edit_note_pick"), colLabels,
                    [](int) {}, 0,
                    [collections, memberCols, primaryId, gameTitle,
                     onChanged = std::move(onChanged)](int picked) mutable {
                        if (picked < 0 ||
                            static_cast<size_t>(picked) >= memberCols.size())
                            return;
                        openEditTitleNoteIme(
                            collections,
                            memberCols[static_cast<size_t>(picked)].id,
                            primaryId, gameTitle, std::move(onChanged));
                    });
                brls::Application::pushActivity(new brls::Activity(picker));
                return;
            }
            if (index == newIndex) {
                brls::Application::getImeManager()->openForText(
                    [collections, identity, primaryId,
                     onChanged = std::move(onChanged)](std::string title) {
                        brls::sync([collections, identity, primaryId,
                                    title = std::move(title),
                                    onChanged = std::move(onChanged)]() mutable {
                            if (title.empty())
                                return;
                            std::string author = identity ? identity->author() : "Player";
                            if (author.empty())
                                author = "Player";
                            std::string err;
                            auto created = collections->createLocal(
                                title, "", author, {primaryId}, err);
                            if (!created) {
                                brls::Application::notify(
                                    tr("pipensx/collections/action_failed",
                                       formatCollectionError(err)));
                                return;
                            }
                            brls::Application::notify(
                                tr("pipensx/collections/added_to", created->title));
                            if (onChanged)
                                onChanged();
                        });
                    },
                    tr("pipensx/collections/create_title"), "", 64, "",
                    brls::KEYBOARD_DISABLE_NONE);
                return;
            }
            const std::string& colId = ids[static_cast<size_t>(index)];
            std::string err;
            bool added = false;
            if (!collections->toggleTitle(colId, primaryId, err, &added)) {
                brls::Application::notify(
                    tr("pipensx/collections/action_failed",
                       formatCollectionError(err)));
                return;
            }
            const auto col = collections->findLocal(colId);
            const std::string colTitle = col ? col->title : colId;
            brls::Application::notify(
                tr(added ? "pipensx/collections/added_to"
                         : "pipensx/collections/removed_from",
                   colTitle));
            if (onChanged)
                onChanged();
        });
    brls::Application::pushActivity(new brls::Activity(menu));
}

// Full-screen controller-friendly manager for local user collections and the
// community collections catalog. Performs zero SD or network I/O in its
// constructor; local cache loading happens lazily in willAppear().
class CollectionsManagerActivity : public brls::Activity {
public:
    using SelectFilterCallback =
        std::function<void(const std::string& key, const std::string& title)>;

    CollectionsManagerActivity(IdentityService* identity,
                               UserCollectionsService* collections,
                               FavoritesService* favorites,
                               CatalogService* catalog,
                               AppSettings* settings,
                               SelectFilterCallback onSelectFilter = {})
        : identity_(identity),
          collections_(collections),
          favorites_(favorites),
          catalog_(catalog),
          settings_(settings),
          onSelectFilter_(std::move(onSelectFilter)),
          alive_(std::make_shared<std::atomic<bool>>(true)) {}

    ~CollectionsManagerActivity() override { alive_->store(false); }

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setPadding(16, 36, 16, 36);
        root->setGrow(1.0f);

        auto* topBar = new brls::Box(brls::Axis::ROW);
        topBar->setAlignItems(brls::AlignItems::CENTER);
        topBar->setMarginBottom(12);
        topBar->setShrink(0.0f);

        createBtn_ = makeActionButton(
            tr("pipensx/collections/new_short"), &brls::BUTTONSTYLE_PRIMARY,
            [this] { openCreateCollectionIme(); });
        createBtn_->setMarginLeft(0);
        topBar->addView(createBtn_);

        exportFavBtn_ = makeActionButton(
            tr("pipensx/collections/export_favorites"),
            &brls::BUTTONSTYLE_DEFAULT,
            [this] { exportFavoritesFlow(); });
        if (!favorites_ || !catalog_)
            exportFavBtn_->setVisibility(brls::Visibility::GONE);
        topBar->addView(exportFavBtn_);

        importBtn_ = makeActionButton(
            tr("pipensx/collections/import_sd"),
            &brls::BUTTONSTYLE_DEFAULT,
            [this] { importFromSdFlow(); });
        topBar->addView(importBtn_);

        refreshBtn_ = makeActionButton(
            tr("pipensx/collections/refresh_community"),
            &brls::BUTTONSTYLE_DEFAULT,
            [this] { refreshCommunityAsync(); });
        topBar->addView(refreshBtn_);

        auto* spacer = new brls::Box();
        spacer->setGrow(1.0f);
        spacer->setShrink(1.0f);
        topBar->addView(spacer);

        statusLabel_ = new brls::Label();
        statusLabel_->setFontSize(theme::kFontCaption);
        statusLabel_->setTextColor(theme::textTertiary());
        statusLabel_->setShrink(0.0f);
        topBar->addView(statusLabel_);

        root->addView(topBar);

        scroll_ = new StickScrollingFrame();
        scroll_->setGrow(1.0f);
        scroll_->setShrink(1.0f);

        listBox_ = new brls::Box(brls::Axis::COLUMN);
        listBox_->setPadding(0, 4, 24, 4);
        scroll_->setContentView(listBox_);
        root->addView(scroll_);

        auto* frame = new brls::AppletFrame(root);
        frame->setTitle(tr("pipensx/collections/manager_title"));
        frame_ = frame;
        return frame;
    }

    void willAppear(bool resetState) override {
        brls::Activity::willAppear(resetState);
        ensureCollectionsLoadedLazy(collections_, loaded_);
        rebuildList();
    }

    void onContentAvailable() override {
        if (createBtn_)
            brls::Application::giveFocus(createBtn_);
    }

private:
    brls::Button* makeActionButton(const std::string& text,
                                   const brls::ButtonStyle* style,
                                   std::function<void()> onClick) {
        auto* btn = new brls::Button();
        btn->setStyle(style);
        btn->setHeight(42);
        btn->setPadding(0, 14, 0, 14);
        btn->setMarginLeft(8);
        btn->setShrink(0.0f);
        btn->setFontSize(theme::kFontSmall);
        btn->setText(text);
        btn->registerClickAction([onClick = std::move(onClick)](brls::View*) {
            onClick();
            return true;
        });
        return btn;
    }

    std::string currentProxyUrl() const {
        return settings_ ? settings_->get().proxyUrl : std::string();
    }

    std::string defaultAuthor() const {
        if (identity_) {
            const std::string author = identity_->author();
            if (!author.empty())
                return author;
        }
        return "Player";
    }

    void updateStatusLabel() {
        if (!statusLabel_)
            return;
        if (networkBusy_) {
            statusLabel_->setText(tr("pipensx/collections/working"));
            statusLabel_->setTextColor(theme::warning());
            return;
        }
        if (!lastStatus_.empty()) {
            statusLabel_->setText(lastStatus_);
            statusLabel_->setTextColor(theme::textSecondary());
            return;
        }
        if (identity_ && identity_->hasIdentity()) {
            const std::string pk = identity_->pubkey();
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

    void clearListViewsSafely() {
        if (!listBox_)
            return;
        brls::View* focus = brls::Application::getCurrentFocus();
        bool focusInsideList = false;
        for (brls::View* v = focus; v; v = v->getParent()) {
            if (v == listBox_) {
                focusInsideList = true;
                break;
            }
        }
        if (focusInsideList && createBtn_)
            brls::Application::giveFocus(createBtn_);
        listBox_->clearViews();
    }

    void addSectionHeader(const std::string& text) {
        auto* label = new brls::Label();
        label->setText(text);
        label->setFontSize(theme::kFontBody);
        label->setTextColor(theme::accent());
        label->setMarginTop(14);
        label->setMarginBottom(6);
        label->setMarginLeft(4);
        listBox_->addView(label);
    }

    void addEmptyHint(const std::string& text) {
        auto* hint = new brls::Label();
        hint->setText(text);
        hint->setFontSize(theme::kFontSmall);
        hint->setTextColor(theme::textTertiary());
        hint->setSingleLine(false);
        hint->setMarginBottom(8);
        hint->setMarginLeft(8);
        listBox_->addView(hint);
    }

    void rebuildList() {
        if (!listBox_ || !collections_)
            return;
        clearListViewsSafely();
        updateStatusLabel();

        const auto locals = collections_->listLocal();
        const auto communities = collections_->listCommunity();

        std::vector<brls::View*> focusRows;
        focusRows.reserve(locals.size() + communities.size());

        addSectionHeader(tr("pipensx/collections/my_section") +
                         " (" + std::to_string(locals.size()) + ")");
        if (locals.empty()) {
            addEmptyHint(tr("pipensx/collections/my_empty"));
        } else {
            for (const auto& col : locals) {
                auto* cell = new brls::DetailCell();
                cell->setText(std::string("★ ") + col.title);
                std::string detail = std::to_string(col.titleIds.size()) + " · " +
                    tr(col.published ? "pipensx/collections/badge_published"
                                     : "pipensx/collections/badge_local");
                if (col.published && col.remoteLikes > 0)
                    detail += " · ♥ " + std::to_string(col.remoteLikes);
                cell->setDetailText(detail);
                if (col.published)
                    cell->setDetailTextColor(theme::success());
                const std::string id = col.id;
                cell->registerClickAction([this, id](brls::View*) {
                    openLocalCollectionMenu(id);
                    return true;
                });
                listBox_->addView(cell);
                focusRows.push_back(cell);
            }
        }

        addSectionHeader(tr("pipensx/collections/community_section") +
                         " (" + std::to_string(communities.size()) + ")");
        if (communities.empty()) {
            addEmptyHint(tr("pipensx/collections/community_empty"));
        } else {
            for (const auto& col : communities) {
                const bool liked = collections_->isLiked(col.id);
                auto* cell = new brls::DetailCell();
                cell->setText(col.title + " — " + col.author);
                cell->setDetailText(
                    std::string("♥ ") + std::to_string(col.likes) +
                    " · " + std::to_string(col.titleIds.size()));
                if (liked)
                    cell->setDetailTextColor(theme::accent());
                const std::string id = col.id;
                cell->registerClickAction([this, id](brls::View*) {
                    openCommunityCollectionMenu(id);
                    return true;
                });
                listBox_->addView(cell);
                focusRows.push_back(cell);
            }
        }

        // Wire D-pad cleanly between the top action bar and ScrollingFrame rows.
        if (!focusRows.empty()) {
            brls::View* first = focusRows.front();
            brls::View* last = focusRows.back();
            createBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, first);
            if (exportFavBtn_)
                exportFavBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, first);
            importBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, first);
            refreshBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, first);
            first->setCustomNavigationRoute(brls::FocusDirection::UP, createBtn_);
            // Prevent D-pad DOWN at bottom from escaping into void.
            last->setCustomNavigationRoute(brls::FocusDirection::DOWN, last);
        } else {
            createBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, createBtn_);
            if (exportFavBtn_)
                exportFavBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, exportFavBtn_);
            importBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, importBtn_);
            refreshBtn_->setCustomNavigationRoute(brls::FocusDirection::DOWN, refreshBtn_);
        }
    }

    void openCreateCollectionIme() {
        brls::Application::getImeManager()->openForText(
            [this, alive = alive_](std::string title) {
                brls::sync([this, alive, title = std::move(title)]() mutable {
                    if (!alive->load() || !collections_ || title.empty())
                        return;
                    std::string err;
                    auto created = collections_->createLocal(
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
        if (!collections_ || !favorites_ || !catalog_)
            return;
        brls::Application::getImeManager()->openForText(
            [this, alive = alive_](std::string title) {
                brls::sync([this, alive, title = std::move(title)]() mutable {
                    if (!alive->load() || !collections_ || !favorites_ || !catalog_)
                        return;
                    const std::string finalTitle = title.empty()
                        ? tr("pipensx/collections/default_favorites_title")
                        : title;
                    std::string err;
                    auto created = collections_->exportFavorites(
                        *favorites_, *catalog_, finalTitle, "", defaultAuthor(), err);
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
        if (!collections_)
            return;
        std::string err;
        const size_t count = collections_->importCollectionsFromDirectory(err);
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

    void refreshCommunityAsync() {
        if (!collections_ || networkBusy_)
            return;
        setNetworkBusy(true, tr("pipensx/collections/refreshing"));
        const std::string proxy = currentProxyUrl();
        const bool preferRu =
            settings_ ? shouldPreferRuCollectionsMirror(
                            settings_->get(), brls::Application::getLocale())
                      : false;
        auto alive = alive_;
        UserCollectionsService* cols = collections_;
        brls::async([this, alive, cols, proxy, preferRu] {
            cols->setPreferRuMirror(preferRu);
            std::string err;
            const bool ok = cols->refreshCommunityIndex(proxy, err);
            const bool usedFallback = cols->lastRefreshUsedFallback();
            brls::sync([this, alive, ok, usedFallback, err] {
                if (!alive->load())
                    return;
                setNetworkBusy(
                    false,
                    ok ? tr(usedFallback
                                ? "pipensx/collections/mirror_fallback_hint"
                                : "pipensx/collections/refreshed_ok")
                       : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr(usedFallback
                                ? "pipensx/collections/refreshed_mirror"
                                : "pipensx/collections/refreshed_ok")
                       : tr("pipensx/collections/action_failed",
                            formatCollectionError(err)));
                rebuildList();
            });
        });
    }

    enum class LocalAction {
        Browse,
        EditTitle,
        EditDesc,
        EditAuthor,
        Publish,
        Unpublish,
        ExportJson,
        ShareQr,
        Delete,
    };

    void openLocalCollectionMenu(const std::string& id) {
        if (!collections_)
            return;
        const auto colOpt = collections_->findLocal(id);
        if (!colOpt)
            return;
        const UserCollection col = *colOpt;

        std::vector<LocalAction> actions = {
            LocalAction::Browse,
            LocalAction::EditTitle,
            LocalAction::EditDesc,
            LocalAction::EditAuthor,
            LocalAction::Publish,
        };
        std::vector<std::string> labels = {
            tr("pipensx/collections/action_browse"),
            tr("pipensx/collections/action_edit_title"),
            tr("pipensx/collections/action_edit_desc"),
            tr("pipensx/collections/action_edit_author"),
            tr(col.published ? "pipensx/collections/action_update_remote"
                             : "pipensx/collections/action_publish"),
        };
        if (col.published) {
            actions.push_back(LocalAction::Unpublish);
            labels.push_back(tr("pipensx/collections/action_unpublish"));
        }
        actions.push_back(LocalAction::ExportJson);
        labels.push_back(tr("pipensx/collections/action_export_sd"));
        actions.push_back(LocalAction::ShareQr);
        labels.push_back(tr("pipensx/collections/action_share_qr"));
        actions.push_back(LocalAction::Delete);
        labels.push_back(tr("pipensx/collections/action_delete"));

        auto* menu = new brls::Dropdown(
            col.title, labels, [](int) {}, 0,
            [this, alive = alive_, id, actions](int index) {
                if (!alive->load() || index < 0 ||
                    static_cast<size_t>(index) >= actions.size())
                    return;
                handleLocalAction(id, actions[static_cast<size_t>(index)]);
            });
        brls::Application::pushActivity(new brls::Activity(menu));
    }

    void handleLocalAction(const std::string& id, LocalAction action) {
        if (!collections_)
            return;
        const auto colOpt = collections_->findLocal(id);
        if (!colOpt)
            return;
        const UserCollection col = *colOpt;

        switch (action) {
            case LocalAction::Browse:
                if (onSelectFilter_) {
                    const std::string key = collectionFilterKeyUser(col.id);
                    const std::string title = col.title;
                    auto cb = onSelectFilter_;
                    brls::Application::popActivity();
                    brls::sync([cb, key, title] { cb(key, title); });
                }
                break;
            case LocalAction::EditTitle:
                brls::Application::getImeManager()->openForText(
                    [this, alive = alive_, id](std::string text) {
                        brls::sync([this, alive, id, text = std::move(text)]() mutable {
                            if (!alive->load() || !collections_ || text.empty())
                                return;
                            auto cur = collections_->findLocal(id);
                            if (!cur)
                                return;
                            std::string err;
                            if (!collections_->updateLocal(
                                    id, text, cur->description, cur->author,
                                    cur->titleIds, err)) {
                                brls::Application::notify(
                                    tr("pipensx/collections/action_failed",
                                       formatCollectionError(err)));
                                return;
                            }
                            rebuildList();
                        });
                    },
                    tr("pipensx/collections/action_edit_title"), "", 64,
                    col.title, brls::KEYBOARD_DISABLE_NONE);
                break;
            case LocalAction::EditDesc:
                brls::Application::getImeManager()->openForText(
                    [this, alive = alive_, id](std::string text) {
                        brls::sync([this, alive, id, text = std::move(text)]() mutable {
                            if (!alive->load() || !collections_)
                                return;
                            auto cur = collections_->findLocal(id);
                            if (!cur)
                                return;
                            std::string err;
                            if (!collections_->updateLocal(
                                    id, cur->title, text, cur->author,
                                    cur->titleIds, err)) {
                                brls::Application::notify(
                                    tr("pipensx/collections/action_failed",
                                       formatCollectionError(err)));
                                return;
                            }
                            rebuildList();
                        });
                    },
                    tr("pipensx/collections/action_edit_desc"), "", 280,
                    col.description, brls::KEYBOARD_DISABLE_NONE);
                break;
            case LocalAction::EditAuthor:
                brls::Application::getImeManager()->openForText(
                    [this, alive = alive_, id](std::string text) {
                        brls::sync([this, alive, id, text = std::move(text)]() mutable {
                            if (!alive->load() || !collections_ || text.empty())
                                return;
                            auto cur = collections_->findLocal(id);
                            if (!cur)
                                return;
                            std::string err;
                            if (!collections_->updateLocal(
                                    id, cur->title, cur->description, text,
                                    cur->titleIds, err)) {
                                brls::Application::notify(
                                    tr("pipensx/collections/action_failed",
                                       formatCollectionError(err)));
                                return;
                            }
                            if (identity_) {
                                std::string idErr;
                                identity_->setAuthor(text, idErr);
                            }
                            rebuildList();
                        });
                    },
                    tr("pipensx/collections/action_edit_author"), "", 32,
                    col.author, brls::KEYBOARD_DISABLE_NONE);
                break;
            case LocalAction::Publish:
                publishAsync(col.id);
                break;
            case LocalAction::Unpublish:
                unpublishAsync(col.id);
                break;
            case LocalAction::ExportJson: {
                std::string outPath;
                std::string err;
                if (!collections_->exportCollectionToFile(col.id, outPath, err)) {
                    brls::Application::notify(
                        tr("pipensx/collections/action_failed",
                           formatCollectionError(err)));
                    return;
                }
                brls::Application::notify(
                    tr("pipensx/collections/exported_file", outPath));
                break;
            }
            case LocalAction::ShareQr: {
                const std::string shareUrl = collections_->buildShareUrl(col.id);
                showCollectionQrDialog(
                    col.title, shareUrl,
                    tr(col.published ? "pipensx/collections/share_hint_remote"
                                     : "pipensx/collections/share_hint_local",
                       col.id));
                break;
            }
            case LocalAction::Delete: {
                auto* dialog = new brls::Dialog(
                    tr("pipensx/collections/delete_confirm", col.title));
                dialog->addButton(tr("pipensx/common/cancel"), [] {});
                dialog->addButton(
                    tr("pipensx/common/remove"), [this, alive = alive_, id] {
                        if (!alive->load() || !collections_)
                            return;
                        std::string err;
                        if (!collections_->deleteLocal(id, err)) {
                            brls::Application::notify(
                                tr("pipensx/collections/action_failed",
                                   formatCollectionError(err)));
                            return;
                        }
                        brls::Application::notify(
                            tr("pipensx/collections/deleted"));
                        rebuildList();
                    });
                dialog->open();
                break;
            }
        }
    }

    void publishAsync(const std::string& id) {
        if (!collections_ || networkBusy_)
            return;
        setNetworkBusy(true, tr("pipensx/collections/publishing"));
        const std::string proxy = currentProxyUrl();
        auto alive = alive_;
        UserCollectionsService* cols = collections_;
        brls::async([this, alive, cols, id, proxy] {
            std::string err;
            const bool ok = cols->publishCollection(id, proxy, err);
            brls::sync([this, alive, ok, err] {
                if (!alive->load())
                    return;
                setNetworkBusy(false, ok
                    ? tr("pipensx/collections/published_sync_note")
                    : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr("pipensx/collections/published_sync_note")
                       : tr("pipensx/collections/action_failed",
                            formatCollectionError(err)));
                rebuildList();
            });
        });
    }

    void unpublishAsync(const std::string& id) {
        if (!collections_ || networkBusy_)
            return;
        setNetworkBusy(true, tr("pipensx/collections/unpublishing"));
        const std::string proxy = currentProxyUrl();
        auto alive = alive_;
        UserCollectionsService* cols = collections_;
        brls::async([this, alive, cols, id, proxy] {
            std::string err;
            const bool ok = cols->unpublishCollection(id, proxy, err);
            brls::sync([this, alive, ok, err] {
                if (!alive->load())
                    return;
                setNetworkBusy(false, ok
                    ? tr("pipensx/collections/unpublished_ok")
                    : formatCollectionError(err));
                brls::Application::notify(
                    ok ? tr("pipensx/collections/unpublished_ok")
                       : tr("pipensx/collections/action_failed",
                            formatCollectionError(err)));
                rebuildList();
            });
        });
    }

    void openCommunityCollectionMenu(const std::string& id) {
        if (!collections_)
            return;
        const auto colOpt = collections_->findCommunity(id);
        if (!colOpt)
            return;
        const CommunityCollection col = *colOpt;
        const bool liked = collections_->isLiked(id);

        std::vector<std::string> labels = {
            tr("pipensx/collections/action_browse"),
            tr(liked ? "pipensx/collections/action_unlike"
                     : "pipensx/collections/action_like"),
            tr("pipensx/collections/action_save_local"),
            tr("pipensx/collections/action_share_qr"),
        };
        auto* menu = new brls::Dropdown(
            col.title + " — " + col.author, labels, [](int) {}, 0,
            [this, alive = alive_, col, liked](int index) {
                if (!alive->load())
                    return;
                if (index == 0 && onSelectFilter_) {
                    const std::string key = collectionFilterKeyCommunity(col.id);
                    const std::string title = col.title;
                    auto cb = onSelectFilter_;
                    brls::Application::popActivity();
                    brls::sync([cb, key, title] { cb(key, title); });
                } else if (index == 1) {
                    toggleCommunityLikeAsync(col.id, !liked);
                } else if (index == 2) {
                    saveCommunityCopyLocally(col);
                } else if (index == 3) {
                    const std::string shareUrl = collections_->buildShareUrl(col.id);
                    showCollectionQrDialog(
                        col.title, shareUrl,
                        tr("pipensx/collections/share_hint_remote", col.id));
                }
            });
        brls::Application::pushActivity(new brls::Activity(menu));
    }

    void toggleCommunityLikeAsync(const std::string& id, bool like) {
        if (!collections_ || networkBusy_)
            return;
        setNetworkBusy(true, tr("pipensx/collections/working"));
        const std::string proxy = currentProxyUrl();
        auto alive = alive_;
        UserCollectionsService* cols = collections_;
        brls::async([this, alive, cols, id, like, proxy] {
            std::string err;
            const bool ok = cols->setCommunityLike(id, like, proxy, err);
            brls::sync([this, alive, ok, like, err] {
                if (!alive->load())
                    return;
                setNetworkBusy(false, ok ? "" : formatCollectionError(err));
                if (!ok) {
                    brls::Application::notify(
                        tr("pipensx/collections/action_failed",
                           formatCollectionError(err)));
                } else {
                    brls::Application::notify(
                        tr(like ? "pipensx/collections/liked"
                                : "pipensx/collections/unliked"));
                }
                rebuildList();
            });
        });
    }

    void saveCommunityCopyLocally(const CommunityCollection& col) {
        if (!collections_)
            return;
        std::string err;
        auto created = collections_->copyCommunityToLocal(col.id, err);
        if (!created) {
            brls::Application::notify(
                tr("pipensx/collections/action_failed",
                   formatCollectionError(err)));
            return;
        }
        brls::Application::notify(
            tr("pipensx/collections/saved_local", created->title));
        rebuildList();
    }

    IdentityService* identity_ = nullptr;
    UserCollectionsService* collections_ = nullptr;
    FavoritesService* favorites_ = nullptr;
    CatalogService* catalog_ = nullptr;
    AppSettings* settings_ = nullptr;
    SelectFilterCallback onSelectFilter_;
    std::shared_ptr<std::atomic<bool>> alive_;

    brls::AppletFrame* frame_ = nullptr;
    brls::Button* createBtn_ = nullptr;
    brls::Button* exportFavBtn_ = nullptr;
    brls::Button* importBtn_ = nullptr;
    brls::Button* refreshBtn_ = nullptr;
    brls::Label* statusLabel_ = nullptr;
    StickScrollingFrame* scroll_ = nullptr;
    brls::Box* listBox_ = nullptr;

    bool loaded_ = false;
    bool networkBusy_ = false;
    std::string lastStatus_;
};

} // namespace pipensx::ui
