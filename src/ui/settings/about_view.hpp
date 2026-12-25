#pragma once

#include <functional>

#include <borealis.hpp>

namespace pipensx::ui {

class AboutView : public brls::Box {
public:
    explicit AboutView(std::function<void()> onShowWhatsNew = {});
};

} // namespace pipensx::ui
