#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace dsh::ui {

// 内置输入候选（/、@、+）的刷新节拍：菜单打开期间周期重查；关闭、查询变化或重新打开时
// 通过 generation 立即取消旧 timer 回调，避免过期刷新覆盖当前菜单状态。
inline constexpr double kComposerCandidateRefreshSeconds = 1.0;

struct ComposerCandidateRefreshState {
  bool open = false;
  uint64_t generation = 0;
  uint64_t revision = 0;
};

inline uint64_t openComposerCandidateMenu(ComposerCandidateRefreshState& state) {
  state.open = true;
  return ++state.generation;
}

inline uint64_t closeComposerCandidateMenu(ComposerCandidateRefreshState& state) {
  state.open = false;
  return ++state.generation;
}

inline uint64_t noteComposerCandidateQuery(ComposerCandidateRefreshState& state) {
  return ++state.generation;
}

// 只有当前仍打开且 generation 匹配的 timer 才能推进刷新 revision。
inline bool acceptComposerCandidateRefresh(ComposerCandidateRefreshState& state, uint64_t generation) {
  if (!state.open || generation != state.generation) return false;
  ++state.revision;
  return true;
}

// 刷新后按 value 保留旧高亮项；旧项消失时回退到首个可用项。
template <typename Item>
inline int preserveComposerCandidateActive(const std::vector<Item>& old_items, int old_active,
                                           const std::vector<Item>& new_items) {
  std::wstring value;
  if (old_active >= 0 && old_active < static_cast<int>(old_items.size())) {
    value = old_items[static_cast<size_t>(old_active)].value;
  }
  if (!value.empty()) {
    for (int i = 0; i < static_cast<int>(new_items.size()); ++i) {
      const auto& item = new_items[static_cast<size_t>(i)];
      if (!item.disabled && item.value == value) return i;
    }
  }
  for (int i = 0; i < static_cast<int>(new_items.size()); ++i) {
    if (!new_items[static_cast<size_t>(i)].disabled) return i;
  }
  return -1;
}

// 候选列表含分组标题时的总高度（与 + 面板的 23px 分组头、3px 分区间距一致）。
template <typename Item>
inline float composerCandidateTotalHeight(const std::vector<Item>& items, float row_height,
                                          float section_height, float section_gap) {
  float height = 0.f;
  for (size_t i = 0; i < items.size(); ++i) {
    const bool new_section = !items[i].section.empty() &&
                             (i == 0 || items[i].section != items[i - 1].section);
    if (new_section) height += section_height + (i > 0 ? section_gap : 0.f);
    height += row_height;
  }
  return height;
}

// 候选项顶部偏移，用于刷新后把高亮项滚入视口。
template <typename Item>
inline float composerCandidateItemTop(const std::vector<Item>& items, int active, float row_height,
                                      float section_height, float section_gap) {
  if (active < 0 || items.empty()) return 0.f;
  const int limit = std::min(active, static_cast<int>(items.size()) - 1);
  float top = 0.f;
  for (int i = 0; i <= limit; ++i) {
    const bool new_section = !items[static_cast<size_t>(i)].section.empty() &&
                             (i == 0 || items[static_cast<size_t>(i)].section !=
                                             items[static_cast<size_t>(i - 1)].section);
    if (new_section) top += section_height + (i > 0 ? section_gap : 0.f);
    if (i < active) top += row_height;
  }
  return top;
}

// 高亮位置不变（同 index）时保留/钳制旧 offset；位置变化时才把新高亮滚入视口。
inline float reconcileComposerCandidateOffset(int old_active, int new_active, float old_offset,
                                               float new_active_top, float new_total,
                                               float row_height, float view_height) {
  const float max_offset = std::max(0.f, new_total - view_height);
  const float base = std::clamp(old_offset, 0.f, max_offset);
  if (new_active == old_active) return base;
  float offset = base;
  if (new_active_top < offset) offset = new_active_top;
  else if (new_active_top + row_height > offset + view_height) {
    offset = new_active_top + row_height - view_height;
  }
  return std::clamp(offset, 0.f, max_offset);
}

}  // namespace dsh::ui
