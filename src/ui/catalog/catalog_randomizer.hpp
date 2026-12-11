#pragma once

#include "ui/common/ui_helpers.hpp"
#include <borealis.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <random>
#include <string>

namespace pipensx::ui {

inline std::mt19937_64& catalogRandomEngine() {
    static std::mt19937_64 engine([] {
        std::random_device rd;
        const auto now = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::seed_seq seq{
            rd(), rd(),
            static_cast<uint32_t>(now & 0xffffffffu),
            static_cast<uint32_t>(now >> 32),
        };
        return std::mt19937_64(seq);
    }());
    return engine;
}

inline std::optional<size_t> pickRandomCatalogIndex(
    size_t count, std::optional<size_t> previous = std::nullopt) {
    if (count == 0)
        return std::nullopt;
    if (count == 1)
        return size_t{0};
    auto& engine = catalogRandomEngine();
    if (previous && *previous < count) {
        std::uniform_int_distribution<size_t> dist(0, count - 2);
        size_t picked = dist(engine);
        if (picked >= *previous)
            ++picked;
        return picked;
    }
    std::uniform_int_distribution<size_t> dist(0, count - 1);
    return dist(engine);
}

inline void showRandomPickDialog(const std::string& title,
                                 const std::string& details,
                                 std::function<void()> onOpen,
                                 std::function<void()> onReroll,
                                 bool canReroll = true) {
    std::string body = title;
    if (!details.empty())
        body += "\n\n" + details;
    auto* dialog = new brls::Dialog(body);
    dialog->addButton(tr("pipensx/catalog/random_open"),
                      [onOpen = std::move(onOpen)] {
        if (!onOpen)
            return;
        brls::sync([onOpen] { onOpen(); });
    });
    if (canReroll) {
        dialog->addButton(tr("pipensx/catalog/random_reroll"),
                          [onReroll = std::move(onReroll)] {
            if (!onReroll)
                return;
            brls::sync([onReroll] { onReroll(); });
        });
    }
    dialog->addButton(tr("pipensx/common/cancel"), [] {});
    dialog->open();
}

} // namespace pipensx::ui
