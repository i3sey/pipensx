#pragma once

#include <atomic>
#include <cctype>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/download_manager.hpp"
#include "app/nx_file_types.hpp"
#include "app/ultranx_client.hpp"
#include "app/ultranx_provider.hpp"
#include "ui/common/qr_view.hpp"
#include "ui/common/smooth_recycler.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

inline std::string ultraNxTaskId(const std::string& titleId) {
    // DownloadManager::importDebrid requires a 40-character lowercase hex hash.
    // Prefix with a fixed 24-hex namespace so it never collides with SHA-1 hashes.
    std::string norm = UltraNxClient::normalizeTitleId(titleId);
    for (char& c : norm)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (norm.size() < 16)
        norm.insert(0, 16 - norm.size(), '0');
    else if (norm.size() > 16)
        norm.resize(16);
    return "000000000000000000000001" + norm;
}

inline bool enqueueUltraNxDownload(
    DownloadManager* manager, const std::string& titleId,
    const std::string& displayName, const UltraNxGameFiles& game,
    const std::vector<uint8_t>& fileSelection, TransferMode mode,
    std::string& error) {
    if (!manager) {
        error = "Download manager unavailable.";
        return false;
    }
    const std::vector<DebridFile> files = buildUltraNxFiles(game, displayName);
    if (files.empty() || fileSelection.size() != files.size()) {
        error = "No files selected for notUltraNX download.";
        return false;
    }
    uint64_t totalBytes = 0;
    uint32_t pkgCount = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (fileSelection[i] == static_cast<uint8_t>(FileAction::Skip))
            continue;
        totalBytes += files[i].bytes;
        if (mode == TransferMode::StreamInstall)
            ++pkgCount;
    }
    if (totalBytes == 0 && pkgCount == 0) {
        // Sizes can occasionally be 0 in metadata; verify at least one selected.
        bool any = false;
        for (uint8_t act : fileSelection) {
            if (act != static_cast<uint8_t>(FileAction::Skip)) {
                any = true;
                break;
            }
        }
        if (!any) {
            error = "No files selected for notUltraNX download.";
            return false;
        }
    }

    DebridImport imp;
    imp.infoHash = ultraNxTaskId(titleId);
    imp.name = displayName.empty() ? game.titleId : displayName;
    imp.totalBytes = totalBytes;
    imp.provider = DebridProviderKind::UltraNx;
    imp.debridId = UltraNxClient::normalizeTitleId(titleId);
    imp.mode = mode;
    imp.fileSelection = fileSelection;
    imp.packageCount = pkgCount;

    std::string taskId;
    return manager->importDebrid(imp, taskId, error, /*requireNewTask=*/false);
}

inline void refreshUltraNxIndexAsync(
    AppSettings* settings, UltraNxIndexService* index,
    std::shared_ptr<std::atomic<bool>> alive = {},
    std::function<void(bool ok, const std::string& error)> onDone = {}) {
    if (!index)
        return;
    UltraNxCredentials creds;
    if (settings) {
        const AppSettingsData v = settings->get();
        creds.deviceToken = v.ultraNxDeviceToken;
        creds.deviceSn = v.ultraNxDeviceSn;
    }
    brls::async([index, creds = std::move(creds), alive = std::move(alive),
                 onDone = std::move(onDone)]() mutable {
        UltraNxClient client(creds);
        std::string err;
        const bool ok = index->refresh(client, err);
        brls::sync([ok, err = std::move(err), alive = std::move(alive),
                    onDone = std::move(onDone)]() {
            if (alive && !alive->load())
                return;
            if (onDone)
                onDone(ok, err);
        });
    });
}

inline void loadOrRefreshUltraNxIndexAsync(
    AppSettings* settings, UltraNxIndexService* index, bool refreshOnMiss,
    std::shared_ptr<std::atomic<bool>> alive = {},
    std::function<void(bool ok, const std::string& error)> onDone = {}) {
    if (!index)
        return;
    UltraNxCredentials creds;
    if (settings) {
        const AppSettingsData v = settings->get();
        creds.deviceToken = v.ultraNxDeviceToken;
        creds.deviceSn = v.ultraNxDeviceSn;
    }
    brls::async([index, creds = std::move(creds), refreshOnMiss,
                 alive = std::move(alive),
                 onDone = std::move(onDone)]() mutable {
        std::string err;
        bool ok = index->load(err);
        if (!ok && refreshOnMiss) {
            err.clear();
            UltraNxClient client(creds);
            ok = index->refresh(client, err);
        }
        brls::sync([ok, err = std::move(err), alive = std::move(alive),
                    onDone = std::move(onDone)]() {
            if (alive && !alive->load())
                return;
            if (onDone)
                onDone(ok, err);
        });
    });
}

// Recycled row cell for UltraNxFilePickerActivity. Keeping a bounded pool of
// cells avoids Deko3D's 128 KiB dynamic command buffer overflow on titles with
// dozens or hundreds of DLC files.
class UltraNxFileCell : public brls::RecyclerCell {
public:
    UltraNxFileCell() {
        setFocusable(true);
        setAxis(brls::Axis::ROW);
        setAlignItems(brls::AlignItems::CENTER);
        setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        setHeight(60.0f);
        setPadding(8, 20, 8, 20);
        setCornerRadius(theme::kRadiusSmall);
        setHighlightCornerRadius(theme::kRadiusSmall);
        setLineBottom(1.0f);
        setLineColor(nvgTransRGBA(theme::meterBorder(), 48));

        titleLabel_ = new brls::Label();
        titleLabel_->setFontSize(theme::kFontBody);
        titleLabel_->setTextColor(theme::textPrimary());
        titleLabel_->setSingleLine(true);
        titleLabel_->setGrow(1.0f);
        titleLabel_->setShrink(1.0f);
        titleLabel_->setMinWidth(0.0f);
        titleLabel_->setMarginRight(16.0f);
        addView(titleLabel_);

        stateLabel_ = new brls::Label();
        stateLabel_->setFontSize(theme::kFontSmall);
        stateLabel_->setSingleLine(true);
        stateLabel_->setShrink(0.0f);
        addView(stateLabel_);
    }

    void setItem(const std::string& label, bool selected) {
        setTextIfChanged(titleLabel_, label);
        setSelected(selected);
    }

    void setSelected(bool selected) {
        const std::string text = selected ? "ON" : "OFF";
        setTextIfChanged(stateLabel_, text);
        stateLabel_->setTextColor(selected ? theme::accent()
                                           : theme::textTertiary());
    }

private:
    brls::Label* titleLabel_ = nullptr;
    brls::Label* stateLabel_ = nullptr;
};

// File picker activity for choosing Base / Update / DLCs and Install vs Download.
class UltraNxFilePickerActivity : public brls::Activity {
public:
    UltraNxFilePickerActivity(std::string titleId, std::string displayName,
                              UltraNxGameFiles game, DownloadManager* manager,
                              std::function<void()> onQueued)
        : titleId_(std::move(titleId)),
          displayName_(std::move(displayName)),
          game_(std::move(game)),
          manager_(manager),
          onQueued_(std::move(onQueued)),
          files_(buildUltraNxFiles(game_, displayName_)) {}

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setPadding(20, 40, 20, 40);
        root->setGrow(1.0f);

        auto* heading = new brls::Label();
        heading->setText(displayName_.empty() ? titleId_ : displayName_);
        heading->setFontSize(theme::kFontHeading);
        heading->setTextColor(theme::textPrimary());
        heading->setSingleLine(true);
        heading->setMarginBottom(6);
        root->addView(heading);

        summaryLabel_ = new brls::Label();
        summaryLabel_->setFontSize(theme::kFontSmall);
        summaryLabel_->setTextColor(theme::textSecondary());
        summaryLabel_->setMarginBottom(16);
        root->addView(summaryLabel_);

        selected_.resize(files_.size());
        labels_.reserve(files_.size());
        for (size_t i = 0; i < files_.size(); ++i) {
            const auto& f = files_[i];
            const bool isMod = isMspModName(f.path) ||
                               f.id.compare(0, 4, "mod-") == 0;
            selected_[i] = !isMod;
            if (f.id == "base") {
                labels_.push_back(
                    tr("pipensx/ultranx/file_base", formatBytes(f.bytes)));
            } else if (f.id == "update") {
                std::string ver = game_.updateVersion.empty()
                                      ? ""
                                      : (" " + game_.updateVersion);
                labels_.push_back(tr("pipensx/ultranx/file_update", ver,
                                     formatBytes(f.bytes)));
            } else if (isMod) {
                labels_.push_back(tr("pipensx/ultranx/file_mod", f.path,
                                     formatBytes(f.bytes)));
            } else {
                labels_.push_back(f.path + " (" + formatBytes(f.bytes) + ")");
            }
        }

        recycler_ = new SmoothRecyclerFrame();
        recycler_->setGrow(1.0f);
        recycler_->estimatedRowHeight = 60.0f;
        recycler_->setPadding(0, 24, 8, 0);
        recycler_->registerCell("file", []() { return new UltraNxFileCell(); });
        dataSource_ = new FileListDataSource(this);
        recycler_->setDataSource(dataSource_, /*deleteDataSource=*/true);
        recycler_->setDefaultCellFocus(brls::IndexPath(0, 0));

        recyclerHost_ = recyclerHost(recycler_);
        recyclerHost_->setShrink(1.0f);
        if (files_.empty())
            recyclerHost_->setVisibility(brls::Visibility::GONE);
        root->addView(recyclerHost_);

        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setMarginTop(16);
        actions->setHeight(56);
        actions->setShrink(0);

        installBtn_ = new brls::Button();
        installBtn_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        installBtn_->setFontSize(theme::kFontBody);
        installBtn_->setGrow(1.0f);
        installBtn_->setHeight(56);
        installBtn_->setText(tr("pipensx/ultranx/action_install_selected"));
        installBtn_->registerClickAction([this](brls::View*) {
            submit(TransferMode::StreamInstall);
            return true;
        });
        actions->addView(installBtn_);

        downloadBtn_ = new brls::Button();
        downloadBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        downloadBtn_->setFontSize(theme::kFontBody);
        downloadBtn_->setGrow(1.0f);
        downloadBtn_->setHeight(56);
        downloadBtn_->setMarginLeft(14);
        downloadBtn_->setText(tr("pipensx/ultranx/action_download_selected"));
        downloadBtn_->registerClickAction([this](brls::View*) {
            submit(TransferMode::DownloadOnly);
            return true;
        });
        actions->addView(downloadBtn_);

        if (!files_.empty()) {
            installBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                  recycler_);
            downloadBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                   recycler_);
        }

        root->addView(actions);
        updateSummary();

        auto* frame = new brls::AppletFrame(root);
        frame->setHeaderVisibility(brls::Visibility::VISIBLE);
        frame->setFooterVisibility(brls::Visibility::VISIBLE);
        frame->setTitle(tr("pipensx/ultranx/picker_title"));
        return frame;
    }

private:
    class FileListDataSource : public brls::RecyclerDataSource {
    public:
        explicit FileListDataSource(UltraNxFilePickerActivity* owner)
            : owner_(owner) {}

        int numberOfSections(brls::RecyclerFrame*) override { return 1; }

        int numberOfRows(brls::RecyclerFrame*, int) override {
            return static_cast<int>(owner_->files_.size());
        }

        brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                       brls::IndexPath index) override {
            auto* cell = static_cast<UltraNxFileCell*>(
                recycler->dequeueReusableCell("file"));
            const size_t i = static_cast<size_t>(index.row);
            if (i < owner_->labels_.size() && i < owner_->selected_.size())
                cell->setItem(owner_->labels_[i], owner_->selected_[i]);
            return cell;
        }

        float heightForRow(brls::RecyclerFrame*, brls::IndexPath) override {
            return 60.0f;
        }

        void didSelectRowAt(brls::RecyclerFrame*,
                            brls::IndexPath index) override {
            owner_->toggleRow(index.row);
        }

    private:
        UltraNxFilePickerActivity* owner_ = nullptr;
    };

    void toggleRow(int row) {
        if (row < 0 || static_cast<size_t>(row) >= selected_.size())
            return;
        const size_t idx = static_cast<size_t>(row);
        selected_[idx] = !selected_[idx];
        for (auto* cell : visibleCells<UltraNxFileCell>(recycler_)) {
            if (cell->getIndexPath().row == row)
                cell->setSelected(selected_[idx]);
        }
        updateSummary();
    }

    void updateSummary() {
        size_t count = 0;
        uint64_t bytes = 0;
        for (size_t i = 0; i < files_.size() && i < selected_.size(); ++i) {
            if (selected_[i]) {
                ++count;
                bytes += files_[i].bytes;
            }
        }
        if (summaryLabel_) {
            summaryLabel_->setText(tr("pipensx/ultranx/picker_summary",
                                      count, files_.size(), formatBytes(bytes)));
        }
        const auto state =
            count > 0 ? brls::ButtonState::ENABLED : brls::ButtonState::DISABLED;
        if (installBtn_) installBtn_->setState(state);
        if (downloadBtn_) downloadBtn_->setState(state);
    }

    void submit(TransferMode mode) {
        std::vector<uint8_t> actions(
            files_.size(), static_cast<uint8_t>(FileAction::Skip));
        const uint8_t chosen = static_cast<uint8_t>(
            mode == TransferMode::StreamInstall ? FileAction::Install
                                                : FileAction::Download);
        for (size_t i = 0; i < files_.size() && i < selected_.size(); ++i) {
            if (selected_[i])
                actions[i] = chosen;
        }
        std::string err;
        if (!enqueueUltraNxDownload(manager_, titleId_, displayName_, game_,
                                    actions, mode, err)) {
            brls::Application::notify(err);
            return;
        }
        brls::Application::notify(tr("pipensx/ultranx/queued", displayName_));
        auto cb = onQueued_;
        brls::Application::popActivity(brls::TransitionAnimation::FADE,
                                       [cb] {
                                           if (cb)
                                               cb();
                                       });
    }

    std::string titleId_;
    std::string displayName_;
    UltraNxGameFiles game_;
    DownloadManager* manager_ = nullptr;
    std::function<void()> onQueued_;
    std::vector<DebridFile> files_;
    std::vector<std::string> labels_;
    std::vector<bool> selected_;
    SmoothRecyclerFrame* recycler_ = nullptr;
    brls::Box* recyclerHost_ = nullptr;
    FileListDataSource* dataSource_ = nullptr;
    brls::Label* summaryLabel_ = nullptr;
    brls::Button* installBtn_ = nullptr;
    brls::Button* downloadBtn_ = nullptr;
};

// Immediately enqueues a notUltraNX stream-install for base + update without
// prompting with a secondary file-selection sheet (matching one-tap torrent
// install behavior; users can still use the dedicated "Select files" button).
inline void enqueueUltraNxDefaultInstall(
    const std::string& titleId, const std::string& displayName,
    const UltraNxGameFiles& game, DownloadManager* manager,
    AppSettings* settings, std::function<void()> onQueued) {
    if (!settings || !settings->get().ultraNxEnabled) {
        brls::Application::notify(tr("pipensx/ultranx/sign_in_required"));
        return;
    }
    const AppSettingsData vals = settings->get();
    if (!vals.hasUltraNxAuth()) {
        brls::Application::notify(tr("pipensx/ultranx/sign_in_required"));
        return;
    }

    const std::vector<DebridFile> files = buildUltraNxFiles(game, displayName);
    if (files.empty()) {
        brls::Application::notify(tr("pipensx/ultranx/no_files"));
        return;
    }

    const std::vector<uint8_t> actions = buildUltraNxDefaultActions(
        files, static_cast<uint8_t>(FileAction::Install),
        static_cast<uint8_t>(FileAction::Skip));
    std::string err;
    if (!enqueueUltraNxDownload(manager, titleId, displayName, game, actions,
                                TransferMode::StreamInstall, err)) {
        brls::Application::notify(err);
        return;
    }
    brls::Application::notify(tr("pipensx/ultranx/queued", displayName));
    if (onQueued)
        onQueued();
}

// Opens a concise action menu for downloading/installing a title from notUltraNX.
inline void openUltraNxInstallSheet(
    const std::string& titleId, const std::string& displayName,
    const UltraNxGameFiles& game, DownloadManager* manager,
    AppSettings* settings, std::function<void()> onQueued) {
    if (!settings || !settings->get().ultraNxEnabled) {
        brls::Application::notify(tr("pipensx/ultranx/sign_in_required"));
        return;
    }
    const AppSettingsData vals = settings->get();
    if (!vals.hasUltraNxAuth()) {
        brls::Application::notify(tr("pipensx/ultranx/sign_in_required"));
        return;
    }

    const std::vector<DebridFile> files = buildUltraNxFiles(game, displayName);
    if (files.empty()) {
        brls::Application::notify(tr("pipensx/ultranx/no_files"));
        return;
    }

    std::vector<std::string> options;
    std::vector<std::function<void()>> handlers;

    auto enqueuePreset = [manager, titleId, displayName, game, files, onQueued](
                             bool includeBase, bool includeUpdate,
                             bool includeDlc, TransferMode mode) {
        std::vector<uint8_t> actions(
            files.size(), static_cast<uint8_t>(FileAction::Skip));
        const uint8_t act = static_cast<uint8_t>(
            mode == TransferMode::StreamInstall ? FileAction::Install
                                                : FileAction::Download);
        for (size_t i = 0; i < files.size(); ++i) {
            const bool isMod = isMspModName(files[i].path) ||
                               files[i].id.compare(0, 4, "mod-") == 0;
            if (files[i].id == "base" && includeBase)
                actions[i] = act;
            else if (files[i].id == "update" && includeUpdate)
                actions[i] = act;
            else if (files[i].id != "base" && files[i].id != "update" &&
                     !isMod && includeDlc)
                actions[i] = act;
        }
        std::string err;
        if (!enqueueUltraNxDownload(manager, titleId, displayName, game,
                                    actions, mode, err)) {
            brls::Application::notify(err);
            return;
        }
        brls::Application::notify(tr("pipensx/ultranx/queued", displayName));
        if (onQueued)
            onQueued();
    };

    if (game.hasBase && game.hasUpdate) {
        const uint64_t sz = game.baseSize + game.updateSize;
        options.push_back(
            tr("pipensx/ultranx/preset_base_update", formatBytes(sz)));
        handlers.push_back([enqueuePreset] {
            enqueuePreset(true, true, false, TransferMode::StreamInstall);
        });
    } else if (game.hasBase) {
        options.push_back(
            tr("pipensx/ultranx/preset_base", formatBytes(game.baseSize)));
        handlers.push_back([enqueuePreset] {
            enqueuePreset(true, false, false, TransferMode::StreamInstall);
        });
    } else if (game.hasUpdate) {
        options.push_back(
            tr("pipensx/ultranx/preset_update", formatBytes(game.updateSize)));
        handlers.push_back([enqueuePreset] {
            enqueuePreset(false, true, false, TransferMode::StreamInstall);
        });
    }

    if (!game.dlcs.empty()) {
        uint64_t total = game.baseSize + game.updateSize;
        for (const auto& d : game.dlcs) total += d.size;
        options.push_back(tr("pipensx/ultranx/preset_all",
                             game.dlcs.size(), formatBytes(total)));
        handlers.push_back([enqueuePreset] {
            enqueuePreset(true, true, true, TransferMode::StreamInstall);
        });
    }

    if (!game.mods.empty()) {
        options.push_back(tr("pipensx/ultranx/preset_select_files_mods",
                             game.mods.size()));
    } else {
        options.push_back(tr("pipensx/ultranx/preset_select_files"));
    }
    handlers.push_back([titleId, displayName, game, manager, onQueued] {
        brls::Application::pushActivity(new UltraNxFilePickerActivity(
            titleId, displayName, game, manager, onQueued));
    });

    auto* dropdown = new brls::Dropdown(
        tr("pipensx/ultranx/sheet_title"), options,
        [](int) {}, 0,
        [handlers](int selected) {
            if (selected >= 0 &&
                static_cast<size_t>(selected) < handlers.size()) {
                handlers[static_cast<size_t>(selected)]();
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

// Account pairing / status activity pushed from Settings -> Source.
class UltraNxAccountActivity : public brls::Activity {
public:
    UltraNxAccountActivity(AppSettings* settings, DownloadManager* manager,
                           UltraNxIndexService* index,
                           std::function<void()> onChanged,
                           bool closeOnSignIn = false)
        : settings_(settings),
          manager_(manager),
          index_(index),
          onChanged_(std::move(onChanged)),
          closeOnSignIn_(closeOnSignIn),
          alive_(std::make_shared<std::atomic<bool>>(true)) {}

    ~UltraNxAccountActivity() override { alive_->store(false); }

    brls::View* createContentView() override {
        auto* outer = new brls::Box(brls::Axis::ROW);
        outer->setPadding(24, 48, 24, 48);
        outer->setGrow(1.0f);
        outer->setAlignItems(brls::AlignItems::FLEX_START);

        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setGrow(1.0f);
        root->setShrink(1.0f);
        root->setMinWidth(0);
        root->setMarginRight(28);

        auto* guideCard = new brls::Box(brls::Axis::COLUMN);
        guideCard->setFocusable(false);
        guideCard->setBackgroundColor(theme::panel());
        guideCard->setBorderColor(theme::track());
        guideCard->setBorderThickness(1.0f);
        guideCard->setCornerRadius(theme::kRadiusLarge);
        guideCard->setPadding(16, 20, 16, 20);
        guideCard->setMarginBottom(16);

        auto* guideTitle = new brls::Label();
        guideTitle->setText(tr("pipensx/ultranx/guide_title"));
        guideTitle->setFontSize(theme::kFontBody);
        guideTitle->setTextColor(theme::accent());
        guideTitle->setMarginBottom(8);
        guideCard->addView(guideTitle);

        const char* stepKeys[3] = {
            "pipensx/ultranx/guide_step1",
            "pipensx/ultranx/guide_step2",
            "pipensx/ultranx/guide_step3",
        };
        for (int i = 0; i < 3; ++i) {
            auto* step = new brls::Label();
            step->setText(tr(stepKeys[i]));
            step->setFontSize(theme::kFontSmall);
            step->setTextColor(theme::textSecondary());
            step->setSingleLine(false);
            if (i > 0)
                step->setMarginTop(6);
            guideCard->addView(step);
        }
        root->addView(guideCard);

        codeCell_ = new brls::DetailCell();
        codeCell_->setText(tr("pipensx/ultranx/code_label"));
        codeCell_->registerClickAction([this](brls::View*) {
            brls::Application::getImeManager()->openForText(
                [this, alive = alive_](std::string text) {
                    brls::sync([this, alive, text = std::move(text)]() mutable {
                        if (!alive->load()) return;
                        while (!text.empty() &&
                               std::isspace(static_cast<unsigned char>(text.front())))
                            text.erase(text.begin());
                        while (!text.empty() &&
                               std::isspace(static_cast<unsigned char>(text.back())))
                            text.pop_back();
                        for (char& c : text)
                            c = static_cast<char>(
                                std::toupper(static_cast<unsigned char>(c)));
                        pairingCode_ = std::move(text);
                        refreshCells();
                    });
                },
                tr("pipensx/ultranx/code_label"), "", 32, pairingCode_,
                brls::KEYBOARD_DISABLE_NONE);
            return true;
        });
        root->addView(codeCell_);

        statusLabel_ = new brls::Label();
        statusLabel_->setFontSize(theme::kFontSmall);
        statusLabel_->setTextColor(theme::textSecondary());
        statusLabel_->setSingleLine(false);
        statusLabel_->setMarginTop(12);
        statusLabel_->setVisibility(brls::Visibility::GONE);
        root->addView(statusLabel_);

        hintLabel_ = new brls::Label();
        hintLabel_->setFontSize(theme::kFontCaption);
        hintLabel_->setTextColor(theme::textTertiary());
        hintLabel_->setSingleLine(false);
        hintLabel_->setMarginTop(6);
        hintLabel_->setText(tr("pipensx/ultranx/unlink_slot_hint"));
        hintLabel_->setVisibility(brls::Visibility::GONE);
        root->addView(hintLabel_);

        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setMarginTop(16);
        actions->setHeight(52);
        actions->setShrink(0);

        linkBtn_ = new brls::Button();
        linkBtn_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        linkBtn_->setFontSize(theme::kFontBody);
        linkBtn_->setGrow(1.0f);
        linkBtn_->setHeight(52);
        linkBtn_->setText(tr("pipensx/ultranx/sign_in_button"));
        linkBtn_->registerClickAction([this](brls::View*) {
            link();
            return true;
        });
        actions->addView(linkBtn_);

        unlinkBtn_ = new brls::Button();
        unlinkBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        unlinkBtn_->setFontSize(theme::kFontBody);
        unlinkBtn_->setGrow(1.0f);
        unlinkBtn_->setHeight(52);
        unlinkBtn_->setMarginLeft(14);
        unlinkBtn_->setText(tr("pipensx/ultranx/sign_out_button"));
        unlinkBtn_->registerClickAction([this](brls::View*) {
            unlink();
            return true;
        });
        actions->addView(unlinkBtn_);

        root->addView(actions);
        outer->addView(root);

        auto* qrCard = new brls::Box(brls::Axis::COLUMN);
        qrCard->setFocusable(false);
        qrCard->setWidth(332);
        qrCard->setShrink(0);
        qrCard->setBackgroundColor(theme::panel());
        qrCard->setBorderColor(theme::track());
        qrCard->setBorderThickness(1.0f);
        qrCard->setCornerRadius(theme::kRadiusLarge);
        qrCard->setPadding(20, 20, 20, 20);
        qrCard->setAlignItems(brls::AlignItems::CENTER);
        qrCard->setJustifyContent(brls::JustifyContent::CENTER);

        auto* qrCaption = new brls::Label();
        qrCaption->setText(tr("pipensx/ultranx/qr_caption"));
        qrCaption->setFontSize(theme::kFontSmall);
        qrCaption->setTextColor(theme::textPrimary());
        qrCaption->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        qrCaption->setMarginBottom(12);
        qrCard->addView(qrCaption);

        constexpr const char* kPortalUrl = "https://not.ultranx.ru/";
        auto* qr = new QrCodeView(kPortalUrl, true);
        qr->setWidth(248);
        qr->setHeight(248);
        qr->setShrink(0);
        qrCard->addView(qr);

        auto* urlLabel = new brls::Label();
        urlLabel->setText(kPortalUrl);
        urlLabel->setFontSize(theme::kFontBody);
        urlLabel->setTextColor(theme::accent());
        urlLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        urlLabel->setMarginTop(12);
        qrCard->addView(urlLabel);

        auto* qrNote = new brls::Label();
        qrNote->setText(tr("pipensx/ultranx/qr_note"));
        qrNote->setFontSize(theme::kFontCaption);
        qrNote->setTextColor(theme::textTertiary());
        qrNote->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        qrNote->setSingleLine(false);
        qrNote->setMarginTop(4);
        qrCard->addView(qrNote);

        outer->addView(qrCard);
        refreshCells();

        auto* frame = new brls::AppletFrame(outer);
        frame->setHeaderVisibility(brls::Visibility::VISIBLE);
        frame->setFooterVisibility(brls::Visibility::VISIBLE);
        frame->setTitle(tr("pipensx/ultranx/account_title"));
        return frame;
    }

private:
    void setStatus(const std::string& text, NVGcolor color) {
        if (!statusLabel_)
            return;
        statusLabel_->setText(text);
        statusLabel_->setTextColor(color);
        statusLabel_->setVisibility(text.empty() ? brls::Visibility::GONE
                                                 : brls::Visibility::VISIBLE);
    }

    void refreshCells() {
        if (codeCell_) {
            codeCell_->setDetailText(pairingCode_.empty()
                                         ? tr("pipensx/ultranx/not_set")
                                         : pairingCode_);
        }
        const bool linked = settings_ && settings_->get().hasUltraNxAuth();
        if (linkBtn_) {
            linkBtn_->setText(
                tr(linked ? "pipensx/ultranx/resign_in_button"
                          : "pipensx/ultranx/sign_in_button"));
        }
        if (unlinkBtn_) {
            if (!linked && brls::Application::getCurrentFocus() == unlinkBtn_ &&
                linkBtn_) {
                brls::Application::giveFocus(linkBtn_);
            }
            unlinkBtn_->setVisibility(linked ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
        }
        if (hintLabel_) {
            hintLabel_->setVisibility(linked ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
        }
        if (!busy_) {
            if (linked) {
                const std::string sn = settings_->get().ultraNxDeviceSn;
                setStatus(sn.empty()
                              ? tr("pipensx/ultranx/linked_generic")
                              : tr("pipensx/ultranx/linked_as", sn),
                          theme::success());
            } else {
                setStatus("", theme::textSecondary());
            }
        }
    }

    void link() {
        if (busy_)
            return;
        while (!pairingCode_.empty() &&
               std::isspace(static_cast<unsigned char>(pairingCode_.front())))
            pairingCode_.erase(pairingCode_.begin());
        while (!pairingCode_.empty() &&
               std::isspace(static_cast<unsigned char>(pairingCode_.back())))
            pairingCode_.pop_back();
        if (pairingCode_.empty()) {
            setStatus(tr("pipensx/ultranx/credentials_required"),
                      theme::accent());
            return;
        }
        busy_ = true;
        if (linkBtn_) linkBtn_->setState(brls::ButtonState::DISABLED);
        setStatus(tr("pipensx/ultranx/signing_in"), theme::accent());

        const std::string code = pairingCode_;
        auto alive = alive_;
        brls::async([this, alive, code] {
            UltraNxClient client;
            UltraNxPairResult result;
            std::string err;
            const bool ok = client.pair(code, result, err);
            brls::sync([this, alive, ok, result = std::move(result),
                        err = std::move(err)]() mutable {
                if (!alive->load())
                    return;
                busy_ = false;
                if (linkBtn_)
                    linkBtn_->setState(brls::ButtonState::ENABLED);
                if (!ok) {
                    setStatus(err.empty()
                                  ? tr("pipensx/ultranx/sign_in_failed")
                                  : err,
                              theme::accent());
                    return;
                }
                pairingCode_.clear();
                if (settings_) {
                    AppSettingsData v = settings_->get();
                    v.ultraNxEnabled = true;
                    v.ultraNxDeviceToken = result.deviceToken;
                    v.ultraNxDeviceSn = result.sn;
                    v.ultraNxLegacyMigrationNotice = false;
                    std::string saveErr;
                    settings_->update(v, saveErr);
                }
                if (manager_) {
                    manager_->setUltraNxCredentials(result.deviceToken,
                                                    result.sn);
                }
                auto onChanged = onChanged_;
                const bool shouldClose = closeOnSignIn_;
                if (index_) {
                    // Decouple from `this->alive_` so popping this activity
                    // after pairing never drops the background index refresh.
                    refreshUltraNxIndexAsync(
                        settings_, index_, {},
                        [onChanged](bool idxOk, const std::string& idxErr) {
                            if (idxOk) {
                                brls::Application::notify(
                                    tr("pipensx/ultranx/index_updated"));
                            } else if (!idxErr.empty()) {
                                brls::Application::notify(idxErr);
                            }
                            if (onChanged)
                                onChanged();
                        });
                }
                const std::string toastText =
                    result.sn.empty()
                        ? tr("pipensx/ultranx/linked_generic")
                        : tr("pipensx/ultranx/linked_as", result.sn);
                if (shouldClose) {
                    brls::Application::notify(toastText);
                    brls::Application::popActivity(
                        brls::TransitionAnimation::FADE,
                        [onChanged = std::move(onChanged)] {
                            if (onChanged)
                                onChanged();
                        });
                    return;
                }
                setStatus(toastText, theme::success());
                refreshCells();
                if (onChanged)
                    onChanged();
            });
        });
    }

    void unlink() {
        if (busy_)
            return;
        pairingCode_.clear();
        if (settings_) {
            AppSettingsData v = settings_->get();
            v.ultraNxEnabled = false;
            v.ultraNxDeviceToken.clear();
            v.ultraNxDeviceSn.clear();
            v.ultraNxLegacyMigrationNotice = false;
            std::string saveErr;
            settings_->update(v, saveErr);
        }
        if (manager_)
            manager_->setUltraNxCredentials("", "");
        if (index_)
            index_->clear();
        if (linkBtn_)
            brls::Application::giveFocus(linkBtn_);
        refreshCells();
        brls::Application::notify(tr("pipensx/ultranx/signed_out"));
        if (onChanged_)
            onChanged_();
    }

    AppSettings* settings_ = nullptr;
    DownloadManager* manager_ = nullptr;
    UltraNxIndexService* index_ = nullptr;
    std::function<void()> onChanged_;
    bool closeOnSignIn_ = false;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::string pairingCode_;
    bool busy_ = false;
    brls::DetailCell* codeCell_ = nullptr;
    brls::Label* statusLabel_ = nullptr;
    brls::Label* hintLabel_ = nullptr;
    brls::Button* linkBtn_ = nullptr;
    brls::Button* unlinkBtn_ = nullptr;
};

} // namespace pipensx::ui
