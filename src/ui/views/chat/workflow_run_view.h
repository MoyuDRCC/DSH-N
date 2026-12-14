#pragma once

#include "ui/model/chat_models.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染工作流执行进度与结果卡片（展示目标、阶段列表、子智能体调用数、耗时与后台任务标记）
void renderWorkflowRunCard(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal);

}  // namespace dsh::ui
