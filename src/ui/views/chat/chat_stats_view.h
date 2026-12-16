#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染「统计」对话页签：工具栏、吸顶汇总行与 Turn → Step → Call 三级折叠手风琴表
void renderChatStatsView(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

}  // namespace dsh::ui
