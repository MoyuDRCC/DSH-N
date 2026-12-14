#pragma once

#include "plugin/desktop/cua/cua_types.h"
#include "plugin/desktop/cua/cua_border_overlay.h"
#include "plugin/desktop/cua/cua_virtual_pointer.h"
#include "plugin/desktop/cua/cua_window_watch.h"

#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::cua {

// 统一后端执行请求信封（覆盖全部 24 动作及内部 _resolve_app / _capture_preview）
struct CuaBackendRequest {
  std::string session_id;
  std::string action;
  nlohmann::json args = nlohmann::json::object();
  std::optional<CuaAppInfo> authorized_app;
  CuaConfig config;
  bool model_supports_images = false;
  std::filesystem::path dsh_home;
};

// 统一后端执行响应信封
struct CuaBackendResponse {
  bool ok = true;
  std::string error_code;
  std::string error_message;
  std::string output;
  std::optional<nlohmann::json> meta;
  std::optional<nlohmann::json> program_value;
  std::vector<uint8_t> image_bytes;
  std::string image_media_type;
  int image_width = 0;
  int image_height = 0;
  std::vector<std::string> held_labels;
};

// 物理键鼠自动礼让守卫（仅本机模式执行键鼠输入期间按需挂载 WH_MOUSE_LL / WH_KEYBOARD_LL）
class CuaUserYieldGuard {
public:
  enum class PauseOutcome : uint8_t {
    NotPaused = 0,
    ResumedReobserve = 1,  // 用户点击「继续」，需提示模型重新观察窗口再操作
    EmergencyStopped = 2,  // 用户双击 Esc / 点击急停 / stop_token 取消
  };

  CuaUserYieldGuard();
  ~CuaUserYieldGuard();

  // 开始/结束一段需要监测物理键鼠介入的输入窗口（引用计数，零平时开销）
  void beginInputScope(bool enabled);
  void endInputScope();

  // 当前是否已触发人工介入暂停或急停
  bool isPaused() const noexcept;
  bool isEmergencyStopped() const noexcept;

  // UI 或外部主动暂停 / 恢复 / 急停
  void requestPause();
  void requestResume();
  void requestEmergencyStop();
  void clearStopFlag();

  // 若已暂停则阻塞等待「继续 / 急停 / stop_token」，并在进入暂停时立即回调释放按住键
  PauseOutcome waitIfPaused(std::stop_token stop, const std::function<void()>& on_pause_release);

  void setStateChangedCallback(std::function<void()> cb);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 剪贴板快照辅助：仅保存轻量化文本格式，粘贴完成落定 120ms 后按序列号无损恢复
class ScopedClipboardPreserver {
public:
  explicit ScopedClipboardPreserver(bool enabled);
  ~ScopedClipboardPreserver();

  void markWrittenAfterPaste();

private:
  bool enabled_ = false;
  bool captured_ = false;
  bool written_ = false;
  std::wstring saved_unicode_;
  std::wstring written_unicode_;
};

// Computer Use 统一后端接口：LocalCuaBackend（本机与沙盒代理共用）与 RemoteCuaBackend（隔离沙盒/远程 VM）
class ICuaBackend {
public:
  virtual ~ICuaBackend() = default;

  virtual CuaExecutionMode mode() const noexcept = 0;
  virtual CuaEnvStatus queryEnvStatus() = 0;
  virtual CuaBackendResponse execute(const CuaBackendRequest& req, std::stop_token stop) = 0;
  virtual void clearSession(std::string_view session_id) = 0;
  virtual void releaseAllInputs() = 0;

  // 悬浮小窗实时预览与人工接管（本地后端推送最近截图缩略图，远程后端支持 5~10fps 画面流与接管透传）
  virtual void setPreviewCallback(std::function<void(CuaPreviewFrame)> cb) = 0;
  virtual void setPreviewStreaming(bool /*enabled*/, int /*fps*/ = 8) {}
  virtual bool sendTakeoverEvent(const CuaTakeoverEvent& /*ev*/) { return false; }
};

// 本机后端：直接驱动当前桌面 CuaUiaEngine / CuaCaptureEngine / CuaInputEngine / CuaCoordTracker
// （宿主机本机模式与沙盒内 dsh_cua_agent.exe 复用同一份实现）
class LocalCuaBackend final : public ICuaBackend {
public:
  explicit LocalCuaBackend(std::shared_ptr<CuaUserYieldGuard> yield_guard = nullptr);
  ~LocalCuaBackend() override;

  CuaExecutionMode mode() const noexcept override { return CuaExecutionMode::Local; }
  CuaEnvStatus queryEnvStatus() override;
  CuaBackendResponse execute(const CuaBackendRequest& req, std::stop_token stop) override;
  void clearSession(std::string_view session_id) override;
  void releaseAllInputs() override;
  void setPreviewCallback(std::function<void(CuaPreviewFrame)> cb) override;
  void setCastTargetCallback(std::function<void(CuaCastTarget)> cb);
  bool sendTakeoverEvent(const CuaTakeoverEvent& ev) override;

  // 抓取整个虚拟主屏缩略 JPEG（供 dsh_cua_agent.exe 实时预览流使用）
  bool captureDesktopPreviewJpeg(int max_width, int jpeg_quality, CuaPreviewFrame& out, uint64_t& last_hash);

  // 本机模式下回报悬浮小窗屏幕矩形，若目标点击点落入悬浮窗内自动触发对角避让
  void setPipAvoidBounds(int left, int top, int right, int bottom, bool visible);
  void setPipNudgeCallback(std::function<void()> cb);

  // 取出 30 秒观察期内积累的外部窗口活动提醒，同步减动偏好，按会话淡出视觉覆层并安全关闭覆层线程
  std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view session_id);
  void setAnimationsReducedMotion(bool reduced);
  void clearSessionVisuals(std::string_view session_id);
  void shutdownOverlays();

private:
  CuaCoordTracker coords_;
  CuaUiaEngine uia_;
  CuaCaptureEngine capture_;
  CuaInputEngine input_;
  std::shared_ptr<CuaUserYieldGuard> yield_;
  // 覆层对象必须早于 watcher_ 构造、晚于 watcher_ 析构，避免钩子回调悬空引用
  CuaBorderOverlay border_;
  CuaVirtualPointer pointer_;
  CuaWindowActivityWatcher watcher_;
  std::mutex preview_mu_;
  std::function<void(CuaPreviewFrame)> preview_cb_;
  std::function<void(CuaCastTarget)> cast_target_cb_;
  uint64_t preview_seq_ = 1;
  std::mutex pip_mu_;
  int pip_l_ = 0, pip_t_ = 0, pip_r_ = 0, pip_b_ = 0;
  bool pip_visible_ = false;
  std::function<void()> pip_nudge_cb_;
};

// 远程/沙盒后端：通过 MappedFolderTransport（3A Windows Sandbox）或 TcpTokenTransport（3B 远程/VM）驱动 dsh_cua_agent.exe
class RemoteCuaBackend final : public ICuaBackend {
public:
  RemoteCuaBackend();
  ~RemoteCuaBackend() override;

  void configure(const CuaConfig& cfg, const std::filesystem::path& app_bin_dir);
  bool start(std::string_view workspace_root, std::string* err_out = nullptr, std::stop_token stop = {});
  void stop();
  void regenerateToken();
  void showNativeSandboxWindow();

  CuaSandboxState sandboxState() const;
  std::string statusMessage() const;
  std::string peerName() const;
  std::string pairCommand() const;
  void setStatusCallback(std::function<void()> cb);

  CuaExecutionMode mode() const noexcept override;
  CuaEnvStatus queryEnvStatus() override;
  CuaBackendResponse execute(const CuaBackendRequest& req, std::stop_token stop) override;
  void clearSession(std::string_view session_id) override;
  void releaseAllInputs() override;
  void setPreviewCallback(std::function<void(CuaPreviewFrame)> cb) override;
  void setPreviewStreaming(bool enabled, int fps = 8) override;
  bool sendTakeoverEvent(const CuaTakeoverEvent& ev) override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

bool isWindowsSandboxInstalled();

// 基于独立 HWND_MESSAGE 宿主的安全剪贴板 UTF-8 文本读写（供本机防抢占与沙盒剪贴板同步共用）
bool readClipboardTextUtf8(std::string& utf8_out);
bool writeClipboardTextUtf8(std::string_view utf8_text);

}  // namespace dsh::plugin::cua
