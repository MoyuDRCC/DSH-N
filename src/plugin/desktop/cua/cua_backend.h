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
#include <utility>
#include <vector>

namespace dsh::plugin::cua {

// 本机 CUA 执行请求信封（覆盖全部桌面动作及内部应用解析）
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
uint32_t lastCuaAgentSystemInputTick() noexcept;
int64_t lastCuaAgentSystemInputMs() noexcept;

// 剪贴板快照辅助：仅在启用保存时持有进程级剪贴板互斥锁；捕获全部可克隆格式（含空剪贴板），
// 写入并记录 GetClipboardSequenceNumber()，粘贴后经可取消消化窗口校验序列号无变更再无损恢复。
// 无法完整捕获原剪贴板时 writePayload 在改写前拒绝，避免破坏用户数据。
class ScopedClipboardPreserver {
public:
  explicit ScopedClipboardPreserver(bool enabled, int settle_ms = 120, std::stop_token stop = {},
                                     size_t max_saved_bytes = 32u * 1024u * 1024u);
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
  size_t max_saved_bytes_ = 32u * 1024u * 1024u;
  uint32_t written_seq_ = 0;
  std::stop_token stop_;
  // 原剪贴板各格式的原始全局内存字节；空列表表示原剪贴板为空
  std::vector<std::pair<unsigned int, std::string>> saved_formats_;
  std::wstring written_unicode_;
};

// 本机后端：直接驱动当前桌面 CuaUiaEngine / CuaCaptureEngine / CuaInputEngine / CuaCoordTracker
class LocalCuaBackend final {
public:
  explicit LocalCuaBackend(std::shared_ptr<CuaUserYieldGuard> yield_guard = nullptr);
  ~LocalCuaBackend();

  CuaEnvStatus queryEnvStatus();
  CuaBackendResponse execute(const CuaBackendRequest& req, std::stop_token stop);
  void clearSession(std::string_view session_id);
  // 非阻塞清理本地会话快照/坐标/观察器/视觉状态（不获取输入互斥锁，供 UI 线程撤销与配置变更即时失效状态）
  void clearSessionState(std::string_view session_id);
  void releaseAllInputs();
  std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view session_id);
  void setPreviewCallback(std::function<void(CuaPreviewFrame)> cb);
  void setCastTargetCallback(std::function<void(CuaCastTarget)> cb);

  // 本机模式下回报悬浮小窗屏幕矩形，若目标点击点落入悬浮窗内自动触发对角避让
  void setPipAvoidBounds(int left, int top, int right, int bottom, bool visible);
  void setPipNudgeCallback(std::function<void()> cb);
  // 自动投屏窗可能同时存在多路，逐窗登记矩形并在命中时通知 UI 集体避让
  void setCastPreviewAvoidBounds(const std::vector<CuaPreviewAvoidRect>& rects);
  void setCastPreviewNudgeCallback(std::function<void(const std::vector<uintptr_t>&, int, int)> cb);

  // 同步减动偏好、按会话淡出视觉覆层并安全关闭覆层线程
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
  std::mutex pip_mu_;
  int pip_l_ = 0, pip_t_ = 0, pip_r_ = 0, pip_b_ = 0;
  bool pip_visible_ = false;
  std::function<void()> pip_nudge_cb_;
  // 与 pip_mu_ 共用一把锁：单路手动 PiP 与多路自动投屏的避让规则一致
  std::vector<CuaPreviewAvoidRect> cast_preview_rects_;
  std::function<void(const std::vector<uintptr_t>&, int, int)> cast_preview_nudge_cb_;
};

// 基于独立 HWND_MESSAGE 宿主的安全剪贴板 UTF-8 文本读写
bool readClipboardTextUtf8(std::string& utf8_out);
bool writeClipboardTextUtf8(std::string_view utf8_text);

}  // namespace dsh::plugin::cua
