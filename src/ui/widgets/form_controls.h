#pragma once

#include "el/ui.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <string_view>

namespace dsh::ui {

// 原版风格基础控件（字段标签与问号提示、黑白开关/复选框、主/次/危险/链接按钮、虚线槽容器）
void renderModelsFieldLabel(std::wstring_view text,
                            const DshPalette& pal,
                            std::wstring_view help_tooltip = {},
                            bool tertiary_regular = false);

void renderMonochromeSwitch(const DshPalette& pal,
                            bool checked,
                            bool disabled,
                            std::function<void(bool)> on_change);

void renderMonochromeCheckbox(const DshPalette& pal,
                              std::wstring_view label,
                              bool checked,
                              bool disabled,
                              std::function<void(bool)> on_change,
                              bool indeterminate = false);

void renderPrimaryActionBtn(const DshPalette& pal,
                            std::wstring_view label,
                            bool disabled,
                            std::function<void()> on_click);

void renderSecondaryOutlineBtn(const DshPalette& pal,
                               std::wstring_view label,
                               bool compact,
                               bool disabled,
                               std::function<void()> on_click);

void renderDangerTextBtn(const DshPalette& pal,
                         std::wstring_view label,
                         bool compact,
                         bool disabled,
                         std::function<void()> on_click);

void renderDangerOutlineBtn(const DshPalette& pal,
                            std::wstring_view label,
                            bool disabled,
                            std::function<void()> on_click);

void renderLinkTextBtn(const DshPalette& pal,
                       std::wstring_view label,
                       bool disabled,
                       std::wstring_view tooltip,
                       std::function<void()> on_click);

void renderDashedSlotBox(const DshPalette& pal,
                         float radius,
                         float fixed_height,
                         std::function<void()> on_click,
                         el::Slot content,
                         bool stop_propagation = true);

}  // namespace dsh::ui
