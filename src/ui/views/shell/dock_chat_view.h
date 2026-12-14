#pragma once

#include "el/dock/model.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染右侧 Dock 嵌入式会话/子代理对话标签页（支持从侧边栏拖入会话或子代理卡片一键在侧栏打开）
void renderDockSessionChatTab(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const el::dock::DockTab& tab);

}  // namespace dsh::ui
