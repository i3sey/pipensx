#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>

#include <borealis.hpp>

#include "app/download_manager.hpp"
#include "app/app_settings.hpp"
#include "app/download_power_policy.hpp"
#include "app/task_files.hpp"
#include "ui/common/progress_bar.hpp"
#include "ui/common/speed_graph.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/downloads/task_files_activity.hpp"
#include "ui/detail/autorun_post_install_dialog.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

class DetailsActivity : public brls::Activity {
public:
    DetailsActivity(std::string taskId, DownloadManager* manager,
                    SwitchDeployService* deploy = nullptr, AppSettings* settings = nullptr)
        : taskId_(std::move(taskId)), manager_(manager), deploy_(deploy), settings_(settings),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setPadding(24, 32, 24, 32);

        auto* headerRow = new brls::Box(brls::Axis::ROW);
        headerRow->setAlignItems(brls::AlignItems::CENTER);
        headerRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        headerRow->setMarginBottom(16);

        status_ = new brls::Label();
        status_->setFontSize(theme::kFontHeading);
        status_->setSingleLine(true);
        status_->setAutoAnimate(false);
        headerRow->addView(status_);

        screenMode_ = new brls::Label();
        screenMode_->setFontSize(theme::kFontCaption);
        screenMode_->setTextColor(theme::textSecondary());
        screenMode_->setSingleLine(true);
        screenMode_->setAutoAnimate(false);
        screenMode_->setVisibility(brls::Visibility::GONE);
        headerRow->addView(screenMode_);

        root->addView(headerRow);

        auto* body = new brls::Box(brls::Axis::ROW);
        body->setGrow(1);
        body->setAlignItems(brls::AlignItems::STRETCH);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setAlignItems(brls::AlignItems::STRETCH);
        left->setPadding(0, 16, 0, 0);

        auto* progressCard = addCard(left, tr("pipensx/downloads/card_progress"));
        progressBar_ = new ProgressBar();
        progressBar_->setHeight(14);
        progressBar_->setMarginBottom(10);
        progressCard->addView(progressBar_);

        auto* progressRow = new brls::Box(brls::Axis::ROW);
        progressRow->setAlignItems(brls::AlignItems::CENTER);
        progressRow->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        progressRow->setMarginBottom(4);
        progress_ = new brls::Label();
        progress_->setFontSize(theme::kFontBody);
        progress_->setSingleLine(true);
        progress_->setAutoAnimate(false);
        progressRow->addView(progress_);
        eta_ = new brls::Label();
        eta_->setFontSize(theme::kFontSmall);
        eta_->setTextColor(theme::textSecondary());
        eta_->setSingleLine(true);
        eta_->setAutoAnimate(false);
        eta_->setVisibility(brls::Visibility::GONE);
        progressRow->addView(eta_);
        progressCard->addView(progressRow);

        package_ = addLine(progressCard, theme::kFontSmall);
        package_->setTextColor(theme::textSecondary());
        package_->setSingleLine(true);
        package_->setAutoAnimate(false);
        recovery_ = addLine(progressCard, theme::kFontSmall);
        recovery_->setTextColor(theme::textSecondary());
        recovery_->setVisibility(brls::Visibility::GONE);
        uploadStats_ = addLine(progressCard, theme::kFontSmall);
        uploadStats_->setTextColor(theme::textSecondary());
        uploadStats_->setVisibility(brls::Visibility::GONE);

        speedCard_ = addCard(left, tr("pipensx/downloads/card_speed"));
        auto* speedLegend = new brls::Box(brls::Axis::ROW);
        speedLegend->setAlignItems(brls::AlignItems::CENTER);
        speedLegend->setMarginBottom(6);
        downloadSpeed_ = addSpeedLegend(speedLegend, theme::accent(), nullptr);
        installSpeed_ = addSpeedLegend(speedLegend, theme::success(),
                                       &installSpeedItem_);
        speedCard_->addView(speedLegend);
        speedGraph_ = new SpeedGraphView();
        speedGraph_->setHeight(82);
        speedCard_->addView(speedGraph_);

        networkCard_ = addCard(left, tr("pipensx/downloads/card_network"));
        networkCard_->setVisibility(brls::Visibility::GONE);
        peers_ = addLine(networkCard_, theme::kFontBody);
        pieces_ = addLine(networkCard_, theme::kFontBody);
        health_ = addLine(networkCard_, theme::kFontBody);

        filesCard_ = addCard(left, tr("pipensx/files/card"));
        filesCard_->setVisibility(brls::Visibility::GONE);
        filesSummary_ = addLine(filesCard_, theme::kFontSmall);
        filesSummary_->setTextColor(theme::textSecondary());
        filesSummary_->setMarginBottom(6);
        deployPhase_ = addLine(filesCard_, theme::kFontBody);
        deployPhase_->setTextColor(theme::textSecondary());
        deployPhase_->setMarginTop(4);
        deployPhase_->setMarginBottom(10);
        deployProgress_ = new ProgressBar();
        deployProgress_->setHeight(14);
        deployProgress_->setMarginBottom(8);
        filesCard_->addView(deployProgress_);
        deployStatus_ = addLine(filesCard_, theme::kFontSmall);
        deployStatus_->setTextColor(theme::textSecondary());
        deployStatus_->setSingleLine(false);

        error_ = addLine(left, theme::kFontSmall);
        error_->setTextColor(theme::error());

        auto* scroll = new brls::ScrollingFrame();
        scroll->setGrow(1);
        scroll->setContentView(left);
        body->addView(scroll);

        auto* sidebar = new brls::Box(brls::Axis::COLUMN);
        sidebar->setWidth(kSidebarWidth);
        sidebar->setAlignSelf(brls::AlignSelf::FLEX_START);
        sidebar->setBackgroundColor(theme::panel());
        sidebar->setBorderColor(theme::track());
        sidebar->setBorderThickness(1.0f);
        sidebar->setCornerRadius(theme::kRadiusMedium);
        sidebar->setPadding(16, 16, 16, 16);
        sidebar->setAlignItems(brls::AlignItems::STRETCH);

        pauseButton_ = addActionButton(sidebar, tr("pipensx/common/pause"),
                                       &brls::BUTTONSTYLE_PRIMARY);
        verifyButton_ = addActionButton(sidebar, tr("pipensx/common/verify"),
                                        &brls::BUTTONSTYLE_DEFAULT);
        removeButton_ = addActionButton(sidebar, tr("pipensx/common/remove"),
                                        &brls::BUTTONSTYLE_DEFAULT);
        detailsButton_ = addActionButton(sidebar, tr("pipensx/common/details"),
                                         &brls::BUTTONSTYLE_DEFAULT);
        detailsButton_->registerClickAction([this](brls::View*) {
            showDetails_ = !showDetails_;
            refresh();
            return true;
        });

        filesButton_ = addActionButton(sidebar, tr("pipensx/files/open"),
                                       &brls::BUTTONSTYLE_DEFAULT);
        setActionVisible(filesButton_, false);
        instructionButton_ = addActionButton(
            sidebar, tr("pipensx/port_install/how_to_install"),
            &brls::BUTTONSTYLE_DEFAULT);
        setActionVisible(instructionButton_, false);
        copyButton_ = addActionButton(sidebar, tr("pipensx/deploy/install_port"),
                                      &brls::BUTTONSTYLE_PRIMARY);
        setActionVisible(copyButton_, false);
        autorunButton_ = addActionButton(sidebar, tr("pipensx/autorun/action_create_forwarder"),
                                         &brls::BUTTONSTYLE_PRIMARY);
        setActionVisible(autorunButton_, false);
        retroCancelButton_ = addActionButton(sidebar, tr("pipensx/retro/prepare_cancel"),
                                             &brls::BUTTONSTYLE_DEFAULT);
        setActionVisible(retroCancelButton_, false);

        pauseButton_->registerClickAction([this](brls::View*) {
            onPauseResume();
            return true;
        });
        verifyButton_->registerClickAction([this](brls::View*) {
            std::string error;
            if (manager_->verify(taskId_, error)) {
                brls::Application::notify(tr("pipensx/downloads/verify_started"));
            } else {
                brls::Application::notify(taskActionReasonText(error));
            }
            refresh();
            return true;
        });
        removeButton_->registerClickAction([this](brls::View*) {
            openRemoveDialog();
            return true;
        });
        filesButton_->registerClickAction([this](brls::View*) {
            if (deploy_)
                brls::Application::pushActivity(
                    new TaskFilesActivity(taskId_, deploy_));
            return true;
        });
        instructionButton_->registerClickAction([this](brls::View*) {
            openPortNoticeDialog();
            return true;
        });
        copyButton_->registerClickAction([this](brls::View*) {
            onCopyToSwitch();
            return true;
        });
        autorunButton_->registerClickAction([this](brls::View*) {
            auto alive = alive_;
            openAutorunPostInstallDialog(taskId_, *manager_, nullptr, [this, alive] {
                if (!alive->load())
                    return;
                refresh();
            });
            return true;
        });
        retroCancelButton_->registerClickAction([this](brls::View*) {
            if (requestRetroAutoPrepareCancel(taskId_)) {
                brls::Application::notify(tr("pipensx/retro/prepare_cancelling"));
                refresh();
            }
            return true;
        });

        body->addView(sidebar);
        root->addView(body);
        frame_ = new brls::AppletFrame(root);
    }

    brls::View* createContentView() override {
        return frame_;
    }

    void onContentAvailable() override {
        refresh();
        loadDeployAvailability();
        timer_.setCallback([this] { refresh(); });
        timer_.start(500);
        brls::Application::giveFocus(firstVisibleActionButton());
    }

    void willAppear(bool resetState) override {
        brls::Activity::willAppear(resetState);
        timer_.start(500);
    }

    void willDisappear(bool resetState) override {
        timer_.stop();
        brls::Activity::willDisappear(resetState);
    }

    ~DetailsActivity() override {
        alive_->store(false);
        timer_.stop();
    }

private:
    static constexpr float kSidebarWidth = 280.0f;

    static brls::Label* addLine(brls::Box* box, float size) {
        auto* label = new brls::Label();
        label->setWidth(brls::View::AUTO);
        label->setFontSize(size);
        label->setShrink(0);
        label->setMarginBottom(4);
        box->addView(label);
        return label;
    }

    static brls::Box* addCard(brls::Box* parent, const std::string& title) {
        auto* card = new brls::Box(brls::Axis::COLUMN);
        card->setShrink(0);
        card->setBackgroundColor(theme::surface());
        card->setCornerRadius(theme::kRadiusMedium);
        card->setPadding(14, 18, 14, 18);
        card->setMarginBottom(14);
        auto* heading = new brls::Label();
        heading->setFontSize(theme::kFontCaption);
        heading->setTextColor(theme::textSecondary());
        heading->setMarginBottom(8);
        heading->setText(title);
        card->addView(heading);
        parent->addView(card);
        return card;
    }

    static brls::Label* addSpeedLegend(brls::Box* row, NVGcolor color,
                                       brls::Box** itemOut) {
        auto* item = new brls::Box(brls::Axis::ROW);
        item->setAlignItems(brls::AlignItems::CENTER);
        item->setMarginRight(28);

        auto* dot = new brls::Box();
        dot->setWidth(10);
        dot->setHeight(10);
        dot->setCornerRadius(5);
        dot->setBackgroundColor(color);
        dot->setMarginRight(8);
        item->addView(dot);

        auto* label = new brls::Label();
        label->setFontSize(theme::kFontBody);
        label->setSingleLine(true);
        label->setAutoAnimate(false);
        item->addView(label);
        row->addView(item);
        if (itemOut)
            *itemOut = item;
        return label;
    }

    static brls::Button* addActionButton(brls::Box* column, const std::string& text,
                                         const brls::ButtonStyle* style) {
        auto* button = new brls::Button();
        button->setStyle(style);
        button->setFontSize(theme::kFontSmall);
        button->setMinHeight(48);
        button->setHeight(brls::View::AUTO);
        button->setShrink(0);
        button->setPadding(10, 12, 10, 12);
        button->setMarginBottom(10);
        button->setText(text);
        column->addView(button);
        return button;
    }

    static void setActionVisible(brls::Button* button, bool visible) {
        if (!button)
            return;
        if (button->isFocusable() != visible)
            button->setFocusable(visible);
        setVisibilityIfChanged(button, visible ? brls::Visibility::VISIBLE
                                               : brls::Visibility::GONE);
    }

    static std::string healthText(TorrentHealth health) {
        switch (health) {
        case TorrentHealth::Excellent:
            return tr("pipensx/downloads/health_line",
                      tr("pipensx/downloads/health_excellent"));
        case TorrentHealth::Slow:
            return tr("pipensx/downloads/health_line",
                      tr("pipensx/downloads/health_slow"));
        case TorrentHealth::Poor:
            return tr("pipensx/downloads/health_line",
                      tr("pipensx/downloads/health_poor"));
        case TorrentHealth::NotActive:
            return {};
        }
        return {};
    }

    static NVGcolor healthColor(TorrentHealth health) {
        switch (health) {
        case TorrentHealth::Excellent: return theme::success();
        case TorrentHealth::Slow: return theme::warning();
        case TorrentHealth::Poor: return theme::error();
        case TorrentHealth::NotActive: return theme::textSecondary();
        }
        return theme::textSecondary();
    }

    const DownloadTask* currentTask() {
        auto task = manager_->snapshotUi(taskId_);
        if (!task)
            return nullptr;
        cache_.clear();
        cache_.push_back(std::move(*task));
        return &cache_.front();
    }

    void onPauseResume() {
        const DownloadTask* task = currentTask();
        if (!task)
            return;
        std::string error;
        const bool ok = task->status == DownloadStatus::Paused ||
                                task->status == DownloadStatus::Error
                            ? manager_->resume(taskId_, error)
                            : manager_->pause(taskId_, error);
        if (!ok)
            brls::Application::notify(taskActionReasonText(error));
        refresh();
    }

    void setSwitchFilesVisible(bool visible) {
        if (!visible) {
            brls::View* focused = brls::Application::getCurrentFocus();
            if (focused && (viewContains(filesButton_, focused) ||
                            viewContains(copyButton_, focused))) {
                if (brls::View* fallback =
                        firstVisibleActionButtonExcluding(filesButton_,
                                                          copyButton_)) {
                    brls::Application::giveFocus(fallback);
                }
            }
        }
        const auto v = visible ? brls::Visibility::VISIBLE
                               : brls::Visibility::GONE;
        setVisibilityIfChanged(filesCard_, v);
        setActionVisible(filesButton_, visible);
        setActionVisible(copyButton_, visible);
        if (!visible)
            setVisibilityIfChanged(deployProgress_, brls::Visibility::GONE);
    }

    void loadDeployAvailability() {
        if (!deploy_ || availabilityLoaded_ || availabilityLoading_)
            return;
        const auto task = manager_->snapshotUi(taskId_);
        if (!task || !taskReadyForSwitchDeploy(*task))
            return;
        availabilityLoading_ = true;
        filesSummary_->setText(tr("pipensx/files/loading"));
        auto alive = alive_;
        const std::string taskId = taskId_;
        SwitchDeployService* deploy = deploy_;
        brls::async([this, alive, taskId, deploy] {
            SwitchDeployInspection inspection = deploy->inspect(taskId);
            brls::sync([this, alive,
                        inspection = std::move(inspection)]() mutable {
                if (!alive->load())
                    return;
                availabilityLoading_ = false;
                availabilityLoaded_ = true;
                filesSummary_->setText(tr(
                    "pipensx/files/summary", inspection.inventory.files.size(),
                    formatBytes(inspection.inventory.presentBytes)));
                copyAvailable_ = switchDeployOffersCopy(inspection.problem);
                installed_ = switchDeployFullyInstalled(inspection);
                if (installed_) {
                    deployProgress_->setProgress(1.0f);
                    deployProgress_->setVisibility(brls::Visibility::VISIBLE);
                    setTextIfChanged(deployPhase_,
                                     tr("pipensx/deploy/installed"));
                    setTextIfChanged(deployStatus_, "");
                } else if (!copyAvailable_) {
                    setTextIfChanged(deployPhase_, "");
                    setTextIfChanged(deployStatus_, "");
                    deployProgress_->setProgress(0.0f);
                    deployProgress_->setVisibility(brls::Visibility::GONE);
                }
                refresh();
            });
        });
    }

    void loadReceiptState() {
        if (!deploy_ || receiptChecked_ || receiptLoading_)
            return;
        receiptLoading_ = true;
        const uint64_t generation = deploy_->snapshot().generation;
        auto alive = alive_;
        const std::string taskId = taskId_;
        SwitchDeployService* deploy = deploy_;
        brls::async([this, alive, taskId, deploy, generation] {
            const SwitchDeployReceiptState state = deploy->receiptState(taskId);
            brls::sync([this, alive, deploy, generation, state] {
                if (!alive->load())
                    return;
                receiptLoading_ = false;
                if (deploy->snapshot().generation != generation)
                    return;
                receiptState_ = state;
                receiptChecked_ = true;
                refresh();
            });
        });
    }

    void showReceiptState() {
        if (installed_) {
            deployProgress_->setProgress(1.0f);
            deployProgress_->setVisibility(brls::Visibility::VISIBLE);
            setTextIfChanged(deployPhase_, tr("pipensx/deploy/installed"));
            setTextIfChanged(deployStatus_, "");
            return;
        }
        if (!receiptChecked_) {
            loadReceiptState();
            deployProgress_->setVisibility(brls::Visibility::GONE);
            setTextIfChanged(deployPhase_, tr("pipensx/deploy/preparing"));
            setTextIfChanged(deployStatus_, "");
        } else if (receiptState_ == SwitchDeployReceiptState::Valid) {
            deployProgress_->setProgress(1.0f);
            deployProgress_->setVisibility(brls::Visibility::VISIBLE);
            setTextIfChanged(deployPhase_, tr("pipensx/deploy/receipt_valid"));
            setTextIfChanged(deployStatus_, "");
        } else if (receiptState_ == SwitchDeployReceiptState::Modified) {
            deployProgress_->setProgress(0.0f);
            deployProgress_->setVisibility(brls::Visibility::GONE);
            setTextIfChanged(deployPhase_,
                             tr("pipensx/deploy/receipt_modified"));
            setTextIfChanged(deployStatus_, "");
        } else {
            deployProgress_->setProgress(0.0f);
            deployProgress_->setVisibility(brls::Visibility::GONE);
            setTextIfChanged(deployPhase_,
                             copyAvailable_
                                 ? tr("pipensx/deploy/ready_to_install")
                                 : std::string());
            setTextIfChanged(deployStatus_, "");
        }
    }

    void onCopyToSwitch() {
        if (!deploy_)
            return;
        const SwitchDeploySnapshot state = deploy_->snapshot();
        if (state.active()) {
            if (state.taskId == taskId_) {
                deploy_->cancel();
                brls::Application::notify(
                    tr("pipensx/deploy/cancel_requested"));
            } else {
                brls::Application::notify(tr("pipensx/deploy/problem_busy"));
            }
            return;
        }
        auto alive = alive_;
        const std::string taskId = taskId_;
        SwitchDeployService* deploy = deploy_;
        buttonAvailableCache_.erase(copyButton_);
        copyButton_->setState(brls::ButtonState::DISABLED);
        setTextIfChanged(deployPhase_, tr("pipensx/deploy/preparing"));
        setTextIfChanged(deployStatus_, "");
        brls::async([this, alive, taskId, deploy] {
            SwitchDeployInspection inspection = deploy->inspect(taskId);
            brls::sync([this, alive,
                        inspection = std::move(inspection)]() mutable {
                if (!alive->load())
                    return;
                buttonAvailableCache_.erase(copyButton_);
                copyButton_->setState(brls::ButtonState::ENABLED);
                if (!switchDeployOffersCopy(inspection.problem)) {
                    copyAvailable_ = false;
                    setTextIfChanged(deployPhase_, "");
                    setTextIfChanged(deployStatus_, "");
                    setSwitchFilesVisible(false);
                    syncActionButtonSpacingAndFocus();
                    return;
                }
                copyAvailable_ = true;
                if (switchDeployFullyInstalled(inspection)) {
                    installed_ = true;
                    deployProgress_->setProgress(1.0f);
                    setTextIfChanged(deployPhase_,
                                     tr("pipensx/deploy/installed"));
                    setTextIfChanged(deployStatus_, "");
                    refresh();
                    return;
                }
                if (inspection.canStart()) {
                    std::string startError;
                    if (!deploy_->start(taskId_, startError, true, true, false,
                                        &inspection)) {
                        const bool busy =
                            startError ==
                                "Another /switch copy is already active." ||
                            startError == "A package installation is active.";
                        brls::Application::notify(deployProblemText(
                            busy ? SwitchDeployProblem::Busy
                                 : SwitchDeployProblem::Io,
                            startError));
                    }
                    refresh();
                    return;
                }
                brls::Application::pushActivity(
                    new SwitchDeployPreviewActivity(std::move(inspection),
                                                    deploy_));
            });
        });
    }

    void refreshDeploy(const DownloadTask& task) {
        if (!deploy_ || cachedIsRetro_) {
            setSwitchFilesVisible(false);
            return;
        }
        const SwitchDeploySnapshot state = deploy_->snapshot();
        if (state.taskId == taskId_ && state.active()) {
            receiptChecked_ = false;
            setSwitchFilesVisible(true);
            setVisibilityIfChanged(deployProgress_, brls::Visibility::VISIBLE);
            const float fraction = state.totalBytes
                ? static_cast<float>(state.bytesCopied) /
                      static_cast<float>(state.totalBytes)
                : 0.0f;
            deployProgress_->setProgress(fraction);
            setTextIfChanged(copyButton_, tr("pipensx/deploy/cancel"));
            const char* phaseKey =
                state.phase == SwitchDeployPhase::Preparing
                    ? "pipensx/deploy/phase_preparing"
                    : state.phase == SwitchDeployPhase::Extracting
                          ? "pipensx/deploy/phase_extracting"
                          : state.phase == SwitchDeployPhase::CommittingPackage
                                ? "pipensx/downloads/status_committing"
                                : state.phase ==
                                          SwitchDeployPhase::InstallingPackages
                                      ? "pipensx/downloads/status_installing"
                                      : "pipensx/deploy/phase_copying";
            setTextIfChanged(deployPhase_, tr(phaseKey));
            deployPhase_->setTextColor(theme::accent());
            setTextIfChanged(
                deployStatus_,
                tr("pipensx/deploy/progress",
                   percentOf(fraction), state.filesCopied, state.totalFiles,
                   formatBytes(state.bytesCopied),
                   formatBytes(state.totalBytes), state.currentPath));
            deployStatus_->setTextColor(theme::accent());
            return;
        }
        setTextIfChanged(copyButton_, tr("pipensx/deploy/install_port"));
        deployPhase_->setTextColor(theme::textSecondary());
        deployStatus_->setTextColor(theme::textSecondary());
        if (state.taskId == taskId_) {
            if (state.phase == SwitchDeployPhase::Completed) {
                if (state.detail.empty())
                    showReceiptState();
                else {
                    setTextIfChanged(
                        deployPhase_,
                        tr("pipensx/deploy/completed_warning", state.detail));
                    setTextIfChanged(deployStatus_, "");
                }
            } else if (state.phase == SwitchDeployPhase::Failed) {
                setVisibilityIfChanged(deployProgress_, brls::Visibility::GONE);
                setTextIfChanged(deployPhase_,
                                 deployProblemText(state.problem,
                                                   state.detail,
                                                   state.unsafeReason));
                deployPhase_->setTextColor(theme::error());
                setTextIfChanged(deployStatus_, "");
            } else if (state.phase == SwitchDeployPhase::Cancelled) {
                setVisibilityIfChanged(deployProgress_, brls::Visibility::GONE);
                setTextIfChanged(deployPhase_,
                                 tr("pipensx/deploy/cancelled"));
                setTextIfChanged(deployStatus_, "");
            }
        } else if (availabilityLoaded_ && copyAvailable_) {
            showReceiptState();
        }
        if (taskReadyForSwitchDeploy(task) && !availabilityLoaded_ &&
            !availabilityLoading_)
            loadDeployAvailability();
    }

    void popOnce() {
        if (popped_)
            return;
        popped_ = true;
        timer_.stop();
        brls::Application::popActivity();
    }

    brls::View* firstVisibleActionButtonExcluding(
        brls::Button* skipA = nullptr, brls::Button* skipB = nullptr) const {
        brls::Button* const buttons[] = {
            pauseButton_, verifyButton_, removeButton_, detailsButton_,
            filesButton_, instructionButton_, copyButton_, autorunButton_,
            retroCancelButton_};
        for (brls::Button* button : buttons) {
            if (button && button != skipA && button != skipB &&
                button->getVisibility() == brls::Visibility::VISIBLE &&
                button->isFocusable())
                return button;
        }
        return removeButton_;
    }

    brls::View* firstVisibleActionButton() const {
        return firstVisibleActionButtonExcluding();
    }

    void syncActionButtonSpacingAndFocus() {
        brls::Button* const buttons[9] = {
            pauseButton_, verifyButton_, removeButton_, detailsButton_,
            filesButton_, instructionButton_, copyButton_, autorunButton_,
            retroCancelButton_};
        int lastVisible = -1;
        for (int i = 0; i < 9; ++i) {
            if (buttons[i] &&
                buttons[i]->getVisibility() == brls::Visibility::VISIBLE)
                lastVisible = i;
        }
        for (int i = 0; i < 9; ++i) {
            brls::Button* button = buttons[i];
            if (!button)
                continue;
            const bool visible =
                button->getVisibility() == brls::Visibility::VISIBLE;
            const float wantMargin = (visible && i != lastVisible) ? 10.0f : 0.0f;
            if (actionButtonMarginBottom_[i] != wantMargin) {
                actionButtonMarginBottom_[i] = wantMargin;
                button->setMarginBottom(wantMargin);
            }
        }

        brls::View* focused = brls::Application::getCurrentFocus();
        for (brls::Button* button : buttons) {
            if (focused == button &&
                (button->getVisibility() != brls::Visibility::VISIBLE ||
                 !button->isFocusable())) {
                brls::Application::giveFocus(firstVisibleActionButton());
                break;
            }
        }
    }

    void refresh() {
        if (popped_)
            return;
        std::string persistenceError;
        if (manager_->takePersistenceError(persistenceError))
            brls::Application::notify(persistenceError);
        const DownloadTask* task = currentTask();
        if (!task) {
            popOnce();
            return;
        }
        if (frameTitle_ != task->name) {
            frameTitle_ = task->name;
            frame_->setTitle(frameTitle_);
        }
        const bool installing = task->status == DownloadStatus::Installing ||
                                task->status == DownloadStatus::Committing;
        const bool fetching = task->status == DownloadStatus::Fetching;
        const SwitchDeploySnapshot deployState =
            deploy_ ? deploy_->snapshot() : SwitchDeploySnapshot{};
        const bool deploying =
            deployState.active() && deployState.taskId == taskId_;
        if (!cachedTaskFlagsValid_ || cachedTaskFlagsStatus_ != task->status) {
            cachedTaskFlagsStatus_ = task->status;
            cachedIsRetro_ =
                manager_ && isRetroDownloadTask(manager_->rootPath(), taskId_);
            cachedHasPortOrArchive_ =
                manager_ && !cachedIsRetro_ &&
                task->status == DownloadStatus::Completed &&
                (task->mode == TransferMode::DownloadOnly ||
                 task->mode == TransferMode::PortInstall) &&
                taskHasPortOrArchiveFiles(manager_->rootPath(), *task);
            cachedTaskFlagsValid_ = true;
        }
        const bool isRetro = cachedIsRetro_;
        const RetroAutoPrepareSnapshot retroPrep =
            isRetro ? retroAutoPrepareSnapshot(taskId_) : RetroAutoPrepareSnapshot{};
        const bool retroPreparing = isRetro && retroPrep.active;
        const bool screenModeActive = downloadPowerActive(task->status) ||
            deploying || retroPrep.active;
        setTextIfChanged(screenMode_, screenModeActive
            ? tr(settings_ && settings_->get().blankScreenDuringTransfers
                     ? "pipensx/downloads/screen_indicator_off"
                     : "pipensx/downloads/screen_indicator_on")
            : std::string());
        setVisibilityIfChanged(screenMode_, screenModeActive
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        if (deploying) {
            const char* phaseKey =
                deployState.phase == SwitchDeployPhase::Preparing
                    ? "pipensx/deploy/phase_preparing"
                    : deployState.phase == SwitchDeployPhase::Extracting
                          ? "pipensx/deploy/phase_extracting"
                          : deployState.phase ==
                                    SwitchDeployPhase::CommittingPackage
                                ? "pipensx/downloads/status_committing"
                                : deployState.phase ==
                                          SwitchDeployPhase::InstallingPackages
                                      ? "pipensx/downloads/status_installing"
                                      : "pipensx/deploy/phase_copying";
            setTextIfChanged(status_, tr("pipensx/downloads/status_line",
                                         tr(phaseKey)));
            status_->setTextColor(theme::accent());
        } else if (retroPreparing) {
            const char* retroPhaseKey = retroPrep.cancelling
                ? "pipensx/retro/prepare_cancelling"
                : retroPrep.creatingForwarder
                      ? "pipensx/retro/home_working"
                      : retroPrep.installingEmulator
                            ? "pipensx/retro/installing"
                            : "pipensx/retro/preparing";
            setTextIfChanged(status_, tr("pipensx/downloads/status_line",
                                         tr(retroPhaseKey)));
            status_->setTextColor(theme::accent());
        } else if (isRetro && retroPrep.cancelled) {
            setTextIfChanged(status_, tr("pipensx/downloads/status_line",
                                         tr("pipensx/retro/prepare_cancelled")));
            status_->setTextColor(theme::textSecondary());
        } else if (isRetro && retroPrep.failed) {
            setTextIfChanged(status_, tr("pipensx/downloads/status_line",
                                         tr("pipensx/retro/preparation_failed",
                                            retroPrep.error)));
            status_->setTextColor(theme::error());
        } else {
            setTextIfChanged(status_, tr("pipensx/downloads/status_line",
                                         taskStatusText(*task)));
            status_->setTextColor(statusColor(task->status));
        }

        float progress;
        uint64_t doneBytes = 0;
        uint64_t totalBytes = 0;
        if (deploying) {
            progress = deployState.totalBytes
                ? std::min(1.0f, static_cast<float>(deployState.bytesCopied) /
                                     static_cast<float>(deployState.totalBytes))
                : 0.0f;
            doneBytes = deployState.bytesCopied;
            totalBytes = deployState.totalBytes;
        } else if (retroPreparing && retroPrep.totalBytes > 0) {
            progress = std::min(1.0f, static_cast<float>(retroPrep.doneBytes) /
                                          static_cast<float>(retroPrep.totalBytes));
            doneBytes = retroPrep.doneBytes;
            totalBytes = retroPrep.totalBytes;
        } else if (fetching) {
            progress = std::clamp(static_cast<float>(task->fetchProgress),
                                  0.0f, 1.0f);
            totalBytes = task->totalBytes;
            doneBytes = totalBytes
                ? static_cast<uint64_t>(static_cast<double>(totalBytes) *
                                       task->fetchProgress)
                : 0;
        } else {
            if (task->mode == TransferMode::StreamInstall)
                progress = streamInstallProgressOf(*task);
            else if (installing)
                progress = installProgressOf(*task);
            else
                progress = progressOf(*task);
            if (installing) {
                doneBytes = task->installedBytes;
                totalBytes = task->installTotalBytes;
            } else {
                const auto wanted = downloadProgressBytes(*task);
                doneBytes = wanted.first;
                totalBytes = wanted.second;
            }
        }
        const RecoveryAccount account = task ? recoveryAccountOf(*task)
                                             : RecoveryAccount{};
        if (task && !deploying && !fetching && account.verifyingSaved &&
            account.downloadTotalBytes) {
            progress = std::min(
                1.0f, static_cast<float>(account.downloadedBytes) /
                          static_cast<float>(account.downloadTotalBytes));
            doneBytes = account.downloadedBytes;
            totalBytes = account.downloadTotalBytes;
        }
        const bool finished = finishedDownloadStatus(task->status) && !deploying && !retroPreparing;
        speedCard_->setVisibility((finished || retroPreparing) ? brls::Visibility::GONE
                                                               : brls::Visibility::VISIBLE);
        progressBar_->setVisibility(finished ? brls::Visibility::GONE
                                             : brls::Visibility::VISIBLE);
        progressBar_->setProgress(progress);
        uint64_t displayDone = doneBytes;
        uint64_t displayTotal = totalBytes;
        if (task && !deploying && !retroPreparing && !fetching &&
            account.showDownloaded && account.downloadTotalBytes > 0) {
            displayDone = account.downloadedBytes;
            displayTotal = account.downloadTotalBytes;
        }
        setTextIfChanged(progress_, displayTotal > 0
            ? formatBytes(displayDone) + " / " + formatBytes(displayTotal)
            : std::to_string(percentOf(progress)) + "%");
        const bool direct = task->source == TaskSource::Torrent;
        const bool showSpeedCard = !finished && !retroPreparing;
        const bool showSwitchFiles = !isRetro && deploy_ != nullptr &&
            ((deployState.active() && deployState.taskId == taskId_) ||
             copyAvailable_ || installed_);
        const bool hasCollapsibleDetails =
            showSpeedCard && (direct || showSwitchFiles);
        const bool expanded = !hasCollapsibleDetails || showDetails_;
        const bool quietTransfer = recoveryTransferQuiet(task->status);
        const RecoveryNotice notice = recoveryNotice(account, quietTransfer);
        const bool showRecoveryNotice =
            !deploying && !retroPreparing &&
            notice != RecoveryNotice::None &&
            !(quietTransfer && notice == RecoveryNotice::RereadPackage);
        const std::string recoveryText = showRecoveryNotice
            ? recoveryWorkText(*task)
            : std::string();
        setTextIfChanged(recovery_, recoveryText);
        recovery_->setVisibility(!recoveryText.empty()
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);

        const uint64_t now = now_ms();
        std::string eta;
        if (auto seconds = taskEtaSeconds(*task, now))
            eta = formatEtaSeconds(*seconds);
        setTextIfChanged(eta_, eta.empty()
                                   ? std::string()
                                   : tr("pipensx/downloads/eta_line", eta));
        eta_->setVisibility(!eta.empty()
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);

        std::string packageLine;
        if (fetching) {
            packageLine = tr("pipensx/downloads/cell_fetching",
                             percentOf(progress));
        } else if ((task->mode == TransferMode::StreamInstall ||
                    task->mode == TransferMode::PortInstall) &&
                   task->packageCount) {
            const bool hasCurrent = !task->currentPackage.empty() &&
                                    task->packagesInstalled < task->packageCount;
            packageLine = hasCurrent
                ? tr("pipensx/downloads/package_of",
                     task->packagesInstalled + 1, task->packageCount)
                : tr("pipensx/downloads/packages_installed",
                     task->packagesInstalled, task->packageCount);
            if (!task->currentPackage.empty())
                packageLine += " · " + task->currentPackage;
        } else if (!task->currentPackage.empty()) {
            packageLine = task->currentPackage;
        }
        setTextIfChanged(package_, packageLine);
        package_->setVisibility(!packageLine.empty()
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);

        recordSpeedSample(*task, now);
        setTextIfChanged(downloadSpeed_,
                          tr("pipensx/downloads/speed_download",
                             formatSpeed(task->speedBytesPerSecond)));
        if (task->seeding || task->uploadedBytes ||
            (expanded && task->seedCacheBytes)) {
            uploadStats_->setVisibility(brls::Visibility::VISIBLE);
            setTextIfChanged(uploadStats_, tr("pipensx/seeding/stats",
                formatSpeed(task->uploadSpeedBytesPerSecond), formatBytes(task->uploadedBytes)) +
                (expanded && task->seedCacheBytes
                    ? " · RAM " + formatBytes(task->seedCacheBytes) : ""));
            if (task->seeding)
                setTextIfChanged(status_, tr("pipensx/seeding/status"));
        } else uploadStats_->setVisibility(brls::Visibility::GONE);
        const uint64_t installSpeed = currentInstallSpeed(*task, now);
        if (task->mode == TransferMode::StreamInstall ||
            task->mode == TransferMode::PortInstall) {
            installSpeedItem_->setVisibility(brls::Visibility::VISIBLE);
            setTextIfChanged(installSpeed_,
                             tr("pipensx/downloads/speed_install",
                                formatSpeed(installSpeed)));
        } else {
            setVisibilityIfChanged(installSpeedItem_, brls::Visibility::GONE);
        }
        setVisibilityIfChanged(networkCard_, expanded && direct
            ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        setActionVisible(detailsButton_, hasCollapsibleDetails);
        setTextIfChanged(detailsButton_, tr(showDetails_
            ? "pipensx/downloads/hide_details" : "pipensx/common/details"));
        if (direct) {
            setTextIfChanged(peers_, tr("pipensx/downloads/peers_line",
                                        task->peers, task->dhtGood,
                                        task->dhtDubious));
            setTextIfChanged(pieces_,
                             tr("pipensx/downloads/pieces_line",
                                task->piecesDone, task->piecesTotal,
                                task->piecesVerified));
            const TorrentHealth health = torrentHealth(*task, now);
            setTextIfChanged(health_, healthText(health));
            health_->setTextColor(healthColor(health));
        }
        setTextIfChanged(error_,
                         task->error.empty()
                             ? std::string()
                              : tr("pipensx/downloads/error_line", task->error));

        refreshDeploy(*task);

        updateButtons(*task);
    }

    void updateButtons(const DownloadTask& task) {
        const SwitchDeploySnapshot deploy = deploy_ ? deploy_->snapshot()
                                                     : SwitchDeploySnapshot{};
        const bool isRetro = cachedIsRetro_;
        const RetroAutoPrepareSnapshot retroPrep =
            isRetro ? retroAutoPrepareSnapshot(task.id) : RetroAutoPrepareSnapshot{};
        const bool leased = (deploy.active() && deploy.taskId == taskId_) ||
                            retroPrep.active ||
                            (manager_ && manager_->externalDeployTaskId() == taskId_);
        const TaskCapabilities caps = taskCapabilities(task, leased);
        const bool resumable = task.status == DownloadStatus::Paused ||
                               task.status == DownloadStatus::Error;
        setTextIfChanged(pauseButton_, resumable ? tr("pipensx/common/resume")
                                                 : tr("pipensx/common/pause"));
        setActionVisible(pauseButton_, caps.pause.allowed || caps.resume.allowed);
        setActionVisible(verifyButton_, caps.verify.allowed);
        setButtonAvailable(pauseButton_,
                           caps.pause.allowed || caps.resume.allowed);
        setButtonAvailable(verifyButton_, caps.verify.allowed);
        setButtonAvailable(removeButton_, caps.remove.allowed);
        const bool busyElsewhere = deploy.active() && deploy.taskId != taskId_;
        const bool packageBusy =
            !leased &&
            (task.status == DownloadStatus::Installing ||
             task.status == DownloadStatus::Committing);
        const bool showSwitchFiles = !isRetro && deploy_ != nullptr &&
            ((deploy.active() && deploy.taskId == taskId_) || copyAvailable_ ||
             installed_);
        setSwitchFilesVisible(showSwitchFiles);
        setButtonAvailable(filesButton_, showSwitchFiles);
        const bool showInstruction = cachedHasPortOrArchive_;
        setActionVisible(instructionButton_, showInstruction);
        setButtonAvailable(instructionButton_, showInstruction);

        const bool showAutorun =
            task.mode == TransferMode::AutoRunInstall &&
            task.status == DownloadStatus::Completed;
        setActionVisible(autorunButton_, showAutorun);
        setButtonAvailable(autorunButton_, showAutorun);
        const bool showRetroCancel = isRetro && retroPrep.active;
        setActionVisible(retroCancelButton_, showRetroCancel);
        setTextIfChanged(retroCancelButton_,
                         tr(retroPrep.cancelling ? "pipensx/retro/prepare_cancelling"
                                                 : "pipensx/retro/prepare_cancel"));
        setButtonAvailable(retroCancelButton_, showRetroCancel && !retroPrep.cancelling);
        syncActionButtonSpacingAndFocus();
        const bool copyEnabled = showSwitchFiles && !installed_ &&
            ((deploy.active() && deploy.taskId == taskId_) ||
             (copyAvailable_ && !busyElsewhere && !packageBusy));
        setButtonAvailable(copyButton_, copyEnabled);
        if (leased) {
            setTextIfChanged(copyButton_, tr("pipensx/deploy/cancel"));
        } else if (installed_) {
            setTextIfChanged(copyButton_, tr("pipensx/deploy/installed"));
        } else if (busyElsewhere || packageBusy) {
            setTextIfChanged(copyButton_, tr("pipensx/deploy/problem_busy"));
        } else {
            setTextIfChanged(copyButton_, tr("pipensx/deploy/install_port"));
        }
    }

    void setButtonAvailable(brls::Button* button, bool available) {
        if (!button)
            return;
        auto it = buttonAvailableCache_.find(button);
        if (it != buttonAvailableCache_.end() && it->second == available)
            return;
        buttonAvailableCache_[button] = available;
        button->setState(available ? brls::ButtonState::ENABLED
                                   : brls::ButtonState::DISABLED);
        button->setAlpha(available ? 1.0f : 0.32f);
    }

    static void appendSpeedSample(std::vector<uint64_t>& samples,
                                  uint64_t value) {
        constexpr size_t kMaxSpeedSamples = 60;
        if (samples.size() == kMaxSpeedSamples)
            samples.erase(samples.begin());
        samples.push_back(value);
    }

    void recordSpeedSample(const DownloadTask& task, uint64_t now) {
        appendSpeedSample(downloadSpeedSamples_, task.speedBytesPerSecond);

        if (task.mode == TransferMode::StreamInstall ||
            task.mode == TransferMode::PortInstall) {
            appendSpeedSample(installSpeedSamples_,
                              currentInstallSpeed(task, now));
        } else {
            installSpeedSamples_.clear();
        }

        speedGraph_->setSamples(downloadSpeedSamples_, installSpeedSamples_);
    }

    void openRemoveDialog() {
        auto* dialog = new brls::Dialog(
            tr("pipensx/downloads/remove_question"));
        auto alive = alive_;
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->addButton(tr("pipensx/downloads/remove_task_only"),
                          [this, alive] {
            if (!alive->load() || popped_)
                return;
            std::string error;
            if (!manager_->remove(taskId_, false, error))
                brls::Application::notify(error);
            else
                popOnce();
        });
        dialog->addButton(tr("pipensx/downloads/remove_task_and_files"),
                          [this, alive] {
            if (!alive->load() || popped_)
                return;
            DownloadManager* manager = manager_;
            const std::string taskId = taskId_;
            brls::async([this, alive, manager, taskId] {
                std::string error;
                const bool ok = manager->remove(taskId, true, error);
                brls::sync([this, alive, ok, error] {
                    if (!alive->load())
                        return;
                    if (!ok)
                        brls::Application::notify(error);
                    else
                        popOnce();
                });
            });
        });
        dialog->open();
    }

    std::string taskId_;
    DownloadManager* manager_;
    SwitchDeployService* deploy_;
    AppSettings* settings_;
    brls::Label* screenMode_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::string frameTitle_;
    brls::AppletFrame* frame_;
    brls::Label* status_;
    brls::Button* pauseButton_;
    brls::Button* verifyButton_;
    brls::Button* removeButton_;
    brls::Button* detailsButton_;
    bool showDetails_ = false;
    bool popped_ = false;
    brls::Box* speedCard_;
    ProgressBar* progressBar_;
    brls::Label* progress_;
    brls::Label* package_;
    brls::Label* recovery_;
    brls::Label* eta_;
    brls::Label* downloadSpeed_;
    brls::Label* uploadStats_;
    brls::Label* installSpeed_;
    brls::Box* installSpeedItem_;
    SpeedGraphView* speedGraph_;
    brls::Box* networkCard_;
    brls::Label* peers_;
    brls::Label* pieces_;
    brls::Label* health_;
    brls::Box* filesCard_;
    brls::Label* filesSummary_;
    brls::Label* deployPhase_;
    brls::Label* deployStatus_;
    ProgressBar* deployProgress_;
    brls::Button* filesButton_;
    brls::Button* copyButton_;
    brls::Button* autorunButton_;
    brls::Button* retroCancelButton_;
    brls::Button* instructionButton_;
    brls::Label* error_;
    brls::RepeatingTimer timer_;
    bool availabilityLoaded_ = false;
    bool availabilityLoading_ = false;
    bool copyAvailable_ = false;
    bool installed_ = false;
    bool receiptChecked_ = false;
    bool receiptLoading_ = false;
    bool cachedTaskFlagsValid_ = false;
    bool cachedIsRetro_ = false;
    bool cachedHasPortOrArchive_ = false;
    DownloadStatus cachedTaskFlagsStatus_ = DownloadStatus::Queued;
    float actionButtonMarginBottom_[9] = {-1.0f, -1.0f, -1.0f, -1.0f,
                                          -1.0f, -1.0f, -1.0f, -1.0f, -1.0f};
    std::unordered_map<brls::Button*, bool> buttonAvailableCache_;
    SwitchDeployReceiptState receiptState_ = SwitchDeployReceiptState::None;
    std::vector<DownloadTask> cache_;
    std::vector<uint64_t> downloadSpeedSamples_;
    std::vector<uint64_t> installSpeedSamples_;
};

}  // namespace pipensx::ui
