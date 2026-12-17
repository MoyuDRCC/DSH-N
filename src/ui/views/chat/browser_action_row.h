#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string_view>

namespace dsh::ui {

// 判断工具名是否为内置浏览器操控动作（统一走紧凑单行视觉卡片与截图落点回显）
bool isBrowserActionToolName(std::wstring_view tool_name) noexcept;

// 内置浏览器操控紧凑动作行视图（对齐 CUA ActionRow 视觉语言，并支持截图点击落点准星叠加）
void renderBrowserActionItem(const std::shared_ptr<AppController>& ctrl,
                             const ChatDisplayItem& item,
                             const DshPalette& pal,
                             float body_fs,
                             float secondary_fs,
                             std::function<void()> on_toggle_collapse = nullptr);

}  // namespace dsh::ui
