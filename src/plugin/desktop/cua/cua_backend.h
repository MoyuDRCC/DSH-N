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

// 物理键鼠自动礼让守卫（懒启动常驻 HWND_MESSAGE + Raw Input RIDEV_INPUTSINK，监听真实物理键鼠与双击 Esc 急停）
class CuaUserYieldGuard {
public:
  enum class PauseOutcome : uint8_t {
    NotPaused = 0,
    ResumedReobserve = 1,  // 用户点击「继续」，需提示模型重新观察窗口再操作
    EmergencyStopped = 2,  // 用户双击 Esc 或点击急停
    Cancelled = 3,         // 外层会话/工具 stop_token 正常取消
  };

  CuaUserYieldGuard();
  ~CuaUserYieldGuard();

  // 懒启动/停止常驻 Raw Input 监测线程（首个活跃 CUA 动作启动，退出时销毁）
  void ensureMonitoringStarted();
  void stopMonitoring();

  // 开始/结束一段需要监测物理键鼠介入的输入窗口（引用计数）
  void beginInputScope(bool enabled);
  void endInputScope();

  // 查询最近一次用户物理键盘 / 任意输入单调毫秒时间戳（全输入查询含 GetLastInputInfo UIPI 兜底）
  int64_t lastKeyboardInputMs() const noexcept;
  int64_t lastAnyInputMs() const noexcept;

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

  // 将活动输入的 stop_source 绑定至急停/礼让信号，确保双击 Esc 或 UI 急停能立即中止耗时输入
  class ScopedStopLink {
  public:
    ScopedStopLink(CuaUserYieldGuard* guard, std::stop_source* src, bool cancel_on_pause);
    ~ScopedStopLink();
    ScopedStopLink(const ScopedStopLink&) = delete;
    ScopedStopLink& operator=(const ScopedStopLink&) = delete;

  private:
    CuaUserYieldGuard* guard_ = nullptr;
    uint64_t id_ = 0;
  };

  void setStateChangedCallback(std::function<void()> cb);

private:
  void unregisterStopLink(uint64_t id);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 在执行 Level 1 SendInput 后记录系统输入节拍，避免 GetLastInputInfo 将自身注入误判为用户活动
void notifyCuaAgentSystemInput() noexcept;

// 剪贴板快照辅助：持有进程级剪贴板互斥锁，写入并记录 GetClipboardSequenceNumber()，
// 粘贴后经可取消消化窗口校验序列号无变更再无损恢复（避免覆盖用户并发 Ctrl+C）
class ScopedClipboardPreserver {
public:
  explicit ScopedClipboardPreserver(bool enabled, int settle_ms = 120, std::stop_token stop = {});
  ~ScopedClipboardPreserver();

  ScopedClipboardPreserver(const ScopedClipboardPreserver&) = delete;
  ScopedClipboardPreserver& operator=(const ScopedClipboardPreserver&) = delete;

  Result<void> writePayload(std::string_view text, bool is_html);
  void markPasted();

private:
  std::unique_lock<std::mutex> clip_lk_;
  bool enabled_ = false;
  bool captured_ = false;
  bool written_ = false;
  bool pasted_ = false;
  int settle_ms_ = 120;
  uint32_t written_seq_ = 0;
  std::stop_token stop_;
  std::wstring saved_unicode_;
  std::wstring written_unicode_;
};

struct CuaCaptureRect {
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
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
  virtual std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view /*session_id*/) {
    return {};
  }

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
  // 非阻塞清理本地会话快照/坐标/观察器/视觉状态（不获取输入互斥锁，供 UI 线程撤销与配置变更即时失效状态）
  void clearSessionState(std::string_view session_id);
  void releaseAllInputs() override;
  std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view session_id) override;
  void setPreviewCallback(std::function<void(CuaPreviewFrame)> cb) override;
  void setCastTargetCallback(std::function<void(CuaCastTarget)> cb);
  bool sendTakeoverEvent(const CuaTakeoverEvent& ev) override;

  // 抓取整个虚拟主屏缩略 JPEG（供 dsh_cua_agent.exe 实时预览流使用）
  bool captureDesktopPreviewJpeg(int max_width, int jpeg_quality, CuaPreviewFrame& out, uint64_t& last_hash);

  // 本机模式下回报悬浮小窗屏幕矩形，若目标点击点落入悬浮窗内自动触发对角避让
  void setPipAvoidBounds(int left, int top, int right, int bottom, bool visible);
  void setPipNudgeCallback(std::function<void()> cb);

  // 同步减动偏好、查询当前截图矩形、按会话淡出视觉覆层并安全关闭覆层线程
  CuaCaptureRect currentPreviewRect() const;
  void setAnimationsReducedMotion(bool reduced);
  CuaCastPointerSnapshot queryCastPointer(uintptr_t target_hwnd) const;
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
  mutable std::mutex preview_mu_;
  std::function<void(CuaPreviewFrame)> preview_cb_;
  std::function<void(CuaCastTarget)> cast_target_cb_;
  CuaCaptureRect last_capture_rect_{};
  std::atomic<uint64_t> preview_seq_{1};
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
  // 永久停机：封锁后续异步 start() 请求并立即中断/回收所有远端连接与沙盒进程
  void shutdown();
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
  std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view session_id) override;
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
