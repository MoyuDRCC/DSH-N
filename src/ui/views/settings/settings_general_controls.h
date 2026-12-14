#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

struct PillOption {
  std::wstring value;
  std::wstring label;
};

// 原版高对比黑白 Switch（36×20px，120ms 滑块平移）
void renderHighContrastSwitch(const DshPalette& pal,
                              bool checked,
                              bool disabled,
                              std::function<void(bool)> on_change);

// 原版无边框浅灰底胶囊下拉选择器（h36, r12；支持忙态旋转图标与禁用）
void renderPillSelector(const DshPalette& pal,
                        const std::vector<PillOption>& options,
                        std::wstring_view current_value,
                        std::function<void(std::wstring)> on_select,
                        float menu_width = 188.f,
                        bool busy = false,
                        std::wstring_view fallback_label = {});

// 原版字号步进器行（72×36 灰底胶囊 + 悬停右侧上下微按钮 + px 单位 + 可选展开披露箭头）
void renderFontSizeStepperRow(const DshPalette& pal,
                              std::wstring_view title,
                              std::wstring_view desc,
                              int value,
                              int min_val,
                              int max_val,
                              std::function<void(int)> on_change,
                              bool with_expander,
                              bool expanded,
                              std::wstring_view expander_tip,
                              std::function<void()> on_toggle_expand,
                              bool with_divider = true);

// 字体族输入行（失焦或 Enter 提交，留空恢复内置字体栈）
void renderFontFamilySettingRow(const DshPalette& pal,
                                std::wstring_view title,
                                std::wstring_view desc,
                                const std::string& persisted_utf8,
                                std::wstring_view placeholder,
                                std::function<void(std::string)> on_commit,
                                bool with_divider = true);

// 命令行工具 (dsh) PATH 安装与卸载管理行
void renderCliPathRow(const std::shared_ptr<AppController>& ctrl,
                      const DshPalette& pal,
                      bool with_divider = true);

}  // namespace dsh::ui
