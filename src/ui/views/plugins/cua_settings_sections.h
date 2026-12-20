#pragma once

#include "plugin/services/cua_service.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

class AppController;

// Computer Use 详情页「偏好设置」即时保存状态（与原版 ui-cua 共享字段对齐）
struct CuaPreferencesViewState {
  bool block_preview = false;
  bool block_animations = false;
  bool block_system_input = true;
};

// 渲染对齐原版 PermissionPanel 的说明文案与即时保存「偏好设置」卡片（显示预览、显示动画、允许系统键鼠）
void renderCuaGuidanceAndPreferencesSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const plugin::CuaEnvStatus& env,
    const CuaPreferencesViewState& prefs,
    bool cua_service_present);

}  // namespace dsh::ui
