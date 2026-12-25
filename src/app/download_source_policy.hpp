#pragma once

#include "app_settings.hpp"

#include <string>
#include <vector>

namespace pipensx {

inline const char* primarySourceDisplayName(const AppSettingsData& settings) {
    if (settings.torrentingEnabled)
        return "P2P";
    switch (settings.debridProvider) {
        case DebridProviderKind::TorrServer: return "TorrServer";
        case DebridProviderKind::TorBox:     return "TorBox";
        case DebridProviderKind::RealDebrid: return "Real-Debrid";
        case DebridProviderKind::AllDebrid:  return "AllDebrid";
        case DebridProviderKind::DebridLink: return "Debrid-Link";
        case DebridProviderKind::Premiumize: return "Premiumize";
        case DebridProviderKind::UltraNx:    return "notUltraNX";
    }
    return "P2P";
}

enum class InstallSourceBackend {
    UltraNx,
    TorrServer,
    DirectP2P,
    CloudDebrid,
};

inline InstallSourceBackend primarySourceBackend(const AppSettingsData& settings) {
    if (settings.torrentingEnabled)
        return InstallSourceBackend::DirectP2P;
    switch (settings.debridProvider) {
        case DebridProviderKind::TorrServer:
            return InstallSourceBackend::TorrServer;
        case DebridProviderKind::UltraNx:
            return InstallSourceBackend::UltraNx;
        case DebridProviderKind::TorBox:
        case DebridProviderKind::RealDebrid:
        case DebridProviderKind::AllDebrid:
        case DebridProviderKind::DebridLink:
        case DebridProviderKind::Premiumize:
            return InstallSourceBackend::CloudDebrid;
    }
    return InstallSourceBackend::DirectP2P;
}

enum class InstallSourceAction {
    NativeEshopUltraNx,
    NativeEshopTorrServer,
    InAppUltraNx,
    InAppPrimary,
};

struct InstallSourceOption {
    InstallSourceAction action = InstallSourceAction::InAppPrimary;
    std::string backendName;
    bool isEshopBackground = false;
    InstallSourceBackend backend = InstallSourceBackend::DirectP2P;
    bool requiresSignIn = false;
};

struct InstallSourceContext {
    AppSettingsData settings;
    bool eshopMode = false;
    bool forcePicker = false;
    bool hasTitleId = false;
    bool isAutorun = false;
    bool hasCatalogTorrent = false;
    bool ultraNxAvailableForTitle = false;
    bool ultraNxAuthenticated = false;
};

enum class InstallSourceEmptyReason {
    None,
    NeedsUltraNxSignIn,
    NeedsTorrServerUrl,
    NoEshopSource,
};

struct InstallSourcePlan {
    std::vector<InstallSourceOption> options;
    bool needsUltraNxSignIn = false;
    bool needsTorrServerUrl = false;
    bool noEshopSource = false;

    InstallSourceEmptyReason emptyReason() const {
        if (!options.empty())
            return InstallSourceEmptyReason::None;
        if (needsUltraNxSignIn)
            return InstallSourceEmptyReason::NeedsUltraNxSignIn;
        if (needsTorrServerUrl)
            return InstallSourceEmptyReason::NeedsTorrServerUrl;
        if (noEshopSource)
            return InstallSourceEmptyReason::NoEshopSource;
        return InstallSourceEmptyReason::None;
    }

    bool hasEshopOption() const {
        for (const auto& opt : options) {
            if (opt.isEshopBackground)
                return true;
        }
        return false;
    }

    int defaultOptionIndex() const {
        for (size_t i = 0; i < options.size(); ++i) {
            if (!options[i].requiresSignIn)
                return static_cast<int>(i);
        }
        return 0;
    }
};

inline InstallSourcePlan planInstallSources(const InstallSourceContext& ctx) {
    InstallSourcePlan plan;

    if (ctx.eshopMode) {
        const bool canNativeUnx =
            ctx.hasTitleId && !ctx.isAutorun &&
            ctx.ultraNxAvailableForTitle && ctx.ultraNxAuthenticated;
        const bool canSignInUnx =
            ctx.hasTitleId && !ctx.isAutorun &&
            ctx.ultraNxAvailableForTitle && !ctx.ultraNxAuthenticated;
        const bool canNativeTs =
            ctx.hasTitleId && !ctx.isAutorun &&
            !ctx.settings.torrserverUrl.empty() && ctx.hasCatalogTorrent;

        if (!canNativeUnx && !canNativeTs) {
            if (canSignInUnx) {
                plan.needsUltraNxSignIn = true;
            } else if (ctx.hasTitleId && !ctx.isAutorun &&
                       ctx.hasCatalogTorrent &&
                       ctx.settings.torrserverUrl.empty()) {
                plan.needsTorrServerUrl = true;
            } else {
                plan.noEshopSource = true;
            }
            return plan;
        }
        if (canNativeUnx && !canNativeTs) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true,
                 InstallSourceBackend::UltraNx, false});
            return plan;
        }
        if (!canNativeUnx && canNativeTs) {
            if (ctx.settings.catalogUltraNxOnly) {
                if (canSignInUnx)
                    plan.needsUltraNxSignIn = true;
                else
                    plan.noEshopSource = true;
                return plan;
            }
            plan.options.push_back(
                {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true,
                 InstallSourceBackend::TorrServer, false});
            // Symmetrically include notUltraNX (login required) in eShop mode
            // below the ready TorrServer option, matching Full mode.
            if (canSignInUnx &&
                ctx.settings.ultraNxPreference !=
                    UltraNxSourcePreference::PreferTorrent) {
                plan.options.push_back(
                    {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true,
                     InstallSourceBackend::UltraNx, true});
            }
            return plan;
        }
        if (ctx.settings.catalogUltraNxOnly ||
            ctx.settings.ultraNxPreference ==
                UltraNxSourcePreference::PreferUltraNx) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true,
                 InstallSourceBackend::UltraNx, false});
            return plan;
        }
        if (ctx.settings.ultraNxPreference ==
            UltraNxSourcePreference::PreferTorrent) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true,
                 InstallSourceBackend::TorrServer, false});
            return plan;
        }
        plan.options.push_back(
            {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true,
             InstallSourceBackend::UltraNx, false});
        plan.options.push_back(
            {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true,
             InstallSourceBackend::TorrServer, false});
        return plan;
    }

    const std::string primaryName = primarySourceDisplayName(ctx.settings);
    const InstallSourceBackend primaryBackend =
        primarySourceBackend(ctx.settings);
    const bool torrServerActive =
        !ctx.settings.torrentingEnabled &&
        ctx.settings.debridProvider == DebridProviderKind::TorrServer;
    const bool bgEnabled = !ctx.forcePicker &&
                           ctx.settings.nativeBackgroundInstall &&
                           ctx.hasTitleId && !ctx.isAutorun;
    const bool canNativeUnx =
        bgEnabled && ctx.ultraNxAvailableForTitle && ctx.ultraNxAuthenticated;
    // Q9=A: Only offer TorrServer background install when TorrServer is the
    // active primary source — never leak a stale saved URL when user switched
    // back to Direct P2P or a cloud Debrid provider.
    const bool canNativeTs =
        bgEnabled && torrServerActive &&
        !ctx.settings.torrserverUrl.empty() && ctx.hasCatalogTorrent;
    const bool canInAppUnx = !ctx.isAutorun && ctx.ultraNxAvailableForTitle;
    const bool canInAppPrimary =
        (ctx.hasCatalogTorrent || ctx.isAutorun) &&
        !(ctx.settings.catalogUltraNxOnly &&
          !ctx.settings.torrentingEnabled &&
          ctx.settings.debridProvider == DebridProviderKind::UltraNx);

    // Q8=A: When nativeBackgroundInstall is enabled and a source supports HOME
    // background installation, expose the single compact HOME card per source
    // (avoiding a 4-card HOME+In-app explosion; in-app stays accessible via
    // "Choose files" which sets forcePicker=true).
    auto pushPrimaryOptions = [&]() {
        if (canNativeTs) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true,
                 InstallSourceBackend::TorrServer, false});
        } else if (canInAppPrimary) {
            plan.options.push_back(
                {InstallSourceAction::InAppPrimary, primaryName, false,
                 primaryBackend, false});
        }
    };

    auto pushUltraNxOptions = [&]() {
        if (canNativeUnx) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true,
                 InstallSourceBackend::UltraNx, false});
        } else if (canInAppUnx) {
            plan.options.push_back(
                {InstallSourceAction::InAppUltraNx, "notUltraNX", false,
                 InstallSourceBackend::UltraNx, !ctx.ultraNxAuthenticated});
        }
    };

    if (!canInAppUnx) {
        pushPrimaryOptions();
        return plan;
    }

    if (!canInAppPrimary) {
        pushUltraNxOptions();
        return plan;
    }

    if (ctx.settings.catalogUltraNxOnly) {
        pushUltraNxOptions();
        return plan;
    }

    if (ctx.settings.ultraNxPreference ==
        UltraNxSourcePreference::PreferTorrent) {
        pushPrimaryOptions();
        return plan;
    }

    if (ctx.settings.ultraNxPreference ==
        UltraNxSourcePreference::PreferUltraNx) {
        if (!ctx.ultraNxAuthenticated) {
            // Do not trap users with an unauthenticated default: put the
            // working primary source first and offer notUltraNX (sign in)
            // right underneath.
            pushPrimaryOptions();
            pushUltraNxOptions();
            return plan;
        }
        // Strictly honor PreferUltraNx: do not append TorrServer/primary cards.
        pushUltraNxOptions();
        return plan;
    }

    // UltraNxSourcePreference::Ask: put ready options first; if notUltraNX is
    // not signed in yet, keep the working primary source at index 0 so tapping
    // A immediately succeeds, with notUltraNX (sign in) below it.
    if (ctx.ultraNxAuthenticated) {
        pushUltraNxOptions();
        pushPrimaryOptions();
    } else {
        pushPrimaryOptions();
        pushUltraNxOptions();
    }
    return plan;
}

} // namespace pipensx
