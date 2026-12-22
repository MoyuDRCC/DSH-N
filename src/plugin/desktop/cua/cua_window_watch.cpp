#include "plugin/desktop/cua/cua_window_watch.h"

#include "plugin/desktop/cua/cua_backend.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace dsh::plugin::cua {

namespace {

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

#ifdef _WIN32
constexpr UINT kCuaWatchTimerSyncMessage = WM_APP + 0x41;
#endif

}  // namespace

CuaInputGapOutcome waitForUserInputGap(const CuaInputGapPolicy& policy,
                                       const CuaUserYieldGuard* yield_guard,
                                       std::stop_token stop) {
#ifdef _WIN32
  const int quiet_ms = std::clamp(policy.quiet_for_ms, 50, 5000);
  const int max_wait_ms = std::clamp(policy.max_wait_ms, quiet_ms, 10'000);
  const int64_t start_ms = steadyNowMs();

  auto sampleLastInputSteadyMs = [&]() -> int64_t {
    if (policy.keyboard_only && yield_guard) {
      return yield_guard->lastKeyboardInputMs();
    }
    if (yield_guard) {
      return yield_guard->lastAnyInputMs();
    }
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(LASTINPUTINFO);
    if (!GetLastInputInfo(&lii)) return 0;
    const int32_t signed_idle = static_cast<int32_t>(GetTickCount() - lii.dwTime);
    const int64_t idle_ms = (signed_idle > 0) ? static_cast<int64_t>(signed_idle) : 0;
    const int64_t now = steadyNowMs();
    return (now > idle_ms) ? (now - idle_ms) : 1;
  };

  // 记录起始输入时间戳，若等待期间用户再次产生新输入则判定 USER_ACTIVE
  const int64_t initial_ts = sampleLastInputSteadyMs();

  while (true) {
    if (stop.stop_requested()) return CuaInputGapOutcome::Cancelled;
    if (yield_guard && (yield_guard->isPaused() || yield_guard->isEmergencyStopped())) {
      return CuaInputGapOutcome::UserActive;
    }

    const int64_t now = steadyNowMs();
    const int64_t last_ts = sampleLastInputSteadyMs();
    if (last_ts <= 0 || (now - last_ts) >= static_cast<int64_t>(quiet_ms)) {
      return CuaInputGapOutcome::Clear;
    }

    if ((now - start_ms) >= static_cast<int64_t>(max_wait_ms)) {
      // 若等待期内有新增物理输入活动，区分为 USER_ACTIVE；否则为 INPUT_GAP_TIMEOUT
      if (last_ts > initial_ts + 5) {
        return CuaInputGapOutcome::UserActive;
      }
      return CuaInputGapOutcome::InputGapTimeout;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
#else
  (void)policy;
  (void)yield_guard;
  return stop.stop_requested() ? CuaInputGapOutcome::Cancelled : CuaInputGapOutcome::Clear;
#endif
}

struct CuaWindowActivityWatcher::Impl {
  struct WatchEntry {
    std::string session_id;
    std::string app_handle;
    std::string window_id;
    uintptr_t hwnd_val = 0;
    int64_t expires_at_ms = 0;
    bool was_foreground = false;
    uint32_t last_input_tick = 0;
  };

  mutable std::mutex lifecycle_mu;
  mutable std::mutex mu;
  std::condition_variable cv;
  std::vector<WatchEntry> watches;
  std::unordered_map<std::string, std::vector<CuaWindowActivityNotice>> pending_notices;
  WindowEventCallback on_win_event;
  bool shut_down = false;

#ifdef _WIN32
  // WINEVENT_OUTOFCONTEXT 回调始终在挂钩线程的消息循环内派发，使用线程局部指针避免多实例互相覆盖
  static inline thread_local Impl* t_active = nullptr;
  std::thread hook_thread;
  DWORD hook_tid = 0;
  bool thread_running = false;
  bool thread_ready = false;
  // 50ms 输入轮询计时器仅由监听线程创建/销毁，无观察窗口时保持不存在（零轮询开销）
  UINT_PTR input_timer = 0;

  void appendNoticeLocked(const WatchEntry& w, std::string_view source) {
    auto& list = pending_notices[w.session_id];
    for (const auto& existing : list) {
      if (existing.window_id == w.window_id && existing.source == source) return;
    }
    list.push_back({w.app_handle, w.window_id, std::string(source)});
  }

  void pruneExpiredLocked(int64_t now_ms) {
    watches.erase(std::remove_if(watches.begin(), watches.end(),
                                 [now_ms](const WatchEntry& e) { return e.expires_at_ms <= now_ms; }),
                  watches.end());
  }

  // 轮询系统最后输入时间：观察窗口处于前台时，外部键鼠输入记为 external-input 活动
  // 返回是否仍有观察窗口（false 表示可停用计时器进入休眠）
  bool pollInputActivity() {
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    const bool have_lii = GetLastInputInfo(&lii) != FALSE;
    HWND fg = GetForegroundWindow();
    const int64_t now_ms = steadyNowMs();
    const uint32_t agent_tick = lastCuaAgentSystemInputTick();
    const int64_t agent_ms = lastCuaAgentSystemInputMs();
    // 50ms 轮询延迟下，100ms 窗口才能稳定滤掉本进程 CUA 自己的 SendInput 节拍
    const bool matches_agent =
        have_lii && agent_ms > 0 &&
        (lii.dwTime == agent_tick ||
         ((now_ms - agent_ms) <= 100 && static_cast<uint32_t>(lii.dwTime - agent_tick) <= 100u));
    std::scoped_lock lk(mu);
    pruneExpiredLocked(now_ms);
    if (watches.empty()) return false;
    if (!have_lii) return true;
    for (auto& w : watches) {
      if (w.last_input_tick == lii.dwTime) continue;
      // 本进程 CUA 自己 SendInput 触发的节拍不算外部输入
      if (!matches_agent && fg && w.hwnd_val == reinterpret_cast<uintptr_t>(fg)) {
        appendNoticeLocked(w, "external-input");
      }
      w.last_input_tick = lii.dwTime;
    }
    return true;
  }

  void syncPollTimer() {
    std::scoped_lock lk(mu);
    const bool need = !shut_down && !watches.empty();
    if (need && input_timer == 0) {
      input_timer = SetTimer(nullptr, 0, 50, nullptr);
    } else if (!need && input_timer != 0) {
      KillTimer(nullptr, input_timer);
      input_timer = 0;
    }
  }

  // 在持有 mu 时通知监听线程按 watches 状态启停轮询计时器
  void postTimerSync() noexcept {
    if (hook_tid != 0) PostThreadMessageW(hook_tid, kCuaWatchTimerSyncMessage, 0, 0);
  }

  void handleWinEvent(DWORD event_id, HWND hwnd, LONG id_object, LONG id_child) {
    if (!hwnd || id_object != OBJID_WINDOW || id_child != CHILDID_SELF) return;
    const uintptr_t hv = reinterpret_cast<uintptr_t>(hwnd);
    const int64_t now_ms = steadyNowMs();

    WindowEventCallback cb;
    std::vector<std::pair<uintptr_t, CuaTrackedWindowEvent>> fires;
    {
      std::scoped_lock lk(mu);
      pruneExpiredLocked(now_ms);
      cb = on_win_event;

      if (event_id == EVENT_SYSTEM_FOREGROUND) {
        for (auto& w : watches) {
          if (w.hwnd_val == hv) {
            w.was_foreground = true;
          } else if (w.was_foreground) {
            w.was_foreground = false;
            appendNoticeLocked(w, "foreground_changed");
            fires.push_back({w.hwnd_val, CuaTrackedWindowEvent::ForegroundLost});
          }
        }
      } else if (event_id == EVENT_OBJECT_DESTROY) {
        for (auto it = watches.begin(); it != watches.end();) {
          if (it->hwnd_val == hv) {
            appendNoticeLocked(*it, "window_closed");
            fires.push_back({hv, CuaTrackedWindowEvent::Closed});
            it = watches.erase(it);
          } else {
            ++it;
          }
        }
      }
    }
    if (cb) {
      for (const auto& [target_hv, ev_kind] : fires) {
        try {
          cb(target_hv, ev_kind);
        } catch (...) {
        }
      }
    }
  }

  static void CALLBACK winEventProc(HWINEVENTHOOK /*hook*/,
                                    DWORD event_id,
                                    HWND hwnd,
                                    LONG id_object,
                                    LONG id_child,
                                    DWORD /*event_thread*/,
                                    DWORD /*event_time*/) {
    if (auto* self = t_active) {
      self->handleWinEvent(event_id, hwnd, id_object, id_child);
    }
  }

  void ensureStarted() {
    std::scoped_lock life_lk(lifecycle_mu);
    std::unique_lock lk(mu);
    if (shut_down || thread_running) return;
    thread_running = true;
    thread_ready = false;
    hook_tid = 0;

    hook_thread = std::thread([this]() {
      t_active = this;
      MSG init_msg{};
      PeekMessageW(&init_msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
      // 仅订阅全局前台切换与窗口销毁事件（窗口几何跟踪由 CuaBorderOverlay 按目标 PID 作用域独立管理）
      HWINEVENTHOOK h_fg = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                           &Impl::winEventProc, 0, 0,
                                           WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      HWINEVENTHOOK h_des = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY, nullptr,
                                            &Impl::winEventProc, 0, 0,
                                            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      {
        std::scoped_lock slk(mu);
        hook_tid = GetCurrentThreadId();
        thread_ready = true;
      }
      cv.notify_all();

      MSG msg{};
      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == kCuaWatchTimerSyncMessage) {
          syncPollTimer();
          continue;
        }
        if (msg.message == WM_TIMER && msg.hwnd == nullptr) {
          if (!pollInputActivity() && input_timer != 0) {
            KillTimer(nullptr, input_timer);
            input_timer = 0;
          }
          continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }

      if (input_timer) {
        KillTimer(nullptr, input_timer);
        input_timer = 0;
      }
      if (h_des) UnhookWinEvent(h_des);
      if (h_fg) UnhookWinEvent(h_fg);
      t_active = nullptr;
    });
    cv.wait(lk, [&]() { return thread_ready; });
  }

  void stopThread() {
    std::scoped_lock life_lk(lifecycle_mu);
    std::unique_lock lk(mu);
    shut_down = true;
    if (!thread_running) return;
    cv.wait(lk, [&]() { return thread_ready; });
    const DWORD tid = hook_tid;
    std::thread joining = std::move(hook_thread);
    lk.unlock();
    if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (joining.joinable()) joining.join();
    {
      std::scoped_lock slk(mu);
      thread_running = false;
      thread_ready = false;
      hook_tid = 0;
    }
  }
#endif
};

CuaWindowActivityWatcher::CuaWindowActivityWatcher() : impl_(std::make_unique<Impl>()) {}

CuaWindowActivityWatcher::~CuaWindowActivityWatcher() {
  shutdown();
}

void CuaWindowActivityWatcher::observeWindow(std::string_view session_id,
                                             std::string_view app_handle,
                                             std::string_view window_id,
                                             uintptr_t hwnd_val,
                                             int duration_ms) {
  if (session_id.empty() || hwnd_val == 0) return;
  const int64_t now_ms = steadyNowMs();
  const int64_t exp_ms = now_ms + std::clamp(duration_ms, 1000, 120'000);
#ifdef _WIN32
  const bool fg = (GetForegroundWindow() == reinterpret_cast<HWND>(hwnd_val));
  LASTINPUTINFO lii{};
  lii.cbSize = sizeof(lii);
  const uint32_t input_tick = GetLastInputInfo(&lii) ? lii.dwTime : 0;
#else
  const bool fg = false;
  const uint32_t input_tick = 0;
#endif
#ifdef _WIN32
  impl_->ensureStarted();
#endif
  std::scoped_lock lk(impl_->mu);
  if (impl_->shut_down) return;
#ifdef _WIN32
  impl_->pruneExpiredLocked(now_ms);
#endif
  for (auto& w : impl_->watches) {
    if (w.session_id == session_id && w.hwnd_val == hwnd_val) {
      w.app_handle = std::string(app_handle);
      w.window_id = std::string(window_id);
      w.expires_at_ms = exp_ms;
      w.was_foreground = fg;
      w.last_input_tick = input_tick;
#ifdef _WIN32
      impl_->postTimerSync();
#endif
      return;
    }
  }
  impl_->watches.push_back(
      {std::string(session_id), std::string(app_handle), std::string(window_id), hwnd_val, exp_ms, fg, input_tick});
#ifdef _WIN32
  impl_->postTimerSync();
#endif
}

std::vector<CuaWindowActivityNotice> CuaWindowActivityWatcher::takeNotices(std::string_view session_id) {
  std::scoped_lock lk(impl_->mu);
  auto it = impl_->pending_notices.find(std::string(session_id));
  if (it == impl_->pending_notices.end()) return {};
  auto out = std::move(it->second);
  impl_->pending_notices.erase(it);
  return out;
}

void CuaWindowActivityWatcher::setWindowEventCallback(WindowEventCallback cb) {
  std::scoped_lock lk(impl_->mu);
  impl_->on_win_event = std::move(cb);
}

void CuaWindowActivityWatcher::clearSession(std::string_view session_id) {
  std::scoped_lock lk(impl_->mu);
  if (session_id.empty()) {
    impl_->watches.clear();
    impl_->pending_notices.clear();
#ifdef _WIN32
    impl_->postTimerSync();
#endif
    return;
  }
  impl_->watches.erase(std::remove_if(impl_->watches.begin(), impl_->watches.end(),
                                      [session_id](const Impl::WatchEntry& e) {
                                        return e.session_id == session_id;
                                      }),
                       impl_->watches.end());
  impl_->pending_notices.erase(std::string(session_id));
#ifdef _WIN32
  impl_->postTimerSync();
#endif
}

void CuaWindowActivityWatcher::shutdown() {
#ifdef _WIN32
  impl_->stopThread();
#endif
  std::scoped_lock lk(impl_->mu);
  impl_->shut_down = true;
  impl_->watches.clear();
  impl_->pending_notices.clear();
  impl_->on_win_event = nullptr;
}

}  // namespace dsh::plugin::cua
