#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::cua {

class CuaUserYieldGuard;

// 物理输入静默探针策略（对齐原版 cua-windows InputGap.cs）
struct CuaInputGapPolicy {
  int quiet_for_ms = 250;
  int max_wait_ms = 1200;
  bool keyboard_only = false;
};

enum class CuaInputGapOutcome : uint8_t {
  Clear = 0,            // 用户已静默，可安全下发窗口激活或键鼠动作
  UserActive = 1,       // 用户持续输入或已触发礼让暂停，放弃抢占
  InputGapTimeout = 2,  // 等待超过 max_wait_ms 仍未静默
  Cancelled = 3,
};

// 等待物理输入静默窗口（基于 GetLastInputInfo 与 CuaUserYieldGuard 双信号裁决）
CuaInputGapOutcome waitForUserInputGap(const CuaInputGapPolicy& policy,
                                       const CuaUserYieldGuard* yield_guard,
                                       std::stop_token stop);

// 被操控窗口在 30 秒观察期内发生的外部活动通知（对齐原版 WindowActivity.cs）
struct CuaWindowActivityNotice {
  std::string app_handle;
  std::string window_id;
  std::string source;  // "foreground_changed" | "window_closed"
};

enum class CuaTrackedWindowEvent : uint8_t {
  Closed = 0,
  ForegroundLost = 1,
};

// 30 秒窗口生命周期与外部活动监听器（独立轻量化 WinEventHook 线程，无活跃观察窗口时自动休眠零开销）
class CuaWindowActivityWatcher {
public:
  using WindowEventCallback = std::function<void(uintptr_t hwnd_val, CuaTrackedWindowEvent ev)>;

  CuaWindowActivityWatcher();
  ~CuaWindowActivityWatcher();

  CuaWindowActivityWatcher(const CuaWindowActivityWatcher&) = delete;
  CuaWindowActivityWatcher& operator=(const CuaWindowActivityWatcher&) = delete;

  // 注册或续期对目标窗口的 30 秒观察期
  void observeWindow(std::string_view session_id,
                     std::string_view app_handle,
                     std::string_view window_id,
                     uintptr_t hwnd_val,
                     int duration_ms = 30'000);

  // 取出并清空该会话累计的外部活动提醒（供下一次 CUA 调用注入 <system-reminder>）
  std::vector<CuaWindowActivityNotice> takeNotices(std::string_view session_id);

  // 绑定实时窗口几何/关闭回调（供蓝色发光边框与悬浮窗同步跟随或退场）
  void setWindowEventCallback(WindowEventCallback cb);

  void clearSession(std::string_view session_id);
  void shutdown();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::plugin::cua
