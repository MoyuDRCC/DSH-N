#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

struct CuaEnvStatus {
  bool desktop_interactive = false;
  bool wgc_available = false;
  bool uia_available = false;
  bool process_elevated = false;
  bool sandbox_feature_available = false;
  int virtual_w = 0;
  int virtual_h = 0;
  int monitor_count = 0;
};

enum class CuaAppDecisionState : uint8_t {
  Allowed = 0,
  Denied = 1,
};

struct CuaAppDecisionRow {
  std::string session_id;
  std::string app_id;
  std::string display_name;
  std::string exe_path;
  CuaAppDecisionState state = CuaAppDecisionState::Denied;
  std::vector<std::string> attributes;  // 共享权限属性（aumid:<lower> / exe:<lower>）
  bool persistent = false;              // 跨会话持久化（始终允许 / 始终拒绝）标记
};

enum class CuaExecutionMode : uint8_t {
  Local = 0,
  WindowsSandbox = 1,
  RemoteAgent = 2,
};

enum class CuaRunState : uint8_t {
  Idle = 0,
  Running = 1,
  PausedByUser = 2,
  ManualTakeover = 3,
};

enum class CuaSandboxState : uint8_t {
  Stopped = 0,
  Starting = 1,
  WaitingForAgent = 2,
  Connected = 3,
  Error = 4,
};

struct CuaLiveSnapshot {
  CuaExecutionMode mode = CuaExecutionMode::Local;
  CuaRunState run_state = CuaRunState::Idle;
  CuaSandboxState sandbox_state = CuaSandboxState::Stopped;
  bool sandbox_enabled = false;
  bool sandbox_available = false;
  bool show_pip_enabled = true;
  bool block_preview = false;
  bool block_animations = false;
  bool yield_enabled = true;
  int64_t last_action_at_ms = 0;
  std::string sandbox_backend = "windows_sandbox";
  std::string sandbox_workspace_mount = "readonly";
  std::string sandbox_status_msg;
  std::string remote_peer_name;
  std::string remote_pair_command;
  std::string active_app_name;
  std::string active_window_title;
  std::string active_action;
  int active_call_count = 0;
  // 最近一次点击/拖拽落点可视化反馈（预览图归一化坐标 0..1，< 0 表示无）
  double last_marker_nx = -1.0;
  double last_marker_ny = -1.0;
  int64_t last_marker_ms = 0;
  std::string last_marker_action;
};

struct CuaPreviewFrame {
  uint64_t seq = 0;
  int width = 0;
  int height = 0;
  std::vector<uint8_t> jpeg_bytes;
  std::string window_id;
  std::string app_name;
  std::string target_title;
  int64_t captured_at_ms = 0;
};

// 本机 CUA 活跃实时投屏目标（由本地窗口操作自动登记，驱动多窗口 15fps 原生悬浮预览）
struct CuaCastTarget {
  std::string session_id;
  std::string window_id;
  uintptr_t hwnd_val = 0;
  std::string app_name;
  std::string title;
  int width = 0;
  int height = 0;
  int64_t last_active_ms = 0;
  int64_t expires_at_ms = 0;  // 自动回收截止时间戳（操作续期 60s，turn/end 收口至 10s）
};

// 本地实时投屏窗口单帧 RGBA8888 缓冲（由 WGC 零 Shader GPU 缩放提供，UI 侧零拷贝上传纹理）
struct CuaCastFrameRgba {
  int width = 0;
  int height = 0;
  uint64_t hash = 0;
  bool changed = false;
  std::vector<uint8_t> rgba;
};

// 客户端投屏画布虚拟指针叠加快照（独立于 WDA_EXCLUDEFROMCAPTURE 截屏绘制）
struct CuaCastPointerSnapshot {
  bool visible = false;
  double norm_x = -1.0;        // 目标窗口内容归一化 X (0..1)
  double norm_y = -1.0;        // 目标窗口内容归一化 Y (0..1)
  float angle_rad = 0.f;       // 飞行动态倾角（弧度）
  uint64_t pose_seq = 0;       // 位置/姿态版本号（驱动静态画面按需重绘）
  uint64_t click_seq = 0;      // 点击脉冲序号
  int64_t click_age_ms = -1;   // 距最近点击的经过毫秒数（<0 表示无活跃点击动画）
  int click_count = 1;         // 单击/双击
  int hold_ms = 0;             // 长按/拖拽时长
  bool reduced_motion = false; // 是否启用减动静态反馈
};

enum class CuaSessionAppStatus : uint8_t {
  Running = 0,   // 60s 活跃窗口内正在操控
  Done = 1,      // 仍持有应用句柄但当前空闲
  Inactive = 2,  // 句柄已关闭或已撤销
};

// 会话级实时操控应用快照（供会话面板 order=400 与会话岛联动展示）
struct CuaSessionAppRow {
  std::string app_id;
  std::string display_name;
  std::string exe_path;
  std::string icon_png_path;
  CuaSessionAppStatus status = CuaSessionAppStatus::Inactive;
  int64_t last_used_at_ms = 0;
};

struct CuaTakeoverEvent {
  std::string kind;  // "move" | "down" | "up" | "wheel" | "key_down" | "key_up" | "char"
  double norm_x = 0.0;
  double norm_y = 0.0;
  int button = 0;        // 0=left, 1=right, 2=middle
  int wheel_delta = 0;   // 120 倍数
  uint32_t vk = 0;
  uint32_t ch = 0;
  bool shift = false;
  bool ctrl = false;
  bool alt = false;
};

// Computer Use 运行态、授权管理与隔离沙盒控制服务（由 dsh_plugin_desktop 注册，供 UI 零耦合读写）
class CuaAccessService {
public:
  virtual ~CuaAccessService() = default;

  // 环境与授权管理
  virtual CuaEnvStatus queryEnvStatus() const = 0;
  virtual bool isSessionAllowAll(std::string_view session_id) const = 0;
  virtual void setSessionAllowAll(std::string_view session_id, bool allow_all) = 0;
  virtual std::vector<CuaAppDecisionRow> listSessionDecisions(std::string_view session_id) const = 0;
  virtual void revokeApp(std::string_view session_id, std::string_view app_id) = 0;
  virtual void clearRefusal(std::string_view session_id, std::string_view app_id) = 0;
  // 无会话持久化应用权限只读列表与重置（撤销「始终允许 / 始终拒绝」）
  virtual std::vector<CuaAppDecisionRow> listSavedAppDecisions() const { return {}; }
  virtual void resetSavedAppDecision(std::string_view /*app_id*/) {}
  virtual void setUiNotify(std::function<void()> notify) = 0;

  // 运行态控制、悬浮画中画与人工接管
  virtual CuaLiveSnapshot queryLiveSnapshot() const = 0;
  virtual std::optional<CuaPreviewFrame> latestPreviewFrame(uint64_t after_seq) const = 0;
  virtual std::vector<CuaPreviewFrame> listActivePreviewWindows() const { return {}; }
  virtual std::vector<CuaCastTarget> listLocalCastTargets(std::string_view /*session_id*/ = {}) const { return {}; }
  virtual bool grabLocalCastFrameRgba(uintptr_t /*target_hwnd*/,
                                      int /*max_edge_px*/,
                                      uint64_t /*prev_hash*/,
                                      bool /*force_convert*/,
                                      CuaCastFrameRgba& /*out*/) {
    return false;
  }
  virtual void releaseLocalCastStream(uintptr_t /*target_hwnd*/) {}
  virtual CuaCastPointerSnapshot queryCastPointer(uintptr_t /*target_hwnd*/) const { return {}; }
  virtual void dismissLocalCastTarget(std::string_view /*session_id*/,
                                      std::string_view /*window_id*/,
                                      uintptr_t /*hwnd_val*/) {}
  virtual std::vector<CuaSessionAppRow> listSessionApps(std::string_view /*session_id*/) const { return {}; }
  virtual void requestPause() = 0;
  virtual void requestResume() = 0;
  virtual void requestEmergencyStop() = 0;
  virtual void setManualTakeover(bool enabled) = 0;
  virtual bool sendTakeoverEvent(const CuaTakeoverEvent& ev) = 0;
  virtual void setPreviewStreamWanted(bool wanted) = 0;

  // 悬浮小窗区域回报与自动避让通知（本机模式下防止点击点落入悬浮窗自身）
  virtual void updatePipBounds(int left, int top, int right, int bottom, bool visible) = 0;
  virtual void setPipNudgeCallback(std::function<void()> on_nudge) = 0;

  // 隔离沙盒生命周期控制（仅在手动开启沙盒后触发）
  virtual bool startSandbox(std::string_view workspace_root, std::string* err_out = nullptr) = 0;
  virtual void stopSandbox() = 0;
  virtual void regenerateRemoteToken() = 0;
  virtual void showNativeSandboxWindow() = 0;

  // 宿主机 ⇄ 隔离沙盒剪贴板双向文本同步（仅在沙盒已连接时可用）
  virtual bool pushHostClipboardToSandbox(std::string_view utf8_text, std::string* err_out = nullptr) = 0;
  virtual bool pullSandboxClipboardToHost(std::string& utf8_out, std::string* err_out = nullptr) = 0;
};

}  // namespace dsh::plugin
