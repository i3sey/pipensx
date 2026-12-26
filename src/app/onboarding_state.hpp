#pragma once

// Pure, Borealis-free state and readiness logic for the pipensx 2.0 Native
// Background Install Setup Wizard. Kept separate from UI so every edge case
// (partial setup, skipped steps, stale sysmodule update, deferred reboot,
// setting enablement) is directly covered by PC unit tests.

#include "app_settings.hpp"
#include "native_memory.hpp"

#include <cctype>
#include <string>

namespace pipensx {

enum class NativeWizardOutcome {
    // Compatible source configured + sysmodule installed, up to date, and
    // running (no reboot needed).
    Ready,
    // Compatible source configured + sysmodule installed, and either a fresh
    // install/update/eShop/sleep change was made or the installed sysmodule is
    // not running yet in memory (deferred reboot).
    NeedsReboot,
    // Compatible source configured + sysmodule installed and running, but a
    // newer bundled sysmodule update was skipped.
    UpdateAvailable,
    // Either source or sysmodule is configured, but the other required piece
    // is still missing or skipped.
    Partial,
    // Neither a compatible source nor the sysmodule is configured.
    NotConfigured,
};

struct NativeWizardState {
    bool hasUltraNxSource = false;
    bool hasTorrServerSource = false;
    bool sysmoduleInstalled = false;
    bool sysmoduleUpdatePending = false;
    bool sysmoduleLiveChecked = false;
    bool sysmoduleLiveReachable = false;
    bool eshopInstalled = false;
    bool eshopUpdatePending = false;
    bool rebootRequired = false;
    bool systemRamChecked = false;
    uint64_t freeSystemRamBytes = 0;

    static constexpr uint64_t kRecommendedMinFreeSystemRam =
        kNativeSysmoduleMinFreeRamBytes;

    bool lowSystemRamWarning() const {
        return (!sysmoduleInstalled || sysmoduleUpdatePending) && systemRamChecked &&
               freeSystemRamBytes < kRecommendedMinFreeSystemRam;
    }

    static bool hasNonWhitespace(const std::string& s) {
        for (unsigned char c : s) {
            if (!std::isspace(c))
                return true;
        }
        return false;
    }

    void syncFromSettings(const AppSettingsData& v) {
        hasUltraNxSource =
            v.ultraNxEnabled &&
            (hasNonWhitespace(v.ultraNxAccessToken) ||
             (hasNonWhitespace(v.ultraNxUsername) &&
              hasNonWhitespace(v.ultraNxPassword)));
        hasTorrServerSource = hasNonWhitespace(v.torrserverUrl);
    }

    bool hasCompatibleSource() const {
        return hasUltraNxSource || hasTorrServerSource;
    }

    std::string sourceLabel() const {
        if (hasUltraNxSource && hasTorrServerSource)
            return "notUltraNX + TorrServer";
        if (hasUltraNxSource)
            return "notUltraNX";
        if (hasTorrServerSource)
            return "TorrServer";
        return "";
    }

    // Only enable nativeBackgroundInstall when both required prerequisites
    // (a compatible server source AND the installed sysmodule) are actually
    // present — never silently flip it on after skipped steps.
    bool canEnableNativeBackground() const {
        return hasCompatibleSource() && sysmoduleInstalled;
    }

    // True when a change was made in this session OR the sysmodule is
    // installed on SD but not yet running in memory (e.g. reopened wizard
    // after "Reboot later").
    bool shouldRecommendReboot() const {
        if (rebootRequired)
            return true;
        if (sysmoduleInstalled && sysmoduleLiveChecked &&
            !sysmoduleLiveReachable)
            return true;
        return false;
    }

    NativeWizardOutcome outcome() const {
        const bool src = hasCompatibleSource();
        const bool mod = sysmoduleInstalled;
        if (src && mod) {
            if (shouldRecommendReboot())
                return NativeWizardOutcome::NeedsReboot;
            if (sysmoduleUpdatePending)
                return NativeWizardOutcome::UpdateAvailable;
            return NativeWizardOutcome::Ready;
        }
        if (src || mod || rebootRequired)
            return NativeWizardOutcome::Partial;
        return NativeWizardOutcome::NotConfigured;
    }

    // First incomplete or outdated required step (1 = source, 2 = sysmodule, 0 = none).
    int firstIncompleteRequiredStep() const {
        if (!hasCompatibleSource())
            return 1;
        if (!sysmoduleInstalled || sysmoduleUpdatePending)
            return 2;
        return 0;
    }
};

// BUG-099: Only offer the automatic post-source Native Background Install
// wizard prompt when the user explicitly opted into the Beta feature on slide
// 3, native background install is not already enabled, and the chosen source
// supports native HOME background installs (notUltraNX or TorrServer).
inline bool shouldOfferPostSourceNativeWizard(
    bool chainDisclaimer, bool betaOptIn, bool nativeBackgroundInstallEnabled,
    bool ultraNxEnabled, bool torrenting, DebridProviderKind provider) {
    if (!chainDisclaimer || !betaOptIn || nativeBackgroundInstallEnabled)
        return false;
    return ultraNxEnabled ||
           (!torrenting && provider == DebridProviderKind::TorrServer);
}

} // namespace pipensx
