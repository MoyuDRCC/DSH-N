#pragma once

#include "el/ui.h"
#include "ui/theme/dsh_theme.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

enum class SegmentedSliderPreset : uint8_t {
  TabsSm,
  Control,
};

struct SegmentedSliderItem {
  std::string key;
  std::wstring label;
  bool disabled = false;
};

// 原版双预设纯绘制分段滑块（TabsSm 34px / Control 36px）：零重排平移指示器，支持方向键循环导航与减弱动效降级
void renderDshSegmentedSlider(
    SegmentedSliderPreset preset,
    const std::vector<SegmentedSliderItem>& items,
    std::string_view active_key,
    const DshPalette& pal,
    std::function<void(const std::string&)> on_select,
    float min_width = 0.f,
    bool disabled = false,
    el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

}  // namespace dsh::ui
