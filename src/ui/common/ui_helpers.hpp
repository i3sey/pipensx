#pragma once

#include <switch.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

#include <borealis.hpp>
#include <borealis/views/hint.hpp>

extern "C" {
#include "core/util.h"
}
#include "app/app_settings.hpp"
#include "app/native_install_service.hpp"
#include "app/catalog_service.hpp"
#include "app/catalog_urls.hpp"
#include "app/download_manager.hpp"
#include "app/switch_clock_sync.hpp"
#include "app/task_actions.hpp"
#include "app/game_metadata_service.hpp"
#include "app/installed_title_service.hpp"
#include "install/install_backend.hpp"
#include "install/package_stream.hpp"
#include "platform/switch_crashlog.h"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

inline pipensx::install::InstallStorageTarget installTargetFor(InstallLocation value) {
    return value == InstallLocation::SystemMemory
               ? pipensx::install::InstallStorageTarget::Nand
               : pipensx::install::InstallStorageTarget::SdCard;
}

inline pipensx::install::NcaVerifyMode ncaVerifyModeFor(NcaVerificationMode value) {
    switch (value) {
        case NcaVerificationMode::Off:
            return pipensx::install::NcaVerifyMode::Off;
        case NcaVerificationMode::Warn:
            return pipensx::install::NcaVerifyMode::Warn;
        case NcaVerificationMode::Block:
            return pipensx::install::NcaVerifyMode::Block;
    }
    return pipensx::install::NcaVerifyMode::Warn;
}

inline std::string installDestinationLabel(
    pipensx::install::InstallStorageTarget target) {
    return target == pipensx::install::InstallStorageTarget::Nand
               ? tr("pipensx/settings/install_nand")
               : tr("pipensx/settings/install_sd");
}

inline std::string storageMeterHeader(
    pipensx::install::InstallStorageTarget target) {
    return target == pipensx::install::InstallStorageTarget::Nand
               ? tr("pipensx/settings/install_nand")
               : tr("pipensx/torrent/sd_card");
}

inline std::atomic<uint32_t> gCatalogTempSerial{0};
inline std::atomic<bool> gUiShuttingDown{false};

// BUG-104: Mirror preference for community collections follows the active
// RU/Global catalog source/locale so RU users hit jsDelivr -> GitLab first.
inline bool shouldPreferRuCollectionsMirror(const AppSettingsData& vals,
                                            const std::string& appLocale) {
    if (vals.catalogSourceUrl == kCatalogGitLabBaseUrl ||
        vals.catalogSourceUrl == kCatalogGitVerseBaseUrl)
        return true;
    const std::string eff = effectiveCatalogSourceUrl(
        vals.catalogSourceUrl, vals.language, appLocale);
    return eff.find("RU_catalog.json") != std::string::npos ||
           eff.rfind(kCatalogGitLabBaseUrl, 0) == 0 ||
           eff.rfind(kCatalogGitVerseBaseUrl, 0) == 0;
}

// BUG-112 (#143): Actionable SSL / NetworkSystemClock diagnostic dialog with
// an async one-button NTP sync action that updates TimeType_NetworkSystemClock
// without ever disabling TLS certificate verification.
inline void showSslClockFixDialog(const std::string& /*errorDetail*/,
                                  std::function<void()> onRetry = {}) {
    const SwitchClockSnapshot snap = pipensx::querySwitchClockSnapshot();
    const std::string summary = pipensx::formatClockDiagnosticSummary(snap);
    std::string body = tr("pipensx/catalog/tls_cert_hint");
    if (!summary.empty()) {
        body += "\n\n";
        body += summary;
    }

    auto* box = new brls::Box(brls::Axis::COLUMN);
    box->setMaxWidth(640);
    box->setAlignSelf(brls::AlignSelf::CENTER);
    box->setPadding(
        brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
        brls::Application::getStyle()["brls/dialog/paddingLeftRight"],
        brls::Application::getStyle()["brls/dialog/paddingTopBottom"],
        brls::Application::getStyle()["brls/dialog/paddingLeftRight"]);
    auto* label = new brls::Label();
    label->setFontSize(theme::kFontSmall);
    label->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    label->setSingleLine(false);
    label->setText(body);
    box->addView(label);

    auto* dlg = new brls::Dialog(box);
    dlg->addButton(tr("pipensx/common/close"), [] {});
    dlg->addButton(tr("pipensx/network/sync_clock_ntp"),
                   [onRetry = std::move(onRetry)]() mutable {
                       brls::Application::notify(
                           tr("pipensx/network/syncing_clock"));
                       brls::async([onRetry = std::move(onRetry)]() mutable {
                           const NtpSyncResult res =
                               pipensx::syncSwitchNetworkClockNtp();
                           brls::sync([res, onRetry = std::move(onRetry)] {
                               if (gUiShuttingDown.load(
                                       std::memory_order_relaxed))
                                   return;
                               if (res.ok) {
                                   brls::Application::notify(
                                       tr("pipensx/network/sync_clock_ok",
                                          res.formattedUtc, res.server));
                                   if (onRetry)
                                       onRetry();
                               } else {
                                   brls::Application::notify(
                                       tr("pipensx/network/sync_clock_failed",
                                          res.error.empty()
                                              ? tr("pipensx/common/unknown")
                                              : res.error));
                               }
                           });
                       });
                   });
    dlg->open();
}
inline constexpr const char* TelemetryFlagPath =
    "sdmc:/switch/pipensx/throughput_telemetry.enabled";
inline constexpr const char* SettingsPath =
    "sdmc:/switch/pipensx/settings.json";
inline constexpr const char* LogPath =
    "sdmc:/switch/pipensx/pipensx.log";

// Point borealis at the log handle log_init() already owns. Opening the path
// a second time looks like it works on PC and writes nothing on the Switch,
// whose filesystem refuses to hand out a second handle on a file this process
// already has open - which silently dropped every borealis line on device.
inline void openBorealisLog() {
    if (FILE* file = log_file()) {
        brls::Logger::setLogOutput(file);
        // INFO, not DEBUG: borealis logs every focus move, cell recycle and
        // input token at DEBUG, which was 91% of a real session's log once
        // these lines started reaching the file at all - and it crowds the
        // app's own events out of a bug report, which only carries a few KB.
        brls::Logger::setLogLevel(brls::LogLevel::LOG_INFO);
    }
}

inline bool clearApplicationLog() {
    // log_clear() truncates in place and keeps the handle, so borealis' output
    // target stays valid across the clear.
    return log_clear() != 0;
}

inline std::string readApplicationLogTail(std::size_t maxBytes) {
    if (!maxBytes)
        return {};
    std::string tail(maxBytes, '\0');
    tail.resize(log_read_tail(tail.data(), maxBytes));
    return tail;
}

inline void startupStage(const char* stage) {
    switch_crashlog_stage(stage);
    log_msg("[startup] %s\n", stage);
}

// Build, firmware, storage and library state at one instant. Logged as a
// "[diagnostic] schema=1 ... [system]" line, and shown as-is on the bug-report
// screen so a reporter can read the essentials out loud without a decoder.
struct SystemSnapshot {
    uint32_t hos;
    int operationMode;
    bool telemetry;
    size_t catalog;
    size_t metadata;
    size_t installed;
    size_t active;
    size_t errors;
    uint64_t freeBytes;
};

inline SystemSnapshot captureSystemSnapshot(DownloadManager* manager,
                                            CatalogService* catalog,
                                            GameMetadataService* metadata,
                                            InstalledTitleService* installed) {
    SystemSnapshot snapshot{};
    for (const DownloadTask& task : manager->snapshotUi()) {
        if (task.status == DownloadStatus::Error)
            ++snapshot.errors;
        else if (task.status != DownloadStatus::Completed &&
                 task.status != DownloadStatus::Installed &&
                 task.status != DownloadStatus::Paused)
            ++snapshot.active;
    }
    struct statvfs storage {};
    if (statvfs("sdmc:/", &storage) == 0)
        snapshot.freeBytes = static_cast<uint64_t>(storage.f_bavail) *
                             static_cast<uint64_t>(storage.f_frsize);
    snapshot.hos = hosversionGet();
    snapshot.operationMode = static_cast<int>(appletGetOperationMode());
    snapshot.telemetry = telemetry_enabled() != 0;
    snapshot.catalog = catalog->entries().size();
    snapshot.metadata = metadata->size();
    snapshot.installed = installed->titles().size();
    return snapshot;
}

// Write one snapshot line into the log. Shared by Advanced's "Capture
// snapshot" action and the bug-report screen (which reads it straight back out
// of the log tail it encodes). diagnostic_snapshot() flushes to disk on its own.
inline SystemSnapshot writeSystemSnapshot(DownloadManager* manager,
                                          CatalogService* catalog,
                                          GameMetadataService* metadata,
                                          InstalledTitleService* installed,
                                          const char* tag) {
    SystemSnapshot snapshot =
        captureSystemSnapshot(manager, catalog, metadata, installed);
    diagnostic_snapshot("system", tag,
        "version=%s hos=%u.%u.%u operation_mode=%d telemetry=%d "
        "catalog=%zu metadata=%zu installed=%zu active=%zu errors=%zu "
        "sd_free_bytes=%llu",
        PIPENSX_VERSION, HOSVER_MAJOR(snapshot.hos),
        HOSVER_MINOR(snapshot.hos), HOSVER_MICRO(snapshot.hos),
        snapshot.operationMode, snapshot.telemetry ? 1 : 0, snapshot.catalog,
        snapshot.metadata, snapshot.installed, snapshot.active,
        snapshot.errors,
        static_cast<unsigned long long>(snapshot.freeBytes));
    return snapshot;
}

inline bool isApplicationMode() {
    AppletType type = appletGetAppletType();
    return type == AppletType_Application ||
           type == AppletType_SystemApplication;
}

inline bool& eshopAppletModeFlag() {
    static bool enabled = false;
    return enabled;
}

inline bool isEshopAppletMode() {
    return eshopAppletModeFlag();
}

inline void setEshopAppletMode(bool enabled) {
    eshopAppletModeFlag() = enabled;
}

inline void requestReturnToHome() {
#ifdef __SWITCH__
    if (!isApplicationMode())
        appletRequestExitToSelf();
#endif
    brls::Application::quit();
}

inline void showFullAppOnlyDialog() {
    auto* dlg = new brls::Dialog(tr("pipensx/eshop/full_app_only_body"));
    dlg->addButton(tr("pipensx/common/ok"), [] {});
    if (isEshopAppletMode()) {
        dlg->addButton(tr("pipensx/eshop/go_home"), [] {
            requestReturnToHome();
        });
    }
    dlg->open();
}

inline void showNativeHandoffStartedDialog(bool updateOnly) {
    const std::string msg = tr(
        updateOnly ? "pipensx/native_install/handoff_update_started"
                   : "pipensx/native_install/handoff_install_started");
    auto* dlg = new brls::Dialog(msg);
    if (isEshopAppletMode()) {
        dlg->addButton(tr("pipensx/eshop/continue_browsing"), [] {});
        dlg->addButton(tr("pipensx/eshop/go_home"), [] {
            requestReturnToHome();
        });
    } else {
        dlg->addButton(tr("pipensx/common/ok"), [] {});
    }
    dlg->open();
}

inline void showApplicationModeRequired() {
    consoleInit(nullptr);
    std::printf("\npipensx requires application mode.\n\n");
    std::printf("Press HOME for exit.\n");
    std::printf("After that, hold R while launching a game.\n");
    std::printf("Keep holding R until hbmenu opens, then start pipensx.\n\n");
    std::printf("Album applet mode does not provide enough memory and\n");
    std::printf("network sessions for the GUI torrent client.\n\n");
    consoleUpdate(nullptr);

    while (appletMainLoop()) {
        svcSleepThread(100000000ULL);
    }
    consoleExit(nullptr);
}

// brls::RecyclerFrame culls cells against getVisibleFrame(), whose origin is
// the frame's offset inside its PARENT (ScrollingFrame::getVisibleFrame ->
// getLocalFrame), while cell positions are relative to the content top
// (RecyclerFrame::addCellAt accumulates y from 0). A recycler that is not its
// parent's first child therefore blanks the top N px of its own viewport, and
// because getNextCellFocus() can only focus a *rendered* cell, those rows drop
// out of gamepad navigation entirely. Being the sole child of a bare box pins
// that offset to 0. Keep the host padding/margin/border-free. Drop this the day
// borealis fixes getVisibleFrame().
inline brls::Box* recyclerHost(brls::RecyclerFrame* recycler) {
    auto* host = new brls::Box(brls::Axis::COLUMN);
    host->setGrow(1);
    host->addView(recycler);
    return host;
}

inline bool viewContains(brls::View* root, brls::View* needle) {
    for (brls::View* view = needle; view; view = view->getParent())
        if (view == root)
            return true;
    return false;
}

// Dialog / preview / details sit on the activity stack above the root tab.
// Reloading a recycler while an overlay owns focus frees cells that Borealis
// still keeps on focusStack — dismiss then UAF in giveFocus/onFocusLost.
inline bool activityStackHasOverlay() {
    return brls::Application::getActivitiesStack().size() > 1;
}

inline bool activityStackHasOverlay(brls::View* view) {
    const auto stack = brls::Application::getActivitiesStack();
    if (stack.empty())
        return false;
    if (view) {
        if (brls::Activity* parent = view->getParentActivity())
            return stack.back() != parent;
        return false;
    }
    return stack.size() > 1;
}

// The cells currently on screen — enough to repaint a row in place instead of
// paying a full reloadData(), which recycles every cell, snaps the scroll to 0
// and re-homes focus.
//
// RecyclerFrame keeps its cells in the content box it hands to
// setContentView(), but that is not the frame's only child: ScrollingFrame's
// constructor adds the scrolling indicator first. Which of the two ends up at
// index 0 falls out of Box::addView positioning by *yoga* child count while
// both views are detached — too subtle to depend on, so scan every child
// instead of assuming a slot.
template <typename Cell>
std::vector<Cell*> visibleCells(brls::RecyclerFrame* recycler) {
    std::vector<Cell*> cells;
    if (!recycler)
        return cells;
    for (brls::View* child : recycler->getChildren()) {
        auto* box = dynamic_cast<brls::Box*>(child);
        if (!box)
            continue;
        for (brls::View* view : box->getChildren()) {
            if (auto* cell = dynamic_cast<Cell*>(view))
                cells.push_back(cell);
        }
    }
    return cells;
}

// Timer-driven refresh paths re-set most of their labels with unchanged text
// every tick. Label::setText always invalidates, which schedules a Yoga
// re-layout plus a nanovg text re-measure — so compare first and skip the
// no-op sets.
inline void setVisibilityIfChanged(brls::View* view, brls::Visibility want) {
    if (view && view->getVisibility() != want)
        view->setVisibility(want);
}

inline void setTextIfChanged(brls::Label* label, const std::string& text) {
    if (!label)
        return;
    if (label->getFullText() != text)
        label->setText(text);
    const brls::Visibility want = text.empty() ? brls::Visibility::GONE
                                               : brls::Visibility::VISIBLE;
    if (label->getVisibility() != want)
        label->setVisibility(want);
}

inline void setTextIfChanged(brls::Button* button, const std::string& text) {
    if (button && button->getText() != text)
        button->setText(text);
}

inline std::string formatBytes(uint64_t bytes) {
    char buffer[32];
    fmt_bytes(buffer, sizeof(buffer), bytes);
    return buffer;
}

// fmt_bytes always prints two decimals ("118.24 GB"), which is too wide for the
// narrow sidebar column. Same units, no fraction.
inline std::string formatBytesShort(uint64_t bytes) {
    char buffer[32];
    if (bytes >= 1024ULL * 1024 * 1024)
        std::snprintf(buffer, sizeof(buffer), "%.0f GB",
                      bytes / (1024.0 * 1024 * 1024));
    else if (bytes >= 1024ULL * 1024)
        std::snprintf(buffer, sizeof(buffer), "%.0f MB",
                      bytes / (1024.0 * 1024));
    else if (bytes >= 1024ULL)
        std::snprintf(buffer, sizeof(buffer), "%.0f KB", bytes / 1024.0);
    else
        std::snprintf(buffer, sizeof(buffer), "%llu B",
                      static_cast<unsigned long long>(bytes));
    return buffer;
}

inline std::string formatSpeed(uint64_t bytes) {
    char buffer[32];
    fmt_speed(buffer, sizeof(buffer), bytes);
    return buffer;
}

inline float progressOf(const DownloadTask& task) {
    const auto wanted = downloadProgressBytes(task);
    if (!wanted.second)
        return 0.0f;
    return std::min(1.0f, static_cast<float>(wanted.first) /
                              static_cast<float>(wanted.second));
}

inline float installProgressOf(const DownloadTask& task) {
    const float pkgFrac = task.installTotalBytes
        ? std::min(1.0f, static_cast<float>(task.installedBytes) /
                             static_cast<float>(task.installTotalBytes))
        : 0.0f;
    if (task.packageCount > 1) {
        return std::min(1.0f,
                        (static_cast<float>(task.packagesInstalled) + pkgFrac) /
                            static_cast<float>(task.packageCount));
    }
    return pkgFrac;
}

inline int percentOf(float progress) {
    return static_cast<int>(std::clamp(progress, 0.0f, 1.0f) * 100.0f);
}

inline std::string formatEtaSeconds(uint64_t seconds) {
    if (!seconds)
        return {};
    if (seconds < 60)
        return tr("pipensx/downloads/eta_seconds", seconds);

    uint64_t minutes = seconds / 60;
    if (minutes < 60)
        return tr("pipensx/downloads/eta_minutes", minutes, seconds % 60);

    uint64_t hours = minutes / 60;
    if (hours < 24)
        return tr("pipensx/downloads/eta_hours", hours, minutes % 60);

    return tr("pipensx/downloads/eta_days", hours / 24, hours % 24);
}

inline NVGcolor statusColor(DownloadStatus status) {
    switch (status) {
        case DownloadStatus::Error:
            return theme::error();
        case DownloadStatus::Completed:
        case DownloadStatus::Installed:
            return theme::success();
        case DownloadStatus::Paused:
        case DownloadStatus::Removing:
            return theme::textSecondary();
        case DownloadStatus::Queued:
        case DownloadStatus::Checking:
        case DownloadStatus::Fetching:
        case DownloadStatus::Downloading:
        case DownloadStatus::Verifying:
        case DownloadStatus::Installing:
        case DownloadStatus::Committing:
            return theme::accent();
    }
    return theme::accent();
}

// pipensx::statusName stays the English persistence/log name (it is written
// into queue.bencode); the screen reads from the locale catalog instead.
inline std::string downloadStatusLabel(DownloadStatus status) {
    switch (status) {
        case DownloadStatus::Queued:
            return tr("pipensx/downloads/status_queued");
        case DownloadStatus::Checking:
            return tr("pipensx/downloads/status_checking");
        case DownloadStatus::Fetching:
            return tr("pipensx/downloads/status_fetching");
        case DownloadStatus::Downloading:
            return tr("pipensx/downloads/status_downloading");
        case DownloadStatus::Paused:
            return tr("pipensx/downloads/status_paused");
        case DownloadStatus::Verifying:
            return tr("pipensx/downloads/status_verifying");
        case DownloadStatus::Completed:
            return tr("pipensx/downloads/status_completed");
        case DownloadStatus::Installing:
            return tr("pipensx/downloads/status_installing");
        case DownloadStatus::Committing:
            return tr("pipensx/downloads/status_committing");
        case DownloadStatus::Installed:
            return tr("pipensx/downloads/status_installed");
        case DownloadStatus::Error:
            return tr("pipensx/downloads/status_error");
        case DownloadStatus::Removing:
            return tr("pipensx/downloads/status_removing");
    }
    return tr("pipensx/common/unknown");
}

inline std::string downloadStatusLabel(const DownloadTask& task) {
    if (task.status == DownloadStatus::Paused &&
        task.error == kPauseReasonSlowSkip)
        return tr("pipensx/downloads/status_paused_slow_skip");
    if (task.status == DownloadStatus::Completed &&
        (task.mode == TransferMode::DownloadOnly ||
         task.mode == TransferMode::PortInstall))
        return tr("pipensx/downloads/status_completed_saved");
    return downloadStatusLabel(task.status);
}

inline std::string recoveryWorkText(const DownloadTask& task) {
    const RecoveryAccount account = recoveryAccountOf(task);
    switch (recoveryNotice(account, recoveryTransferQuiet(task.status))) {
        case RecoveryNotice::Verifying:
            return tr("pipensx/downloads/axis_verifying");
        case RecoveryNotice::VerifyRework:
            return tr("pipensx/downloads/recovery_verify",
                      formatBytes(account.reworkBytes),
                      formatBytes(account.savedBytes));
        case RecoveryNotice::RereadPackage:
            return tr(recoveryTransferQuiet(task.status)
                          ? "pipensx/downloads/package_processing"
                          : "pipensx/downloads/recovery_reread",
                      formatBytes(account.reworkBytes),
                      account.packagesInstalled);
        case RecoveryNotice::RefetchFile:
            return tr("pipensx/downloads/recovery_refetch",
                      formatBytes(account.reworkBytes),
                      formatBytes(account.savedBytes));
        case RecoveryNotice::Recopy:
            return tr("pipensx/downloads/recovery_recopy",
                      formatBytes(account.reworkBytes));
        case RecoveryNotice::PieceResume:
            return tr("pipensx/downloads/recovery_pieces");
        case RecoveryNotice::ByteResume:
            return tr("pipensx/downloads/recovery_byte");
        case RecoveryNotice::None:
            break;
    }
    return {};
}

inline std::string recoveryNoticeText(const DownloadTask& task) {
    std::string text = recoveryWorkText(task);
    if ((task.status == DownloadStatus::Installing ||
         task.status == DownloadStatus::Committing) &&
        task.currentPackage.size() >= 4) {
        std::string extension = task.currentPackage.substr(
            task.currentPackage.size() - 4);
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (extension == ".nsz") {
            if (!text.empty())
                text += "\n";
            text += tr("pipensx/downloads/nsz_unpack_hint");
        }
    }
    return text;
}

inline std::string recoveryAxesText(const DownloadTask& task) {
    const RecoveryAccount account = recoveryAccountOf(task);
    std::string line;
    if (account.showDownloaded)
        line = tr("pipensx/downloads/axis_downloaded",
                  formatBytes(account.downloadedBytes),
                  formatBytes(account.downloadTotalBytes));
    if (account.showInstalled) {
        if (!line.empty())
            line += "   ";
        line += tr("pipensx/downloads/axis_installed",
                   account.packagesInstalled, account.packageCount);
    }
    return line;
}

inline std::string taskStatusText(const DownloadTask& task) {
    auto withPercent = [](const std::string& label, int percent) {
        return label + " " + std::to_string(percent) + "%";
    };

    switch (task.status) {
        // Fetch progress is the provider's own cache-fill percentage, not a
        // byte count we can derive from the task.
        case DownloadStatus::Fetching:
            return withPercent(downloadStatusLabel(task.status),
                               percentOf(
                                   static_cast<float>(task.fetchProgress)));
        case DownloadStatus::Checking:
        case DownloadStatus::Verifying: {
            const RecoveryAccount account = recoveryAccountOf(task);
            if (account.verifyingSaved || account.downloadedBytes > 0)
                return tr("pipensx/downloads/axis_verifying");
            return downloadStatusLabel(task.status);
        }
        case DownloadStatus::Downloading:
            return withPercent(downloadStatusLabel(task.status),
                               percentOf(task.mode == TransferMode::StreamInstall
                                             ? streamInstallProgressOf(task)
                                             : progressOf(task)));
        case DownloadStatus::Installing:
        case DownloadStatus::Committing:
            return withPercent(downloadStatusLabel(task.status),
                               percentOf(task.mode == TransferMode::StreamInstall
                                             ? streamInstallProgressOf(task)
                                             : installProgressOf(task)));
        case DownloadStatus::Paused:
        case DownloadStatus::Error: {
            const std::string label = downloadStatusLabel(task);
            int pct = percentOf(progressOf(task));
            return pct > 0 ? withPercent(label, pct) : label;
        }
        case DownloadStatus::Completed:
            if (task.mode == TransferMode::DownloadOnly ||
                task.mode == TransferMode::PortInstall)
                return tr("pipensx/downloads/status_completed_saved");
            return downloadStatusLabel(task.status);
        case DownloadStatus::Installed:
        case DownloadStatus::Queued:
        case DownloadStatus::Removing:
            return downloadStatusLabel(task.status);
    }
    return downloadStatusLabel(task.status);
}
inline std::string placeholderLetter(const std::string& title) {
    size_t offset = 0;
    while (offset < title.size() &&
           std::isspace(static_cast<unsigned char>(title[offset])))
        ++offset;
    if (offset == title.size())
        return "?";
    const unsigned char lead = static_cast<unsigned char>(title[offset]);
    if (lead < 0x80)
        return std::string(1, static_cast<char>(std::toupper(lead)));
    if ((lead & 0xE0) == 0xC0 && offset + 1 < title.size()) {
        const unsigned char b1 = static_cast<unsigned char>(title[offset + 1]);
        if ((b1 & 0xC0) != 0x80)
            return "?";
        uint32_t cp = (static_cast<uint32_t>(lead & 0x1F) << 6) | (b1 & 0x3F);
        if ((cp >= 0x00E0 && cp <= 0x00F6) || (cp >= 0x00F8 && cp <= 0x00FE) ||
            (cp >= 0x0430 && cp <= 0x044F)) {
            cp -= 0x20;
        } else if (cp == 0x0451 || cp == 0x0454 || cp == 0x0456 ||
                   cp == 0x0457 || cp == 0x045E) {
            cp -= 0x50;
        }
        return std::string{static_cast<char>(0xC0 | (cp >> 6)),
                           static_cast<char>(0x80 | (cp & 0x3F))};
    }
    if ((lead & 0xF0) == 0xE0 && offset + 2 < title.size() &&
        (static_cast<unsigned char>(title[offset + 1]) & 0xC0) == 0x80 &&
        (static_cast<unsigned char>(title[offset + 2]) & 0xC0) == 0x80)
        return title.substr(offset, 3);
    if ((lead & 0xF8) == 0xF0 && offset + 3 < title.size() &&
        (static_cast<unsigned char>(title[offset + 1]) & 0xC0) == 0x80 &&
        (static_cast<unsigned char>(title[offset + 2]) & 0xC0) == 0x80 &&
        (static_cast<unsigned char>(title[offset + 3]) & 0xC0) == 0x80)
        return title.substr(offset, 4);
    return "?";
}

inline std::string taskActionReasonText(const std::string& reason) {
    if (reason == "leased")
        return tr("pipensx/downloads/action_leased");
    if (reason == "committing")
        return tr("pipensx/downloads/action_committing");
    if (reason == "not_pausable")
        return tr("pipensx/downloads/action_not_pausable");
    if (reason == "not_resumable")
        return tr("pipensx/downloads/action_not_resumable");
    if (reason == "not_completed")
        return tr("pipensx/downloads/action_not_completed");
    if (reason == "debrid")
        return tr("pipensx/downloads/action_debrid");
    if (reason == "not_queued")
        return tr("pipensx/downloads/action_not_queued");
    if (reason == "removing")
        return tr("pipensx/downloads/action_removing");
    if (reason == "not_found")
        return tr("pipensx/downloads/action_not_found");
    if (reason.empty())
        return tr("pipensx/downloads/action_not_pausable");
    return reason;
}

inline void setShellHintStyle(brls::View* root) {
    if (!root)
        return;
    if (auto* hints = dynamic_cast<brls::Hints*>(root))
        hints->setAddUnableAButtonAction(false);
    if (auto* box = dynamic_cast<brls::Box*>(root)) {
        for (brls::View* child : box->getChildren())
            setShellHintStyle(child);
    }
}

inline void openPortNoticeDialog(std::function<void()> onDetails = nullptr) {
    auto* dialog = new brls::Dialog(
        tr("pipensx/port_install/notice_dialog_body"));
    dialog->addButton(tr("pipensx/common/ok"), [] {});
    if (onDetails) {
        dialog->addButton(tr("pipensx/common/details"),
                          [onDetails = std::move(onDetails)] { onDetails(); });
    }
    dialog->open();
}

inline bool nativeHosAvailable(bool notify = false) {
    std::string error;
    if (checkNativeHos(error)) return true;
    if (notify) brls::Application::notify(tr("pipensx/native_install/hos_required"));
    return false;
}

inline void offerForegroundInstall(std::function<void()> install) {
    const bool ready = isApplicationMode() && !isEshopAppletMode() &&
                       pipensx::install::nczDecodeArenaCapacity() >= (128ULL << 20);
    auto* dialog = new brls::Dialog(tr(ready ? "pipensx/native_install/window_offer"
                                              : "pipensx/native_install/window_title_mode"));
    if (ready) {
        dialog->addButton(tr("pipensx/common/cancel"), [] {});
        dialog->addButton(tr("pipensx/common/install"), std::move(install));
    } else {
        dialog->addButton(tr("pipensx/common/ok"), [] {});
    }
    dialog->open();
}

inline void showNativeRamBlockedDialog(
    const std::string& freeText,
    const std::string& requiredText,
    bool memModeAlreadyEnabled,
    std::function<void()> onEnableMemMode = nullptr,
    bool ramChecked = true) {
    if (!ramChecked) {
        auto* dlg = new brls::Dialog(tr(
            "pipensx/native_install/ram_unknown_body", requiredText));
        dlg->addButton(tr("pipensx/common/ok"), [] {});
        dlg->open();
        return;
    }
    if (!memModeAlreadyEnabled && onEnableMemMode) {
        auto* dlg = new brls::Dialog(tr(
            "pipensx/native_install/ram_blocked_mem_mode_body",
            freeText, requiredText));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/native_install/btn_enable_mem_mode"),
                       [cb = std::move(onEnableMemMode)] { cb(); });
        dlg->open();
        return;
    }
    auto* dlg = new brls::Dialog(tr(
        "pipensx/native_install/ram_blocked_body", freeText, requiredText));
    dlg->addButton(tr("pipensx/common/ok"), [] {});
    dlg->open();
}
}  // namespace pipensx::ui
