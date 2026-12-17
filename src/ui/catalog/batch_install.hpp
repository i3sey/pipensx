#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <unordered_set>
#include <vector>

#include <borealis.hpp>
#include "ui/common/smooth_recycler.hpp"

#include "app/app_settings.hpp"
#include "app/catalog_batch_installer.hpp"
#include "app/catalog_service.hpp"
#include "app/download_manager.hpp"
#include "app/game_metadata_service.hpp"
#include "app/install_space.hpp"
#include "app/installed_title_service.hpp"
#include "ui/catalog/catalog_helpers.hpp"
#include "ui/common/action_icon.hpp"
#include "ui/common/storage_meter.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/debrid_ui.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

class BatchInstallActivity;

class BatchInstallCell : public brls::RecyclerCell {
public:
    BatchInstallCell() {
        setFocusable(true);
        setAxis(brls::Axis::ROW);
        setAlignItems(brls::AlignItems::CENTER);
        setPadding(12, 20, 12, 20);
        setHeight(82);

        icon_ = new ActionIcon();
        icon_->setMarginRight(14);
        addView(icon_);

        auto* body = new brls::Box(brls::Axis::COLUMN);
        body->setGrow(1);
        body->setJustifyContent(brls::JustifyContent::CENTER);
        title_ = new brls::Label();
        title_->setSingleLine(true);
        title_->setAutoAnimate(false);
        title_->setFontSize(18);
        meta_ = new brls::Label();
        meta_->setSingleLine(true);
        meta_->setAutoAnimate(false);
        meta_->setFontSize(14);
        meta_->setMarginTop(4);
        meta_->setTextColor(theme::textTertiary());
        body->addView(title_);
        body->addView(meta_);
        addView(body);
    }

    void setReady(const PreparedCatalogInstall& item) {
        icon_->setKind(item.selected ? ActionIconKind::Checked
                                     : ActionIconKind::Unchecked);
        title_->setTextColor(item.selected ? theme::textPrimary()
                                           : theme::textDisabled());
        title_->setText(item.entry.title);
        std::string meta = tr("pipensx/batch/item_selected",
                              formatBytes(item.space.requiredBytes));
        if (item.space.packageFiles)
            meta += tr("pipensx/batch/item_packages", item.space.packageFiles);
        if (item.space.certainty ==
            SpaceEstimateCertainty::CompressedUnknown) {
            meta += tr("pipensx/batch/item_nsz");
        }
        meta_->setText(meta);
    }

    void setFailure(const pipensx::BatchItemFailure& failure) {
        icon_->setKind(ActionIconKind::Error);
        title_->setTextColor(theme::textPrimary());
        title_->setText(failure.entry.title);
        meta_->setText(failure.error);
    }

    void onFocusGained() override {
        brls::RecyclerCell::onFocusGained();
        title_->setAnimated(true);
    }

    void onFocusLost() override {
        brls::RecyclerCell::onFocusLost();
        title_->setAnimated(false);
    }

private:
    ActionIcon* icon_ = nullptr;
    brls::Label* title_ = nullptr;
    brls::Label* meta_ = nullptr;
};

class BatchInstallDataSource : public brls::RecyclerDataSource {
public:
    explicit BatchInstallDataSource(BatchInstallActivity* owner)
        : owner_(owner) {}

    void setPreparation(std::shared_ptr<BatchPreparation> prepared) {
        prepared_ = std::move(prepared);
    }

    int numberOfRows(brls::RecyclerFrame*, int) override {
        if (!prepared_)
            return 0;
        return static_cast<int>(prepared_->items().size() +
                                prepared_->failures().size());
    }

    brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler,
                                   brls::IndexPath index) override {
        auto* cell = static_cast<BatchInstallCell*>(
            recycler->dequeueReusableCell("BatchItem"));
        const size_t row = static_cast<size_t>(index.row);
        if (row < prepared_->items().size())
            cell->setReady(prepared_->items()[row]);
        else
            cell->setFailure(
                prepared_->failures()[row - prepared_->items().size()]);
        return cell;
    }

    void didSelectRowAt(brls::RecyclerFrame*, brls::IndexPath index) override;

private:
    BatchInstallActivity* owner_ = nullptr;
    std::shared_ptr<BatchPreparation> prepared_;
};

class BatchInstallActivity : public brls::Activity {
public:
    using CompletionCallback =
        std::function<void(const std::unordered_set<std::string>&)>;

    BatchInstallActivity(DownloadManager* manager, AppSettings* settings,
                         std::vector<CatalogEntry> entries,
                         StreamSelection selection,
                         CompletionCallback completion,
                         std::function<void()> viewDownloads)
        : manager_(manager), settings_(settings), entries_(std::move(entries)),
          selection_(selection), completion_(std::move(completion)),
          viewDownloads_(std::move(viewDownloads)),
          alive_(std::make_shared<std::atomic<bool>>(true)),
          cancelled_(std::make_shared<std::atomic<bool>>(false)) {
        for (const CatalogEntry& entry : entries_)
            remaining_.insert(catalogLower(entry.infoHash));

        auto resolver = [](const CatalogEntry& entry, const std::string& path,
                           std::atomic<bool>& cancelled,
                           const MagnetResolver::ProgressCallback& progress,
                           std::vector<uint8_t>& initialPeers,
                           std::string& error) {
            MagnetResolver instance;
            return instance.resolveToFile(
                entry.magnetUri, path, cancelled, progress, error,
                &initialPeers,
                entry.infoDict.empty() ? nullptr : &entry.infoDict);
        };
        installer_ = std::make_shared<CatalogBatchInstaller>(
            manager_->rootPath(), std::move(resolver));
        debridMode_ = debridModeActive(settings_);
        if (debridMode_) {
            const AppSettingsData values = settings_->get();
            debridProviderKind_ = values.debridProvider;
            debridProvider_ = std::shared_ptr<DebridProvider>(
                makeDebridProvider(values.debridProvider,
                                   activeDebridKey(values)).release());
        }

        auto* content = new brls::Box(brls::Axis::COLUMN);
        content->setGrow(1);
        content->setPadding(24, 38, 24, 34);
        content->setBackgroundColor(theme::overlay());
        content->setCornerRadius(12);

        status_ = new brls::Label();
        status_->setFontSize(17);
        status_->setMarginBottom(12);
        status_->setTextColor(theme::textSecondary());
        status_->setText(tr("pipensx/batch/preparing"));
        content->addView(status_);

        meter_ = new StorageMeter();
        meter_->setHeader(tr("pipensx/batch/sd_card"));
        meter_->setLegendVisible(true);
        meter_->setMarginBottom(12);
        content->addView(meter_);

        recycler_ = new SmoothRecyclerFrame();
        recycler_->setGrow(1);
        recycler_->setPadding(6, 0, 6, 0);
        recycler_->estimatedRowHeight = 82;
        recycler_->registerCell("BatchItem",
                                [] { return new BatchInstallCell(); });
        dataSource_ = new BatchInstallDataSource(this);
        recycler_->setDataSource(dataSource_);
        // Visibility is toggled on the host, not the recycler: the host is the
        // grow(1) box, so hiding only the recycler would leave its slot behind.
        recyclerHost_ = recyclerHost(recycler_);
        recyclerHost_->setVisibility(brls::Visibility::GONE);
        content->addView(recyclerHost_);

        controls_ = new brls::Box(brls::Axis::COLUMN);
        controls_->setMarginTop(14);
        controls_->setVisibility(brls::Visibility::GONE);
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setMarginBottom(10);
        auto* selectAll = new brls::Button();
        selectAll->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        selectAll->setGrow(1);
        selectAll->setHeight(48);
        selectAll->setMarginRight(10);
        selectAll->setText(tr("pipensx/batch/select_ready"));
        selectAll->registerClickAction([this](brls::View*) {
            setAllPrepared(true);
            return true;
        });
        row->addView(selectAll);
        auto* clear = new brls::Button();
        clear->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        clear->setGrow(1);
        clear->setHeight(48);
        clear->setText(tr("pipensx/common/clear"));
        clear->registerClickAction([this](brls::View*) {
            setAllPrepared(false);
            return true;
        });
        row->addView(clear);
        controls_->addView(row);

        enqueue_ = new brls::Button();
        enqueue_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        enqueue_->setHeight(58);
        enqueue_->setText(tr("pipensx/batch/add_to_queue"));
        enqueue_->registerClickAction([this](brls::View*) {
            enqueuePrepared();
            return true;
        });
        controls_->addView(enqueue_);
        content->addView(controls_);

        resultControls_ = new brls::Box(brls::Axis::ROW);
        resultControls_->setMarginTop(14);
        resultControls_->setVisibility(brls::Visibility::GONE);
        auto* downloads = new brls::Button();
        downloads->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        downloads->setGrow(1);
        downloads->setHeight(54);
        downloads->setMarginRight(10);
        downloads->setText(tr("pipensx/batch/view_downloads"));
        downloads->registerClickAction([this](brls::View*) {
            auto callback = viewDownloads_;
            brls::delay(100, [callback] {
                if (callback)
                    callback();
            });
            brls::Application::popActivity();
            return true;
        });
        resultControls_->addView(downloads);
        resultBack_ = new brls::Button();
        resultBack_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
        resultBack_->setGrow(1);
        resultBack_->setHeight(54);
        resultBack_->setText(tr("pipensx/batch/back_to_catalog"));
        resultBack_->registerClickAction([](brls::View*) {
            brls::Application::popActivity();
            return true;
        });
        resultControls_->addView(resultBack_);
        content->addView(resultControls_);

        frame_ = new brls::AppletFrame(content);
        frame_->setTitle(tr("pipensx/batch/frame_title"));
    }

    ~BatchInstallActivity() override {
        alive_->store(false);
        cancelled_->store(true);
        if (debridMode_ && !enqueueFinished_ && !enqueueInFlight_ &&
            prepared_ && manager_) {
            for (const PreparedCatalogInstall& item : prepared_->items())
                if (!item.debridId.empty())
                    manager_->cleanupDebridAsync(debridProviderKind_,
                                                 item.debridId);
        }
    }

    brls::View* createContentView() override { return frame_; }

    void onContentAvailable() override {
        cancelAction_ = registerAction(tr("pipensx/common/cancel"), brls::BUTTON_Y,
                                       [this](brls::View*) {
            cancelled_->store(true);
            status_->setText(tr("pipensx/batch/cancelling"));
            return true;
        });
        startPreparation();
    }

    void togglePrepared(size_t index) {
        if (!prepared_ || enqueueValidationInFlight_ || enqueueInFlight_ ||
            index >= prepared_->items().size())
            return;
        prepared_->items()[index].selected =
            !prepared_->items()[index].selected;
        repaintRow(static_cast<int>(index));
        refreshSummary();
    }

private:
    void startPreparation() {
        auto alive = alive_;
        auto cancelled = cancelled_;
        auto installer = installer_;
        auto provider = debridProvider_;
        auto entries = entries_;
        const bool debridMode = debridMode_;
        StreamSelection selection = selection_;
        const bool keepUncached = settings_ && settings_->get().keepUncachedDebrid;
        brls::async([this, alive, cancelled, installer, provider, entries,
                     debridMode, selection, keepUncached] {
            auto progress = [this, alive](
                                const pipensx::BatchPrepareProgress& value) {
                std::string stage;
                switch (value.magnet.stage) {
                    case pipensx::MagnetProgress::Stage::FindingPeers:
                        stage = tr("pipensx/batch/stage_peers");
                        break;
                    case pipensx::MagnetProgress::Stage::Connecting:
                        stage = tr("pipensx/batch/stage_connecting");
                        break;
                    case pipensx::MagnetProgress::Stage::FetchingMetadata:
                        stage = tr("pipensx/batch/stage_metadata");
                        break;
                    case pipensx::MagnetProgress::Stage::Validating:
                        stage = tr("pipensx/batch/stage_validating");
                        break;
                }
                std::string text = tr("pipensx/batch/progress", value.index,
                                      value.total, value.title, stage);
                brls::sync([this, alive, text] {
                    if (alive->load())
                        status_->setText(text);
                });
            };
            auto prepared = std::make_shared<BatchPreparation>(
                debridMode && provider
                    ? installer->prepareViaDebrid(entries, selection,
                          *provider, *cancelled, progress, {}, keepUncached)
                    : installer->prepare(entries, selection, *cancelled,
                          progress));
            brls::sync([this, alive, prepared] {
                if (!alive->load())
                    return;
                prepared_ = prepared;
                if (prepared_->cancelled()) {
                    status_->setText(tr("pipensx/batch/cancelled"));
                    return;
                }
                dataSource_->setPreparation(prepared_);
                recyclerHost_->setVisibility(brls::Visibility::VISIBLE);
                controls_->setVisibility(brls::Visibility::VISIBLE);
                recycler_->setDefaultCellFocus(brls::IndexPath(0, 0));
                recycler_->reloadData();
                if (cancelAction_ != ACTION_NONE) {
                    unregisterAction(cancelAction_);
                    cancelAction_ = ACTION_NONE;
                }
                refreshSummary();
                refreshStorageSnapshots();
                brls::sync([this, alive] {
                    if (alive->load())
                        brls::Application::giveFocus(recycler_);
                });
            });
        });
    }

    void setAllPrepared(bool selected) {
        if (!prepared_ || enqueueValidationInFlight_ || enqueueInFlight_)
            return;
        for (PreparedCatalogInstall& item : prepared_->items())
            item.selected = selected;
        for (auto* cell : visibleCells<BatchInstallCell>(recycler_))
            repaint(cell);
        refreshSummary();
    }

    // Repaint in place so the cursor and scroll offset survive a toggle;
    // reloadData() would recycle every cell and snap focus back to row 0.
    void repaintRow(int row) {
        for (auto* cell : visibleCells<BatchInstallCell>(recycler_)) {
            if (cell->getIndexPath().row == row)
                repaint(cell);
        }
    }

    void repaint(BatchInstallCell* cell) {
        if (!prepared_)
            return;
        const size_t row = static_cast<size_t>(cell->getIndexPath().row);
        // Failure rows sit after the item rows and are not toggleable.
        if (row < prepared_->items().size())
            cell->setReady(prepared_->items()[row]);
    }

    void refreshSummary() {
        if (!prepared_)
            return;
        size_t selected = 0;
        for (const PreparedCatalogInstall& item : prepared_->items())
            selected += item.selected ? 1 : 0;
        const auto estimate = prepared_->selectedSpace();
        const auto target = manager_->installTarget();
        const uint64_t safetyMargin = estimate.packageFiles > 0
            ? pipensx::installTargetSafetyMarginBytes(target)
            : 0;
        const auto check = pipensx::assessTransferSpace(
            estimate, storage_, packageStorage_, safetyMargin);

        std::string text = tr("pipensx/batch/ready_selected", selected);
        if (!prepared_->failures().empty())
            text += tr("pipensx/batch/failed_count",
                       prepared_->failures().size());
        text += tr("pipensx/batch/selected_bytes",
                   formatBytes(estimate.requiredBytes));
        if (estimate.certainty ==
            SpaceEstimateCertainty::CompressedUnknown) {
            text += tr("pipensx/batch/nsz_note");
        }
        if (!storage_.available && !storage_.error.empty())
            text += "\n" + storage_.error;
        status_->setText(text);

        meter_->setHeader(storageMeterHeader(manager_->installTarget()));
        const StorageSpaceSnapshot& meterStorage =
            estimate.packageFiles > 0 ? packageStorage_ : storage_;
        if (storageReady_ && meterStorage.available)
            meter_->setEstimate(
                meterStorage.totalBytes, meterStorage.freeBytes,
                estimate.packageFiles > 0 ? estimate.packageBytes
                                          : estimate.requiredBytes,
                check.status == InstallSpaceCheckStatus::Insufficient,
                estimate.certainty == SpaceEstimateCertainty::CompressedUnknown);
        else
            meter_->setUnavailable();

        const bool enabled = storageReady_ && !enqueueValidationInFlight_ &&
            !enqueueInFlight_ && selected > 0 && !estimate.overflow &&
            check.status != InstallSpaceCheckStatus::Insufficient;
        enqueue_->setState(enabled ? brls::ButtonState::ENABLED
                                   : brls::ButtonState::DISABLED);
        enqueue_->setText(tr("pipensx/batch/add_n_to_queue", selected));
    }

    void enqueuePrepared() {
        if (!prepared_ || enqueueFinished_ || enqueueValidationInFlight_ ||
            enqueueInFlight_ || !storageReady_)
            return;
        const auto estimate = prepared_->selectedSpace();
        if (estimate.selectedFiles == 0 || estimate.overflow) {
            refreshSummary();
            brls::Application::notify(tr("pipensx/batch/select_one_ready"));
            return;
        }
        enqueueValidationInFlight_ = true;
        refreshSummary();
        auto alive = alive_;
        const std::string root = manager_->rootPath();
        const auto target = manager_->installTarget();
        brls::async([this, alive, root, target, estimate] {
            const auto storage = pipensx::queryStorageSpace(root);
            const auto packageStorage =
                target == pipensx::install::InstallStorageTarget::SdCard
                    ? storage
                    : pipensx::queryInstallStorageSpace(target, root);
            brls::sync([this, alive, estimate, storage, packageStorage] {
                if (!alive->load() || enqueueFinished_)
                    return;
                enqueueValidationInFlight_ = false;
                storage_ = storage;
                packageStorage_ = packageStorage;
                storageReady_ = true;
                refreshSummary();
                const auto target = manager_->installTarget();
                const uint64_t safetyMargin = estimate.packageFiles > 0
                    ? pipensx::installTargetSafetyMarginBytes(target)
                    : 0;
                if (pipensx::assessTransferSpace(
                        estimate, storage_, packageStorage_, safetyMargin)
                        .status == InstallSpaceCheckStatus::Insufficient) {
                    if (target == pipensx::install::InstallStorageTarget::Nand &&
                        estimate.packageFiles > 0) {
                        auto* dialog = new brls::Dialog(
                            tr("pipensx/torrent/nand_safety_margin_error"));
                        dialog->addButton(tr("pipensx/common/ok"), [] {});
                        dialog->open();
                    } else {
                        brls::Application::notify(tr("pipensx/batch/no_space"));
                    }
                    return;
                }
                enqueueValidated();
            });
        });
    }

    void enqueueValidated() {
        if (!prepared_ || enqueueFinished_ || enqueueInFlight_)
            return;
        enqueueInFlight_ = true;
        enqueue_->setState(brls::ButtonState::DISABLED);
        status_->setText(tr("pipensx/batch/preparing"));
        auto alive = alive_;
        auto installer = installer_;
        auto prepared = prepared_;
        auto provider = debridProvider_;
        DownloadManager* manager = manager_;
        const bool debridMode = debridMode_;
        const DebridProviderKind providerKind =
            settings_ ? settings_->get().debridProvider : debridProviderKind_;
        brls::async([this, alive, installer, prepared, provider, manager,
                     debridMode, providerKind] {
            pipensx::BatchEnqueueResult result =
                debridMode && provider
                    ? installer->enqueueViaDebrid(*prepared, *manager,
                                                  providerKind, *provider)
                    : installer->enqueue(*prepared, *manager);
            brls::sync([this, alive, result = std::move(result)]() mutable {
                if (!alive->load())
                    return;
                enqueueInFlight_ = false;
                for (const std::string& hash : result.queuedInfoHashes)
                    remaining_.erase(catalogLower(hash));
                if (completion_)
                    completion_(remaining_);
                enqueueFinished_ = true;
                std::string message = tr("pipensx/batch/added",
                                         result.taskIds.size());
                const size_t failures = prepared_->failures().size() +
                                        result.failures.size();
                if (failures)
                    message += tr("pipensx/batch/added_failed", failures);
                if (result.skipped)
                    message += tr("pipensx/batch/added_skipped",
                                  result.skipped);
                if (!remaining_.empty())
                    message += tr("pipensx/batch/retry_note");
                size_t shown = 0;
                for (const pipensx::BatchItemFailure& failure :
                     prepared_->failures()) {
                    if (shown++ == 3)
                        break;
                    message += "\n" + failure.entry.title + ": " +
                               failure.error;
                }
                for (const pipensx::BatchItemFailure& failure :
                     result.failures) {
                    if (shown++ == 3)
                        break;
                    message += "\n" + failure.entry.title + ": " +
                               failure.error;
                }
                status_->setText(message);
                resultControls_->setVisibility(brls::Visibility::VISIBLE);
                resultBack_->setText(remaining_.empty()
                                         ? tr("pipensx/batch/back_to_catalog")
                                         : tr("pipensx/batch/back_to_selected"));
                brls::Application::giveFocus(resultBack_);
                recyclerHost_->setVisibility(brls::Visibility::GONE);
                controls_->setVisibility(brls::Visibility::GONE);
            });
        });
    }

    void refreshStorageSnapshots() {
        if (storageQueryInFlight_)
            return;
        storageQueryInFlight_ = true;
        auto alive = alive_;
        const std::string root = manager_->rootPath();
        const auto target = manager_->installTarget();
        brls::async([this, alive, root, target] {
            const auto storage = pipensx::queryStorageSpace(root);
            const auto packageStorage =
                target == pipensx::install::InstallStorageTarget::SdCard
                    ? storage
                    : pipensx::queryInstallStorageSpace(target, root);
            brls::sync([this, alive, storage, packageStorage] {
                if (!alive->load())
                    return;
                storageQueryInFlight_ = false;
                storage_ = storage;
                packageStorage_ = packageStorage;
                storageReady_ = true;
                refreshSummary();
            });
        });
    }

    DownloadManager* manager_ = nullptr;
    AppSettings* settings_ = nullptr;
    std::vector<CatalogEntry> entries_;
    StreamSelection selection_ = StreamSelection::AllFiles;
    CompletionCallback completion_;
    std::function<void()> viewDownloads_;
    std::unordered_set<std::string> remaining_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::shared_ptr<std::atomic<bool>> cancelled_;
    std::shared_ptr<CatalogBatchInstaller> installer_;
    DebridProviderKind debridProviderKind_ = DebridProviderKind::TorBox;
    std::shared_ptr<DebridProvider> debridProvider_;
    std::shared_ptr<BatchPreparation> prepared_;
    StorageSpaceSnapshot storage_;
    StorageSpaceSnapshot packageStorage_;
    brls::AppletFrame* frame_ = nullptr;
    brls::Label* status_ = nullptr;
    StorageMeter* meter_ = nullptr;
    brls::RecyclerFrame* recycler_ = nullptr;
    brls::Box* recyclerHost_ = nullptr;
    BatchInstallDataSource* dataSource_ = nullptr;
    brls::Box* controls_ = nullptr;
    brls::Button* enqueue_ = nullptr;
    brls::Box* resultControls_ = nullptr;
    brls::Button* resultBack_ = nullptr;
    brls::ActionIdentifier cancelAction_ = ACTION_NONE;
    bool storageQueryInFlight_ = false;
    bool storageReady_ = false;
    bool enqueueValidationInFlight_ = false;
    bool enqueueInFlight_ = false;
    bool enqueueFinished_ = false;
    bool debridMode_ = false;
};

}  // namespace pipensx::ui
