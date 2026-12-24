#pragma once

#include <functional>
#include <string>

#include <borealis.hpp>

#include "app/download_source_policy.hpp"
#include "app/game_update_install.hpp"
#include "app/native_install_service.hpp"
#include "ui/i18n.hpp"

namespace pipensx::ui {

inline std::string formatInstallSourceOptionLabel(
    const InstallSourceOption& opt, bool showDeliveryMode) {
    if (opt.isEshopBackground) {
        return tr("pipensx/native_install/source_option_eshop",
                  opt.backendName);
    }
    if (showDeliveryMode) {
        return tr("pipensx/native_install/source_option_in_app",
                  opt.backendName);
    }
    return opt.backendName;
}

// BUG-096: Pre-flight HOS firmware compatibility check before starting an
// install or update. Hard-blocks when NCA keyGeneration exceeds console max
// MasterKey; warns with explicit confirmation when CNMT required_system_version
// exceeds console HOS.
inline void checkHosCompatibilityAndProceed(
    uint32_t cnmtRequiredSystemVersion,
    uint8_t ncaKeyGeneration,
    bool eshopNative,
    std::function<void()> onProceed) {
    unsigned hosMaj = 0, hosMin = 0, hosMic = 0;
    queryConsoleHosVersion(hosMaj, hosMin, hosMic);
    const HosCompatibilityResult check = evaluateHosCompatibility(
        cnmtRequiredSystemVersion, ncaKeyGeneration, hosMaj, hosMin, hosMic);

    if (check.verdict == HosCompatVerdict::Ok) {
        if (onProceed)
            onProceed();
        return;
    }

    if (check.verdict == HosCompatVerdict::BlockKeyGeneration) {
        auto* dlg = new brls::Dialog(tr("pipensx/hos/block_keygen_body",
                                        check.requiredHosText,
                                        check.consoleHosText));
        dlg->addButton(tr("pipensx/common/ok"), [] {});
        dlg->open();
        return;
    }

    // WarnCnmtVersion
    const std::string body = tr(
        eshopNative ? "pipensx/hos/warn_eshop_body"
                    : "pipensx/hos/warn_in_app_body",
        check.requiredHosText, check.consoleHosText);
    auto* dlg = new brls::Dialog(body);
    dlg->addButton(tr("pipensx/common/cancel"), [] {});
    dlg->addButton(tr("pipensx/hos/continue_anyway"),
                   [onProceed = std::move(onProceed)] {
                       if (onProceed)
                           onProceed();
                   });
    dlg->open();
}

// Handles HOS verdicts returned by NativeInstallService::handoff*() after
// preparing package metadata. Returns true if the verdict was handled with a
// dialog (so the caller should not also show a generic error toast).
inline bool handleNativeHandoffHosResult(
    const NativeHandoffResult& res,
    std::function<void()> onConfirmAnyway) {
    if (res.hosCheck.verdict == HosCompatVerdict::BlockKeyGeneration) {
        auto* dlg = new brls::Dialog(tr("pipensx/hos/block_keygen_body",
                                        res.hosCheck.requiredHosText,
                                        res.hosCheck.consoleHosText));
        dlg->addButton(tr("pipensx/common/ok"), [] {});
        dlg->open();
        return true;
    }
    if (res.hosCheck.verdict == HosCompatVerdict::WarnCnmtVersion &&
        res.needsHosConfirmation) {
        auto* dlg = new brls::Dialog(tr("pipensx/hos/warn_eshop_body",
                                        res.hosCheck.requiredHosText,
                                        res.hosCheck.consoleHosText));
        dlg->addButton(tr("pipensx/common/cancel"), [] {});
        dlg->addButton(tr("pipensx/hos/continue_anyway"),
                       [onConfirmAnyway = std::move(onConfirmAnyway)] {
                           if (onConfirmAnyway)
                               onConfirmAnyway();
                       });
        dlg->open();
        return true;
    }
    return false;
}

} // namespace pipensx::ui
