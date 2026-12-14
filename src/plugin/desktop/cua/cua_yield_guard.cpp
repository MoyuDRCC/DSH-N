#include "plugin/desktop/cua/cua_backend.h"

#include "base/utf.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr DWORD kHookFlagInjected = 0x00000001u;       // LLMHF_INJECTED / LLKHF_INJECTED
constexpr DWORD kHookFlagLowerInjected = 0x00000002u;  // LLMHF_LOWER_IL_INJECTED / LLKHF_LOWER_IL_INJECTED
constexpr size_t kMaxSavedClipboardChars = 512u * 1024u;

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
  static inline std::atomic<Impl*> s_active{nullptr};

  std::mutex mu;
  std::condition_variable cv;
  int active_scopes = 0;
  std::atomic<bool> paused{false};
  std::atomic<bool> emergency_stopped{false};
  std::atomic<bool> anchor_valid{false};
  std::atomic<int> anchor_x{0};
  std::atomic<int> anchor_y{0};
  std::atomic<int64_t> last_esc_ms{0};

  std::mutex cb_mu;
  std::function<void()> on_state_changed;

  std::thread hook_thread;
  DWORD hook_tid = 0;
  bool thread_running = false;
  bool thread_ready = false;

  void notifyStateAsync() {
    std::function<void()> cb;
    {
      std::scoped_lock lk(cb_mu);
      cb = on_state_changed;
    }
    if (cb) cb();
  }

  void triggerPauseFromHook() {
    if (!paused.exchange(true, std::memory_order_acq_rel)) {
      cv.notify_all();
      // 严禁在低级钩子回调内执行任何重操作，通知留给等待侧或 UI 线程异步拉取
    }
  }

  void triggerEmergencyStopFromHook() {
    emergency_stopped.store(true, std::memory_order_release);
    paused.store(false, std::memory_order_release);
    cv.notify_all();
  }

  static LRESULT CALLBACK mouseProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && lp != 0) {
      auto* self = s_active.load(std::memory_order_acquire);
      if (self) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        const bool is_injected = (ms->flags & (kHookFlagInjected | kHookFlagLowerInjected)) != 0;
        if (!is_injected) {
          if (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN || wp == WM_MBUTTONDOWN ||
              wp == WM_MOUSEWHEEL || wp == WM_MOUSEHWHEEL) {
            self->triggerPauseFromHook();
          } else if (wp == WM_MOUSEMOVE) {
            if (!self->anchor_valid.exchange(true, std::memory_order_acq_rel)) {
              self->anchor_x.store(ms->pt.x, std::memory_order_relaxed);
              self->anchor_y.store(ms->pt.y, std::memory_order_relaxed);
            } else {
              const int dx = ms->pt.x - self->anchor_x.load(std::memory_order_relaxed);
              const int dy = ms->pt.y - self->anchor_y.load(std::memory_order_relaxed);
              // 过滤 < 8px 桌面微抖动，仅明显人工移动才触发礼让暂停
              if (dx * dx + dy * dy >= 64) {
                self->triggerPauseFromHook();
              }
            }
          }
        }
      }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
  }

  static LRESULT CALLBACK keyboardProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && lp != 0 && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) {
      auto* self = s_active.load(std::memory_order_acquire);
      if (self) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        const bool is_injected = (kb->flags & (kHookFlagInjected | kHookFlagLowerInjected)) != 0;
        if (!is_injected) {
          if (kb->vkCode == VK_ESCAPE) {
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
            const int64_t prev = self->last_esc_ms.exchange(now_ms, std::memory_order_acq_rel);
            if (prev > 0 && (now_ms - prev) <= 650) {
              self->triggerEmergencyStopFromHook();
            } else {
              self->triggerPauseFromHook();
            }
          } else {
            self->triggerPauseFromHook();
          }
        }
      }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
  }

  void startHookThreadLocked() {
    if (thread_running) return;
    anchor_valid.store(false, std::memory_order_release);
    thread_ready = false;
    thread_running = true;
    hook_tid = 0;
    s_active.store(this, std::memory_order_release);

    hook_thread = std::thread([this]() {
      MSG init_msg{};
      PeekMessageW(&init_msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
      HHOOK h_mouse = SetWindowsHookExW(WH_MOUSE_LL, &Impl::mouseProc, nullptr, 0);
      HHOOK h_kb = SetWindowsHookExW(WH_KEYBOARD_LL, &Impl::keyboardProc, nullptr, 0);
      {
        std::scoped_lock lk(mu);
        hook_tid = GetCurrentThreadId();
        thread_ready = true;
      }
      cv.notify_all();

      MSG msg{};
      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }

      if (h_kb) UnhookWindowsHookEx(h_kb);
      if (h_mouse) UnhookWindowsHookEx(h_mouse);
    });
  }

  void stopHookThreadLocked(std::unique_lock<std::mutex>& lk) {
    if (!thread_running) return;
    cv.wait(lk, [&]() { return thread_ready; });
    const DWORD tid = hook_tid;
    thread_running = false;
    std::thread joining = std::move(hook_thread);
    Impl* expected = this;
    s_active.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    lk.unlock();
    if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (joining.joinable()) joining.join();
    lk.lock();
  }
};

CuaUserYieldGuard::CuaUserYieldGuard() : impl_(std::make_unique<Impl>()) {}

CuaUserYieldGuard::~CuaUserYieldGuard() {
  std::unique_lock lk(impl_->mu);
  impl_->active_scopes = 0;
  impl_->stopHookThreadLocked(lk);
}

void CuaUserYieldGuard::beginInputScope(bool enabled) {
  if (!enabled) return;
  std::unique_lock lk(impl_->mu);
  ++impl_->active_scopes;
  if (impl_->active_scopes == 1) {
    impl_->startHookThreadLocked();
  }
}

void CuaUserYieldGuard::endInputScope() {
  std::unique_lock lk(impl_->mu);
  if (impl_->active_scopes <= 0) return;
  --impl_->active_scopes;
  if (impl_->active_scopes == 0) {
    impl_->stopHookThreadLocked(lk);
  }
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
    impl_->paused.store(true, std::memory_order_release);
  }
  impl_->cv.notify_all();
  impl_->notifyStateAsync();
}

void CuaUserYieldGuard::requestResume() {
  {
    std::scoped_lock lk(impl_->mu);
    impl_->paused.store(false, std::memory_order_release);
    impl_->anchor_valid.store(false, std::memory_order_release);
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
  impl_->cv.notify_all();
  impl_->notifyStateAsync();
}

void CuaUserYieldGuard::clearStopFlag() {
  impl_->emergency_stopped.store(false, std::memory_order_release);
  impl_->paused.store(false, std::memory_order_release);
  impl_->anchor_valid.store(false, std::memory_order_release);
}

CuaUserYieldGuard::PauseOutcome CuaUserYieldGuard::waitIfPaused(
    std::stop_token stop,
    const std::function<void()>& on_pause_release) {
  if (stop.stop_requested() || impl_->emergency_stopped.load(std::memory_order_acquire)) {
    return PauseOutcome::EmergencyStopped;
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
  // 配合 50ms 有界轮询：低级键鼠钩子不能持锁，避免极端窗口内丢唤醒导致永久挂死
  while (impl_->paused.load(std::memory_order_acquire) &&
         !impl_->emergency_stopped.load(std::memory_order_acquire) &&
         !stop.stop_requested()) {
    impl_->cv.wait_for(lk, std::chrono::milliseconds(50));
  }
  lk.unlock();
  impl_->notifyStateAsync();

  if (stop.stop_requested() || impl_->emergency_stopped.load(std::memory_order_acquire)) {
    return PauseOutcome::EmergencyStopped;
  }
  return PauseOutcome::ResumedReobserve;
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
}  // namespace

// ---- 剪贴板无损保存与恢复 ----
ScopedClipboardPreserver::ScopedClipboardPreserver(bool enabled) : enabled_(enabled) {
  if (!enabled_) return;
  captured_ = readClipboardUnicode(saved_unicode_);
}

void ScopedClipboardPreserver::markWrittenAfterPaste() {
  if (!enabled_ || !captured_) return;
  (void)readClipboardUnicode(written_unicode_);
  written_ = true;
}

ScopedClipboardPreserver::~ScopedClipboardPreserver() {
  if (!enabled_ || !captured_ || !written_) return;
  // 留出 120ms 给目标窗口异步消费 WM_PASTE，防止过早还原导致粘出旧文本
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  // 仅当剪贴板仍是刚才粘贴写入的内容时才还原（避免覆盖用户在 120ms 内新复制的内容，同时不受系统合成格式干扰）
  std::wstring cur_now;
  if (readClipboardUnicode(cur_now) && cur_now != written_unicode_) return;
  ScopedWinClipboard clip;
  if (!clip.opened) return;
  if (EmptyClipboard()) {
    const size_t bytes = (saved_unicode_.size() + 1u) * sizeof(wchar_t);
    if (HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
      if (void* dst = GlobalLock(hmem)) {
        std::memcpy(dst, saved_unicode_.c_str(), bytes);
        GlobalUnlock(hmem);
        if (!SetClipboardData(CF_UNICODETEXT, hmem)) GlobalFree(hmem);
      } else {
        GlobalFree(hmem);
      }
    }
  }
}

bool readClipboardTextUtf8(std::string& utf8_out) {
  utf8_out.clear();
  std::wstring w;
  if (!readClipboardUnicode(w)) return false;
  utf8_out = utf::wideToUtf8(w);
  return true;
}

bool writeClipboardTextUtf8(std::string_view utf8_text) {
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
void CuaUserYieldGuard::beginInputScope(bool) {}
void CuaUserYieldGuard::endInputScope() {}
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
ScopedClipboardPreserver::ScopedClipboardPreserver(bool) {}
void ScopedClipboardPreserver::markWrittenAfterPaste() {}
ScopedClipboardPreserver::~ScopedClipboardPreserver() = default;
bool readClipboardTextUtf8(std::string&) { return false; }
bool writeClipboardTextUtf8(std::string_view) { return false; }

#endif

}  // namespace dsh::plugin::cua
