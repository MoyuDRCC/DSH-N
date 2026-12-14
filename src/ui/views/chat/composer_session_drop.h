#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 拖拽左侧会话到输入框上方时的投递覆盖层（松手在光标处插入 @session:<id>，悬停时抑制右边缘侧栏提示）
void renderComposerSessionDropOverlay(const std::shared_ptr<AppController>& ctrl,
                                      const DshPalette& pal,
                                      bool can_accept_drop);

}  // namespace dsh::ui
