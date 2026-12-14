#pragma once

#include "ui/model/chat_models.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染轮尾持久区：ChangedFiles 审查卡、交付文件网格、PlanCards 计划卡（含完整 Markdown 预览弹窗）、推荐动作卡与操作栏
void renderTurnTailItem(const std::shared_ptr<AppController>& ctrl,
                        const ChatDisplayItem& item,
                        const DshPalette& pal,
                        float body_fs,
                        float content_w);

}  // namespace dsh::ui
