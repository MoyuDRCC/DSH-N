#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string_view>

namespace dsh::ui {

// 工具行通用轻量视觉原语（由 tool_card_view 与 ptc_subcall_view 共用）
void renderToolSepDot(const DshPalette& pal);
void renderToolVariantIcon(ToolVariant variant, float size, el::Color color);
void renderToolDottedLinkText(std::wstring_view text,
                              float font_size,
                              float line_h,
                              el::TokenId color_tok,
                              el::Color line_col,
                              std::function<void()> on_click,
                              float max_w = 0.f,
                              bool running = false,
                              el::Color highlight_col = el::Color(0u));

// 渲染 PTC run_code 折叠卡片内的子工具调用列表（computer_use 子调用直接委托原生 CUA 动作行与截图灯箱）
void renderPtcSubCallsList(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal,
                           float body_fs,
                           float secondary_fs);

}  // namespace dsh::ui
