#pragma once

#include <borealis.hpp>
#include "ui/theme.hpp"

namespace pipensx::ui {

inline brls::Label* detailFactRowLabel(brls::Box* table, const std::string& name,
                                       const std::string& value = {}) {
    auto* row = new brls::Box(brls::Axis::ROW);
    row->setAlignItems(brls::AlignItems::FLEX_START);
    row->setMarginTop(8);
    row->setShrink(0);
    auto* key = new brls::Label();
    key->setFontSize(theme::kFontCaption);
    key->setTextColor(theme::textSecondary());
    key->setVerticalAlign(brls::VerticalAlign::TOP);
    key->setWidth(205);
    key->setMarginRight(20);
    key->setSingleLine(false);
    key->setShrink(0);
    key->setText(name);
    row->addView(key);
    auto* val = new brls::Label();
    val->setFontSize(theme::kFontCaption);
    val->setTextColor(theme::textSecondary());
    val->setVerticalAlign(brls::VerticalAlign::TOP);
    val->setGrow(1);
    val->setShrink(1);
    val->setMinWidth(0);
    val->setSingleLine(false);
    val->setText(value);
    row->addView(val);
    table->addView(row);
    return val;
}

inline void detailFactRow(brls::Box* table, const std::string& name, const std::string& value) {
    if (value.empty()) return;
    detailFactRowLabel(table, name, value);
}

} // namespace pipensx::ui
