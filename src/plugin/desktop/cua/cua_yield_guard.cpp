#include "plugin/desktop/cua/cua_backend.h"

#include "base/utf.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr ULONG kCuaInjectedExtraInfo = 0x44534843u;  // "DSHC" 自身 SendInput 注入标记
constexpr size_t kMaxSavedClipboardChars = 512u * 1024u;
constexpr wchar_t kRawInputWndClass[] = L"DSH_CUA_RawInput_Sink";

// 记录自身 SendInput 触发的系统最后输入节拍，防止 GetLastInputInfo 把自身注入误判为用户物理活动
std::atomic<uint32_t> g_last_agent_lii_tick{0};
std::atomic<int64_t> g_last_agent_input_ms{0};

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct ScopedWinClipboard {
  HWND hwnd = nullptr;
  bool opened = false;

  ScopedWinClipboard() {
    // 使用独立 HWND_MESSAGE 隐藏窗口打开剪贴板，避免 OpenClipboard(nullptr) + EmptyClipboard() 导致无主剪贴板及 SetClipboardData 失败
    hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    for (int i = 0; i < 12; ++i) {
      if (OpenClipboard(hwnd)) {
        opened = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  ~ScopedWinClipboard() {
    if (opened) CloseClipboard();
    if (hwnd) DestroyWindow(hwnd);
  }
};

}  // namespace

struct CuaUserYieldGuard::Impl {
  // 启停串行锁（锁序严格先 lifecycle_mu 后 mu），确保旧监听线程完成 RIDEV_REMOVE 并 join 后再允许新线程启动
  std::mutex lifecycle_mu;
  std::mutex mu;
  std::condition_variable cv;
  std::atomic<int> active_scopes{0};
  std::atomic<bool> paused{false};
  std::atomic<bool> emergency_stopped{false};

  // 非作用域期间无锁原子维护最近物理输入时间戳（零分配、零阻塞）
  std::atomic<int64_t> last_keyboard_input_ms{0};
  std::atomic<int64_t> last_any_input_ms{0};

  // GetLastInputInfo 增量追踪（按 dwTime 变更检测，彻底消除 15.625ms GetTickCount 量子漂移与自身 SendInput 误触发）
  mutable std::mutex lii_mu;
  mutable bool lii_initialized = false;
  mutable DWORD lii_last_tick = 0;
  mutable int64_t lii_last_steady_ms = 0;

  // 作用域内鼠标位移与双击 Esc 边沿状态（仅在 Raw Input 消息线程内读写，beginInputScope 递增值重置）
  std::atomic<uint64_t> scope_gen{0};
  uint64_t observed_gen = 0;
  int rel_acc_x = 0;
  int rel_acc_y = 0;
  bool abs_prev_valid = false;
  int abs_prev_x = 0;
  int abs_prev_y = 0;
  bool abs_anchor_valid = false;
  int abs_anchor_x = 0;
  int abs_anchor_y = 0;
  bool esc_currently_down = false;
  int64_t last_esc_down_ms = 0;

  std::mutex cb_mu;
  std::function<void()> on_state_changed;

  struct StopLink {
    uint64_t id = 0;
    std::stop_source* src = nullptr;
    bool cancel_on_pause = false;
  };
  std::mutex stop_links_mu;
  std::atomic<int> active_links{0};
  uint64_t next_stop_link_id = 1;
  std::vector<StopLink> stop_links;

  void fireStopLinks(bool emergency_stop) noexcept {
    std::scoped_lock lk(stop_links_mu);
    for (const auto& l : stop_links) {
      if (l.src && (emergency_stop || l.cancel_on_pause)) {
        l.src->request_stop();
      }
    }
  }

  std::thread raw_thread;
  HWND raw_hwnd = nullptr;
  DWORD raw_tid = 0;
  bool thread_running = false;
  bool thread_ready = false;

  void notifyStateAsync() noexcept {
    std::function<void()> cb;
    {
      std::scoped_lock lk(cb_mu);
      cb = on_state_changed;
    }
    if (cb) {
      try {
        cb();
      } catch (...) {
      }
    }
  }

  void triggerPauseFromRaw() {
    // 已处于急停状态时忽略并发物理输入触发的暂停，防止 UI 误切回「已暂停/继续」状态
    if (emergency_stopped.load(std::memory_order_acquire)) return;
    if (!paused.exchange(true, std::memory_order_acq_rel)) {
      if (emergency_stopped.load(std::memory_order_acquire)) {
        paused.store(false, std::memory_order_release);
        return;
      }
      fireStopLinks(/*emergency_stop=*/false);
      cv.notify_all();
      notifyStateAsync();
    }
  }

  void triggerEmergencyStopFromRaw() {
    emergency_stopped.store(true, std::memory_order_release);
    paused.store(false, std::memory_order_release);
    fireStopLinks(/*emergency_stop=*/true);
    cv.notify_all();
    notifyStateAsync();
  }

  void resetTrackingIfNewScope() noexcept {
    const uint64_t g = scope_gen.load(std::memory_order_acquire);
    if (g != observed_gen) {
      observed_gen = g;
      rel_acc_x = 0;
      rel_acc_y = 0;
      abs_anchor_valid = false;
    }
  }

  void handleRawInput(HRAWINPUT hraw) noexcept {
    alignas(8) uint8_t stack_buf[128]{};
    UINT sz = static_cast<UINT>(sizeof(stack_buf));
    if (GetRawInputData(hraw, RID_INPUT, stack_buf, &sz, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
      return;
    }
    const auto* raw = reinterpret_cast<const RAWINPUT*>(stack_buf);
    const int64_t now_ms = steadyNowMs();
    const bool in_scope = (active_scopes.load(std::memory_order_acquire) > 0);
    resetTrackingIfNewScope();

    if (raw->header.dwType == RIM_TYPEKEYBOARD) {
      const auto& kb = raw->data.keyboard;
      // 过滤自身 SendInput 注入事件（hDevice == nullptr 且带有 "DSHC" 标记）
      if (raw->header.hDevice == nullptr && kb.ExtraInformation == kCuaInjectedExtraInfo) {
        return;
      }
      if (kb.VKey == 0xFF) return;
      const bool is_up = (kb.Flags & RI_KEY_BREAK) != 0;
      if (kb.VKey == VK_ESCAPE) {
        if (is_up) {
          esc_currently_down = false;
          return;
        }
        // 严格边沿检测：过滤按住 Esc 自动连发，650ms 内两次独立按下触发急停
        if (esc_currently_down) return;
        esc_currently_down = true;
        last_keyboard_input_ms.store(now_ms, std::memory_order_release);
        last_any_input_ms.store(now_ms, std::memory_order_release);
        const int64_t prev_esc = last_esc_down_ms;
        last_esc_down_ms = now_ms;
        // 处于活跃动作（含 Level 4 后台输入与 yield_on_user_input=false）、系统输入窗口或已暂停等待时，650ms 内双击 Esc 均触发急停；
        // 单击 Esc 仅在 Level 1 系统输入礼让作用域内触发暂停，不打扰 Level 4 后台操作
        const bool active_or_paused =
            in_scope || paused.load(std::memory_order_acquire) ||
            (active_links.load(std::memory_order_acquire) > 0);
        if (active_or_paused) {
          if (prev_esc > 0 && (now_ms - prev_esc) <= 650) {
            triggerEmergencyStopFromRaw();
          } else if (in_scope) {
            triggerPauseFromRaw();
          }
        }
        return;
      }
      if (!is_up) {
        last_keyboard_input_ms.store(now_ms, std::memory_order_release);
        last_any_input_ms.store(now_ms, std::memory_order_release);
        if (in_scope) triggerPauseFromRaw();
      }
      return;
    }

    if (raw->header.dwType == RIM_TYPEMOUSE) {
      const auto& ms = raw->data.mouse;
      if (raw->header.hDevice == nullptr && ms.ulExtraInformation == kCuaInjectedExtraInfo) {
        return;
      }

      const bool has_btn_or_wheel =
          (ms.usButtonFlags & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN |
                               RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_BUTTON_4_DOWN |
                               RI_MOUSE_BUTTON_5_DOWN | RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) != 0;
      if (has_btn_or_wheel) {
        last_any_input_ms.store(now_ms, std::memory_order_release);
        if (in_scope) triggerPauseFromRaw();
        return;
      }

      if ((ms.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) {
        // 触控板 / 数位板 / RDP 绝对坐标模式：将 0..65535 换算为像素坐标并差分
        const bool vdesk = (ms.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
        const int w = std::max(1, GetSystemMetrics(vdesk ? SM_CXVIRTUALSCREEN : SM_CXSCREEN));
        const int h = std::max(1, GetSystemMetrics(vdesk ? SM_CYVIRTUALSCREEN : SM_CYSCREEN));
        const int ox = vdesk ? GetSystemMetrics(SM_XVIRTUALSCREEN) : 0;
        const int oy = vdesk ? GetSystemMetrics(SM_YVIRTUALSCREEN) : 0;
        const int px = ox + static_cast<int>(std::lround(static_cast<double>(ms.lLastX) * w / 65535.0));
        const int py = oy + static_cast<int>(std::lround(static_cast<double>(ms.lLastY) * h / 65535.0));

        if (!abs_prev_valid) {
          abs_prev_valid = true;
          abs_prev_x = px;
          abs_prev_y = py;
        } else if (px != abs_prev_x || py != abs_prev_y) {
          abs_prev_x = px;
          abs_prev_y = py;
          last_any_input_ms.store(now_ms, std::memory_order_release);
        }

        if (in_scope) {
          if (!abs_anchor_valid) {
            abs_anchor_valid = true;
            abs_anchor_x = px;
            abs_anchor_y = py;
          } else {
            const int dx = px - abs_anchor_x;
            const int dy = py - abs_anchor_y;
            if (dx * dx + dy * dy >= 64) {
              triggerPauseFromRaw();
            }
          }
        }
      } else {
        // 物理鼠标相对位移模式：累积像素位移并过滤 < 8px 微抖动
        if (ms.lLastX != 0 || ms.lLastY != 0) {
          last_any_input_ms.store(now_ms, std::memory_order_release);
          if (in_scope) {
            rel_acc_x += static_cast<int>(ms.lLastX);
            rel_acc_y += static_cast<int>(ms.lLastY);
            if (rel_acc_x * rel_acc_x + rel_acc_y * rel_acc_y >= 64) {
              triggerPauseFromRaw();
            }
          }
        }
      }
    }
  }

  static LRESULT CALLBACK rawWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
      const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return TRUE;
    }
    if (msg == WM_INPUT) {
      auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
      if (self) self->handleRawInput(reinterpret_cast<HRAWINPUT>(lp));
      return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
  }

  void ensureThreadStartedLocked() {
    if (thread_running) return;
    thread_ready = false;
    thread_running = true;
    raw_tid = 0;
    raw_hwnd = nullptr;
    // 监听线程重启时重置按键边沿与鼠标累计器，避免停机前按住 Esc 导致重启后首次按键被忽略
    esc_currently_down = false;
    last_esc_down_ms = 0;
    rel_acc_x = 0;
    rel_acc_y = 0;
    abs_prev_valid = false;
    abs_anchor_valid = false;

    raw_thread = std::thread([this]() {
      HINSTANCE hinst = GetModuleHandleW(nullptr);
      WNDCLASSEXW wc{};
      wc.cbSize = sizeof(wc);
      wc.lpfnWndProc = &Impl::rawWndProc;
      wc.hInstance = hinst;
      wc.lpszClassName = kRawInputWndClass;
      RegisterClassExW(&wc);

      // 先强制创建本线程消息队列，确保即使 CreateWindowExW 失败也不会发生 PostThreadMessageW 丢消息挂死
      MSG init_msg{};
      PeekMessageW(&init_msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

      HWND hwnd = CreateWindowExW(0, kRawInputWndClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hinst, this);
      bool registered = false;
      if (hwnd) {
        RAWINPUTDEVICE devs[2]{};
        devs[0].usUsagePage = 0x01;
        devs[0].usUsage = 0x02;  // Mouse
        devs[0].dwFlags = RIDEV_INPUTSINK;
        devs[0].hwndTarget = hwnd;
        devs[1].usUsagePage = 0x01;
        devs[1].usUsage = 0x06;  // Keyboard
        devs[1].dwFlags = RIDEV_INPUTSINK;
        devs[1].hwndTarget = hwnd;
        registered = (RegisterRawInputDevices(devs, 2, sizeof(RAWINPUTDEVICE)) != FALSE);
      }

      {
        std::scoped_lock lk(mu);
        raw_hwnd = hwnd;
        raw_tid = hwnd ? GetCurrentThreadId() : 0;
        thread_ready = true;
      }
      cv.notify_all();

      if (hwnd) {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
      }

      if (registered) {
        RAWINPUTDEVICE unreg[2]{};
        unreg[0].usUsagePage = 0x01;
        unreg[0].usUsage = 0x02;
        unreg[0].dwFlags = RIDEV_REMOVE;
        unreg[1].usUsagePage = 0x01;
        unreg[1].usUsage = 0x06;
        unreg[1].dwFlags = RIDEV_REMOVE;
        (void)RegisterRawInputDevices(unreg, 2, sizeof(RAWINPUTDEVICE));
      }
      if (hwnd) DestroyWindow(hwnd);
    });
  }

  void stopThreadLocked(std::unique_lock<std::mutex>& lk) {
    if (!thread_running) return;
    cv.wait(lk, [&]() { return thread_ready; });
    const DWORD tid = raw_tid;
    thread_running = false;
    raw_hwnd = nullptr;
    raw_tid = 0;
    std::thread joining = std::move(raw_thread);
    lk.unlock();
    if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (joining.joinable()) joining.join();
    lk.lock();
  }
};

CuaUserYieldGuard::CuaUserYieldGuard() : impl_(std::make_unique<Impl>()) {}

CuaUserYieldGuard::~CuaUserYieldGuard() {
  stopMonitoring();
}

void CuaUserYieldGuard::ensureMonitoringStarted() {
  std::scoped_lock llk(impl_->lifecycle_mu);
  std::unique_lock lk(impl_->mu);
  impl_->ensureThreadStartedLocked();
}

void CuaUserYieldGuard::stopMonitoring() {
  std::scoped_lock llk(impl_->lifecycle_mu);
  std::unique_lock lk(impl_->mu);
  impl_->active_scopes.store(0, std::memory_order_release);
  impl_->stopThreadLocked(lk);
}

void CuaUserYieldGuard::beginInputScope(bool enabled) {
  if (!enabled) return;
  std::scoped_lock llk(impl_->lifecycle_mu);
  std::unique_lock lk(impl_->mu);
  impl_->ensureThreadStartedLocked();
  if (impl_->active_scopes.fetch_add(1, std::memory_order_acq_rel) == 0) {
    impl_->scope_gen.fetch_add(1, std::memory_order_acq_rel);
  }
}

void CuaUserYieldGuard::endInputScope() {
  int cur = impl_->active_scopes.load(std::memory_order_acquire);
  while (cur > 0 && !impl_->active_scopes.compare_exchange_weak(
                        cur, cur - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
  }
}

int64_t CuaUserYieldGuard::lastKeyboardInputMs() const noexcept {
  return impl_->last_keyboard_input_ms.load(std::memory_order_acquire);
}

int64_t CuaUserYieldGuard::lastAnyInputMs() const noexcept {
  const int64_t raw_ts = impl_->last_any_input_ms.load(std::memory_order_acquire);
  // 按 GetLastInputInfo dwTime 跳变做 UIPI 兜底（滤除自身 SendInput 节拍并缓存稳定时间戳消除 15.6ms 漂移）
  int64_t lii_ts = 0;
  LASTINPUTINFO lii{};
  lii.cbSize = sizeof(LASTINPUTINFO);
  if (GetLastInputInfo(&lii)) {
    const int64_t now = steadyNowMs();
    const uint32_t agent_tick = g_last_agent_lii_tick.load(std::memory_order_acquire);
    const int64_t agent_ms = g_last_agent_input_ms.load(std::memory_order_acquire);
    const bool matches_agent =
        (agent_ms > 0) &&
        (lii.dwTime == agent_tick ||
         ((now - agent_ms) <= 45 && static_cast<uint32_t>(lii.dwTime - agent_tick) <= 45u));

    std::scoped_lock lk(impl_->lii_mu);
    if (!impl_->lii_initialized || lii.dwTime != impl_->lii_last_tick) {
      impl_->lii_initialized = true;
      impl_->lii_last_tick = lii.dwTime;
      if (!matches_agent) {
        // 用有符号 32 位差值回溯真实空闲时长，既防无符号下溢回绕，又避免跨轮次陈旧输入误判为当前时刻
        const int32_t signed_idle = static_cast<int32_t>(GetTickCount() - lii.dwTime);
        const int64_t idle_ms = (signed_idle > 0) ? static_cast<int64_t>(signed_idle) : 0;
        impl_->lii_last_steady_ms = (now > idle_ms) ? (now - idle_ms) : 1;
      }
    }
    lii_ts = impl_->lii_last_steady_ms;
  }
  return std::max(raw_ts, lii_ts);
}

bool CuaUserYieldGuard::isPaused() const noexcept {
  return impl_->paused.load(std::memory_order_acquire);
}

bool CuaUserYieldGuard::isEmergencyStopped() const noexcept {
  return impl_->emergency_stopped.load(std::memory_order_acquire);
}

void CuaUserYieldGuard::requestPause() {
  {
    std::scoped_lock lk(impl_->mu);
    if (impl_->emergency_stopped.load(std::memory_order_acquire)) return;
    impl_->paused.store(true, std::memory_order_release);
  }
  impl_->fireStopLinks(/*emergency_stop=*/false);
  impl_->cv.notify_all();
  impl_->notifyStateAsync();
}

void CuaUserYieldGuard::requestResume() {
  {
    std::scoped_lock lk(impl_->mu);
    impl_->emergency_stopped.store(false, std::memory_order_release);
    impl_->paused.store(false, std::memory_order_release);
    impl_->scope_gen.fetch_add(1, std::memory_order_acq_rel);
  }
  impl_->cv.notify_all();
  impl_->notifyStateAsync();
}

void CuaUserYieldGuard::requestEmergencyStop() {
  {
    std::scoped_lock lk(impl_->mu);
    impl_->emergency_stopped.store(true, std::memory_order_release);
    impl_->paused.store(false, std::memory_order_release);
  }
  impl_->fireStopLinks(/*emergency_stop=*/true);
  impl_->cv.notify_all();
  impl_->notifyStateAsync();
}

void CuaUserYieldGuard::clearStopFlag() {
  bool changed = false;
  {
    std::scoped_lock lk(impl_->mu);
    if (impl_->emergency_stopped.exchange(false, std::memory_order_acq_rel)) changed = true;
    if (impl_->paused.exchange(false, std::memory_order_acq_rel)) changed = true;
    impl_->scope_gen.fetch_add(1, std::memory_order_acq_rel);
  }
  if (changed) {
    impl_->cv.notify_all();
    impl_->notifyStateAsync();
  }
}

CuaUserYieldGuard::PauseOutcome CuaUserYieldGuard::waitIfPaused(
    std::stop_token stop,
    const std::function<void()>& on_pause_release) {
  if (impl_->emergency_stopped.load(std::memory_order_acquire)) {
    return PauseOutcome::EmergencyStopped;
  }
  if (stop.stop_requested()) {
    return PauseOutcome::Cancelled;
  }
  if (!impl_->paused.load(std::memory_order_acquire)) {
    return PauseOutcome::NotPaused;
  }

  // 进入礼让暂停：先立即释放按住的修饰键/鼠标键并通知悬浮小窗刷新
  if (on_pause_release) on_pause_release();
  impl_->notifyStateAsync();

  std::stop_callback scb(stop, [this]() {
    {
      std::scoped_lock slk(impl_->mu);
    }
    impl_->cv.notify_all();
  });
  std::unique_lock lk(impl_->mu);
  // 配合 50ms 有界轮询：Raw Input 回调线程不持 mu，避免极端窗口内丢唤醒导致永久挂死
  while (impl_->paused.load(std::memory_order_acquire) &&
         !impl_->emergency_stopped.load(std::memory_order_acquire) &&
         !stop.stop_requested()) {
    impl_->cv.wait_for(lk, std::chrono::milliseconds(50));
  }
  lk.unlock();
  impl_->notifyStateAsync();

  if (impl_->emergency_stopped.load(std::memory_order_acquire)) {
    return PauseOutcome::EmergencyStopped;
  }
  if (stop.stop_requested()) {
    return PauseOutcome::Cancelled;
  }
  return PauseOutcome::ResumedReobserve;
}

CuaUserYieldGuard::ScopedStopLink::ScopedStopLink(
    CuaUserYieldGuard* guard,
    std::stop_source* src,
    bool cancel_on_pause)
    : guard_(guard) {
  if (!guard_ || !src) return;
  bool already_stopped = false;
  {
    std::scoped_lock lk(guard_->impl_->stop_links_mu);
    id_ = guard_->impl_->next_stop_link_id++;
    guard_->impl_->stop_links.push_back({id_, src, cancel_on_pause});
    guard_->impl_->active_links.fetch_add(1, std::memory_order_acq_rel);
    already_stopped = guard_->impl_->emergency_stopped.load(std::memory_order_acquire) ||
                      (cancel_on_pause && guard_->impl_->paused.load(std::memory_order_acquire));
  }
  if (already_stopped) src->request_stop();
}

CuaUserYieldGuard::ScopedStopLink::~ScopedStopLink() {
  if (guard_ && id_ != 0) guard_->unregisterStopLink(id_);
}

void CuaUserYieldGuard::unregisterStopLink(uint64_t id) {
  std::scoped_lock lk(impl_->stop_links_mu);
  const size_t removed = std::erase_if(impl_->stop_links, [id](const Impl::StopLink& l) { return l.id == id; });
  if (removed > 0) {
    impl_->active_links.fetch_sub(static_cast<int>(removed), std::memory_order_acq_rel);
  }
}

void CuaUserYieldGuard::setStateChangedCallback(std::function<void()> cb) {
  std::scoped_lock lk(impl_->cb_mu);
  impl_->on_state_changed = std::move(cb);
}

namespace {
bool readClipboardUnicode(std::wstring& out) {
  out.clear();
  ScopedWinClipboard clip;
  if (!clip.opened) return false;
  bool ok = false;
  if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
    if (const auto* wptr = static_cast<const wchar_t*>(GlobalLock(h))) {
      const size_t raw_max = GlobalSize(h) / sizeof(wchar_t);
      const size_t limit = (raw_max > 0) ? std::min(raw_max, kMaxSavedClipboardChars) : kMaxSavedClipboardChars;
      const size_t len = wcsnlen(wptr, limit);
      if (len < kMaxSavedClipboardChars) {
        out.assign(wptr, len);
        ok = true;
      }
      GlobalUnlock(h);
    }
  }
  return ok;
}

// GDI 句柄、所有者绘制等格式不能按全局内存字节克隆，遇到则视为无法完整保存
bool isCloneableClipboardFormat(UINT fmt) noexcept {
  switch (fmt) {
    case CF_BITMAP:
    case CF_METAFILEPICT:
    case CF_PALETTE:
    case CF_ENHMETAFILE:
    case CF_OWNERDISPLAY:
    case CF_DSPBITMAP:
    case CF_DSPMETAFILEPICT:
    case CF_DSPENHMETAFILE:
      return false;
    default:
      return true;
  }
}

// 捕获剪贴板全部可克隆格式的原始字节；空剪贴板得到空列表，任一格式无法保存则返回 false
bool captureClipboard(std::vector<std::pair<UINT, std::string>>& formats, size_t max_saved_bytes) {
  formats.clear();
  ScopedWinClipboard clip;
  if (!clip.opened) return false;
  size_t total_bytes = 0;
  UINT fmt = 0;
  while ((fmt = EnumClipboardFormats(fmt)) != 0) {
    if (!isCloneableClipboardFormat(fmt)) return false;
    HANDLE handle = GetClipboardData(fmt);
    if (!handle) return false;
    const SIZE_T bytes = GlobalSize(handle);
    if (bytes == 0 || bytes > max_saved_bytes - total_bytes) return false;
    const void* src = GlobalLock(handle);
    if (!src) return false;
    std::string data(static_cast<const char*>(src), bytes);
    GlobalUnlock(handle);
    formats.emplace_back(fmt, std::move(data));
    total_bytes += bytes;
  }
  return true;
}

// 恢复前先分配并填充全部格式的内存，再 EmptyClipboard，杜绝分配失败时清空用户剪贴板
bool restoreClipboard(const std::vector<std::pair<UINT, std::string>>& formats) {
  ScopedWinClipboard clip;
  if (!clip.opened) return false;
  std::vector<std::pair<UINT, HGLOBAL>> staged;
  staged.reserve(formats.size());
  auto freeStaged = [](std::vector<std::pair<UINT, HGLOBAL>>& items) {
    for (auto& [fmt, hmem] : items) {
      if (hmem) GlobalFree(hmem);
    }
    items.clear();
  };
  for (const auto& [fmt, data] : formats) {
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, data.size());
    if (!hmem) {
      freeStaged(staged);
      return false;
    }
    void* dst = GlobalLock(hmem);
    if (!dst) {
      GlobalFree(hmem);
      freeStaged(staged);
      return false;
    }
    std::memcpy(dst, data.data(), data.size());
    GlobalUnlock(hmem);
    staged.emplace_back(fmt, hmem);
  }
  if (!EmptyClipboard()) {
    freeStaged(staged);
    return false;
  }
  for (auto& [fmt, hmem] : staged) {
    if (!SetClipboardData(fmt, hmem)) {
      GlobalFree(hmem);
    }
    hmem = nullptr;  // SetClipboardData 成功时所有权归系统，失败时已释放
  }
  staged.clear();
  return true;
}
// 进程级剪贴板互斥锁：串行化 paste / bgPaste 与后台剪贴板保存恢复
std::mutex& cuaClipboardMutex() {
  static std::mutex s_mu;
  return s_mu;
}

// 按 Windows CF_HTML 规范组装带精确 10 位字节偏移头的剪贴板 HTML 载荷
std::string buildCfHtmlPayload(std::string_view html_fragment) {
  const std::string pre = "<html><body><!--StartFragment-->";
  const std::string post = "<!--EndFragment--></body></html>";
  const std::string header_tmpl =
      "Version:0.9\r\n"
      "StartHTML:0000000000\r\n"
      "EndHTML:0000000000\r\n"
      "StartFragment:0000000000\r\n"
      "EndFragment:0000000000\r\n";
  const size_t start_html = header_tmpl.size();
  const size_t start_frag = start_html + pre.size();
  const size_t end_frag = start_frag + html_fragment.size();
  const size_t end_html = end_frag + post.size();
  char hdr[256]{};
  std::snprintf(hdr, sizeof(hdr),
                "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
                start_html, end_html, start_frag, end_frag);
  return std::string(hdr) + pre + std::string(html_fragment) + post;
}
}  // namespace

// ---- 剪贴板无损保存与恢复 ----
ScopedClipboardPreserver::ScopedClipboardPreserver(bool enabled, int settle_ms, std::stop_token stop,
                                                   size_t max_saved_bytes)
    : enabled_(enabled),
      settle_ms_(std::clamp(settle_ms, 0, 2000)),
      max_saved_bytes_(std::max<size_t>(max_saved_bytes, 1024)),
      stop_(std::move(stop)) {
  if (!enabled_) return;
  // 仅启用保存时才占用进程级剪贴板锁，preserve_clipboard=false 不阻塞其他剪贴板操作
  clip_lk_ = std::unique_lock<std::mutex>(cuaClipboardMutex());
  captured_ = captureClipboard(saved_formats_, max_saved_bytes);
}

Result<void> ScopedClipboardPreserver::writePayload(std::string_view text, bool is_html) {
  // 已启用保存但原剪贴板无法完整捕获时，必须在改写前拒绝，不能静默覆盖用户数据
  if (enabled_ && !captured_) {
    return Error::make(ErrorDomain::Tool, "CLIPBOARD_UNPRESERVED",
                       "The current clipboard contents cannot be preserved; refusing to overwrite them. "
                       "Clear or replace the clipboard, or disable preserve_clipboard to paste without restoring it.");
  }
  const std::wstring wt = utf::utf8ToWide(text);
  // 与上游 ClipboardPaste 一致：paste 载荷本身也受 maxClipboardBytes 限制（文本按 UTF-16 含 NUL 计）
  if ((wt.size() + 1) * sizeof(wchar_t) > max_saved_bytes_) {
    return Error::make(ErrorDomain::Tool, "CLIPBOARD_LIMIT", "The paste content exceeds maxClipboardBytes");
  }
  // HTML 载荷同样在改写剪贴板前完成组装与限额检查，超限时不触碰宿主剪贴板
  const UINT cf_html = is_html ? RegisterClipboardFormatW(L"HTML Format") : 0;
  const std::string cf_payload = is_html ? buildCfHtmlPayload(text) : std::string{};
  if (is_html) {
    if (cf_html == 0) {
      return Error::make(ErrorDomain::Tool, "CLIPBOARD_FAILED", "Failed to register HTML Format");
    }
    if (cf_payload.size() + 1 > max_saved_bytes_) {
      return Error::make(ErrorDomain::Tool, "CLIPBOARD_LIMIT", "The paste content exceeds maxClipboardBytes");
    }
  }
  {
    ScopedWinClipboard clip;
    if (!clip.opened) {
      return Error::make(ErrorDomain::Tool, "CLIPBOARD_BUSY", "Failed to open Windows clipboard");
    }
    if (!EmptyClipboard()) {
      return Error::make(ErrorDomain::Tool, "CLIPBOARD_FAILED", "EmptyClipboard failed");
    }
    // 剪贴板从此刻起已被改写：后续即使写入失败，析构也必须用已捕获快照恢复原内容
    written_ = true;
    auto fail = [&](const char* code, const char* message) {
      written_seq_ = static_cast<uint32_t>(GetClipboardSequenceNumber());
      return Error::make(ErrorDomain::Tool, code, message);
    };
    auto setMem = [](UINT fmt, const void* src, size_t bytes) -> bool {
      HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
      if (!hg) return false;
      void* dst = GlobalLock(hg);
      if (!dst) { GlobalFree(hg); return false; }
      std::memcpy(dst, src, bytes);
      GlobalUnlock(hg);
      if (!SetClipboardData(fmt, hg)) {
        GlobalFree(hg);
        return false;
      }
      return true;
    };
    if (is_html) {
      if (!setMem(cf_html, cf_payload.c_str(), cf_payload.size() + 1)) {
        return fail("CLIPBOARD_FAILED", "Failed to write HTML Format to clipboard");
      }
    }
    // 始终附带 CF_UNICODETEXT 兼容纯文本输入框
    if (!setMem(CF_UNICODETEXT, wt.c_str(), (wt.size() + 1) * sizeof(wchar_t))) {
      return fail("CLIPBOARD_FAILED", "Failed to write CF_UNICODETEXT to clipboard");
    }
  }
  written_unicode_ = wt;
  written_seq_ = static_cast<uint32_t>(GetClipboardSequenceNumber());
  return Result<void>::success();
}

void ScopedClipboardPreserver::markPasted() {
  if (!enabled_ || !captured_) return;
  pasted_ = true;
}

ScopedClipboardPreserver::~ScopedClipboardPreserver() {
  // 只要已改写宿主机剪贴板（无论后续 Ctrl+V 是否成功/被取消），退出前均须校验序列号后无损还原
  if (!enabled_ || !captured_ || !written_) return;
  if (pasted_ && settle_ms_ > 0) {
    // 按可取消消化窗口等待目标窗口异步消费 Ctrl+V（前台 120ms / 后台 250ms）
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(settle_ms_);
    while (std::chrono::steady_clock::now() < end) {
      if (stop_.stop_requested()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
  }
  // 先比对 GetClipboardSequenceNumber()，若用户在等待期内新复制了内容则绝不回写覆盖
  if (written_seq_ != 0 && static_cast<uint32_t>(GetClipboardSequenceNumber()) != written_seq_) return;
  std::wstring cur_now;
  if (readClipboardUnicode(cur_now) && cur_now != written_unicode_) return;
  // 原剪贴板为空时 formats 为空：restoreClipboard 只执行 EmptyClipboard，恢复为空状态
  restoreClipboard(saved_formats_);
}

void notifyCuaAgentSystemInput() noexcept {
  g_last_agent_input_ms.store(steadyNowMs(), std::memory_order_release);
  LASTINPUTINFO lii{};
  lii.cbSize = sizeof(LASTINPUTINFO);
  if (GetLastInputInfo(&lii)) {
    g_last_agent_lii_tick.store(lii.dwTime, std::memory_order_release);
  }
}

uint32_t lastCuaAgentSystemInputTick() noexcept {
  return g_last_agent_lii_tick.load(std::memory_order_acquire);
}
int64_t lastCuaAgentSystemInputMs() noexcept {
  return g_last_agent_input_ms.load(std::memory_order_acquire);
}

bool readClipboardTextUtf8(std::string& utf8_out) {
  std::scoped_lock lk(cuaClipboardMutex());
  utf8_out.clear();
  std::wstring w;
  if (!readClipboardUnicode(w)) return false;
  utf8_out = utf::wideToUtf8(w);
  return true;
}

bool writeClipboardTextUtf8(std::string_view utf8_text) {
  std::scoped_lock lk(cuaClipboardMutex());
  const std::wstring w = utf::utf8ToWide(utf8_text);
  ScopedWinClipboard clip;
  if (!clip.opened || !EmptyClipboard()) return false;
  const size_t bytes = (w.size() + 1u) * sizeof(wchar_t);
  HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (!hmem) return false;
  if (void* dst = GlobalLock(hmem)) {
    std::memcpy(dst, w.c_str(), bytes);
    GlobalUnlock(hmem);
    if (SetClipboardData(CF_UNICODETEXT, hmem)) return true;
  }
  GlobalFree(hmem);
  return false;
}

#else

struct CuaUserYieldGuard::Impl {};
CuaUserYieldGuard::CuaUserYieldGuard() : impl_(std::make_unique<Impl>()) {}
CuaUserYieldGuard::~CuaUserYieldGuard() = default;
void CuaUserYieldGuard::ensureMonitoringStarted() {}
void CuaUserYieldGuard::stopMonitoring() {}
void CuaUserYieldGuard::beginInputScope(bool) {}
void CuaUserYieldGuard::endInputScope() {}
int64_t CuaUserYieldGuard::lastKeyboardInputMs() const noexcept { return 0; }
int64_t CuaUserYieldGuard::lastAnyInputMs() const noexcept { return 0; }
bool CuaUserYieldGuard::isPaused() const noexcept { return false; }
bool CuaUserYieldGuard::isEmergencyStopped() const noexcept { return false; }
void CuaUserYieldGuard::requestPause() {}
void CuaUserYieldGuard::requestResume() {}
void CuaUserYieldGuard::requestEmergencyStop() {}
void CuaUserYieldGuard::clearStopFlag() {}
CuaUserYieldGuard::PauseOutcome CuaUserYieldGuard::waitIfPaused(std::stop_token, const std::function<void()>&) {
  return PauseOutcome::NotPaused;
}
void CuaUserYieldGuard::setStateChangedCallback(std::function<void()>) {}
CuaUserYieldGuard::ScopedStopLink::ScopedStopLink(CuaUserYieldGuard*, std::stop_source*, bool) {}
CuaUserYieldGuard::ScopedStopLink::~ScopedStopLink() = default;
void CuaUserYieldGuard::unregisterStopLink(uint64_t) {}
ScopedClipboardPreserver::ScopedClipboardPreserver(bool, int, std::stop_token, size_t) {}
Result<void> ScopedClipboardPreserver::writePayload(std::string_view, bool) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
void ScopedClipboardPreserver::markPasted() {}
ScopedClipboardPreserver::~ScopedClipboardPreserver() = default;
void notifyCuaAgentSystemInput() noexcept {}
uint32_t lastCuaAgentSystemInputTick() noexcept { return 0; }
int64_t lastCuaAgentSystemInputMs() noexcept { return 0; }
bool readClipboardTextUtf8(std::string&) { return false; }
bool writeClipboardTextUtf8(std::string_view) { return false; }

#endif

}  // namespace dsh::plugin::cua
