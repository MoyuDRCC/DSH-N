#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 对齐原版 OpenTargetButton：展示真实系统默认关联应用图标 + 下拉切换应用 / 在资源管理器中显示的分体按钮
void renderOpenFileTargetButton(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                const std::wstring& full_path);

}  // namespace dsh::ui
