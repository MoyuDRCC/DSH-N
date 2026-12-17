#pragma once

#include "el/ui.h"
#include "plugin/services/cua_service.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>

namespace dsh::ui {

class AppController;

// Computer Use 置顶悬浮监控 / 沙盒画中画窗口控制器（仅在 UI 线程调用）
class CuaPipController {
public:
  explicit CuaPipController(el::App* app);
  ~CuaPipController();

  void setApp(el::App* app);

  // 根据 CuaAccessService 实时状态自动打开/刷新/收起悬浮窗
  void syncWithController(const std::shared_ptr<AppController>& ctrl);

  // 用户在插件设置页手动点击「打开悬浮小窗」时置顶弹出并保持常驻
  void openPinned(const std::shared_ptr<AppController>& ctrl);

  // 关闭悬浮小窗并停止远程预览流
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
  bool offer_skill = true;
  int64_t approval_timeout_ms = 30'000;
};

// 渲染对齐原版 PermissionPanel 的说明文案与即时保存「偏好设置」卡片（4 个开关 + 1 个审批超时下拉）
void renderCuaGuidanceAndPreferencesSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const plugin::CuaEnvStatus& env,
    const CuaPreferencesViewState& prefs,
    bool cua_active);

// 渲染 Computer Use 设置页中的「运行模式、防抢占与隔离沙盒」区块（供 cua_config_card.cpp 调用）
struct CuaModeDraftState {
  bool yield_on_user_input = true;
  bool preserve_clipboard = true;
  bool show_floating_pip = true;
  bool sandbox_enabled = false;
  std::string sandbox_backend = "windows_sandbox";
  std::string sandbox_workspace_mount = "readonly";
  std::string remote_bind_host;
};

void renderCuaModeAndSandboxSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const std::shared_ptr<plugin::CuaAccessService>& cua_svc,
    const CuaModeDraftState& snap,
    bool sandbox_draft_dirty,
    bool bind_host_valid,
    std::function<void(std::string_view key, bool val)> on_toggle,
    std::function<void(std::string_view key, std::string val)> on_select);

}  // namespace dsh::ui
