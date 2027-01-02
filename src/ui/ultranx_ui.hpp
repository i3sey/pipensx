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
#include "app/catalog_presentation.hpp"
#include "app/download_manager.hpp"
#include "app/nx_file_types.hpp"
#include "app/ultranx_client.hpp"
#include "app/ultranx_provider.hpp"
#include "ui/common/action_icon.hpp"
#include "ui/common/detail_title.hpp"
#include "ui/common/qr_view.hpp"
#include "ui/common/smooth_recycler.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

inline std::string ultraNxTaskId(const std::string& titleId) {
    return ultraNxSyntheticInfoHash(titleId);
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
    bool anySelected = false;
    for (size_t i = 0; i < files.size(); ++i) {
        const uint8_t act = fileSelection[i];
        if (act == static_cast<uint8_t>(FileAction::Skip))
            continue;
        anySelected = true;
        totalBytes += files[i].bytes;
        if (mode == TransferMode::StreamInstall &&
            act == static_cast<uint8_t>(FileAction::Install) &&
            (isPackageName(files[i].path) || isMspModName(files[i].path))) {
            ++pkgCount;
        }
    }
    if (!anySelected) {
        error = "No files selected for notUltraNX download.";
        return false;
    }

    const TransferMode effectiveMode =
        (mode == TransferMode::StreamInstall && pkgCount == 0)
            ? TransferMode::DownloadOnly
            : mode;

    DebridImport imp;
    imp.infoHash = ultraNxTaskId(titleId);
    imp.name = displayName.empty() ? game.titleId : displayName;
    imp.totalBytes = totalBytes;
    imp.provider = DebridProviderKind::UltraNx;
    imp.debridId = UltraNxClient::normalizeTitleId(titleId);
    imp.mode = effectiveMode;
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

namespace ultranx_picker {
inline constexpr float kFileHeight = 60.0f;
inline constexpr float kSectionHeight = 48.0f;

inline std::string stripTrailingExtCaseInsensitive(const std::string& name,
                                                   const char* ext) {
    const size_t extLen = std::char_traits<char>::length(ext);
    if (name.size() <= extLen)
        return name;
    const size_t start = name.size() - extLen;
    for (size_t i = 0; i < extLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(name[start + i])) !=
            std::tolower(static_cast<unsigned char>(ext[i])))
            return name;
    }
    return name.substr(0, start);
}
} // namespace ultranx_picker

enum class UltraNxPickerMode {
    AllFiles,
    ModsOnly,
};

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
        setHeight(ultranx_picker::kFileHeight);
        setPadding(8, 20, 8, 20);
        setCornerRadius(theme::kRadiusSmall);
        setHighlightCornerRadius(theme::kRadiusSmall);
        setLineBottom(1.0f);
        setLineColor(nvgTransRGBA(theme::meterBorder(), 48));

        icon_ = new ActionIcon(ActionIconKind::Unchecked, 22.0f);
        icon_->setShrink(0.0f);
        icon_->setMarginRight(12.0f);
        addView(icon_);

        titleLabel_ = new brls::Label();
        titleLabel_->setFontSize(theme::kFontBody);
        titleLabel_->setTextColor(theme::textPrimary());
        titleLabel_->setSingleLine(true);
        titleLabel_->setGrow(1.0f);
        titleLabel_->setShrink(1.0f);
        titleLabel_->setMinWidth(0.0f);
        titleLabel_->setMarginRight(16.0f);
        addView(titleLabel_);

        sizeLabel_ = new brls::Label();
        sizeLabel_->setFontSize(theme::kFontSmall);
        sizeLabel_->setTextColor(theme::textSecondary());
        sizeLabel_->setSingleLine(true);
        sizeLabel_->setShrink(0.0f);
        sizeLabel_->setMarginRight(16.0f);
        addView(sizeLabel_);

        stateLabel_ = new brls::Label();
        stateLabel_->setFontSize(theme::kFontSmall);
        stateLabel_->setSingleLine(true);
        stateLabel_->setShrink(0.0f);
        addView(stateLabel_);
    }

    void setItem(const std::string& label, const std::string& sizeText,
                 bool selected) {
        setTextIfChanged(titleLabel_, label);
        setTextIfChanged(sizeLabel_, sizeText);
        setSelected(selected);
    }

    void setSelected(bool selected) {
        if (icon_) {
            icon_->setKind(selected ? ActionIconKind::Checked
                                    : ActionIconKind::Unchecked);
        }
        const std::string text =
            tr(selected ? "pipensx/settings/on" : "pipensx/settings/off");
        setTextIfChanged(stateLabel_, text);
        stateLabel_->setTextColor(selected ? theme::accent()
                                           : theme::textTertiary());
    }

    void setOnDownFocus(std::function<brls::View*(int row)> cb) {
        onDownFocus_ = std::move(cb);
    }

    brls::View* getNextFocus(brls::FocusDirection direction,
                             brls::View* currentView) override {
        if (direction == brls::FocusDirection::DOWN && onDownFocus_) {
            if (brls::View* target = onDownFocus_(getIndexPath().row))
                return target;
        }
        return brls::RecyclerCell::getNextFocus(direction, currentView);
    }

private:
    ActionIcon* icon_ = nullptr;
    brls::Label* titleLabel_ = nullptr;
    brls::Label* sizeLabel_ = nullptr;
    brls::Label* stateLabel_ = nullptr;
    std::function<brls::View*(int row)> onDownFocus_;
};

// Non-focusable section header cell for UltraNxFilePickerActivity.
class UltraNxSectionHeaderCell : public brls::RecyclerCell {
public:
    UltraNxSectionHeaderCell() {
        setFocusable(false);
        setAxis(brls::Axis::ROW);
        setAlignItems(brls::AlignItems::CENTER);
        setHeight(ultranx_picker::kSectionHeight);
        setPadding(10, 20, 10, 20);

        label_ = new brls::Label();
        label_->setFontSize(theme::kFontSmall);
        label_->setTextColor(theme::accent());
        label_->setSingleLine(true);
        addView(label_);
    }

    void setHeader(const std::string& text) {
        setTextIfChanged(label_, text);
    }

private:
    brls::Label* label_ = nullptr;
};

// File picker activity for choosing Base / Update / DLCs / Mods and Install vs Download.
class UltraNxFilePickerActivity : public brls::Activity {
public:
    UltraNxFilePickerActivity(
        std::string titleId, std::string displayName, UltraNxGameFiles game,
        DownloadManager* manager, std::function<void()> onQueued,
        bool gameInstalled = false,
        UltraNxPickerMode mode = UltraNxPickerMode::AllFiles,
        bool nativeBgAvailable = false,
        std::function<void()> onStartNativeBg = {})
        : titleId_(std::move(titleId)),
          displayName_(std::move(displayName)),
          game_(std::move(game)),
          manager_(manager),
          onQueued_(std::move(onQueued)),
          gameInstalled_(gameInstalled),
          mode_(mode),
          nativeBgAvailable_(nativeBgAvailable),
          onStartNativeBg_(std::move(onStartNativeBg)),
          files_(buildUltraNxFiles(game_, displayName_)) {}

    brls::View* createContentView() override {
        auto* outer = new brls::Box(brls::Axis::ROW);
        outer->setGrow(1.0f);
        outer->setPadding(20, 0, 20, 0);

        auto* left = new brls::Box();
        left->setWidth(64);
        left->setShrink(0);
        outer->addView(left);

        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidth(0);
        root->setGrow(1.0f);
        root->setShrink(1.0f);
        outer->addView(root);

        auto* right = new brls::Box();
        right->setWidth(64);
        right->setShrink(0);
        outer->addView(right);

        std::string headingText = !game_.name.empty()
                                      ? game_.name
                                      : detailPageTitle(displayName_);
        if (headingText.empty())
            headingText = titleId_;

        auto* heading = new brls::Label();
        heading->setText(headingText);
        heading->setFontSize(theme::kFontHeading);
        heading->setTextColor(theme::textPrimary());
        heading->setSingleLine(true);
        heading->setMarginBottom(6);
        root->addView(heading);

        summaryLabel_ = new brls::Label();
        summaryLabel_->setFontSize(theme::kFontSmall);
        summaryLabel_->setTextColor(theme::textSecondary());
        summaryLabel_->setMarginBottom(12);
        root->addView(summaryLabel_);

        hintLabel_ = new brls::Label();
        hintLabel_->setFontSize(theme::kFontCaption);
        hintLabel_->setTextColor(theme::warning());
        hintLabel_->setSingleLine(false);
        hintLabel_->setMarginBottom(10);
        hintLabel_->setVisibility(brls::Visibility::GONE);
        root->addView(hintLabel_);

        if (mode_ == UltraNxPickerMode::ModsOnly)
            selected_.assign(files_.size(), false);
        else
            selected_ = buildUltraNxPickerInitialSelection(files_, gameInstalled_);

        roles_.reserve(files_.size());
        labels_.reserve(files_.size());
        sizes_.reserve(files_.size());
        for (size_t i = 0; i < files_.size(); ++i) {
            const auto& f = files_[i];
            const UltraNxFileRole role = classifyUltraNxFile(f);
            roles_.push_back(role);
            sizes_.push_back(formatBytes(f.bytes));
            switch (role) {
                case UltraNxFileRole::Base:
                    labels_.push_back(tr("pipensx/ultranx/file_base"));
                    break;
                case UltraNxFileRole::Update: {
                    std::string ver = game_.updateVersion.empty()
                                          ? ""
                                          : (" " + game_.updateVersion);
                    labels_.push_back(tr("pipensx/ultranx/file_update", ver));
                    break;
                }
                case UltraNxFileRole::ModMsp: {
                    const std::string cleanName =
                        ultranx_picker::stripTrailingExtCaseInsensitive(
                            f.path, ".msp");
                    labels_.push_back(
                        tr("pipensx/ultranx/file_mod_msp", cleanName));
                    break;
                }
                case UltraNxFileRole::ModPatchPackage:
                    labels_.push_back(
                        tr("pipensx/ultranx/file_mod_patch", f.path));
                    break;
                case UltraNxFileRole::ModPlainDownload:
                    labels_.push_back(
                        tr("pipensx/ultranx/file_mod_download", f.path));
                    break;
                case UltraNxFileRole::Dlc:
                    labels_.push_back(f.path);
                    break;
            }
        }

        // Flatten into section headers + file rows while keeping RecyclerFrame pooled.
        std::vector<size_t> gameIdx, dlcIdx, modIdx;
        for (size_t i = 0; i < roles_.size(); ++i) {
            if (roles_[i] == UltraNxFileRole::Base ||
                roles_[i] == UltraNxFileRole::Update)
                gameIdx.push_back(i);
            else if (roles_[i] == UltraNxFileRole::Dlc)
                dlcIdx.push_back(i);
            else
                modIdx.push_back(i);
        }

        int defaultRow = 0;
        if (mode_ == UltraNxPickerMode::ModsOnly) {
            totalVisibleCount_ = modIdx.size();
            for (size_t idx : modIdx)
                rows_.push_back({false, idx, {}});
            defaultRow = 0;
        } else {
            totalVisibleCount_ = files_.size();
            auto appendSection = [&](const std::string& title,
                                     const std::vector<size_t>& indices) {
                if (indices.empty())
                    return -1;
                rows_.push_back({true, 0, title});
                const int firstFileRow = static_cast<int>(rows_.size());
                for (size_t idx : indices)
                    rows_.push_back({false, idx, {}});
                return firstFileRow;
            };

            const int firstGameRow =
                appendSection(tr("pipensx/ultranx/section_game"), gameIdx);
            const int firstDlcRow =
                appendSection(tr("pipensx/ultranx/section_dlc"), dlcIdx);
            const int firstModRow =
                appendSection(tr("pipensx/ultranx/section_mods"), modIdx);

            if (firstGameRow >= 0)
                defaultRow = firstGameRow;
            else if (firstDlcRow >= 0)
                defaultRow = firstDlcRow;
            else if (firstModRow >= 0)
                defaultRow = firstModRow;
        }

        lastFileRow_ = -1;
        for (int r = static_cast<int>(rows_.size()) - 1; r >= 0; --r) {
            if (!rows_[static_cast<size_t>(r)].isHeader) {
                lastFileRow_ = r;
                break;
            }
        }

        recycler_ = new SmoothRecyclerFrame();
        recycler_->setGrow(1.0f);
        recycler_->estimatedRowHeight = ultranx_picker::kFileHeight;
        recycler_->setPadding(8, 32, 8, 8);
        recycler_->registerCell(
            "header", []() { return new UltraNxSectionHeaderCell(); });
        recycler_->registerCell("file", []() { return new UltraNxFileCell(); });
        dataSource_ = new FileListDataSource(this);
        recycler_->setDataSource(dataSource_, /*deleteDataSource=*/true);
        if (!rows_.empty())
            recycler_->setDefaultCellFocus(brls::IndexPath(0, defaultRow));

        recyclerHost_ = recyclerHost(recycler_);
        recyclerHost_->setShrink(1.0f);
        if (rows_.empty())
            recyclerHost_->setVisibility(brls::Visibility::GONE);
        root->addView(recyclerHost_);

        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setMarginTop(16);
        actions->setHeight(56);
        actions->setShrink(0);

        installBtn_ = new brls::Button();
        installBtn_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        installBtn_->setFontSize(theme::kFontBody);
        installBtn_->setWidth(0);
        installBtn_->setGrow(1.0f);
        installBtn_->setShrink(1.0f);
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
        downloadBtn_->setWidth(0);
        downloadBtn_->setGrow(1.0f);
        downloadBtn_->setShrink(1.0f);
        downloadBtn_->setHeight(56);
        downloadBtn_->setMarginLeft(16);
        downloadBtn_->setText(tr("pipensx/ultranx/action_download_selected"));
        downloadBtn_->registerClickAction([this](brls::View*) {
            submit(TransferMode::DownloadOnly);
            return true;
        });
        actions->addView(downloadBtn_);

        if (!rows_.empty()) {
            installBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                  recycler_);
            downloadBtn_->setCustomNavigationRoute(brls::FocusDirection::UP,
                                                   recycler_);
        }

        root->addView(actions);
        updateSummary();

        auto* frame = new brls::AppletFrame(outer);
        frame->setHeaderVisibility(brls::Visibility::VISIBLE);
        frame->setFooterVisibility(brls::Visibility::VISIBLE);
        frame->setTitle(tr(mode_ == UltraNxPickerMode::ModsOnly
                               ? "pipensx/ultranx/picker_mods_title"
                               : "pipensx/ultranx/picker_title"));
        return frame;
    }

private:
    struct PickerRow {
        bool isHeader = false;
        size_t fileIndex = 0;
        std::string headerText;
    };

    class FileListDataSource : public brls::RecyclerDataSource {
    public:
        explicit FileListDataSource(UltraNxFilePickerActivity* owner)
            : owner_(owner) {}

        int numberOfSections(brls::RecyclerFrame*) override { return 1; }

        int numberOfRows(brls::RecyclerFrame*, int) override {
            return static_cast<int>(owner_->rows_.size());
        }

        brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                       brls::IndexPath index) override {
            const size_t r = static_cast<size_t>(index.row);
            if (r >= owner_->rows_.size())
                return recycler->dequeueReusableCell("file");
            const PickerRow& row = owner_->rows_[r];
            if (row.isHeader) {
                auto* hdr = static_cast<UltraNxSectionHeaderCell*>(
                    recycler->dequeueReusableCell("header"));
                hdr->setHeader(row.headerText);
                return hdr;
            }
            auto* cell = static_cast<UltraNxFileCell*>(
                recycler->dequeueReusableCell("file"));
            const size_t i = row.fileIndex;
            if (i < owner_->labels_.size() && i < owner_->sizes_.size() &&
                i < owner_->selected_.size()) {
                cell->setItem(owner_->labels_[i], owner_->sizes_[i],
                              owner_->selected_[i]);
            }
            cell->setOnDownFocus([owner = owner_](int cellRow) -> brls::View* {
                if (owner->lastFileRow_ >= 0 && cellRow == owner->lastFileRow_)
                    return owner->firstEnabledActionButton();
                return nullptr;
            });
            return cell;
        }

        float heightForRow(brls::RecyclerFrame*,
                           brls::IndexPath index) override {
            const size_t r = static_cast<size_t>(index.row);
            if (r < owner_->rows_.size() && owner_->rows_[r].isHeader)
                return ultranx_picker::kSectionHeight;
            return ultranx_picker::kFileHeight;
        }

        void didSelectRowAt(brls::RecyclerFrame*,
                            brls::IndexPath index) override {
            owner_->toggleRow(index.row);
        }

    private:
        UltraNxFilePickerActivity* owner_ = nullptr;
    };

    brls::View* firstEnabledActionButton() {
        if (installBtn_ && installBtn_->isFocusable())
            return installBtn_;
        if (downloadBtn_ && downloadBtn_->isFocusable())
            return downloadBtn_;
        return nullptr;
    }

    void toggleRow(int row) {
        if (row < 0 || static_cast<size_t>(row) >= rows_.size())
            return;
        const PickerRow& info = rows_[static_cast<size_t>(row)];
        if (info.isHeader)
            return;
        toggleUltraNxPickerRow(files_, selected_, info.fileIndex);
        // Repaint all visible file cells because toggling a mod patch
        // can automatically uncheck the main update (and vice versa).
        for (auto* cell : visibleCells<UltraNxFileCell>(recycler_)) {
            const int cr = cell->getIndexPath().row;
            if (cr >= 0 && static_cast<size_t>(cr) < rows_.size()) {
                const PickerRow& rinfo = rows_[static_cast<size_t>(cr)];
                if (!rinfo.isHeader && rinfo.fileIndex < selected_.size())
                    cell->setSelected(selected_[rinfo.fileIndex]);
            }
        }
        updateSummary();
    }

    void updateSummary() {
        size_t count = 0;
        size_t installableCount = 0;
        uint64_t bytes = 0;
        bool anyModOrDlc = false;
        size_t selectedMspCount = 0;
        for (size_t i = 0; i < files_.size() && i < selected_.size(); ++i) {
            if (!selected_[i])
                continue;
            ++count;
            bytes += files_[i].bytes;
            const UltraNxFileRole role = roles_[i];
            if (role != UltraNxFileRole::ModPlainDownload)
                ++installableCount;
            if (role != UltraNxFileRole::Base &&
                role != UltraNxFileRole::Update)
                anyModOrDlc = true;
            if (role == UltraNxFileRole::ModMsp)
                ++selectedMspCount;
        }
        if (summaryLabel_) {
            summaryLabel_->setText(tr("pipensx/ultranx/picker_summary", count,
                                      totalVisibleCount_, formatBytes(bytes)));
        }
        if (hintLabel_) {
            std::string hint;
            if (mode_ == UltraNxPickerMode::ModsOnly) {
                if (!gameInstalled_)
                    hint = tr("pipensx/ultranx/hint_base_game_required_for_mods");
            } else if (nativeBgAvailable_ && anyModOrDlc) {
                hint = tr("pipensx/ultranx/hint_in_app_for_mods_dlc");
            }
            if (selectedMspCount >= 2) {
                if (!hint.empty())
                    hint += "\n";
                hint += tr("pipensx/ultranx/hint_msp_conflict");
            }
            hintLabel_->setText(hint);
            hintLabel_->setVisibility(hint.empty() ? brls::Visibility::GONE
                                                   : brls::Visibility::VISIBLE);
        }

        const bool canDownload = count > 0;
        const bool canInstall = installableCount > 0;

        // Enable targets first so focus can move safely before disabling a focused button.
        if (installBtn_ && canInstall) {
            installBtn_->setState(brls::ButtonState::ENABLED);
            installBtn_->setFocusable(true);
        }
        if (downloadBtn_ && canDownload) {
            downloadBtn_->setState(brls::ButtonState::ENABLED);
            downloadBtn_->setFocusable(true);
        }

        auto disableButton = [&](brls::Button* btn, brls::View* fallback) {
            if (!btn)
                return;
            if (brls::Application::getCurrentFocus() == btn) {
                if (fallback && fallback->isFocusable())
                    brls::Application::giveFocus(fallback);
                else if (recycler_ && !rows_.empty())
                    brls::Application::giveFocus(recycler_);
            }
            btn->setState(brls::ButtonState::DISABLED);
            btn->setFocusable(false);
        };

        if (!canInstall)
            disableButton(installBtn_, canDownload ? downloadBtn_ : nullptr);
        if (!canDownload)
            disableButton(downloadBtn_, canInstall ? installBtn_ : nullptr);
    }

    void submit(TransferMode mode) {
        size_t selectedCount = 0;
        size_t installableCount = 0;
        for (size_t i = 0; i < files_.size() && i < selected_.size(); ++i) {
            if (!selected_[i])
                continue;
            ++selectedCount;
            if (roles_[i] != UltraNxFileRole::ModPlainDownload)
                ++installableCount;
        }
        if (selectedCount == 0)
            return;
        if (mode == TransferMode::StreamInstall && installableCount == 0)
            return;

        if (mode_ == UltraNxPickerMode::AllFiles &&
            mode == TransferMode::StreamInstall && nativeBgAvailable_ &&
            onStartNativeBg_) {
            bool hasBase = false;
            bool hasUpdate = false;
            bool hasModOrDlc = false;
            for (size_t i = 0; i < files_.size() && i < selected_.size(); ++i) {
                if (!selected_[i])
                    continue;
                const UltraNxFileRole role = roles_[i];
                if (role == UltraNxFileRole::Base)
                    hasBase = true;
                else if (role == UltraNxFileRole::Update)
                    hasUpdate = true;
                else
                    hasModOrDlc = true;
            }
            const bool bgEligible =
                !hasModOrDlc &&
                ((hasBase && !gameInstalled_) ||
                 (!hasBase && hasUpdate && gameInstalled_));
            if (bgEligible) {
                auto cb = onStartNativeBg_;
                brls::Application::popActivity(
                    brls::TransitionAnimation::FADE, [cb] {
                        if (cb)
                            cb();
                    });
                return;
            }
        }

        TransferMode effectiveMode = mode;
        uint32_t pkgCount = 0;
        const std::vector<uint8_t> actions = buildUltraNxSelectionActions(
            files_, selected_, mode, effectiveMode, pkgCount);
        std::string err;
        if (!enqueueUltraNxDownload(manager_, titleId_, displayName_, game_,
                                    actions, effectiveMode, err)) {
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
    bool gameInstalled_ = false;
    UltraNxPickerMode mode_ = UltraNxPickerMode::AllFiles;
    bool nativeBgAvailable_ = false;
    std::function<void()> onStartNativeBg_;
    std::vector<DebridFile> files_;
    std::vector<UltraNxFileRole> roles_;
    std::vector<std::string> labels_;
    std::vector<std::string> sizes_;
    std::vector<bool> selected_;
    std::vector<PickerRow> rows_;
    size_t totalVisibleCount_ = 0;
    int lastFileRow_ = -1;
    SmoothRecyclerFrame* recycler_ = nullptr;
    brls::Box* recyclerHost_ = nullptr;
    FileListDataSource* dataSource_ = nullptr;
    brls::Label* summaryLabel_ = nullptr;
    brls::Label* hintLabel_ = nullptr;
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

// Opens the picker/account pairing flow directly; the old preset dropdown sheet
// has been replaced by the explicit notUltraNX Mods button + sectioned picker.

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
