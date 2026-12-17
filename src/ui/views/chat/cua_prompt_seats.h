#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 原位一次性 Computer Use 首次使用引导席位（对齐原版 FirstUseNotice.tsx：含插件图标、三条说明、插件设置与 30s 倒计时确认）
void renderCuaFirstUseSeat(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           float seat_w);

// 原位 Computer Use 应用/系统键鼠授权审批席位（拒绝按钮显示 30s 实时倒计时，指针移入/聚焦/按键自动取消倒计时）
void renderCuaApprovalSeat(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           float seat_w);

}  // namespace dsh::ui
