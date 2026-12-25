#include "ui/settings/about_view.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <optional>
#include <string>
#include <utility>

#include "ui/common/qr_view.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

namespace pipensx::ui {

namespace {

constexpr float kCardGap = theme::kSpacingUnit * 2.0f;
constexpr float kIconFrameSize = 140.0f;
constexpr float kIconSize = 112.0f;

brls::Box* makeCard(brls::Axis axis = brls::Axis::COLUMN) {
    auto* card = new brls::Box(axis);
    card->setBackgroundColor(theme::panel());
    card->setBorderColor(theme::track());
    card->setBorderThickness(1.0f);
    card->setCornerRadius(theme::kRadiusLarge);
    card->setPadding(24, 28, 24, 28);
    return card;
}

brls::Label* addLabel(brls::Box* parent, const std::string& text, float size,
                      NVGcolor color) {
    auto* label = new brls::Label();
    label->setText(text);
    label->setFontSize(size);
    label->setTextColor(color);
    parent->addView(label);
    return label;
}

brls::Box* makeQrCard(const std::string& title, const std::string& handle,
                      const std::string& summary, const std::string& url) {
    auto* card = makeCard();
    card->setGrow(1);

    auto* titleLabel =
        addLabel(card, title, theme::kFontBody, theme::textPrimary());
    titleLabel->setMarginBottom(6);

    auto* handleLabel =
        addLabel(card, handle, theme::kFontSmall, theme::accent());
    handleLabel->setMarginBottom(6);

    auto* summaryLabel =
        addLabel(card, summary, theme::kFontCaption, theme::textSecondary());
    summaryLabel->setMarginBottom(16);

    auto* qrRow = new brls::Box(brls::Axis::ROW);
    qrRow->setJustifyContent(brls::JustifyContent::CENTER);
    qrRow->setMarginBottom(12);
    qrRow->addView(new QrCodeView(url));
    card->addView(qrRow);

    addLabel(card, url, theme::kFontCaption, theme::textTertiary());
    return card;
}

} // namespace

AboutView::AboutView(std::function<void()> onShowWhatsNew)
    : brls::Box(brls::Axis::COLUMN) {
    auto* content = new brls::Box(brls::Axis::COLUMN);
    content->setPadding(24, 34, 24, 34);

    auto* hero = makeCard(brls::Axis::ROW);
    hero->setAlignItems(brls::AlignItems::CENTER);
    hero->setMarginBottom(kCardGap);

    auto* iconFrame = new brls::Box(brls::Axis::ROW);
    iconFrame->setWidth(kIconFrameSize);
    iconFrame->setHeight(kIconFrameSize);
    iconFrame->setBackgroundColor(theme::surface());
    iconFrame->setCornerRadius(theme::kRadiusLarge);
    iconFrame->setJustifyContent(brls::JustifyContent::CENTER);
    iconFrame->setAlignItems(brls::AlignItems::CENTER);
    iconFrame->setMarginRight(24);
    auto* icon = new brls::Image();
    icon->setWidth(kIconSize);
    icon->setHeight(kIconSize);
    icon->setScalingType(brls::ImageScalingType::FIT);
    icon->setImageFromRes("icon.png");
    iconFrame->addView(icon);
    hero->addView(iconFrame);

    auto* summary = new brls::Box(brls::Axis::COLUMN);
    summary->setGrow(1);
    auto* title =
        addLabel(summary, "pipensx", theme::kFontTitle, theme::textPrimary());
    title->setMarginBottom(10);
    auto* version = addLabel(summary,
                             tr("pipensx/about/version", PIPENSX_VERSION),
                             theme::kFontSmall, theme::accent());
    version->setMarginBottom(4);
    auto* build = addLabel(summary,
                           tr("pipensx/about/built", __DATE__, __TIME__),
                           theme::kFontCaption, theme::textTertiary());
    build->setMarginBottom(14);
    auto* description = addLabel(
        summary, tr("pipensx/about/description"),
        theme::kFontSmall, theme::textSecondary());
    description->setMarginBottom(12);
    addLabel(summary, tr("pipensx/about/scan_hint"),
             theme::kFontCaption, theme::textSecondary());
    const bool hasAction = static_cast<bool>(onShowWhatsNew);
    if (onShowWhatsNew) {
        auto* btnRow = new brls::Box(brls::Axis::ROW);
        btnRow->setMarginTop(14);
        auto* whatsNewBtn = new theme::Button();
        whatsNewBtn->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        whatsNewBtn->setText(tr("pipensx/onboarding/about_button"));
        whatsNewBtn->registerClickAction(
            [cb = std::move(onShowWhatsNew)](brls::View*) {
                cb();
                return true;
            });
        btnRow->addView(whatsNewBtn);
        summary->addView(btnRow);
    }
    hero->addView(summary);
    content->addView(hero);

    auto* qrRow = new brls::Box(brls::Axis::ROW);
    qrRow->setAlignItems(brls::AlignItems::STRETCH);
    qrRow->setMarginBottom(kCardGap);
    auto* telegram = makeQrCard("Telegram", "@pipensx",
                                tr("pipensx/about/telegram_summary"),
                                "https://t.me/pipensx");
    auto* github = makeQrCard("GitHub", "i3sey/pipensx",
                              tr("pipensx/about/github_summary"),
                              "https://github.com/i3sey/pipensx");
    github->setMarginLeft(kCardGap);
    qrRow->addView(telegram);
    qrRow->addView(github);
    content->addView(qrRow);

    auto* details = makeCard();
    auto* detailsTitle =
        addLabel(details, tr("pipensx/about/project_info"), theme::kFontBody,
                 theme::textPrimary());
    detailsTitle->setMarginBottom(12);
    auto* storage = addLabel(
        details, tr("pipensx/about/storage_info", LogPath, SettingsPath),
        theme::kFontSmall, theme::textSecondary());
    storage->setMarginBottom(16);
    auto* libs = addLabel(
        details, tr("pipensx/about/libraries"),
        theme::kFontCaption, theme::textSecondary());
    libs->setMarginBottom(12);
    addLabel(details, tr("pipensx/about/disclaimer"),
             theme::kFontCaption, theme::textTertiary());
    content->addView(details);

    auto* scroll = new brls::ScrollingFrame();
    scroll->setGrow(1);
    // Nothing inside can take focus. NATURAL mode returns the content box
    // anyway, giveFocus ignores it, and the previous tab's highlight stays.
    // CENTERED returns this frame; its own highlight is already hidden.
    scroll->setScrollingBehavior(hasAction
                                     ? brls::ScrollingBehavior::NATURAL
                                     : brls::ScrollingBehavior::CENTERED);
    scroll->setContentView(content);
    addView(scroll);
}

} // namespace pipensx::ui
