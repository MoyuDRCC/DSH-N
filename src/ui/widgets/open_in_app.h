#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 对齐原版 OpenTargetButton：支持工具栏紧凑态（24px）与空态突出态（36px 含文字标签）
void renderOpenFileTargetButton(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                const std::wstring& full_path,
                                bool prominent = false);

}  // namespace dsh::ui
