#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>

namespace dsh::ui {

// 输入框左下角未锁定会话模式选择器 + 首次浮动引导气泡（对齐原版 ComposerPresetNotice）
void renderComposerPresetSeat(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              float max_w,
                              std::function<void()> on_focus_composer);

}  // namespace dsh::ui
