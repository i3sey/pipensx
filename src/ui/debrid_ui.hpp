#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/bug_report.hpp"
#include "app/curl_https.hpp"
#include "app/download_manager.hpp"
#include "app/native_install_service.hpp"
#include "app/torbox_pairing_server.hpp"
#include "app/torbox_provider.hpp"
#include "app/torrserver_provider.hpp"
#include "app/realdebrid_provider.hpp"
#include "app/alldebrid_provider.hpp"
#include "app/debridlink_provider.hpp"
#include "app/premiumize_provider.hpp"
#include "ui/common/qr_view.hpp"
#include "ui/common/setup_summary_panel.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

inline const std::string& debridKeyFor(const AppSettingsData& values,
                                        DebridProviderKind kind) {
    if (kind == DebridProviderKind::TorrServer)
        return values.torrserverUrl;
    if (kind == DebridProviderKind::RealDebrid)
        return values.realdebridApiKey;
    if (kind == DebridProviderKind::AllDebrid)
        return values.alldebridApiKey;
    if (kind == DebridProviderKind::DebridLink)
        return values.debridlinkApiKey;
    if (kind == DebridProviderKind::Premiumize)
        return values.premiumizeApiKey;
    if (kind == DebridProviderKind::UltraNx)
        return values.ultraNxDeviceToken;
    return values.torboxApiKey;
}

inline const std::string& activeDebridKey(const AppSettingsData& values) {
    return debridKeyFor(values, values.debridProvider);
}

inline std::unique_ptr<DebridProvider> makeDebridProvider(
    DebridProviderKind kind, const std::string& key) {
    if (kind == DebridProviderKind::TorrServer)
        return std::unique_ptr<DebridProvider>(new TorrserverProvider(key));
    if (kind == DebridProviderKind::RealDebrid)
        return std::unique_ptr<DebridProvider>(new RealdebridProvider(key));
    if (kind == DebridProviderKind::AllDebrid)
        return std::unique_ptr<DebridProvider>(new AlldebridProvider(key));
    if (kind == DebridProviderKind::DebridLink)
        return std::unique_ptr<DebridProvider>(new DebridlinkProvider(key));
    if (kind == DebridProviderKind::Premiumize)
        return std::unique_ptr<DebridProvider>(new PremiumizeProvider(key));
    return std::unique_ptr<DebridProvider>(new TorboxProvider(key));
}

inline const char* debridProviderName(DebridProviderKind kind) {
    if (kind == DebridProviderKind::TorrServer)
        return "TorrServer";
    if (kind == DebridProviderKind::RealDebrid)
        return "Real-Debrid";
    if (kind == DebridProviderKind::AllDebrid)
        return "AllDebrid";
    if (kind == DebridProviderKind::DebridLink)
        return "Debrid-Link";
    if (kind == DebridProviderKind::Premiumize)
        return "Premiumize";
    if (kind == DebridProviderKind::UltraNx)
        return "notUltraNX";
    return "TorBox";
}

inline std::string trimDebridInput(const std::string& text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    const size_t last = text.find_last_not_of(" \t\r\n");
    return first == std::string::npos
        ? std::string() : text.substr(first, last - first + 1);
}

inline void openDebridKeyboard(const std::string& prompt,
                               const std::string& initialValue,
                               std::shared_ptr<std::atomic<bool>> alive,
                               std::function<void(std::string)> onSubmitted) {
    brls::Application::getImeManager()->openForText(
        [alive = std::move(alive),
         onSubmitted = std::move(onSubmitted)](std::string text) {
            // SwitchImeManager calls this before swkbdClose(). Starting
            // curl while the keyboard applet is still up takes the
            // process down with std::terminate and no exception.
            brls::sync([alive, onSubmitted,
                        text = std::move(text)]() mutable {
                if (!alive || !alive->load())
                    return;
                onSubmitted(std::move(text));
            });
        },
        prompt, "", 128, initialValue, brls::KEYBOARD_DISABLE_NONE);
}

// User-facing validate failure: SSL cert problems get an explicit clock hint
// (CAINFO may still fail when the console date is wrong).
inline std::string formatDebridValidateError(const std::string& error) {
    if (isSslCertificateErrorMessage(error))
        return tr("pipensx/debrid/ssl_cert_hint");
    if (error.empty())
        return tr("pipensx/debrid/rejected");
    constexpr size_t kMax = 160;
    if (error.size() <= kMax)
        return error;
    return error.substr(0, kMax - 1) + "…";
}

inline std::string debridPairingUrl(const std::string& ip) {
    if (ip.empty() || ip == "0.0.0.0")
        return "";
    return "http://" + ip + ":" + std::to_string(kTorboxPairingPort) + "/";
}

inline std::string debridPairingUrl() {
    return debridPairingUrl(
        brls::Application::getPlatform()->getIpAddress());
}

struct DebridLinkFixture {
    SetupSummaryFixture summary;
    bool pairingAvailable = false;
    bool validationSucceeded = false;
};

class DebridLinkView : public brls::Box {
public:
    DebridLinkView(AppSettings* settings, DownloadManager* manager,
                   DebridProviderKind provider,
                   std::optional<DebridLinkFixture> fixture = std::nullopt,
                   std::function<void()> onChanged = {})
        : brls::Box(brls::Axis::ROW), settings_(settings), manager_(manager),
          provider_(provider), onChanged_(std::move(onChanged)),
          alive_(std::make_shared<std::atomic<bool>>(true)) {
        setPadding(24, 40, 24, 40);

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setWidthPercentage(54);
        left->setShrink(0);
        left->setMarginRight(24);

        const bool isTorrServer = provider_ == DebridProviderKind::TorrServer;

        auto* explanation = new brls::Label();
        explanation->setText(isTorrServer
            ? tr("pipensx/debrid/link_hint_url")
            : tr("pipensx/debrid/link_hint", debridProviderName(provider_)));
        explanation->setFontSize(theme::kFontSmall);
        explanation->setTextColor(theme::textSecondary());
        explanation->setSingleLine(false);
        if (!isTorrServer)
            explanation->setMarginBottom(16);

        const std::string ip = fixture
            ? fixture->summary.lanAddress
            : brls::Application::getPlatform()->getIpAddress();
        const std::string pairingUrl = debridPairingUrl(ip);
        bool pairingAvailable = fixture && fixture->pairingAvailable &&
                                !pairingUrl.empty();
        if (!fixture && !pairingUrl.empty()) {
            server_ = std::make_unique<TorboxPairingServer>(
                kTorboxPairingPort,
                [provider](const std::string& key, std::string& error) {
                    auto done = std::make_shared<
                        std::promise<std::pair<bool, std::string>>>();
                    auto future = done->get_future();
                    brls::async([provider, key, done] {
                        std::string err;
                        bool ok = false;
                        try {
                            ok = makeDebridProvider(provider, key)
                                     ->validate(err);
                        } catch (const std::exception& e) {
                            err = e.what();
                        } catch (...) {
                            err = "Validation failed.";
                        }
                        if (!ok)
                            err = formatDebridValidateError(err);
                        done->set_value({ok, std::move(err)});
                    });
                    const auto result = future.get();
                    error = result.second;
                    return result.first;
                },
                isTorrServer
                    ? "Enter your TorrServer address (e.g. http://192.168.1.10:8090) "
                      "and optional username and password."
                    : provider == DebridProviderKind::RealDebrid
                    ? "Paste your Real-Debrid API token. Find it at "
                      "real-debrid.com/apitoken. A premium subscription "
                      "is required — free accounts cannot add torrents."
                    : provider == DebridProviderKind::AllDebrid
                    ? "Paste your AllDebrid API key. Find it at "
                      "alldebrid.com/apikeys. A premium subscription "
                      "is required — free accounts cannot add torrents."
                    : provider == DebridProviderKind::DebridLink
                    ? "Paste your Debrid-Link API key. Find it at "
                      "debrid-link.com/webapp/apikey. A premium subscription "
                      "is required — free accounts cannot add torrents."
                    : provider == DebridProviderKind::Premiumize
                    ? "Paste your Premiumize API key. Find it at "
                      "premiumize.me/account. A premium subscription "
                      "is required — free accounts cannot add torrents."
                    : kTorboxPairingHint,
                isTorrServer);
            std::string error;
            pairingAvailable = server_->start(error);
            if (pairingAvailable) {
                timer_.setCallback([this] { pollPairing(); });
            } else {
                server_.reset();
            }
        }
        if (isTorrServer) {
            auto* headerRow = new brls::Box(brls::Axis::ROW);
            headerRow->setFocusable(false);
            headerRow->setAlignItems(brls::AlignItems::CENTER);
            headerRow->setMarginBottom(14);
            explanation->setGrow(1.0f);
            explanation->setShrink(1.0f);
            explanation->setMinWidth(0.0f);
            headerRow->addView(explanation);
            if (pairingAvailable) {
                auto* qrBox = new brls::Box(brls::Axis::COLUMN);
                qrBox->setFocusable(false);
                qrBox->setAlignItems(brls::AlignItems::CENTER);
                qrBox->setMarginLeft(12);
                qrBox->setShrink(0.0f);
                auto* qr = new QrCodeView(pairingUrl);
                qr->setWidth(116);
                qr->setHeight(116);
                qrBox->addView(qr);
                auto* url = new brls::Label();
                url->setText(pairingUrl);
                url->setFontSize(13.0f);
                url->setTextColor(theme::accent());
                url->setMarginTop(4);
                qrBox->addView(url);
                headerRow->addView(qrBox);
            }
            left->addView(headerRow);

            const auto parts = TorrserverProvider::splitUrl(activeKey());
            tsAddress_ = parts.address;
            tsUsername_ = parts.username;
            tsPassword_ = parts.password;

            tsAddressCell_ = new brls::DetailCell();
            tsAddressCell_->setText(tr("pipensx/debrid/torrserver_address"));
            tsAddressCell_->registerClickAction([this](brls::View*) {
                openDebridKeyboard(
                    tr("pipensx/debrid/keyboard_prompt_url"), tsAddress_,
                    alive_, [this](std::string text) {
                        const std::string trimmed = trimDebridInput(text);
                        if (urlHasUserinfo(trimmed)) {
                            const auto split =
                                TorrserverProvider::splitUrl(trimmed);
                            tsAddress_ = split.address;
                            tsUsername_ = split.username;
                            tsPassword_ = split.password;
                        } else {
                            tsAddress_ = trimmed;
                        }
                        refreshTorrserverCells();
                    });
                return true;
            });
            left->addView(tsAddressCell_);

            tsUserCell_ = new brls::DetailCell();
            tsUserCell_->setText(tr("pipensx/debrid/torrserver_username"));
            tsUserCell_->registerClickAction([this](brls::View*) {
                openDebridKeyboard(
                    tr("pipensx/debrid/keyboard_prompt_username"), tsUsername_,
                    alive_, [this](std::string text) {
                        tsUsername_ = trimDebridInput(text);
                        refreshTorrserverCells();
                    });
                return true;
            });
            left->addView(tsUserCell_);

            tsPassCell_ = new brls::DetailCell();
            tsPassCell_->setText(tr("pipensx/debrid/torrserver_password"));
            tsPassCell_->registerClickAction([this](brls::View*) {
                openDebridKeyboard(
                    tr("pipensx/debrid/keyboard_prompt_password"), tsPassword_,
                    alive_, [this](std::string text) {
                        tsPassword_ = std::move(text);
                        refreshTorrserverCells();
                    });
                return true;
            });
            left->addView(tsPassCell_);

            auto* actions = new brls::Box(brls::Axis::ROW);
            actions->setMarginTop(14);
            actions->setHeight(50);
            actions->setShrink(0);

            tsSaveBtn_ = new brls::Button();
            tsSaveBtn_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
            tsSaveBtn_->setFontSize(theme::kFontBody);
            tsSaveBtn_->setGrow(1.0f);
            tsSaveBtn_->setHeight(50);
            tsSaveBtn_->setText(tr("pipensx/debrid/torrserver_connect"));
            tsSaveBtn_->registerClickAction([this](brls::View*) {
                validate(TorrserverProvider::composeUrl(
                    tsAddress_, tsUsername_, tsPassword_));
                return true;
            });
            actions->addView(tsSaveBtn_);

            tsClearBtn_ = new brls::Button();
            tsClearBtn_->setStyle(&brls::BUTTONSTYLE_DEFAULT);
            tsClearBtn_->setFontSize(theme::kFontBody);
            tsClearBtn_->setGrow(1.0f);
            tsClearBtn_->setHeight(50);
            tsClearBtn_->setMarginLeft(12);
            tsClearBtn_->setText(tr("pipensx/debrid/unlink"));
            tsClearBtn_->registerClickAction([this](brls::View*) {
                tsAddress_.clear();
                tsUsername_.clear();
                tsPassword_.clear();
                if (saveKey({}))
                    setCheckNeutral();
                refreshTorrserverCells();
                return true;
            });
            actions->addView(tsClearBtn_);
            left->addView(actions);
        } else {
            left->addView(explanation);
            if (pairingAvailable) {
                auto* qr = new QrCodeView(pairingUrl);
                qr->setMarginBottom(8);
                left->addView(qr);
                auto* url = new brls::Label();
                url->setText(pairingUrl);
                url->setFontSize(theme::kFontSmall);
                url->setTextColor(theme::accent());
                url->setMarginBottom(8);
                left->addView(url);
            }

            enter_ = new brls::DetailCell();
            enter_->setText(tr("pipensx/debrid/enter_key"));
            enter_->setDetailText(tr("pipensx/debrid/enter_key_detail"));
            enter_->registerClickAction([this](brls::View*) {
                openKeyboard();
                return true;
            });
            left->addView(enter_);

            unlink_ = new brls::DetailCell();
            unlink_->setText(tr("pipensx/debrid/unlink"));
            unlink_->setDetailText(tr("pipensx/debrid/unlink_detail"));
            unlink_->registerClickAction([this](brls::View*) {
                if (saveKey({}))
                    setCheckNeutral();
                return true;
            });
            left->addView(unlink_);
        }
        addView(left);

        summary_ = new SetupSummaryPanel();
        summary_->setGrow(1);
        addView(summary_);

        const bool online = !pairingUrl.empty();
        summary_->setConnection(
            !online ? tr("pipensx/setup_summary/network_unavailable")
            : pairingAvailable ? tr("pipensx/setup_summary/pairing_available")
                               : tr("pipensx/setup_summary/pairing_unavailable"),
            !online ? theme::warning()
                    : pairingAvailable ? theme::success() : theme::warning());
        if (fixture && fixture->validationSucceeded)
            setCheckSuccess();
        else
            setCheckNeutral();

        if (fixture) {
            const DiagnosticSummary diagnostics =
                summarizeDiagnostics(fixture->summary.diagnosticTail);
            summary_->setDiagnostics(setupDiagnosticText(diagnostics),
                                     setupDiagnosticColor(diagnostics));
        } else {
            summary_->setDiagnostics(tr("pipensx/settings/checking"),
                                     theme::textSecondary());
            auto alive = alive_;
            brls::async([this, alive] {
                const std::string tail =
                    readApplicationLogTail(kBugReportMaxTailBytes);
                const DiagnosticSummary diagnostics =
                    summarizeDiagnostics(tail);
                brls::sync([this, alive, diagnostics] {
                    if (!alive->load())
                        return;
                    summary_->setDiagnostics(
                        setupDiagnosticText(diagnostics),
                        setupDiagnosticColor(diagnostics));
                });
            });
        }
        refresh();
    }

    void willAppear(bool resetState) override {
        brls::Box::willAppear(resetState);
        if (server_)
            timer_.start(500);
    }

    void willDisappear(bool resetState) override {
        timer_.stop();
        brls::Box::willDisappear(resetState);
    }

    ~DebridLinkView() override {
        alive_->store(false);
        validationGeneration_->fetch_add(1);
        stopPairing();
    }

    static void push(AppSettings* settings, DownloadManager* manager,
                     DebridProviderKind provider,
                     std::function<void()> onChanged = {}) {
        auto* frame = new brls::AppletFrame(
            new DebridLinkView(settings, manager, provider, std::nullopt,
                               std::move(onChanged)));
        frame->setTitle(tr("pipensx/debrid/link_title",
                           debridProviderName(provider)));
        brls::Application::pushActivity(new brls::Activity(frame));
    }

private:
    void stopPairing() {
        timer_.stop();
        if (server_) {
            server_->stop();
            server_.reset();
        }
    }

    void pollPairing() {
        if (!server_ || !server_->keyAccepted())
            return;
        const std::string key = server_->acceptedKey();
        stopPairing();
        if (provider_ == DebridProviderKind::TorrServer) {
            const auto parts = TorrserverProvider::splitUrl(key);
            tsAddress_ = parts.address;
            tsUsername_ = parts.username;
            tsPassword_ = parts.password;
            refreshTorrserverCells();
        }
        setCheckSuccess();
        saveKey(key);
    }

    const std::string& activeKey() const {
        if (provider_ == DebridProviderKind::TorrServer)
            return settings_->get().torrserverUrl;
        if (provider_ == DebridProviderKind::RealDebrid)
            return settings_->get().realdebridApiKey;
        if (provider_ == DebridProviderKind::AllDebrid)
            return settings_->get().alldebridApiKey;
        if (provider_ == DebridProviderKind::DebridLink)
            return settings_->get().debridlinkApiKey;
        if (provider_ == DebridProviderKind::Premiumize)
            return settings_->get().premiumizeApiKey;
        return settings_->get().torboxApiKey;
    }

    void refreshTorrserverCells() {
        if (tsAddressCell_) {
            tsAddressCell_->setDetailText(
                tsAddress_.empty() ? tr("pipensx/debrid/not_set")
                                   : tsAddress_);
        }
        if (tsUserCell_) {
            tsUserCell_->setDetailText(
                tsUsername_.empty() ? tr("pipensx/debrid/optional")
                                    : tsUsername_);
        }
        if (tsPassCell_) {
            tsPassCell_->setDetailText(
                tsPassword_.empty() ? tr("pipensx/debrid/optional")
                                    : std::string("••••••••"));
        }
    }

    void refresh() {
        const bool saved = !activeKey().empty();
        summary_->setSelected(
            saved ? tr("pipensx/setup_summary/provider_saved",
                       debridProviderName(provider_))
                  : tr("pipensx/setup_summary/provider_not_saved",
                       debridProviderName(provider_)),
            saved ? theme::success() : theme::accent());
        if (provider_ == DebridProviderKind::TorrServer) {
            refreshTorrserverCells();
            if (tsClearBtn_) {
                if (!saved && tsSaveBtn_ &&
                    brls::Application::getCurrentFocus() == tsClearBtn_)
                    brls::Application::giveFocus(tsSaveBtn_);
                tsClearBtn_->setVisibility(saved ? brls::Visibility::VISIBLE
                                                 : brls::Visibility::GONE);
            }
            return;
        }
        if (!saved && enter_ && brls::Application::getCurrentFocus() == unlink_)
            brls::Application::giveFocus(enter_);
        unlink_->setVisibility(saved ? brls::Visibility::VISIBLE
                                     : brls::Visibility::GONE);
    }

    void setCheckNeutral() {
        summary_->setCheck(tr("pipensx/setup_summary/not_checked"),
                           theme::textSecondary());
    }

    void setCheckSuccess() {
        summary_->setCheck(tr("pipensx/setup_summary/check_success"),
                           theme::success());
    }

    void openKeyboard() {
        const std::string prompt =
            provider_ == DebridProviderKind::TorrServer
                ? tr("pipensx/debrid/keyboard_prompt_url")
                : tr("pipensx/debrid/keyboard_prompt",
                     debridProviderName(provider_));
        openDebridKeyboard(prompt, activeKey(), alive_,
                           [this](std::string text) {
                               validate(std::move(text));
                           });
    }

    void validate(std::string text) {
        std::string key = trimDebridInput(text);
        if (key.empty()) {
            validationGeneration_->fetch_add(1);
            summary_->setCheck(tr("pipensx/debrid/no_key"),
                               theme::textSecondary());
            return;
        }
        summary_->setCheck(tr("pipensx/debrid/validating"), theme::accent());
        auto alive = alive_;
        auto generation = validationGeneration_;
        const uint64_t attempt = generation->fetch_add(1) + 1;
        const DebridProviderKind provider = provider_;
        brls::async([this, alive, generation, attempt, provider, key] {
            std::string error;
            bool ok = false;
            try {
                ok = makeDebridProvider(provider, key)->validate(error);
            } catch (const std::exception& e) {
                error = e.what();
            } catch (...) {
                error = "Validation failed.";
            }
            if (!ok)
                error = formatDebridValidateError(error);
            brls::sync([this, alive, generation, attempt, ok, key,
                        error = std::move(error)] {
                if (!alive->load() || generation->load() != attempt)
                    return;
                if (ok) {
                    setCheckSuccess();
                    saveKey(key);
                } else {
                    summary_->setCheck(error, theme::error());
                }
            });
        });
    }

    bool saveKey(const std::string& typed) {
        if (typed.empty())
            validationGeneration_->fetch_add(1);
        const std::string key =
            provider_ == DebridProviderKind::TorrServer
                ? TorrserverProvider::normalizeBaseUrl(typed) : typed;
        AppSettingsData values = settings_->get();
        if (provider_ == DebridProviderKind::TorrServer)
            values.torrserverUrl = key;
        else if (provider_ == DebridProviderKind::RealDebrid)
            values.realdebridApiKey = key;
        else if (provider_ == DebridProviderKind::AllDebrid)
            values.alldebridApiKey = key;
        else if (provider_ == DebridProviderKind::DebridLink)
            values.debridlinkApiKey = key;
        else if (provider_ == DebridProviderKind::Premiumize)
            values.premiumizeApiKey = key;
        else
            values.torboxApiKey = key;
        std::string error;
        if (!settings_->update(values, error)) {
            brls::Application::notify(error);
            return false;
        }
        if (provider_ == DebridProviderKind::TorrServer) {
            if (manager_)
                manager_->setTorrserverUrl(key);
            if (!key.empty()) {
                brls::async([key] {
                    NativeInstallService svc;
                    if (svc.inspectInstallStatus().exefsInstalled) {
                        std::string ignored;
                        svc.syncConfig(key, ignored);
                    }
                });
            }
        } else if (provider_ == DebridProviderKind::RealDebrid) {
            if (manager_)
                manager_->setRealdebridApiKey(key);
        } else if (provider_ == DebridProviderKind::AllDebrid) {
            if (manager_)
                manager_->setAlldebridApiKey(key);
        } else if (provider_ == DebridProviderKind::DebridLink) {
            if (manager_)
                manager_->setDebridlinkApiKey(key);
        } else if (provider_ == DebridProviderKind::Premiumize) {
            if (manager_)
                manager_->setPremiumizeApiKey(key);
        } else {
            if (manager_)
                manager_->setTorboxApiKey(key);
        }
        if (!key.empty())
            stopPairing();
        brls::Application::notify(key.empty()
            ? tr("pipensx/debrid/unlinked_notify")
            : tr("pipensx/debrid/linked_notify"));
        refresh();
        if (onChanged_)
            onChanged_();
        return true;
    }

    AppSettings* settings_;
    DownloadManager* manager_;
    DebridProviderKind provider_;
    std::function<void()> onChanged_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::shared_ptr<std::atomic<uint64_t>> validationGeneration_ =
        std::make_shared<std::atomic<uint64_t>>(0);
    std::unique_ptr<TorboxPairingServer> server_;
    brls::RepeatingTimer timer_;
    SetupSummaryPanel* summary_ = nullptr;
    brls::DetailCell* enter_ = nullptr;
    brls::DetailCell* unlink_ = nullptr;
    std::string tsAddress_;
    std::string tsUsername_;
    std::string tsPassword_;
    brls::DetailCell* tsAddressCell_ = nullptr;
    brls::DetailCell* tsUserCell_ = nullptr;
    brls::DetailCell* tsPassCell_ = nullptr;
    brls::Button* tsSaveBtn_ = nullptr;
    brls::Button* tsClearBtn_ = nullptr;
};

inline void removeDebridTransferAsync(DebridProviderKind provider,
                                      std::string key, std::string id) {
    if (key.empty() || id.empty())
        return;
    log_msg("[DEBUG-debrid-picker] cleanup queued id=%s\n", id.c_str());
    brls::async([provider, key = std::move(key), id = std::move(id)] {
        try {
            log_msg("[DEBUG-debrid-picker] cleanup started id=%s\n", id.c_str());
            std::string ignored;
            makeDebridProvider(provider, key)->remove(id, ignored);
            log_msg("[DEBUG-debrid-picker] cleanup finished id=%s\n", id.c_str());
        } catch (const std::exception& e) {
            log_msg("[DEBUG-debrid-picker] cleanup threw: %s\n", e.what());
        } catch (...) {
            log_msg("[DEBUG-debrid-picker] cleanup threw non-std exception\n");
        }
    });
}

inline bool ensureDebridLinked(AppSettings* settings,
                               DownloadManager* manager) {
    if (!settings || !activeDebridKey(settings->get()).empty())
        return true;
    const DebridProviderKind provider = settings->get().debridProvider;
    auto* dialog = new brls::Dialog(tr("pipensx/debrid/needs_account"));
    dialog->addButton(tr("pipensx/debrid/link_now"),
        [settings, manager, provider] {
            DebridLinkView::push(settings, manager, provider);
        });
    dialog->addButton(tr("pipensx/common/cancel"), [] {});
    dialog->open();
    return false;
}

inline bool debridModeActive(const AppSettings* settings) {
    return settings && !settings->get().torrentingEnabled;
}

inline bool torrserverModeActive(const AppSettings* settings) {
    return debridModeActive(settings) &&
           settings->get().debridProvider == DebridProviderKind::TorrServer;
}

inline bool cloudDebridModeActive(const AppSettings* settings) {
    if (!debridModeActive(settings))
        return false;
    const DebridProviderKind kind = settings->get().debridProvider;
    return kind == DebridProviderKind::TorBox ||
           kind == DebridProviderKind::RealDebrid ||
           kind == DebridProviderKind::AllDebrid ||
           kind == DebridProviderKind::DebridLink ||
           kind == DebridProviderKind::Premiumize;
}

}  // namespace pipensx::ui
