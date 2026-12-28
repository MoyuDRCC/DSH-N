#pragma once

#include "base/result.h"
#include "plugin/desktop/cua/cua_coord_tracker.h"
#include "plugin/services/cua_service.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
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

namespace dsh::compat {
struct JsonUnitDocument;
}  // namespace dsh::compat

namespace dsh::plugin::cua {

// standaloneRunCode 的默认执行参数（cua_run_code 独立 runtime）
struct CuaStandaloneRunCodeConfig {
  int64_t default_timeout_ms = 120'000;
  int64_t max_timeout_ms = 600'000;
  size_t max_output_bytes = 67'108'864;
  int max_sub_calls_per_minute = 1024;
  size_t max_parallel_sub_calls = 10;
};

// inputGap 的单动作静默策略
struct CuaInputGapPolicyConfig {
  bool enabled = true;
  int quiet_for_ms = 500;
  int max_wait_ms = 1000;
  bool keyboard_only = false;
};

struct CuaInputGapConfig {
  CuaInputGapPolicyConfig show{false, 500, 2000, true};
  CuaInputGapPolicyConfig activate{true, 1000, 4000, true};
  CuaInputGapPolicyConfig use_system_input{true, 500, 1000, false};
};

// screenshotTarget：未配置时沿用按模型路由的默认图像归一化
struct CuaScreenshotTargetConfig {
  int long_edge = 2048;
  int64_t max_bytes = 2'097'152;
};

// 插件全局运行配置（支持热更新）
struct CuaConfig {
  bool block_system_input = false;  // 默认允许按需申请显式 Level 1 系统输入；scroll 始终走系统指针，不受此开关限制
  int max_elements = 2000;
  int max_depth = 25;
  int max_app_matches = 20;
  int recent_activity_window_ms = 30'000;  // 0 表示关闭最近活动监控（recentActivityWindowMs: 'off'）
  CuaInputGapConfig input_gap;
  int max_click_hold_ms = 5000;
  int drag_duration_ms = 400;
  int drag_steps = 20;
  int64_t timeout_ms = 60'000;
  int64_t approval_timeout_ms = 30'000;  // CUA 应用/系统输入审批与首次引导阻塞超时（0 表示永不超时）
  bool require_system_input_approval = true;  // requireSystemInputApproval
  bool offer_skill = true;               // 默认向技能目录注册内置 computer-use 技能
  bool progressive_disclosure = true;    // 默认把 CUA API 参考与平台规则移入 computer-use 技能，系统提示只留短指引
  size_t max_clipboard_bytes = 32u * 1024u * 1024u;  // maxClipboardBytes：paste 载荷与宿主机剪贴板快照的字节上限
  std::optional<CuaScreenshotTargetConfig> screenshot_target;  // screenshotTarget：显式固定截图的目标长边与编码字节上限
  // agentPreset：false 表示所有 Agent 都直接暴露 cua；字符串限定哪个 Agent preset 用 raw cua
  bool agent_preset_all = false;
  std::string agent_preset = "ptc";
  CuaStandaloneRunCodeConfig standalone_run_code;
  bool block_preview = false;     // 显式屏蔽实时画面推流浮窗（对应配置键 ui-cua.blockPreview）
  bool block_animations = false;  // 以静态或减动模式呈现操作反馈（对应配置键 ui-cua.blockAnimations）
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

struct CuaHeldInput {
  bool is_mouse = false;
  bool is_background = false;
  uintptr_t target_hwnd = 0;
  uintptr_t recipient_hwnd = 0;
  std::string label;
  uint16_t vk = 0;
  bool extended = false;
  std::string mouse_button;  // "left" | "right" | "middle"
  std::string app_handle;   // appHandle：按下时所用的应用句柄，供 native getHeldInputs 原样报告
  std::string window_id;    // windowId：DSH-N 的窗口 ID（如 0x1A02B4），即按下时解析到的目标窗口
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
  bool diff_applied = false;             // show_diff=true 且成功产出紧凑增量 Diff 时为 true
  std::string diff_fallback_reason;      // 溢出或 Diff 过大回退完整树时的说明文本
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

// 仅查询已缓存的 Windows 应用图标 PNG 路径（不触发提取或文件系统写入；未命中返回空串）
std::string cachedCuaAppIconPng(std::string_view exe_path, const std::filesystem::path& cache_dir);
// 提取 Windows 应用可执行文件的 32x32 图标并缓存为 PNG 文件路径（失败返回空串）
std::string extractCuaAppIconPng(std::string_view exe_path, const std::filesystem::path& cache_dir);
// 读取原生应用图标并编码为 ApplicationIcon（64x64 限定的 data:image/png;base64,...）。
// 目标不存在（或 shell:AppsFolder 无法解析）返回空串；目标存在但 artwork 不可读时使用系统通用应用图标。
std::string readCuaAppIconDataUrl(std::string_view path);
// 把 native applicationIcons 返回的 PNG data URL 解码并原子写入该可执行文件的应用图标缓存，返回缓存文件路径（失败为空）。
std::string writeCuaAppIconCachePng(std::string_view exe_path, const std::filesystem::path& cache_dir, std::string_view data_url);

// 实时环境探测与桌面会话锁屏检查
CuaEnvStatus queryNativeEnvStatus();
Result<void> requireInteractiveDesktop();

// 应用枚举、搜索、解析、启动与窗口生命周期管理（硬过滤当前进程自身窗口）
std::vector<CuaAppInfo> listDesktopApps();
Result<std::vector<CuaAppInfo>> findDesktopApps(std::string_view query, int max_matches = 20);
Result<CuaAppInfo> resolveDesktopApp(std::string_view selector);
Result<nlohmann::json> getUiaActionSchema(std::string_view uia_action);
Result<CuaAppInfo> launchDesktopApp(const CuaAppInfo& app, int64_t timeout_ms, std::stop_token stop);
std::vector<CuaWindowInfo> listAppWindows(std::string_view app_id);
Result<CuaWindowInfo> resolveAppWindow(std::string_view app_id, std::string_view window_id);
Result<CuaWindowInfo> activateAppWindow(const CuaWindowInfo& win);
Result<CuaWindowInfo> showAppWindow(const CuaWindowInfo& win);
Result<CuaWindowInfo> requireWindowForeground(const CuaWindowInfo& win);
Result<void> requirePointUnobscured(const CuaWindowInfo& win, int screen_x, int screen_y);
Result<void> checkNotBlockedWindow(const CuaWindowInfo& win);
Result<void> checkNotBlockedWindowHwnd(uintptr_t hwnd_val);
// UIPI 完整性预检：比较 TokenIntegrityLevel RID 与 TokenUIAccess，阻止越权输入与 UIA 写操作
Result<void> requireWindowControllable(uintptr_t hwnd_val);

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
                                     std::stop_token stop,
                                     bool show_diff = false,
                                     bool include_menus = false);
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
                                           std::string_view selection_type,
                                           std::string_view prefix = {},
                                           std::string_view suffix = {});
  Result<CuaElementPoint> locateElementCenter(std::string_view session_id,
                                              std::string_view snapshot_id,
                                              std::string_view element_id,
                                              uintptr_t expected_hwnd = 0);
  // O(1) 查询快照对应的原生窗口句柄（供 UIA 动作续期窗口高亮边框，不触发 COM 往返）
  uintptr_t snapshotWindowHwnd(std::string_view session_id, std::string_view snapshot_id) const;
  void notifyWindowClosed(uintptr_t hwnd_val);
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
                                         std::stop_token stop,
                                         const CuaScreenshotTargetConfig* screenshot_target = nullptr);
  void releaseWindow(uintptr_t hwnd_val);
  void releaseAll();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 串行化键鼠输入与跨轮按住键追踪引擎（统一路由 Level 4 后台窗口消息与 Level 1 系统键鼠）
class CuaInputEngine {
public:
  CuaInputEngine();
  ~CuaInputEngine();

  Result<nlohmann::json> mouseMove(std::string_view session_id,
                                   const CuaWindowInfo& win,
                                   int sx,
                                   int sy,
                                   bool use_system_input = false);
  // 相对位移（moveBy）：窗口路线从客户区中心加位移并夹取，系统路线直接投递相对移动
  Result<nlohmann::json> mouseMoveRelative(std::string_view session_id,
                                           const CuaWindowInfo& win,
                                           int dx,
                                           int dy,
                                           bool use_system_input = false);
  Result<nlohmann::json> click(std::string_view session_id,
                               const CuaWindowInfo& win,
                               int sx,
                               int sy,
                               std::string_view button,
                               int clicks,
                               const std::vector<std::string>& modifiers,
                               int hold_ms,
                               int max_hold_ms,
                               bool use_system_input,
                               std::stop_token stop);
  Result<nlohmann::json> toggleMouse(std::string_view session_id,
                                     const CuaWindowInfo& win,
                                     std::string_view button,
                                     std::string_view direction,
                                     bool use_system_input = false,
                                     std::string_view app_handle = {});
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
                              bool use_system_input,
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
                                  bool use_system_input,
                                  std::stop_token stop);
  Result<nlohmann::json> pasteText(std::string_view session_id,
                                   const CuaWindowInfo& win,
                                   std::string_view text,
                                   std::string_view format,
                                   bool use_system_input,
                                   std::stop_token stop,
                                   bool preserve_clipboard = true,
                                   size_t max_clipboard_bytes = 32u * 1024u * 1024u);
  Result<nlohmann::json> pressKey(std::string_view session_id,
                                  const CuaWindowInfo& win,
                                  std::string_view key,
                                  const std::vector<std::string>& modifiers,
                                  bool use_system_input = false,
                                  std::stop_token stop = {});
  Result<nlohmann::json> sendKeyEvent(std::string_view session_id,
                                      const CuaWindowInfo& win,
                                      std::string_view key,
                                      std::string_view direction,
                                      bool use_system_input = false,
                                      std::string_view app_handle = {});

  void clearWindowState(uintptr_t hwnd_val);
  std::vector<std::string> heldLabels(std::string_view session_id) const;
  int releaseHeldInputs(std::string_view session_id);
  // 当前按住输入的完整记录（只读快照，供 native getHeldInputs 按协议字段报告）
  std::vector<CuaHeldInput> heldInputs(std::string_view session_id) const;
  // 逆序释放并返回本次释放的记录（供 native releaseHeldInputs 的数组结果）
  std::vector<CuaHeldInput> releaseHeldInputsDetailed(std::string_view session_id);
  void releaseAllSessions();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 会话级按应用授权管理器（支持单应用允许、拒绝、撤销与实时 UI 同步）
class CuaConsentManager {
public:
  explicit CuaConsentManager(std::filesystem::path storages_root = {});
  ~CuaConsentManager() = default;

  void setConfig(CuaConfig cfg);
  CuaConfig config() const;
  bool offerSkill() const noexcept { return offer_skill_.load(std::memory_order_acquire); }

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
                                           std::stop_token stop,
                                           bool* newly_approved = nullptr);

  // 根据 app_handle 校验会话内授权是否依然有效（含持久化拒绝与会话决定的实时复核）
  Result<CuaAppInfo> resolveAuthorizedApp(std::string_view session_id, std::string_view app_handle) const;

  void clearSession(std::string_view session_id);
  void clearAllHandles();
  void bindRevokeCallback(std::function<void(std::string_view session_id)> on_revoke);
  // 绑定根会话解析器：委托子智能体查询父链路至根会话以共享其已允许授权
  void setRootSessionResolver(std::function<std::string(std::string_view session_id)> resolver);
  std::string resolveRootSessionId(std::string_view session_id) const;

  CuaEnvStatus queryEnvStatus() const;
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
  compat::JsonUnitDocument snapshotPersistentGrantsLocked() const;
  // 落盘授权状态；失败时记录日志并返回 false，由调用方决定是否提示
  bool flushPersistentGrants() const;
  // 会话清理代际：阻塞审批返回后若代际变化，说明会话已被销毁，不得回写授权
  uint64_t sessionEpochLocked(std::string_view session_id) const;
  std::vector<std::string> collectRelatedAttributesLocked(std::string_view app_id,
                                                          bool include_grants,
                                                          bool include_denials,
                                                          bool include_sessions,
                                                          const std::vector<std::string>& seed_attrs = {}) const;
  static bool erasePersistentMatchingLocked(std::vector<PersistentGrant>& list,
                                            std::string_view app_id,
                                            const std::vector<std::string>& attrs);
  static void pushDecisionDenyFirst(std::vector<CuaAppDecisionRow>& out, const CuaAppDecisionRow& row);
  static void sortDecisionRows(std::vector<CuaAppDecisionRow>& out);
  std::vector<std::string> collectDelegatedTargetSessions(const std::string& sid) const;
  void fireUiNotify() const;
  bool confirmFirstUseIfNeeded(std::string_view session_id,
                               int delegation_depth,
                               agent::IUserInteractionGate* interaction,
                               std::stop_token stop);

  std::filesystem::path storages_root_;

  mutable std::mutex cfg_mu_;
  CuaConfig cfg_;
  std::atomic<bool> offer_skill_{true};

  // 锁序约束：始终 persist_mu_ -> mu_（flushPersistentGrants 在 persist_mu_ 下短持 mu_ 快照最新状态再写盘，避免阻塞 mu_ 或乱序覆盖）
  mutable std::mutex persist_mu_;
  mutable std::mutex mu_;
  bool first_use_dismissed_ = false;
  std::unordered_map<std::string, std::shared_ptr<SessionConsentState>> sessions_;
  std::unordered_map<std::string, bool> session_system_input_approved_;  // 根会话 -> 系统键鼠二次审批结果
  struct PersistentSessionGrant {
    std::string session_id;
    PersistentGrant grant;
  };
  std::vector<PersistentGrant> persistent_grants_;
  std::vector<PersistentGrant> persistent_denials_;
  std::vector<PersistentSessionGrant> persistent_session_grants_;  // Allow for this session，跨重启保留
  std::unordered_map<std::string, uint64_t> session_clear_epochs_;  // session_id -> clearSession 次数（不随会话删除）
  std::mutex first_use_mu_;
  std::condition_variable first_use_cv_;
  bool first_use_in_flight_ = false;
  std::mutex ask_locks_mu_;
  std::unordered_map<std::string, std::shared_ptr<std::mutex>> ask_locks_;
  uint64_t next_handle_seq_ = 1;

  mutable std::mutex notify_mu_;
  std::function<void()> ui_notify_;
  std::function<void(std::string_view)> on_revoke_;
  std::function<std::string(std::string_view)> root_session_resolver_;
};

}  // namespace dsh::plugin::cua
