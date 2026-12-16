#pragma once

#include "el/ui.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

struct DshRichTooltipOpts {
  el::Placement placement = el::Placement::AboveCenter;
  int delay_ms = 300;
  float max_width = 300.f;
  bool open_on_click = false;
  bool only_when_clipped = false;
  std::wstring clipped_text;
  el::FontSpec clipped_font{};
  float clip_container_w = 0.f;
  bool disabled = false;
  uint64_t dismiss_epoch = 0;
  std::shared_ptr<int> open_counter;  // 打开态 RAII 计数（组件卸载时自动递减，避免滚动回收后泄漏）
  std::function<void(bool)> on_open_change;
};

// 增强暗色提示：支持仅文本溢出时挂载（only_when_clipped）与点击固定（open_on_click 暗色无箭头受控 Popover）
void renderDshRichTooltip(std::wstring_view tip_text,
                          const DshRichTooltipOpts& opts,
                          el::Slot content,
                          el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

}  // namespace dsh::ui
