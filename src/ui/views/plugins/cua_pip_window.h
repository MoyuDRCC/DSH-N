#pragma once

#include "el/ui.h"
#include "plugin/services/cua_service.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>

namespace dsh::ui {

class AppController;

// Computer Use 置顶悬浮监控窗口控制器（仅在 UI 线程调用）
class CuaPipController {
public:
  explicit CuaPipController(el::App* app);
  ~CuaPipController();

  void setApp(el::App* app);

  // 根据 CuaAccessService 实时状态同步多窗口投屏，并刷新/收起用户手动钉选的主悬浮窗
  void syncWithController(const std::shared_ptr<AppController>& ctrl);

  // 用户在插件设置页手动点击「打开悬浮小窗」时置顶弹出并保持常驻
  void openPinned(const std::shared_ptr<AppController>& ctrl);

  // 关闭悬浮小窗并停止预览帧流
  void closeWindow();

  // 应用退出期永久回收悬浮窗、本机投屏后台线程并解绑 el::App*
  void shutdown();

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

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
    bool cua_active);

}  // namespace dsh::ui
