#include "plugin/desktop/cua/cua_bg_input.h"
#include "plugin/desktop/cua/cua_backend.h"

#include "base/utf.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <dwmapi.h>
#endif

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr int kWindowMessageHoldMs = 50;

struct BgMouseMsgSpec {
  WPARAM mask = 0;
  UINT down_msg = 0;
  UINT up_msg = 0;
  UINT dbl_msg = 0;
  const char* norm = "left";
};

bool resolveBgMouseSpec(std::string_view raw, BgMouseMsgSpec& out) noexcept {
  const std::string low = toLowerAscii(raw.empty() ? "left" : raw);
  if (low == "left") {
    out = {MK_LBUTTON, WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, "left"};
    return true;
  }
  if (low == "right") {
    out = {MK_RBUTTON, WM_RBUTTONDOWN, WM_RBUTTONUP, WM_RBUTTONDBLCLK, "right"};
    return true;
  }
  if (low == "middle") {
    out = {MK_MBUTTON, WM_MBUTTONDOWN, WM_MBUTTONUP, WM_MBUTTONDBLCLK, "middle"};
    return true;
  }
  return false;
}

// 同步更新键盘状态数组（同时双向同步通用键与左右侧修饰键位，严禁写入鼠标按键位防止 Electron/VS Code 卡死）
void applyVkState(BYTE state[256], uint16_t vk, bool down) noexcept {
  auto setBit = [&](UINT idx) {
    if (idx < 256u) {
      state[idx] = down ? static_cast<BYTE>(state[idx] | 0x80u)
                        : static_cast<BYTE>(state[idx] & 0x7Fu);
    }
  };
  if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON ||
      vk == VK_XBUTTON1 || vk == VK_XBUTTON2) {
    return;
  }
  setBit(vk);
  if (vk == VK_SHIFT) setBit(VK_LSHIFT);
  else if (vk == VK_LSHIFT || vk == VK_RSHIFT) setBit(VK_SHIFT);
  else if (vk == VK_CONTROL) setBit(VK_LCONTROL);
  else if (vk == VK_LCONTROL || vk == VK_RCONTROL) setBit(VK_CONTROL);
  else if (vk == VK_MENU) setBit(VK_LMENU);
  else if (vk == VK_LMENU || vk == VK_RMENU) setBit(VK_MENU);
}

// 探测目标窗口消息循环未挂起，避免 AttachThreadInput 永久卡住工作线程
Result<void> ensureWindowResponsive(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Target window no longer exists");
  }
  DWORD_PTR res = 0;
  if (!SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 500, &res)) {
    const DWORD err = GetLastError();
    if (err == ERROR_TIMEOUT) {
      return Error::make(ErrorDomain::Tool, "WINDOW_UNRESPONSIVE",
                         "Target window message loop is hung; cannot send background input safely");
    }
    if (!IsWindow(hwnd)) {
      return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Target window closed");
    }
  }
  return Result<void>::success();
}

// 循环下钻目标窗口客户区子窗口；命中标题栏/边框等非客户区时返回明确 UNSUPPORTED 错误
Result<HWND> resolveClientMouseRecipient(HWND top_hwnd, POINT screen_pt) {
  HWND cur = top_hwnd;
  for (int depth = 0; depth < 64; ++depth) {
    POINT client = screen_pt;
    if (!ScreenToClient(cur, &client)) {
      return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                         "Failed to map screen point into target window client coordinates");
    }
    HWND child = ChildWindowFromPointEx(cur, client,
                                        CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
    if (!child) {
      return Error::make(ErrorDomain::Tool, "UNSUPPORTED",
                         "Background mouse input requires a point inside the window client area; "
                         "use WindowPattern or use_system_input=true for titlebar/non-client chrome");
    }
    if (child == cur) return cur;
    cur = child;
  }
  return cur;
}

Result<POINT> toCheckedClientPoint(HWND top_hwnd, HWND recipient, POINT screen_pt) {
  if (!IsWindow(recipient) || (recipient != top_hwnd && !IsChild(top_hwnd, recipient))) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "Target mouse recipient window is no longer valid; re-read state");
  }
  POINT pt = screen_pt;
  if (!ScreenToClient(recipient, &pt)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "Failed to convert screen coordinates to client coordinates");
  }
  // ScreenToClient 返回物理像素，PostMessage 鼠标消息使用接收窗口逻辑单位：
  // 按接收者窗口 DPI / 其所在显示器有效 DPI 缩放（不依赖进程 DPI 感知级别）。
  const UINT win_dpi = GetDpiForWindow(recipient);
  if (win_dpi == 0) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "The mouse recipient is no longer available; re-read state");
  }
  UINT mon_dpi = 0;
  HMONITOR mon = MonitorFromWindow(recipient, MONITOR_DEFAULTTONEAREST);
  if (mon) {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn s_get_monitor_dpi = []() -> GetDpiForMonitorFn {
      HMODULE mod = LoadLibraryW(L"shcore.dll");
      return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
    }();
    if (s_get_monitor_dpi) {
      UINT dx = 0, dy = 0;
      if (SUCCEEDED(s_get_monitor_dpi(mon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy))) mon_dpi = dx;
    }
  }
  if (mon_dpi == 0) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "The mouse recipient's display DPI is unavailable; re-read state");
  }
  if (win_dpi != mon_dpi) {
    // 与上游 Math.Round 一致采用银行家舍入（就近取偶）
    pt.x = static_cast<LONG>(std::nearbyint(static_cast<double>(pt.x) * win_dpi / mon_dpi));
    pt.y = static_cast<LONG>(std::nearbyint(static_cast<double>(pt.y) * win_dpi / mon_dpi));
  }
  if (pt.x < std::numeric_limits<int16_t>::min() || pt.x > std::numeric_limits<int16_t>::max() ||
      pt.y < std::numeric_limits<int16_t>::min() || pt.y > std::numeric_limits<int16_t>::max()) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                       "Target client coordinates exceed Win32 message 16-bit coordinate range");
  }
  return pt;
}

void sleepCancellable(int ms, std::stop_token stop) {
  if (ms <= 0) return;
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < end) {
    if (stop.stop_requested()) return;
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                         end - std::chrono::steady_clock::now())
                         .count();
    std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp<int64_t>(rem, 1, 20)));
  }
}

struct BgWindowState {
  bool has_mouse_pos = false;
  int rel_mouse_x = 0;
  int rel_mouse_y = 0;
  HWND capture_recipient = nullptr;
  WPARAM capture_buttons = 0;
  HWND last_down_recipient = nullptr;
  std::string last_down_btn;
  POINT last_down_screen{};
  uint64_t last_down_tick = 0;
  std::vector<uint16_t> pressed_keys;

  bool hasKey(uint16_t vk) const noexcept {
    return std::find(pressed_keys.begin(), pressed_keys.end(), vk) != pressed_keys.end();
  }
  void addKey(uint16_t vk) {
    if (!hasKey(vk)) pressed_keys.push_back(vk);
  }
  void removeKey(uint16_t vk) {
    pressed_keys.erase(std::remove(pressed_keys.begin(), pressed_keys.end(), vk), pressed_keys.end());
  }
};

}  // namespace

struct CuaBgInputEngine::Impl {
  std::mutex q_mu;
  std::condition_variable q_cv;
  std::deque<std::function<void()>> queue;
  bool stopping = false;
  bool started = false;
  std::thread worker;

  // 仅在专用消息队列线程上读写，无锁竞争
  std::unordered_map<uintptr_t, BgWindowState> windows;

  void ensureThreadStartedLocked() {
    if (started || stopping) return;
    started = true;
    worker = std::thread([this]() { runMessageQueueLoop(); });
  }

  void runMessageQueueLoop() {
    // 强制初始化 Win32 线程消息队列，保证跨线程 AttachThreadInput / SetKeyboardState 可靠生效
    MSG init_msg{};
    PeekMessageW(&init_msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock lk(q_mu);
        q_cv.wait(lk, [&]() { return stopping || !queue.empty(); });
        if (stopping && queue.empty()) break;
        task = std::move(queue.front());
        queue.pop_front();
      }
      if (task) {
        try {
          task();
        } catch (...) {
        }
      }
    }
    windows.clear();
  }

  void shutdown() {
    std::thread to_join;
    {
      std::scoped_lock lk(q_mu);
      stopping = true;
      if (worker.joinable()) to_join = std::move(worker);
    }
    q_cv.notify_all();
    if (to_join.joinable()) to_join.join();
  }

  template <typename Fn>
  auto runOnQueueThread(Fn&& fn) -> decltype(fn()) {
    using Ret = decltype(fn());
    auto prom = std::make_shared<std::promise<Ret>>();
    auto fut = prom->get_future();
    {
      std::scoped_lock lk(q_mu);
      if (stopping) {
        if constexpr (!std::is_void_v<Ret>) {
          return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Background input engine shutting down");
        } else {
          return;
        }
      }
      ensureThreadStartedLocked();
      queue.push_back([prom, f = std::forward<Fn>(fn)]() mutable {
        if constexpr (std::is_void_v<Ret>) {
          try {
            f();
          } catch (...) {
          }
          prom->set_value();
        } else {
          try {
            prom->set_value(f());
          } catch (const std::exception& ex) {
            prom->set_value(Error::make(ErrorDomain::Tool, "INPUT_EXCEPTION", ex.what()));
          } catch (...) {
            prom->set_value(Error::make(ErrorDomain::Tool, "INPUT_EXCEPTION", "Unexpected background input error"));
          }
        }
      });
    }
    q_cv.notify_one();
    if constexpr (!std::is_void_v<Ret>) {
      return fut.get();
    } else {
      fut.wait();
    }
  }

  // 在专用消息队列线程上投递单条后台鼠标消息：仅在存在修饰键/按住键时才附加线程输入并同步键盘状态
  Result<void> postBgMouseOnThread(HWND top_hwnd,
                                   HWND recipient,
                                   BgWindowState& wst,
                                   UINT msg,
                                   WPARAM buttons,
                                   POINT screen_pt,
                                   int delay_ms,
                                   std::stop_token stop) {
    if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Background mouse cancelled");
    auto pt = toCheckedClientPoint(top_hwnd, recipient, screen_pt);
    if (!pt) return pt.error();

    const LPARAM lparam = MAKELPARAM(static_cast<int16_t>(pt->x), static_cast<int16_t>(pt->y));
    WPARAM wparam = buttons;
    if (wst.hasKey(VK_SHIFT) || wst.hasKey(VK_LSHIFT) || wst.hasKey(VK_RSHIFT)) wparam |= MK_SHIFT;
    if (wst.hasKey(VK_CONTROL) || wst.hasKey(VK_LCONTROL) || wst.hasKey(VK_RCONTROL)) wparam |= MK_CONTROL;

    const bool need_mod_sync = !wst.pressed_keys.empty();
    DWORD attached_tid = 0;
    const DWORD my_tid = GetCurrentThreadId();
    BYTE orig_state[256]{};
    struct DetachGuard {
      DWORD my_tid = 0;
      DWORD* target_tid = nullptr;
      bool saved_kbd = false;
      const BYTE* orig_state = nullptr;
      ~DetachGuard() {
        if (saved_kbd && orig_state) {
          SetKeyboardState(const_cast<BYTE*>(orig_state));
        }
        if (target_tid && *target_tid != 0 && *target_tid != my_tid) {
          AttachThreadInput(my_tid, *target_tid, FALSE);
        }
      }
    } dg{my_tid, &attached_tid, false, orig_state};

    if (need_mod_sync) {
      if (auto resp = ensureWindowResponsive(recipient); !resp) return resp.error();
      const DWORD target_tid = GetWindowThreadProcessId(recipient, nullptr);
      if (target_tid == 0) {
        return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED", "Target mouse recipient thread disappeared");
      }
      if (target_tid != my_tid) {
        if (!AttachThreadInput(my_tid, target_tid, TRUE)) {
          return Error::make(ErrorDomain::Tool, "UNSUPPORTED",
                             "AttachThreadInput failed (err=" + std::to_string(GetLastError()) +
                                 "); retry with use_system_input=true");
        }
        attached_tid = target_tid;
      }
      if (!GetKeyboardState(orig_state)) {
        return Error::make(ErrorDomain::Tool, "INPUT_UNAVAILABLE",
                           "GetKeyboardState failed on attached input queue (err=" +
                               std::to_string(GetLastError()) + ")");
      }
      dg.saved_kbd = true;
      BYTE mod_state[256];
      std::memcpy(mod_state, orig_state, sizeof(mod_state));
      for (uint16_t vk : wst.pressed_keys) applyVkState(mod_state, vk, true);
      if (!SetKeyboardState(mod_state)) {
        return Error::make(ErrorDomain::Tool, "INPUT_FAILED",
                           "SetKeyboardState failed on attached input queue (err=" +
                               std::to_string(GetLastError()) + ")");
      }
    }

    const BOOL posted = PostMessageW(recipient, msg, wparam, lparam);
    if (!posted) {
      return Error::make(ErrorDomain::Tool, "INPUT_FAILED",
                         "PostMessageW failed for background mouse event (err=" +
                             std::to_string(GetLastError()) + ")");
    }
    const int settle = need_mod_sync ? std::max(delay_ms, kWindowMessageHoldMs) : delay_ms;
    if (settle > 0) sleepCancellable(settle, stop);
    return Result<void>::success();
  }

  // 在专用消息队列线程上投递后台键盘消息序列（严格按 Get -> Set -> Post -> Sleep(50ms) -> Restore -> Detach 时序）
  Result<HWND> sendBgKeysOnThread(HWND top_hwnd,
                                  BgWindowState& wst,
                                  const std::vector<BgKeyStep>& steps,
                                  std::stop_token stop,
                                  HWND saved_recipient = nullptr) {
    HWND probe_hwnd = saved_recipient ? saved_recipient : top_hwnd;
    if (saved_recipient &&
        (!IsWindow(saved_recipient) || (saved_recipient != top_hwnd && !IsChild(top_hwnd, saved_recipient)))) {
      return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED", "Remembered keyboard recipient no longer exists");
    }
    if (auto resp = ensureWindowResponsive(probe_hwnd); !resp) return resp.error();

    const DWORD target_tid = GetWindowThreadProcessId(probe_hwnd, nullptr);
    if (target_tid == 0) {
      return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED", "Target keyboard window thread unavailable");
    }
    const DWORD my_tid = GetCurrentThreadId();
    DWORD attached_tid = 0;
    if (target_tid != my_tid) {
      if (!AttachThreadInput(my_tid, target_tid, TRUE)) {
        return Error::make(ErrorDomain::Tool, "UNSUPPORTED",
                           "AttachThreadInput failed for background keyboard input (err=" +
                               std::to_string(GetLastError()) + "); retry with use_system_input=true");
      }
      attached_tid = target_tid;
    }

    BYTE orig_state[256]{};
    const bool saved_kbd = (GetKeyboardState(orig_state) != FALSE);
    struct DetachGuard {
      DWORD my_tid = 0;
      DWORD target_tid = 0;
      bool saved_kbd = false;
      const BYTE* orig_state = nullptr;
      ~DetachGuard() {
        if (saved_kbd && orig_state) {
          SetKeyboardState(const_cast<BYTE*>(orig_state));
        }
        if (target_tid != 0 && target_tid != my_tid) {
          AttachThreadInput(my_tid, target_tid, FALSE);
        }
      }
    } dg{my_tid, attached_tid, saved_kbd, orig_state};

    HWND recipient = saved_recipient;
    if (!recipient) {
      recipient = pickGuiInputRecipient(top_hwnd, target_tid);
    }

    if (!saved_kbd) {
      return Error::make(ErrorDomain::Tool, "INPUT_UNAVAILABLE",
                         "GetKeyboardState failed on attached input queue (err=" +
                             std::to_string(GetLastError()) + ")");
    }

    BYTE cur_state[256];
    std::memcpy(cur_state, orig_state, sizeof(cur_state));
    for (uint16_t vk : wst.pressed_keys) applyVkState(cur_state, vk, true);
    const HKL layout = GetKeyboardLayout(target_tid);

    bool cancelled = false;
    bool post_failed = false;
    DWORD post_err = 0;
    for (const auto& step : steps) {
      if (steps.size() == 1 && stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Background key event cancelled");
      }
      if (steps.size() > 1) {
        if (step.down && (stop.stop_requested() || post_failed)) {
          if (stop.stop_requested()) cancelled = true;
          continue;
        }
        if (!step.down && !wst.hasKey(step.vk)) continue;
      }
      applyVkState(cur_state, step.vk, step.down);
      if (!SetKeyboardState(cur_state)) {
        const DWORD set_err = GetLastError();
        if (steps.size() == 1) {
          return Error::make(ErrorDomain::Tool, "INPUT_FAILED",
                             "SetKeyboardState failed for background key event (err=" +
                                 std::to_string(set_err) + ")");
        }
        if (!post_failed) {
          post_failed = true;
          post_err = set_err;
        }
        if (!step.down) wst.removeKey(step.vk);
        continue;
      }

      const UINT scan = MapVirtualKeyExW(step.vk, MAPVK_VK_TO_VSC_EX, layout);
      uint32_t lparam_u = 1u | ((scan & 0xFFu) << 16);
      if (step.extended || (scan & 0xFF00u) == 0xE000u) lparam_u |= (1u << 24);
      if (!step.down) lparam_u |= (1u << 30) | (1u << 31);
      const UINT msg = step.down ? WM_KEYDOWN : WM_KEYUP;
      const BOOL posted = PostMessageW(recipient, msg, static_cast<WPARAM>(step.vk),
                                       static_cast<LPARAM>(static_cast<int32_t>(lparam_u)));
      if (!posted) {
        if (steps.size() == 1) {
          return Error::make(ErrorDomain::Tool, "INPUT_FAILED",
                             "PostMessageW failed for background key event (err=" +
                                 std::to_string(GetLastError()) + ")");
        }
        if (!post_failed) {
          post_failed = true;
          post_err = GetLastError();
        }
        if (!step.down) wst.removeKey(step.vk);
        continue;
      }
      // 保持附加队列与键盘状态 50ms，待目标消息循环读取修饰键位后再恢复原键盘状态
      sleepCancellable(kWindowMessageHoldMs, steps.size() > 1 && !step.down ? std::stop_token{} : stop);
      if (step.down) wst.addKey(step.vk);
      else wst.removeKey(step.vk);
    }
    if (post_failed) {
      return Error::make(ErrorDomain::Tool, "INPUT_FAILED",
                         "PostMessageW failed for background key chord (err=" +
                             std::to_string(post_err) + ")");
    }
    if (cancelled) {
      return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Background key chord cancelled");
    }
    return recipient;
  }

  // 无侵入查询后台键盘接收子控件：按焦点控件 -> 插入符控件（失焦后仍常指向活跃编辑框）-> 顶层窗顺序解析，不调用 SetFocus
  static HWND pickGuiInputRecipient(HWND top_hwnd, DWORD target_tid) noexcept {
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(target_tid, &gti)) {
      auto belongs = [top_hwnd](HWND h) noexcept {
        return h != nullptr && IsWindow(h) && (h == top_hwnd || IsChild(top_hwnd, h));
      };
      if (belongs(gti.hwndFocus)) return gti.hwndFocus;
      if (belongs(gti.hwndCaret)) return gti.hwndCaret;
    }
    return top_hwnd;
  }

  Result<HWND> resolveFocusRecipientOnThread(HWND top_hwnd) {
    if (auto resp = ensureWindowResponsive(top_hwnd); !resp) return resp.error();
    const DWORD target_tid = GetWindowThreadProcessId(top_hwnd, nullptr);
    if (target_tid == 0) {
      return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED", "Target window thread unavailable");
    }
    return pickGuiInputRecipient(top_hwnd, target_tid);
  }

  void postToQueueThread(std::function<void()> fn) {
    std::scoped_lock lk(q_mu);
    if (stopping || !worker.joinable()) return;
    queue.push_back(std::move(fn));
    q_cv.notify_one();
  }
};

CuaBgInputEngine::CuaBgInputEngine() : impl_(std::make_unique<Impl>()) {}
CuaBgInputEngine::~CuaBgInputEngine() { shutdown(); }

void CuaBgInputEngine::shutdown() {
  if (impl_) impl_->shutdown();
}

void CuaBgInputEngine::clearWindowState(uintptr_t hwnd_val) {
  if (!impl_ || hwnd_val == 0) return;
  // 异步投递至队列线程清理，严禁阻塞 WinEventHook 消息泵线程
  impl_->postToQueueThread([this, hwnd_val]() { impl_->windows.erase(hwnd_val); });
}

Result<nlohmann::json> CuaBgInputEngine::bgMouseMove(const CuaWindowInfo& win, int sx, int sy) {
  return impl_->runOnQueueThread([&]() -> Result<nlohmann::json> {
    HWND top = reinterpret_cast<HWND>(win.hwnd_val);
    if (auto resp = ensureWindowResponsive(top); !resp) return resp.error();
    auto& wst = impl_->windows[win.hwnd_val];
    POINT screen{sx, sy};
    HWND recipient = wst.capture_recipient;
    if (!recipient || !IsWindow(recipient) || (recipient != top && !IsChild(top, recipient))) {
      auto r = resolveClientMouseRecipient(top, screen);
      if (!r) return r.error();
      recipient = *r;
    }
    auto posted = impl_->postBgMouseOnThread(top, recipient, wst, WM_MOUSEMOVE, wst.capture_buttons, screen, 0, {});
    if (!posted) return posted.error();
    wst.has_mouse_pos = true;
    wst.rel_mouse_x = sx - win.left;
    wst.rel_mouse_y = sy - win.top;
    return nlohmann::json{{"dispatched", true},
                          {"x", sx},
                          {"y", sy},
                          {"hover_route", "window-message"},
                          {"system_pointer_moved", false}};
  });
}

Result<nlohmann::json> CuaBgInputEngine::bgClick(const CuaWindowInfo& win,
                                                 int sx,
                                                 int sy,
                                                 std::string_view button,
                                                 int clicks,
                                                 const std::vector<uint16_t>& mod_vks,
                                                 int hold_ms,
                                                 int max_hold_ms,
                                                 std::stop_token stop) {
  if (hold_ms < 0 || hold_ms > max_hold_ms) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                       "hold_ms (" + std::to_string(hold_ms) + ") exceeds max_click_hold_ms (" +
                           std::to_string(max_hold_ms) + ")");
  }
  BgMouseMsgSpec spec{};
  if (!resolveBgMouseSpec(button, spec)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button: " + std::string(button));
  }
  const int eff_clicks = std::clamp(clicks, 1, 3);

  return impl_->runOnQueueThread([&]() -> Result<nlohmann::json> {
    HWND top = reinterpret_cast<HWND>(win.hwnd_val);
    if (auto resp = ensureWindowResponsive(top); !resp) return resp.error();
    POINT screen{sx, sy};
    auto rec_r = resolveClientMouseRecipient(top, screen);
    if (!rec_r) return rec_r.error();
    HWND recipient = *rec_r;

    auto& wst = impl_->windows[win.hwnd_val];
    for (uint16_t vk : mod_vks) {
      if (wst.hasKey(vk)) {
        return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key is currently held on this window");
      }
    }
    for (uint16_t vk : mod_vks) wst.addKey(vk);
    struct ModRelease {
      BgWindowState* wst;
      const std::vector<uint16_t>* mods;
      ~ModRelease() {
        for (uint16_t vk : *mods) wst->removeKey(vk);
      }
    } mr{&wst, &mod_vks};

    const bool support_dbl = (GetClassLongPtrW(recipient, GCL_STYLE) & CS_DBLCLKS) != 0;
    auto mv = impl_->postBgMouseOnThread(top, recipient, wst, WM_MOUSEMOVE, 0, screen, 0, stop);
    if (!mv) return mv.error();
    wst.has_mouse_pos = true;
    wst.rel_mouse_x = sx - win.left;
    wst.rel_mouse_y = sy - win.top;

    for (int c = 0; c < eff_clicks; ++c) {
      if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Background click cancelled");
      const UINT dn_msg = (support_dbl && (c % 2 == 1)) ? spec.dbl_msg : spec.down_msg;
      auto dn = impl_->postBgMouseOnThread(top, recipient, wst, dn_msg, spec.mask, screen, hold_ms, stop);
      if (!dn) return dn.error();
      const int inter_delay = (c + 1 < eff_clicks) ? kWindowMessageHoldMs : 0;
      auto up = impl_->postBgMouseOnThread(top, recipient, wst, spec.up_msg, 0, screen, inter_delay, {});
      if (!up) return up.error();
      // 补发抬起消息防卡键后，若按住期间已收到取消/急停信号则如实回报 CANCELLED 而非误报成功
      if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Background click cancelled");
    }
    return nlohmann::json{{"dispatched", true},
                          {"button", spec.norm},
                          {"clicks", eff_clicks},
                          {"x", sx},
                          {"y", sy},
                          {"route", "window-message"}};
  });
}

Result<BgHeldMouseResult> CuaBgInputEngine::bgToggleMouseDown(const CuaWindowInfo& win, std::string_view button) {
  BgMouseMsgSpec spec{};
  if (!resolveBgMouseSpec(button, spec)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button");
  }
  return impl_->runOnQueueThread([&]() -> Result<BgHeldMouseResult> {
    HWND top = reinterpret_cast<HWND>(win.hwnd_val);
    if (auto resp = ensureWindowResponsive(top); !resp) return resp.error();
    auto& wst = impl_->windows[win.hwnd_val];

    POINT screen{};
    if (wst.has_mouse_pos) {
      screen.x = win.left + wst.rel_mouse_x;
      screen.y = win.top + wst.rel_mouse_y;
    } else if (GetCursorPos(&screen)) {
      wst.has_mouse_pos = true;
      wst.rel_mouse_x = screen.x - win.left;
      wst.rel_mouse_y = screen.y - win.top;
    } else {
      return Error::make(ErrorDomain::Tool, "INPUT_UNAVAILABLE", "Pointer position unavailable");
    }

    HWND recipient = wst.capture_recipient;
    if (!recipient || !IsWindow(recipient) || (recipient != top && !IsChild(top, recipient))) {
      auto rec_r = resolveClientMouseRecipient(top, screen);
      if (!rec_r) return rec_r.error();
      recipient = *rec_r;
    }

    const uint64_t now_tick = GetTickCount64();
    const bool dbl = ((wst.capture_buttons & spec.mask) == 0) &&
                     wst.last_down_recipient == recipient && wst.last_down_btn == spec.norm &&
                     (now_tick - wst.last_down_tick) <= GetDoubleClickTime() &&
                     std::abs(static_cast<long>(screen.x) - wst.last_down_screen.x) * 2 <= GetSystemMetrics(SM_CXDOUBLECLK) &&
                     std::abs(static_cast<long>(screen.y) - wst.last_down_screen.y) * 2 <= GetSystemMetrics(SM_CYDOUBLECLK) &&
                     (GetClassLongPtrW(recipient, GCL_STYLE) & CS_DBLCLKS) != 0;
    const WPARAM next_buttons = wst.capture_buttons | spec.mask;
    auto posted = impl_->postBgMouseOnThread(top, recipient, wst, dbl ? spec.dbl_msg : spec.down_msg,
                                             next_buttons, screen, 0, {});
    if (!posted) return posted.error();
    wst.capture_recipient = recipient;
    wst.capture_buttons = next_buttons;
    if (dbl) {
      wst.last_down_recipient = nullptr;
    } else {
      wst.last_down_recipient = recipient;
      wst.last_down_btn = spec.norm;
      wst.last_down_screen = screen;
      wst.last_down_tick = now_tick;
    }
    return BgHeldMouseResult{win.hwnd_val, reinterpret_cast<uintptr_t>(recipient), spec.norm};
  });
}

Result<void> CuaBgInputEngine::bgToggleMouseUp(uintptr_t target_hwnd,
                                               uintptr_t recipient_hwnd,
                                               std::string_view button) {
  BgMouseMsgSpec spec{};
  if (!resolveBgMouseSpec(button, spec)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button");
  }
  return impl_->runOnQueueThread([&]() -> Result<void> {
    HWND top = reinterpret_cast<HWND>(target_hwnd);
    HWND recipient = reinterpret_cast<HWND>(recipient_hwnd);
    auto it = impl_->windows.find(target_hwnd);
    if (it == impl_->windows.end()) {
      return Result<void>::success();
    }
    auto& wst = it->second;
    const WPARAM remaining = wst.capture_buttons & ~spec.mask;
    wst.capture_buttons = remaining;
    if (remaining == 0) wst.capture_recipient = nullptr;

    if (!top || !IsWindow(top) || !recipient || !IsWindow(recipient)) {
      if (!top || !IsWindow(top)) impl_->windows.erase(it);
      return Result<void>::success();
    }
    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(top, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
      GetWindowRect(top, &rc);
    }
    POINT screen{};
    if (wst.has_mouse_pos) {
      screen.x = rc.left + wst.rel_mouse_x;
      screen.y = rc.top + wst.rel_mouse_y;
    } else {
      screen.x = rc.left + std::max<int>(0, (rc.right - rc.left) / 2);
      screen.y = rc.top + std::max<int>(0, (rc.bottom - rc.top) / 2);
    }
    (void)impl_->postBgMouseOnThread(top, recipient, wst, spec.up_msg, remaining, screen, 0, {});
    return Result<void>::success();
  });
}

Result<nlohmann::json> CuaBgInputEngine::bgDrag(const CuaWindowInfo& win,
                                                int from_x,
                                                int from_y,
                                                int to_x,
                                                int to_y,
                                                std::string_view button,
                                                const std::vector<uint16_t>& mod_vks,
                                                int duration_ms,
                                                int steps,
                                                std::stop_token stop,
                                                std::function<void(int, int)> on_step) {
  BgMouseMsgSpec spec{};
  if (!resolveBgMouseSpec(button, spec)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button");
  }
  const int eff_steps = std::clamp(steps, 4, 60);
  const int step_ms = std::clamp(duration_ms / eff_steps, 5, 100);

  return impl_->runOnQueueThread([&]() -> Result<nlohmann::json> {
    HWND top = reinterpret_cast<HWND>(win.hwnd_val);
    if (auto resp = ensureWindowResponsive(top); !resp) return resp.error();
    POINT from_pt{from_x, from_y};
    POINT to_pt{to_x, to_y};
    auto rec_r = resolveClientMouseRecipient(top, from_pt);
    if (!rec_r) return rec_r.error();
    HWND recipient = *rec_r;
    if (auto chk_to = toCheckedClientPoint(top, recipient, to_pt); !chk_to) return chk_to.error();

    auto& wst = impl_->windows[win.hwnd_val];
    for (uint16_t vk : mod_vks) {
      if (wst.hasKey(vk)) {
        return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key is currently held on this window");
      }
    }
    for (uint16_t vk : mod_vks) wst.addKey(vk);
    struct ModRelease {
      BgWindowState* wst;
      const std::vector<uint16_t>* mods;
      ~ModRelease() {
        for (uint16_t vk : *mods) wst->removeKey(vk);
      }
    } mr{&wst, &mod_vks};

    if (auto r = impl_->postBgMouseOnThread(top, recipient, wst, WM_MOUSEMOVE, 0, from_pt, 0, stop); !r) return r.error();
    wst.has_mouse_pos = true;
    wst.rel_mouse_x = from_x - win.left;
    wst.rel_mouse_y = from_y - win.top;

    if (auto r = impl_->postBgMouseOnThread(top, recipient, wst, spec.down_msg, spec.mask, from_pt, 0, stop); !r) return r.error();

    POINT last_pt = from_pt;
    struct UpGuard {
      Impl* impl;
      HWND top;
      HWND rec;
      BgWindowState* wst;
      UINT up_msg;
      POINT* last_pt;
      bool armed = true;
      ~UpGuard() {
        if (armed) {
          (void)impl->postBgMouseOnThread(top, rec, *wst, up_msg, 0, *last_pt, 0, {});
        }
      }
    } up_guard{impl_.get(), top, recipient, &wst, spec.up_msg, &last_pt, true};

    for (int i = 1; i <= eff_steps; ++i) {
      if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Background drag cancelled");
      const double t = static_cast<double>(i) / static_cast<double>(eff_steps);
      POINT cur{static_cast<LONG>(std::lround(from_x + (to_x - from_x) * t)),
                static_cast<LONG>(std::lround(from_y + (to_y - from_y) * t))};
      if (auto r = impl_->postBgMouseOnThread(top, recipient, wst, WM_MOUSEMOVE, spec.mask, cur, step_ms, stop); !r) {
        return r.error();
      }
      last_pt = cur;
      wst.rel_mouse_x = cur.x - win.left;
      wst.rel_mouse_y = cur.y - win.top;
      if (on_step) on_step(cur.x, cur.y);
    }

    up_guard.armed = false;
    if (auto r = impl_->postBgMouseOnThread(top, recipient, wst, spec.up_msg, 0, last_pt, 0, {}); !r) return r.error();
    return nlohmann::json{{"dispatched", true},
                          {"from", {from_x, from_y}},
                          {"to", {to_x, to_y}},
                          {"route", "window-message"}};
  });
}

Result<nlohmann::json> CuaBgInputEngine::bgTypeText(const CuaWindowInfo& win,
                                                    std::string_view text,
                                                    std::stop_token stop) {
  if (text.find('\0') != std::string_view::npos) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "NUL character is not allowed in type_text");
  }
  const std::wstring wt = utf::utf8ToWide(text);
  return impl_->runOnQueueThread([&]() -> Result<nlohmann::json> {
    HWND top = reinterpret_cast<HWND>(win.hwnd_val);
    auto rec_r = impl_->resolveFocusRecipientOnThread(top);
    if (!rec_r) return rec_r.error();
    HWND recipient = *rec_r;
    for (size_t i = 0; i < wt.size(); ++i) {
      if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "type_text cancelled");
      const wchar_t ch = wt[i];
      if (ch == L'\r' && i + 1 < wt.size() && wt[i + 1] == L'\n') ++i;
      BOOL posted = TRUE;
      if (ch == L'\r' || ch == L'\n') {
        // 仅投递 WM_KEYDOWN/WM_KEYUP，避免目标窗口 TranslateMessage 二次翻译产出双回车
        posted = PostMessageW(recipient, WM_KEYDOWN, VK_RETURN, 1) &&
                 PostMessageW(recipient, WM_KEYUP, VK_RETURN, static_cast<LPARAM>(0xC0000001u));
      } else if (ch == L'\t') {
        posted = PostMessageW(recipient, WM_KEYDOWN, VK_TAB, 1) &&
                 PostMessageW(recipient, WM_KEYUP, VK_TAB, static_cast<LPARAM>(0xC0000001u));
      } else {
        posted = PostMessageW(recipient, WM_CHAR, static_cast<WPARAM>(static_cast<uint16_t>(ch)), 1);
      }
      if (!posted) {
        return Error::make(ErrorDomain::Tool, "INPUT_FAILED",
                           "PostMessageW failed during background type_text (err=" +
                               std::to_string(GetLastError()) + ")");
      }
      if ((i & 31u) == 31u) sleepCancellable(4, stop);
    }
    return nlohmann::json{{"dispatched", true}, {"bytes", text.size()}, {"route", "window-message"}};
  });
}

Result<nlohmann::json> CuaBgInputEngine::bgPressKey(const CuaWindowInfo& win,
                                                    std::string_view display_key,
                                                    const std::vector<BgKeyStep>& steps,
                                                    std::stop_token stop) {
  return impl_->runOnQueueThread([&]() -> Result<nlohmann::json> {
    HWND top = reinterpret_cast<HWND>(win.hwnd_val);
    auto& wst = impl_->windows[win.hwnd_val];
    for (const auto& st : steps) {
      if (st.down && wst.hasKey(st.vk)) {
        return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Key already held on target window");
      }
    }
    auto r = impl_->sendBgKeysOnThread(top, wst, steps, stop);
    if (!r) return r.error();
    return nlohmann::json{{"dispatched", true}, {"key", std::string(display_key)}, {"route", "window-message"}};
  });
}

Result<uintptr_t> CuaBgInputEngine::bgSendKeyDown(const CuaWindowInfo& win, uint16_t vk, bool extended) {
  return impl_->runOnQueueThread([&]() -> Result<uintptr_t> {
    HWND top = reinterpret_cast<HWND>(win.hwnd_val);
    auto& wst = impl_->windows[win.hwnd_val];
    if (wst.hasKey(vk)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Key already held on target window");
    }
    auto r = impl_->sendBgKeysOnThread(top, wst, {BgKeyStep{vk, extended, true}}, {});
    if (!r) return r.error();
    return reinterpret_cast<uintptr_t>(*r);
  });
}

Result<void> CuaBgInputEngine::bgSendKeyUp(uintptr_t target_hwnd,
                                           uintptr_t recipient_hwnd,
                                           uint16_t vk,
                                           bool extended) {
  return impl_->runOnQueueThread([&]() -> Result<void> {
    HWND top = reinterpret_cast<HWND>(target_hwnd);
    HWND rec = reinterpret_cast<HWND>(recipient_hwnd);
    auto it = impl_->windows.find(target_hwnd);
    if (it == impl_->windows.end()) {
      return Result<void>::success();
    }
    auto& wst = it->second;
    if (!top || !IsWindow(top) || !rec || !IsWindow(rec)) {
      wst.removeKey(vk);
      if (!top || !IsWindow(top)) impl_->windows.erase(it);
      return Result<void>::success();
    }
    auto r = impl_->sendBgKeysOnThread(top, wst, {BgKeyStep{vk, extended, false}}, {}, rec);
    wst.removeKey(vk);
    if (!r) return Result<void>::success();
    return Result<void>::success();
  });
}

Result<nlohmann::json> CuaBgInputEngine::bgPaste(const CuaWindowInfo& win,
                                                 std::string_view text,
                                                 std::string_view format,
                                                 std::stop_token stop,
                                                 bool preserve_clipboard,
                                                 size_t max_clipboard_bytes) {
  const std::string fmt = toLowerAscii(format.empty() ? "text" : format);
  if (fmt != "text" && fmt != "html") {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "format must be 'text' or 'html'");
  }
  // 进程级剪贴板互斥锁 + 250ms 可取消后台消化窗口 + GetClipboardSequenceNumber() 防覆盖用户新复制内容
  ScopedClipboardPreserver clip_guard(preserve_clipboard, /*settle_ms=*/250, stop, max_clipboard_bytes);
  if (auto cw = clip_guard.writePayload(text, fmt == "html"); !cw) return cw.error();

  const std::vector<BgKeyStep> ctrl_v = {
      {VK_CONTROL, false, true},
      {'V', false, true},
      {'V', false, false},
      {VK_CONTROL, false, false},
  };
  auto pr = bgPressKey(win, "Ctrl+V", ctrl_v, stop);
  if (!pr) return pr.error();
  clip_guard.markPasted();
  return nlohmann::json{{"dispatched", true}, {"format", fmt}, {"bytes", text.size()}, {"route", "window-message"}};
}

#else

struct CuaBgInputEngine::Impl {};
CuaBgInputEngine::CuaBgInputEngine() : impl_(std::make_unique<Impl>()) {}
CuaBgInputEngine::~CuaBgInputEngine() = default;
void CuaBgInputEngine::shutdown() {}
void CuaBgInputEngine::clearWindowState(uintptr_t) {}
Result<nlohmann::json> CuaBgInputEngine::bgMouseMove(const CuaWindowInfo&, int, int) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaBgInputEngine::bgClick(const CuaWindowInfo&, int, int, std::string_view, int, const std::vector<uint16_t>&, int, int, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<BgHeldMouseResult> CuaBgInputEngine::bgToggleMouseDown(const CuaWindowInfo&, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<void> CuaBgInputEngine::bgToggleMouseUp(uintptr_t, uintptr_t, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaBgInputEngine::bgDrag(const CuaWindowInfo&, int, int, int, int, std::string_view, const std::vector<uint16_t>&, int, int, std::stop_token, std::function<void(int, int)>) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaBgInputEngine::bgTypeText(const CuaWindowInfo&, std::string_view, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaBgInputEngine::bgPressKey(const CuaWindowInfo&, std::string_view, const std::vector<BgKeyStep>&, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<uintptr_t> CuaBgInputEngine::bgSendKeyDown(const CuaWindowInfo&, uint16_t, bool) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<void> CuaBgInputEngine::bgSendKeyUp(uintptr_t, uintptr_t, uint16_t, bool) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaBgInputEngine::bgPaste(const CuaWindowInfo&, std::string_view, std::string_view, std::stop_token, bool, size_t) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }

#endif

}  // namespace dsh::plugin::cua
