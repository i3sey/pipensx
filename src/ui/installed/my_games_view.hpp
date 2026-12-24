#pragma once

#include "installed_view.hpp"
#include "ui/homebrew/homebrew_view.hpp"
#include "ui/main_frame.hpp"
#include "ui/retro/retro_download_view.hpp"
#include <array>

namespace pipensx::ui {

class MyGamesView : public brls::Box, public SubTabHost {
public:
    using Factory = std::function<brls::View*(size_t)>;
    explicit MyGamesView(Factory factory, bool switchGamesOnly = false)
        : brls::Box(brls::Axis::COLUMN), factory_(std::move(factory)),
          switchGamesOnly_(switchGamesOnly) {
        if (!switchGamesOnly_) {
            auto* menuWrap = new brls::Box(brls::Axis::ROW);
            menuWrap->setShrink(0);
            menuWrap->setPadding(8, 32, 4, 32);

            auto* menu = new brls::Box(brls::Axis::ROW);
            menu->setGrow(1);
            menu->setAlignItems(brls::AlignItems::CENTER);
            menu->setPadding(4, 4, 4, 4);
            menu->setCornerRadius(theme::isCustom() ? theme::kRadiusLarge : 10);
            menu->setBackgroundColor(theme::panel());

            const float tabRadius = theme::navigationRadius();
            const std::array<const char*, 4> keys = {
                "pipensx/nav/games", "pipensx/nav/ports",
                "pipensx/nav/homebrew", "pipensx/nav/retro"};
            for (size_t i = 0; i < buttons_.size(); ++i) {
                auto* button = new theme::Button();
                button->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
                button->setText(tr(keys[i]));
                button->setFontSize(theme::kFontSmall);
                button->setHeight(36);
                button->setWidth(0);
                button->setMinWidth(0);
                button->setGrow(1);
                button->setShrink(1);
                button->setPadding(0, 8, 0, 8);
                button->setMarginRight(i + 1 == buttons_.size() ? 0 : 6);
                button->setCornerRadius(tabRadius);
                button->setHighlightCornerRadius(tabRadius);
                button->registerClickAction([this, i](brls::View*) {
                    select(i);
                    return true;
                });
                buttons_[i] = button;
                menu->addView(button);
            }
            menuWrap->addView(menu);
            addView(menuWrap);
        }
        host_ = new brls::Box(brls::Axis::COLUMN);
        host_->setGrow(1);
        addView(host_);
        select(0);
    }

    ~MyGamesView() override {
        for (size_t i = 0; i < pages_.size(); ++i)
            if (i != active_ && pages_[i])
                pages_[i]->freeView();
    }

    void cycleSubTab(int delta) override {
        if (switchGamesOnly_)
            return;
        const size_t n = buttons_.size();
        const size_t cur = active_ < n ? active_ : 0;
        const int next = (static_cast<int>(cur) + delta % static_cast<int>(n) +
                          static_cast<int>(n)) %
                         static_cast<int>(n);
        select(static_cast<size_t>(next));
    }

    brls::View* getDefaultFocus() override {
        if (switchGamesOnly_ && pages_[0])
            return pages_[0]->getDefaultFocus();
        if (active_ < buttons_.size() && buttons_[active_])
            return buttons_[active_];
        return brls::Box::getDefaultFocus();
    }

private:
    static bool containsView(brls::View* root, brls::View* target) {
        for (brls::View* v = target; v; v = v->getParent()) {
            if (v == root)
                return true;
        }
        return false;
    }

    void select(size_t index) {
        if (index == active_) return;
        if (!pages_[index]) pages_[index] = factory_(index);
        pages_[index]->setGrow(1);
        if (active_ < pages_.size()) {
            if (containsView(this, brls::Application::getCurrentFocus()))
                brls::Application::giveFocus(buttons_[index]);
            host_->setLastFocusedView(nullptr);
            auto* outgoing = pages_[active_];
            host_->removeView(outgoing, false);
            outgoing->setParent(nullptr);
        }
        active_ = index;
        host_->addView(pages_[index]);
        for (size_t i = 0; i < buttons_.size(); ++i) {
            if (!buttons_[i])
                continue;
            const bool selected = (i == index);
            buttons_[i]->setBackgroundColor(selected
                ? theme::sidebarActive() : brls::TRANSPARENT);
            buttons_[i]->setTextColor(selected
                ? theme::accent() : theme::textSecondary());
            if (isTerminalTheme(theme::activeTheme)) {
                buttons_[i]->setLineColor(theme::accent());
                buttons_[i]->setLineBottom(selected ? 2 : 0);
            } else {
                buttons_[i]->setLineBottom(0);
            }
        }
    }

    Factory factory_;
    bool switchGamesOnly_ = false;
    std::array<brls::View*, 4> pages_{};
    std::array<theme::Button*, 4> buttons_{};
    brls::Box* host_ = nullptr;
    size_t active_ = 4;
};

} // namespace pipensx::ui
