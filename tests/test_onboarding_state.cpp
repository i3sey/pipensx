#include "app/onboarding_state.hpp"

#include <cassert>
#include <cstdio>

using pipensx::AppSettingsData;
using pipensx::NativeWizardOutcome;
using pipensx::NativeWizardState;

static void testNothingConfigured() {
    NativeWizardState st;
    AppSettingsData s;
    st.syncFromSettings(s);
    assert(!st.hasCompatibleSource());
    assert(st.sourceLabel().empty());
    assert(!st.canEnableNativeBackground());
    assert(!st.shouldRecommendReboot());
    assert(st.outcome() == NativeWizardOutcome::NotConfigured);
    assert(st.firstIncompleteRequiredStep() == 1);
}

static void testWhitespaceOnlyCredentialsIgnored() {
    NativeWizardState st;
    AppSettingsData s;
    s.ultraNxEnabled = true;
    s.ultraNxDeviceToken = "   \t\n ";
    s.torrserverUrl = "   ";
    st.syncFromSettings(s);
    assert(!st.hasCompatibleSource());
    assert(st.outcome() == NativeWizardOutcome::NotConfigured);
}

static void testSourceOnlyIsPartialAndDoesNotEnableFlag() {
    NativeWizardState st;
    AppSettingsData s;
    s.ultraNxEnabled = true;
    s.ultraNxDeviceToken = "token-123";
    st.syncFromSettings(s);
    assert(st.hasCompatibleSource());
    assert(st.sourceLabel() == "notUltraNX");
    assert(!st.canEnableNativeBackground());
    assert(st.outcome() == NativeWizardOutcome::Partial);
    assert(st.firstIncompleteRequiredStep() == 2);
}

static void testSysmoduleOnlyIsPartial() {
    NativeWizardState st;
    AppSettingsData s;
    st.syncFromSettings(s);
    st.sysmoduleInstalled = true;
    st.rebootRequired = true;
    assert(!st.hasCompatibleSource());
    assert(!st.canEnableNativeBackground());
    assert(st.outcome() == NativeWizardOutcome::Partial);
    assert(st.firstIncompleteRequiredStep() == 1);
}

static void testEshopOnlyIsPartialAndRecommendsReboot() {
    NativeWizardState st;
    st.eshopInstalled = true;
    st.rebootRequired = true;
    assert(!st.canEnableNativeBackground());
    assert(st.shouldRecommendReboot());
    assert(st.outcome() == NativeWizardOutcome::Partial);
}

static void testFullyConfiguredRunningAndCurrentIsReady() {
    NativeWizardState st;
    AppSettingsData s;
    s.ultraNxEnabled = true;
    s.ultraNxDeviceToken = "tok";
    s.torrserverUrl = "http://192.168.1.5:8090";
    st.syncFromSettings(s);
    st.sysmoduleInstalled = true;
    st.sysmoduleUpdatePending = false;
    st.sysmoduleLiveChecked = true;
    st.sysmoduleLiveReachable = true;
    st.rebootRequired = false;
    assert(st.sourceLabel() == "notUltraNX + TorrServer");
    assert(st.canEnableNativeBackground());
    assert(!st.shouldRecommendReboot());
    assert(st.outcome() == NativeWizardOutcome::Ready);
    assert(st.firstIncompleteRequiredStep() == 0);
}

static void testUpdatePendingReportsUpdateAvailableNotReady() {
    NativeWizardState st;
    AppSettingsData s;
    s.torrserverUrl = "http://torrserver.home";
    st.syncFromSettings(s);
    st.sysmoduleInstalled = true;
    st.sysmoduleUpdatePending = true;
    st.sysmoduleLiveChecked = true;
    st.sysmoduleLiveReachable = true;
    st.rebootRequired = false;
    assert(st.canEnableNativeBackground());
    assert(!st.shouldRecommendReboot());
    assert(st.outcome() == NativeWizardOutcome::UpdateAvailable);
    assert(st.firstIncompleteRequiredStep() == 2);
}

static void testReopenAfterDeferredRebootStillNeedsReboot() {
    NativeWizardState st;
    AppSettingsData s;
    s.torrserverUrl = "http://torrserver.home";
    st.syncFromSettings(s);
    st.sysmoduleInstalled = true;
    st.sysmoduleUpdatePending = false;
    // Reopened wizard: rebootRequired starts false, but live probe shows
    // the sysmodule is not running yet in memory.
    st.rebootRequired = false;
    st.sysmoduleLiveChecked = true;
    st.sysmoduleLiveReachable = false;
    assert(st.shouldRecommendReboot());
    assert(st.outcome() == NativeWizardOutcome::NeedsReboot);
}

static void testUltraNxDisabledIgnoresSavedToken() {
    NativeWizardState st;
    AppSettingsData s;
    s.ultraNxEnabled = false;
    s.ultraNxDeviceToken = "stale-token";
    st.syncFromSettings(s);
    assert(!st.hasCompatibleSource());
    assert(st.outcome() == NativeWizardOutcome::NotConfigured);
}

static void testLowSystemRamWarningOnlyWhenNotInstalled() {
    NativeWizardState st;
    st.systemRamChecked = true;
    st.freeSystemRamBytes = 15ULL * 1024ULL * 1024ULL;
    assert(st.lowSystemRamWarning());
    st.sysmoduleInstalled = true;
    assert(!st.lowSystemRamWarning());
    st.sysmoduleInstalled = false;
    st.freeSystemRamBytes = NativeWizardState::kRecommendedMinFreeSystemRam;
    assert(!st.lowSystemRamWarning());
}

static void testPostSourceNativeWizardRequiresBetaOptIn() {
    using pipensx::DebridProviderKind;
    using pipensx::shouldOfferPostSourceNativeWizard;

    // Skipping Beta on slide 3 suppresses the post-source prompt even with
    // compatible sources (notUltraNX or TorrServer).
    assert(!shouldOfferPostSourceNativeWizard(
        /*chainDisclaimer=*/true, /*betaOptIn=*/false,
        /*nativeBackgroundInstallEnabled=*/false, /*ultraNxEnabled=*/true,
        /*torrenting=*/true, DebridProviderKind::TorrServer));
    assert(!shouldOfferPostSourceNativeWizard(
        true, false, false, false, false, DebridProviderKind::TorrServer));

    // Opting into Beta enables the prompt when a compatible source is chosen.
    assert(shouldOfferPostSourceNativeWizard(
        true, true, false, true, true, DebridProviderKind::TorBox));
    assert(shouldOfferPostSourceNativeWizard(
        true, true, false, false, false, DebridProviderKind::TorrServer));

    // Incompatible sources (direct torrents only or Debrid without notUltraNX),
    // already-enabled native install, or non-FirstRun flows stay suppressed.
    assert(!shouldOfferPostSourceNativeWizard(
        true, true, false, false, true, DebridProviderKind::TorrServer));
    assert(!shouldOfferPostSourceNativeWizard(
        true, true, false, false, false, DebridProviderKind::RealDebrid));
    assert(!shouldOfferPostSourceNativeWizard(
        true, true, true, true, false, DebridProviderKind::UltraNx));
    assert(!shouldOfferPostSourceNativeWizard(
        false, true, false, true, false, DebridProviderKind::UltraNx));
}

int main() {
    testNothingConfigured();
    testWhitespaceOnlyCredentialsIgnored();
    testSourceOnlyIsPartialAndDoesNotEnableFlag();
    testSysmoduleOnlyIsPartial();
    testEshopOnlyIsPartialAndRecommendsReboot();
    testFullyConfiguredRunningAndCurrentIsReady();
    testUpdatePendingReportsUpdateAvailableNotReady();
    testReopenAfterDeferredRebootStillNeedsReboot();
    testUltraNxDisabledIgnoresSavedToken();
    testLowSystemRamWarningOnlyWhenNotInstalled();
    testPostSourceNativeWizardRequiresBetaOptIn();
    std::printf("test_onboarding_state: all ok\n");
    return 0;
}
