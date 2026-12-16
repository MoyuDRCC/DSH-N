#pragma once

#include "base/result.h"
#include "plugin/services/cua_service.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::agent {
class IUserInteractionGate;
}  // namespace dsh::agent

namespace dsh::plugin::cua {

// 插件全局运行配置（支持热更新）
struct CuaConfig {
  bool allow_all_apps = false;
  bool block_system_input = true;  // 默认禁止请求系统鼠键输入，需用户在插件详情页显式开启
  std::vector<std::string> blocked_apps;
  int max_elements = 2000;
  int max_depth = 25;
  int max_click_hold_ms = 5000;
  int drag_duration_ms = 400;
  int drag_steps = 20;
  int64_t timeout_ms = 30'000;
  // 防抢占（默认本机 A 方案）
  bool yield_on_user_input = true;
  bool preserve_clipboard = true;
  bool show_floating_pip = true;
  bool block_preview = false;     // 显式屏蔽实时画面推流浮窗（对应配置键 ui-cua.blockPreview）
  bool block_animations = false;  // 以静态或减动模式呈现操作反馈（对应配置键 ui-cua.blockAnimations）
  // 隔离沙盒模式（默认关闭，需用户在插件配置页手动开启）
  bool sandbox_enabled = false;
  std::string sandbox_backend = "windows_sandbox";  // "windows_sandbox" | "remote_agent"
  std::string sandbox_workspace_mount = "readonly"; // "none" | "readonly" | "readwrite"
};

struct CuaAppInfo {
  std::string app_id;       // 稳定规范键（小写 AUMID 或小写规范 .exe 路径）
  std::string display_name;
  std::string exe_path;     // 规范可执行文件路径（UWP 应用可为空）
  std::string aumid;        // shell:AppsFolder AUMID（传统桌面程序可为空）
  bool running = false;
  int window_count = 0;
};

struct CuaWindowInfo {
  std::string window_id;    // 十六进制 HWND 字符串（如 "0x1A02B4"）
  uintptr_t hwnd_val = 0;
  uint32_t pid = 0;
  std::string app_id;
  std::string exe_name;
  std::string exe_path;
  std::string title;
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  uint32_t dpi = 96;
  bool minimized = false;
  bool foreground = false;
  bool elevated = false;
};

struct CuaCoordFrame {
  std::string window_id;
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  uint32_t dpi = 96;
  bool has_image = false;
  int img_w = 0;
  int img_h = 0;
};

struct CuaHeldInput {
  bool is_mouse = false;
  std::string label;
  uint16_t vk = 0;
  bool extended = false;
  std::string mouse_button;  // "left" | "right" | "middle"
};

struct CuaCapturedImage {
  std::vector<uint8_t> bytes;
  std::string media_type;  // "image/jpeg" | "image/png" | "image/webp"
  int width = 0;
  int height = 0;
  int raw_width = 0;
  int raw_height = 0;
  std::string capture_method;  // "wgc" | "print_window" | "bitblt"
  CuaWindowInfo window;
};

struct CuaUiaStateResult {
  std::string snapshot_id;
  std::string tree_text;
  int element_count = 0;
  bool truncated = false;
  bool has_unreadable_elements = false;  // 读取期间有后代节点失效时为 true，树中包含占位标记
  CuaWindowInfo window;
};

struct CuaElementPoint {
  uintptr_t hwnd_val = 0;  // 所属目标窗口句柄，供反馈覆层校验窗口可见性与最小尺寸
  int screen_x = 0;
  int screen_y = 0;
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  std::string name;
  std::string control_type;
};

std::string toLowerAscii(std::string_view s);
std::string trimAscii(std::string_view s);
std::string formatHwndId(uintptr_t hwnd_val);
std::optional<uintptr_t> parseHwndId(std::string_view raw);

// 收集应用权限共享属性（规范化 AUMID 与可执行文件路径，去重）
std::vector<std::string> collectCuaAppAttributes(const CuaAppInfo& app);
bool hasSharedCuaAttribute(const std::vector<std::string>& a, const std::vector<std::string>& b);

// 字符串黑名单匹配（进程名、完整路径、AUMID 或窗口标题包含任一关键词即阻断）
bool matchesBlockedKeywords(std::string_view hay, const std::vector<std::string>& blocked);

// 提取 Windows 应用可执行文件的 32x32 图标并缓存为 PNG 文件路径（失败返回空串）
std::string extractCuaAppIconPng(std::string_view exe_path, const std::filesystem::path& cache_dir);

// 实时环境探测与桌面会话锁屏检查
CuaEnvStatus queryNativeEnvStatus();
Result<void> requireInteractiveDesktop();

// 应用枚举、解析、启动与窗口生命周期管理（硬过滤当前进程自身窗口）
std::vector<CuaAppInfo> listDesktopApps(const std::vector<std::string>& blocked_apps);
Result<CuaAppInfo> resolveDesktopApp(std::string_view selector, const std::vector<std::string>& blocked_apps);
Result<CuaAppInfo> launchDesktopApp(const CuaAppInfo& app, int64_t timeout_ms, std::stop_token stop);
std::vector<CuaWindowInfo> listAppWindows(std::string_view app_id);
Result<CuaWindowInfo> resolveAppWindow(std::string_view app_id, std::string_view window_id);
Result<CuaWindowInfo> activateAppWindow(const CuaWindowInfo& win);
Result<CuaWindowInfo> showAppWindow(const CuaWindowInfo& win);
Result<CuaWindowInfo> requireWindowForeground(const CuaWindowInfo& win);
Result<void> requirePointUnobscured(const CuaWindowInfo& win, int screen_x, int screen_y);
Result<void> checkNotBlockedWindow(const CuaWindowInfo& win, const std::vector<std::string>& blocked_apps);

// 坐标帧追踪器：绑定窗口最新截屏/观测几何，并在尺寸或 DPI 变更时自动失效
class CuaCoordTracker {
public:
  void observeWindow(std::string_view session_id, const CuaWindowInfo& win);
  void recordScreenshot(std::string_view session_id, const CuaWindowInfo& win, int img_w, int img_h);
  Result<std::pair<int, int>> mapToDesktopPixel(std::string_view session_id,
                                                const CuaWindowInfo& live_win,
                                                double x,
                                                double y,
                                                bool relative) const;
  void clearSession(std::string_view session_id);

private:
  static std::string makeKey(std::string_view session_id, std::string_view window_id);
  mutable std::mutex mu_;
  std::unordered_map<std::string, CuaCoordFrame> frames_;
};

// 原生 C++ COM UI Automation (IUIAutomation2) 引擎（独立 MTA 线程运行）
class CuaUiaEngine {
public:
  CuaUiaEngine();
  ~CuaUiaEngine();

  CuaUiaEngine(const CuaUiaEngine&) = delete;
  CuaUiaEngine& operator=(const CuaUiaEngine&) = delete;

  Result<CuaUiaStateResult> getState(std::string_view session_id,
                                     const CuaWindowInfo& win,
                                     bool details,
                                     int max_elements,
                                     int max_depth,
                                     int64_t timeout_ms,
                                     std::stop_token stop);
  Result<nlohmann::json> listActions(std::string_view session_id,
                                     std::string_view snapshot_id,
                                     std::string_view element_id);
  Result<nlohmann::json> performAction(std::string_view session_id,
                                       std::string_view snapshot_id,
                                       std::string_view element_id,
                                       std::string_view action,
                                       const nlohmann::json& argument);
  Result<nlohmann::json> invokeElement(std::string_view session_id,
                                       std::string_view snapshot_id,
                                       std::string_view element_id);
  Result<nlohmann::json> setElementValue(std::string_view session_id,
                                         std::string_view snapshot_id,
                                         std::string_view element_id,
                                         std::string_view value);
  Result<nlohmann::json> selectElementText(std::string_view session_id,
                                           std::string_view snapshot_id,
                                           std::string_view element_id,
                                           std::string_view text,
                                           std::string_view selection_type);
  Result<CuaElementPoint> locateElementCenter(std::string_view session_id,
                                              std::string_view snapshot_id,
                                              std::string_view element_id);
  // O(1) 查询快照对应的原生窗口句柄（供 UIA 动作续期窗口高亮边框，不触发 COM 往返）
  uintptr_t snapshotWindowHwnd(std::string_view session_id, std::string_view snapshot_id) const;
  void clearSession(std::string_view session_id);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 单窗口捕获引擎（优先 WinRT WGC，降级 PrintWindow，直接按模型视觉预算归一化）
class CuaCaptureEngine {
public:
  CuaCaptureEngine();
  ~CuaCaptureEngine();

  CuaCaptureEngine(const CuaCaptureEngine&) = delete;
  CuaCaptureEngine& operator=(const CuaCaptureEngine&) = delete;

  Result<CuaCapturedImage> captureWindow(const CuaWindowInfo& win,
                                         const std::filesystem::path& dsh_home,
                                         int64_t timeout_ms,
                                         std::stop_token stop);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 串行化键鼠输入与跨轮按住键追踪引擎
class CuaInputEngine {
public:
  CuaInputEngine();
  ~CuaInputEngine();

  Result<nlohmann::json> mouseMove(std::string_view session_id, const CuaWindowInfo& win, int sx, int sy);
  Result<nlohmann::json> click(std::string_view session_id,
                               const CuaWindowInfo& win,
                               int sx,
                               int sy,
                               std::string_view button,
                               int clicks,
                               const std::vector<std::string>& modifiers,
                               int hold_ms,
                               std::stop_token stop);
  Result<nlohmann::json> toggleMouse(std::string_view session_id,
                                     const CuaWindowInfo& win,
                                     std::string_view button,
                                     std::string_view direction);
  Result<nlohmann::json> drag(std::string_view session_id,
                              const CuaWindowInfo& win,
                              int from_x,
                              int from_y,
                              int to_x,
                              int to_y,
                              std::string_view button,
                              const std::vector<std::string>& modifiers,
                              int duration_ms,
                              int steps,
                              std::stop_token stop,
                              std::function<void(int, int)> on_step = nullptr);
  Result<nlohmann::json> scroll(std::string_view session_id,
                                const CuaWindowInfo& win,
                                int sx,
                                int sy,
                                double delta_lines_x,
                                double delta_lines_y);
  Result<nlohmann::json> typeText(std::string_view session_id,
                                  const CuaWindowInfo& win,
                                  std::string_view text,
                                  std::stop_token stop);
  Result<nlohmann::json> pasteText(std::string_view session_id,
                                   const CuaWindowInfo& win,
                                   std::string_view text,
                                   std::string_view format,
                                   std::stop_token stop,
                                   bool preserve_clipboard = true);
  Result<nlohmann::json> pressKey(std::string_view session_id,
                                  const CuaWindowInfo& win,
                                  std::string_view key,
                                  const std::vector<std::string>& modifiers);
  Result<nlohmann::json> sendKeyEvent(std::string_view session_id,
                                      const CuaWindowInfo& win,
                                      std::string_view key,
                                      std::string_view direction);

  std::vector<std::string> heldLabels(std::string_view session_id) const;
  int releaseHeldInputs(std::string_view session_id);
  void releaseAllSessions();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 会话级按应用授权管理器（支持单应用允许、允许所有应用、拒绝、撤销与实时 UI 同步）
class CuaConsentManager {
public:
  explicit CuaConsentManager(std::filesystem::path storages_root = {});
  ~CuaConsentManager() = default;

  void setConfig(CuaConfig cfg);
  CuaConfig config() const;

  // 在 get_app 时确保目标应用已获授权（未授权时通过 interaction 弹窗 fail-closed 询问）
  Result<std::string> ensureAppAuthorized(std::string_view session_id,
                                          std::string_view call_id,
                                          int delegation_depth,
                                          const CuaAppInfo& app,
                                          agent::IUserInteractionGate* interaction,
                                          std::stop_token stop);

  // 本机桌面系统键鼠每会话二次审批（子智能体直接拒绝，批准状态随会话清理自动释放）
  Result<void> ensureSystemInputAuthorized(std::string_view session_id,
                                           std::string_view call_id,
                                           int delegation_depth,
                                           agent::IUserInteractionGate* interaction,
                                           std::stop_token stop);

  // 根据 app_handle 校验会话内授权是否依然有效（含黑名单与撤销代际复核）
  Result<CuaAppInfo> resolveAuthorizedApp(std::string_view session_id, std::string_view app_handle) const;

  void clearSession(std::string_view session_id);
  void clearAllHandles();
  void bindRevokeCallback(std::function<void(std::string_view session_id)> on_revoke);
  // 绑定根会话解析器：委托子智能体查询父链路至根会话以共享其已允许授权
  void setRootSessionResolver(std::function<std::string(std::string_view session_id)> resolver);
  std::string resolveRootSessionId(std::string_view session_id) const;

  CuaEnvStatus queryEnvStatus() const;
  bool isSessionAllowAll(std::string_view session_id) const;
  void setSessionAllowAll(std::string_view session_id, bool allow_all);
  std::vector<CuaAppDecisionRow> listSessionDecisions(std::string_view session_id) const;
  void revokeApp(std::string_view session_id, std::string_view app_id);
  void clearRefusal(std::string_view session_id, std::string_view app_id);
  std::vector<CuaAppDecisionRow> listSavedAppDecisions() const;
  void resetSavedAppDecision(std::string_view app_id);
  void setUiNotify(std::function<void()> notify);

private:
  struct SessionConsentState;
  struct PersistentGrant {
    std::string app_id;
    std::string display_name;
    std::string exe_path;
    std::vector<std::string> attributes;
  };
  void loadPersistentGrantsLocked();
  void savePersistentGrantsLocked() const;
  void fireUiNotify() const;

  std::filesystem::path storages_root_;

  mutable std::mutex cfg_mu_;
  CuaConfig cfg_;

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<SessionConsentState>> sessions_;
  std::unordered_map<std::string, bool> session_system_input_approved_;  // 根会话 -> 系统键鼠二次审批结果
  std::vector<PersistentGrant> persistent_grants_;
  std::vector<PersistentGrant> persistent_denials_;
  std::mutex ask_locks_mu_;
  std::unordered_map<std::string, std::shared_ptr<std::mutex>> ask_locks_;
  uint64_t next_handle_seq_ = 1;

  mutable std::mutex notify_mu_;
  std::function<void()> ui_notify_;
  std::function<void(std::string_view)> on_revoke_;
  std::function<std::string(std::string_view)> root_session_resolver_;
};

}  // namespace dsh::plugin::cua
