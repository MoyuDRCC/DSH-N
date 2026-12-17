#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>

namespace dsh::ui {

// Computer Use 专用动作行视图（严格对齐原版 cua/src/client/actions/ActionRow.tsx + action-model.ts + key-notation.ts）
void renderCuaActionItem(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const DshPalette& pal,
                         float body_fs,
                         float secondary_fs,
                         std::function<void()> on_toggle_collapse = nullptr);

}  // namespace dsh::ui
