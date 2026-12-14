#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

// 单个活动条目在会话面板 10 项预算算法中的轻量描述
struct SessionPanelBudgetItem {
  bool active = false;  // attention / running / waiting
  int active_tier = 3;  // 0=attention, 1=running, 2=waiting, 3=settled
  int64_t time_ms = 0;  // 最新时间戳（用于同档内倒序排布）
  double weight = 1.0;  // 折叠优先级权重（越低越先折叠）
};

struct SessionPanelBudgetSection {
  std::string id;
  std::vector<SessionPanelBudgetItem> items;
};

// 对齐原版 ui-session-panel/ActivitySection.tsx selectAutoCollapsedSections：
// 当所有参与预算分栏的总条目数超过 max_visible（默认 10）时，
// 仅当某分栏保留至多 4 条活跃项后至少可隐藏 2 条时才具备自动折叠资格；
// 按可隐藏项总权重升序（同权时面板靠下者优先）依次自动折叠，直至可见总数 <= max_visible。
std::unordered_set<std::string> selectAutoCollapsedPanelSections(
    const std::vector<SessionPanelBudgetSection>& sections,
    size_t max_visible = 10);

// 计算单分栏在折叠态下展示的活跃条目上限（至多 4 条；仅当至少可隐藏 2 条时返回 true）
bool computeSectionFoldSplit(const std::vector<SessionPanelBudgetItem>& items,
                             size_t& out_shown_count,
                             size_t& out_hidden_count) noexcept;

}  // namespace dsh::ui
