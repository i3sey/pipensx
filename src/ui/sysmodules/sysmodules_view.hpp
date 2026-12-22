#pragma once

#include <borealis.hpp>

#include "app/app_settings.hpp"
#include "app/sysmodule_manager.hpp"
#include "ui/main_frame.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace pipensx::ui {

enum class SysmoduleFilter : size_t {
    All = 0,
    Installed = 1,
    Catalog = 2,
};

inline constexpr size_t kSysmoduleFilterCount = 3;

class SysRamCard;
class SysFilterItem;

class SysmodulesView : public brls::Box, public SubTabHost {
public:
    SysmodulesView(std::string appRoot,
                   std::string sdRoot,
                   AppSettings* settings);
    ~SysmodulesView() override;

    void willAppear(bool resetState) override;
    void willDisappear(bool resetState) override;
    void cycleSubTab(int delta) override;

private:
    void setFilter(SysmoduleFilter filter);
    void refreshAsync(bool silent = false);
    void rebuildList();
    void updateSidebarStats();
    void updateRamPreview(const SysmoduleInfo* focused);
    void openDetail(const SysmoduleInfo& mod);
    void quickToggle(const SysmoduleInfo& mod);

    std::shared_ptr<SysmoduleManager> manager_;
    AppSettings* settings_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;

    SysmoduleFilter filter_ = SysmoduleFilter::All;
    bool initialized_ = false;
    bool loading_ = false;
    bool busyAction_ = false;

    SystemMemorySnapshot memory_;
    std::vector<SysmoduleInfo> modules_;
    std::string focusedTid_;

    brls::Box* sidebar_ = nullptr;
    brls::Label* sidebarSummary_ = nullptr;
    SysFilterItem* filterItems_[kSysmoduleFilterCount] = {};
    SysRamCard* ramCard_ = nullptr;

    brls::Box* rightPane_ = nullptr;
    brls::Label* heading_ = nullptr;
    brls::Label* subheading_ = nullptr;
    brls::Box* listHost_ = nullptr;
    brls::ScrollingFrame* scroll_ = nullptr;

    brls::RepeatingTimer ramTimer_;
};

} // namespace pipensx::ui
