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
    }
    return "P2P";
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

struct InstallSourcePlan {
    std::vector<InstallSourceOption> options;
    bool needsUltraNxSignIn = false;
    bool needsTorrServerUrl = false;
    bool noEshopSource = false;

    bool hasEshopOption() const {
        for (const auto& opt : options) {
            if (opt.isEshopBackground)
                return true;
        }
        return false;
    }
};

inline InstallSourcePlan planInstallSources(const InstallSourceContext& ctx) {
    InstallSourcePlan plan;

    if (ctx.eshopMode) {
        const bool canNativeUnx =
            ctx.hasTitleId && !ctx.isAutorun &&
            ctx.ultraNxAvailableForTitle && ctx.ultraNxAuthenticated;
        const bool canNativeTs =
            ctx.hasTitleId && !ctx.isAutorun &&
            !ctx.settings.torrserverUrl.empty() && ctx.hasCatalogTorrent;

        if (!canNativeUnx && !canNativeTs) {
            if (ctx.ultraNxAvailableForTitle && !ctx.ultraNxAuthenticated)
                plan.needsUltraNxSignIn = true;
            else if (ctx.settings.torrserverUrl.empty())
                plan.needsTorrServerUrl = true;
            else
                plan.noEshopSource = true;
            return plan;
        }
        if (canNativeUnx && !canNativeTs) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true});
            return plan;
        }
        if (!canNativeUnx && canNativeTs) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true});
            return plan;
        }
        if (ctx.settings.catalogUltraNxOnly ||
            ctx.settings.ultraNxPreference ==
                UltraNxSourcePreference::PreferUltraNx) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true});
            return plan;
        }
        if (ctx.settings.ultraNxPreference ==
            UltraNxSourcePreference::PreferTorrent) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true});
            return plan;
        }
        plan.options.push_back(
            {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true});
        plan.options.push_back(
            {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true});
        return plan;
    }

    const std::string primaryName = primarySourceDisplayName(ctx.settings);
    const bool bgEnabled = !ctx.forcePicker &&
                           ctx.settings.nativeBackgroundInstall &&
                           ctx.hasTitleId && !ctx.isAutorun;
    const bool canNativeUnx =
        bgEnabled && ctx.ultraNxAvailableForTitle && ctx.ultraNxAuthenticated;
    const bool canNativeTs =
        bgEnabled && !ctx.settings.torrserverUrl.empty() &&
        ctx.hasCatalogTorrent;
    const bool canInAppUnx = !ctx.isAutorun && ctx.ultraNxAvailableForTitle;
    const bool canInAppPrimary = ctx.hasCatalogTorrent || ctx.isAutorun;

    if (!canInAppUnx) {
        if (canNativeTs) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true});
        }
        if (canInAppPrimary) {
            plan.options.push_back(
                {InstallSourceAction::InAppPrimary, primaryName, false});
        }
        return plan;
    }

    if (!canInAppPrimary) {
        if (canNativeUnx) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true});
        }
        plan.options.push_back(
            {InstallSourceAction::InAppUltraNx, "notUltraNX", false});
        return plan;
    }

    if (ctx.settings.catalogUltraNxOnly ||
        ctx.settings.ultraNxPreference ==
            UltraNxSourcePreference::PreferUltraNx) {
        if (canNativeUnx) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true});
        }
        plan.options.push_back(
            {InstallSourceAction::InAppUltraNx, "notUltraNX", false});
        return plan;
    }

    if (ctx.settings.ultraNxPreference ==
        UltraNxSourcePreference::PreferTorrent) {
        if (canNativeTs) {
            plan.options.push_back(
                {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true});
        }
        plan.options.push_back(
            {InstallSourceAction::InAppPrimary, primaryName, false});
        return plan;
    }

    // UltraNxSourcePreference::Ask — present all available options with real
    // backend names and explicit delivery mode when eShop background is active.
    if (canNativeUnx) {
        plan.options.push_back(
            {InstallSourceAction::NativeEshopUltraNx, "notUltraNX", true});
    }
    plan.options.push_back(
        {InstallSourceAction::InAppUltraNx, "notUltraNX", false});
    if (canNativeTs) {
        plan.options.push_back(
            {InstallSourceAction::NativeEshopTorrServer, "TorrServer", true});
    }
    plan.options.push_back(
        {InstallSourceAction::InAppPrimary, primaryName, false});
    return plan;
}

} // namespace pipensx
