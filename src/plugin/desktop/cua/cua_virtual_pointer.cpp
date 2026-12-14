#include "plugin/desktop/cua/cua_virtual_pointer.h"

#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_border_overlay.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr UINT kMsgDrainCmds = WM_APP + 121;
constexpr UINT_PTR kPtrScheduleTimer = 1;
constexpr int64_t kPtrHoldMs = 30'000;
constexpr int64_t kPtrFadeMs = 1'000;
constexpr int64_t kRippleAnimMs = 360;
constexpr int64_t kStillClickMs = 200;
constexpr int kCanvasSize = 64;
constexpr int kTipOffset = 18;  // 指针尖端在 64x64 贴图内的像素锚点

inline float clip01(float v) noexcept { return std::clamp(v, 0.f, 1.f); }

// 对齐原版 PointerMotion.cs Duration() 并封顶 <= 2.0s
double pointerDurationSec(double distance, int drag_ms) noexcept {
  if (distance < 0.5) return 0.0;
  if (drag_ms > 0) return std::clamp(static_cast<double>(drag_ms) / 1000.0, 0.06, 2.0);
  const double raw = 0.4 * std::clamp(0.45 + 0.55 * std::sqrt(distance / 320.0), 0.4, 1.65);
  return std::min(2.0, raw);
}

// 对齐原版 PointerMotion.cs cubic-bezier(0.2, 0, 0.2, 1)
double pointerEasePosition(double u) noexcept {
  u = std::clamp(u, 0.0, 1.0);
  double s = u;
  for (int i = 0; i < 8; ++i) {
    const double dx = std::max(0.08, 0.6 - 1.2 * s + 3.0 * s * s);
    s = std::clamp(s - (s * (0.6 + s * (s - 0.6)) - u) / dx, 0.0, 1.0);
  }
  return s * s * (3.0 - 2.0 * s);
}

bool querySystemReducedMotion() noexcept {
  BOOL anim = TRUE;
  if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0)) {
    return anim == FALSE;
  }
  return false;
}

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

float distPointSegment(float px, float py, float ax, float ay, float bx, float by) noexcept {
  const float abx = bx - ax, aby = by - ay;
  const float len2 = abx * abx + aby * aby;
  const float t = (len2 > 1e-6f) ? std::clamp(((px - ax) * abx + (py - ay) * aby) / len2, 0.f, 1.f) : 0.f;
  const float dx = px - (ax + t * abx);
  const float dy = py - (ay + t * aby);
  return std::sqrt(dx * dx + dy * dy);
}

float sdPolygon(float px, float py, const float* vx, const float* vy, int n) noexcept {
  bool inside = false;
  float min_d = 1e9f;
  for (int i = 0, j = n - 1; i < n; j = i++) {
    min_d = std::min(min_d, distPointSegment(px, py, vx[j], vy[j], vx[i], vy[i]));
    const bool cond = ((vy[i] > py) != (vy[j] > py)) &&
                      (px < (vx[j] - vx[i]) * (py - vy[i]) / ((vy[j] - vy[i]) + 1e-9f) + vx[i]);
    if (cond) inside = !inside;
  }
  return inside ? -min_d : min_d;
}

bool targetStillForeground(uintptr_t target_hwnd) noexcept {
  if (target_hwnd == 0) return true;
  HWND target = reinterpret_cast<HWND>(target_hwnd);
  if (!IsWindow(target) || IsIconic(target)) return false;
  HWND fg = GetForegroundWindow();
  return fg == target || (fg && GetAncestor(fg, GA_ROOT) == target);
}

std::string normalizeOwner(std::string_view sid) {
  return sid.empty() ? std::string("__default__") : std::string(sid);
}

}  // namespace

struct CuaVirtualPointer::Impl {
  enum class CmdKind : uint8_t { Pose, Ripple, HoldOwner, ClearSession, FadeAll, HideAll, ReducedChanged };
  struct Cmd {
    CmdKind kind = CmdKind::HideAll;
    std::string owner;
    int x = 0;
    int y = 0;
    float angle = 0.f;
    int64_t deadline = 0;
  };

  std::mutex mu;
  std::condition_variable cv;
  std::thread ui_thread;
  DWORD tid = 0;
  HWND hwnd = nullptr;
  bool running = false;
  bool ready = false;

  std::atomic<bool> config_reduced{false};
  std::atomic<bool> sys_reduced{false};

  // 共享当前位置（供 flyTo 计算起点）
  std::mutex pose_mu;
  bool has_pos = false;
  double cur_x = 0.0;
  double cur_y = 0.0;

  std::mutex cmd_mu;
  std::vector<Cmd> pending_cmds;

  // 以下状态仅在覆层窗口线程内访问
  std::unordered_map<std::string, int64_t> owners;
  bool visible = false;
  bool shown_flag = false;
  std::optional<int64_t> fade_end;
  int64_t ripple_start_ms = 0;
  bool ripple_static = false;
  int64_t scheduled_deadline = std::numeric_limits<int64_t>::max();
  int last_x = 0;
  int last_y = 0;
  float last_angle = 0.f;

  // 持久复用的 64×64 虚拟指针 GDI 位图缓冲（淡出与等角平移阶段零像素光栅化）
  HDC cached_dc = nullptr;
  HBITMAP cached_dib = nullptr;
  HGDIOBJ cached_old = nullptr;
  uint8_t* cached_bits = nullptr;
  bool has_baked = false;
  float baked_angle = 0.f;
  float baked_ripple = -1.f;
  bool baked_static_ring = false;

  bool isReducedMotion() const noexcept {
    return config_reduced.load(std::memory_order_acquire) || sys_reduced.load(std::memory_order_acquire);
  }

  void enqueue(Cmd cmd, bool only_if_running = false) {
    HWND target_w = nullptr;
    {
      std::scoped_lock lk(mu);
      target_w = hwnd;
    }
    if (only_if_running && !target_w) return;
    {
      std::scoped_lock lk(cmd_mu);
      pending_cmds.push_back(std::move(cmd));
    }
    if (target_w) PostMessageW(target_w, kMsgDrainCmds, 0, 0);
  }

  void releaseSurface() noexcept {
    if (cached_dc && cached_old) {
      SelectObject(cached_dc, cached_old);
      cached_old = nullptr;
    }
    if (cached_dib) {
      DeleteObject(cached_dib);
      cached_dib = nullptr;
    }
    if (cached_dc) {
      DeleteDC(cached_dc);
      cached_dc = nullptr;
    }
    cached_bits = nullptr;
    has_baked = false;
  }

  bool ensureSurface(HDC screen_dc) noexcept {
    if (cached_dc && cached_dib && cached_bits) return true;
    HDC dc = CreateCompatibleDC(screen_dc);
    if (!dc) return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kCanvasSize;
    bi.bmiHeader.biHeight = -kCanvasSize;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
      if (dib) DeleteObject(dib);
      DeleteDC(dc);
      return false;
    }
    cached_dc = dc;
    cached_dib = dib;
    cached_old = SelectObject(dc, dib);
    cached_bits = static_cast<uint8_t*>(bits);
    has_baked = false;
    return true;
  }

  void paintPointer(int screen_x, int screen_y, float angle_rad, float ripple_t, bool static_ring, float master_alpha) {
    if (!hwnd) return;
    HDC screen_dc = GetDC(nullptr);
    if (!ensureSurface(screen_dc)) {
      if (screen_dc) ReleaseDC(nullptr, screen_dc);
      return;
    }

    const bool need_bake = !has_baked || ripple_t >= 0.f || baked_ripple >= 0.f ||
                           static_ring != baked_static_ring || std::abs(angle_rad - baked_angle) > 1e-3f;
    if (need_bake) {
      static constexpr float kVx[6] = {0.f, 0.f, 6.f, 11.5f, 14.5f, 15.f};
      static constexpr float kVy[6] = {0.f, 20.5f, 15.5f, 24.f, 22.f, 13.5f};
      const float cs = std::cos(-angle_rad);
      const float sn = std::sin(-angle_rad);
      auto* px = cached_bits;

      for (int iy = 0; iy < kCanvasSize; ++iy) {
        for (int ix = 0; ix < kCanvasSize; ++ix) {
          const float lx = static_cast<float>(ix - kTipOffset);
          const float ly = static_cast<float>(iy - kTipOffset);
          const float rx = lx * cs - ly * sn;
          const float ry = lx * sn + ly * cs;

          float out_r = 0.f, out_g = 0.f, out_b = 0.f, out_a = 0.f;
          auto blendOver = [&](float sr, float sg, float sb, float sa) {
            if (sa <= 0.f) return;
            const float inv = 1.f - sa;
            out_r = sr * sa + inv * out_r;
            out_g = sg * sa + inv * out_g;
            out_b = sb * sa + inv * out_b;
            out_a = sa + inv * out_a;
          };

          if (static_ring) {
            // 减动模式静态点击圈（固定半径 12px，持续 200ms 后直接撤除）
            const float dist = std::sqrt(lx * lx + ly * ly);
            if (dist < 12.f) blendOver(106.f / 255.f, 163.f / 255.f, 233.f / 255.f, 0.08f);
            const float ring = clip01(1.f - std::abs(dist - 12.f) / 1.8f);
            blendOver(78.f / 255.f, 133.f / 255.f, 211.f / 255.f, ring * 0.62f);
          } else if (ripple_t >= 0.f && ripple_t < 1.f) {
            const float dist = std::sqrt(lx * lx + ly * ly);
            const float rad = 3.f + ripple_t * 15.f;
            const float ring = clip01(1.f - std::abs(dist - rad) / 2.2f);
            const float ra = ring * (1.f - ripple_t) * 0.78f;
            blendOver(107.f / 255.f, 169.f / 255.f, 250.f / 255.f, ra);
          }

          if (rx >= -6.f && rx <= 22.f && ry >= -6.f && ry <= 30.f) {
            const float sd = sdPolygon(rx, ry, kVx, kVy, 6);
            const float sd_sh = sdPolygon(rx - 1.f, ry - 1.5f, kVx, kVy, 6);
            if (sd_sh < 3.5f) {
              const float sh_a = clip01((3.5f - sd_sh) / 4.5f) * 0.28f;
              blendOver(0.f, 0.f, 0.f, sh_a);
            }
            if (sd < 1.8f) {
              const float border_cov = clip01(1.8f - sd);
              blendOver(1.f, 1.f, 1.f, border_cov * 0.96f);
            }
            if (sd < 0.3f) {
              const float fill_cov = clip01(0.3f - sd);
              const float grad_t = clip01((ry + rx * 0.5f) / 24.f);
              const float r = (107.f + (42.f - 107.f) * grad_t) / 255.f;
              const float g = (169.f + (102.f - 169.f) * grad_t) / 255.f;
              const float b = (250.f + (217.f - 250.f) * grad_t) / 255.f;
              blendOver(r, g, b, fill_cov);
            }
          }

          const size_t off = (static_cast<size_t>(iy) * kCanvasSize + static_cast<size_t>(ix)) * 4u;
          px[off + 0] = static_cast<uint8_t>(std::lround(clip01(out_b) * 255.f));
          px[off + 1] = static_cast<uint8_t>(std::lround(clip01(out_g) * 255.f));
          px[off + 2] = static_cast<uint8_t>(std::lround(clip01(out_r) * 255.f));
          px[off + 3] = static_cast<uint8_t>(std::lround(clip01(out_a) * 255.f));
        }
      }
      has_baked = true;
      baked_angle = angle_rad;
      baked_ripple = ripple_t;
      baked_static_ring = static_ring;
    }

    POINT dst_pt{screen_x - kTipOffset, screen_y - kTipOffset};
    SIZE dst_sz{kCanvasSize, kCanvasSize};
    POINT src_pt{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = static_cast<BYTE>(std::lround(clip01(master_alpha) * 255.f));
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(hwnd, screen_dc, &dst_pt, &dst_sz, cached_dc, &src_pt, 0, &bf, ULW_ALPHA);
    if (screen_dc) ReleaseDC(nullptr, screen_dc);
  }

  void hideNow() {
    if (!hwnd) return;
    KillTimer(hwnd, kPtrScheduleTimer);
    scheduled_deadline = std::numeric_limits<int64_t>::max();
    ShowWindow(hwnd, SW_HIDE);
    visible = false;
    shown_flag = false;
    fade_end.reset();
    ripple_start_ms = 0;
    ripple_static = false;
  }

  void refreshState() {
    if (!hwnd) return;
    const int64_t now = steadyNowMs();
    const bool animated = !isReducedMotion();

    for (auto it = owners.begin(); it != owners.end();) {
      if (it->second <= now) it = owners.erase(it);
      else ++it;
    }

    float alpha = 1.f;
    if (!owners.empty()) {
      shown_flag = true;
      fade_end.reset();
    } else {
      if (shown_flag && animated) {
        fade_end = now + kPtrFadeMs;
      }
      shown_flag = false;
      if (!animated || !fade_end.has_value() || now >= *fade_end) {
        hideNow();
        return;
      }
      alpha = clip01(static_cast<float>(*fade_end - now) / static_cast<float>(kPtrFadeMs));
    }

    float rt = -1.f;
    bool static_ring = false;
    int64_t next_ripple_ms = std::numeric_limits<int64_t>::max();
    if (ripple_start_ms > 0) {
      const int64_t elapsed = now - ripple_start_ms;
      if (ripple_static || !animated) {
        if (elapsed >= kStillClickMs) {
          ripple_start_ms = 0;
          ripple_static = false;
        } else {
          static_ring = true;
          next_ripple_ms = ripple_start_ms + kStillClickMs;
        }
      } else {
        if (elapsed >= kRippleAnimMs) {
          ripple_start_ms = 0;
        } else {
          rt = static_cast<float>(elapsed) / static_cast<float>(kRippleAnimMs);
          next_ripple_ms = std::min(now + 16, ripple_start_ms + kRippleAnimMs);
        }
      }
    }

    paintPointer(last_x, last_y, animated ? last_angle : 0.f, rt, static_ring, alpha);
    if (!visible) {
      ShowWindow(hwnd, SW_SHOWNOACTIVATE);
      visible = true;
    }
    SetWindowPos(hwnd, HWND_TOPMOST, last_x - kTipOffset, last_y - kTipOffset, kCanvasSize, kCanvasSize,
                 SWP_NOACTIVATE | SWP_NOSIZE);

    int64_t next = next_ripple_ms;
    if (!owners.empty()) {
      int64_t latest = std::numeric_limits<int64_t>::min();
      for (const auto& [_, dl] : owners) {
        if (dl > latest) latest = dl;
      }
      next = std::min(next, latest);
    } else if (fade_end.has_value()) {
      next = std::min(next, std::min(now + 16, *fade_end));
    }

    KillTimer(hwnd, kPtrScheduleTimer);
    scheduled_deadline = next;
    if (next != std::numeric_limits<int64_t>::max()) {
      const UINT delay_ms = static_cast<UINT>(std::clamp<int64_t>(next - now, 1, 30'000));
      SetTimer(hwnd, kPtrScheduleTimer, delay_ms, nullptr);
    }
  }

  void drainCommands() {
    std::vector<Cmd> cmds;
    {
      std::scoped_lock lk(cmd_mu);
      cmds.swap(pending_cmds);
    }
    if (cmds.empty()) return;
    const int64_t now = steadyNowMs();
    for (const auto& c : cmds) {
      switch (c.kind) {
        case CmdKind::Pose:
          last_x = c.x;
          last_y = c.y;
          last_angle = c.angle;
          owners[c.owner] = c.deadline;
          break;
        case CmdKind::Ripple:
          last_x = c.x;
          last_y = c.y;
          last_angle = 0.f;
          ripple_start_ms = now;
          ripple_static = isReducedMotion();
          owners[c.owner] = now + kPtrHoldMs;
          break;
        case CmdKind::HoldOwner:
          if (c.deadline == 0) {
            owners.erase(c.owner);
          } else {
            owners[c.owner] = c.deadline;
          }
          break;
        case CmdKind::ClearSession:
          owners.erase(c.owner);
          break;
        case CmdKind::FadeAll:
          owners.clear();
          break;
        case CmdKind::HideAll:
          owners.clear();
          hideNow();
          break;
        case CmdKind::ReducedChanged:
          break;
      }
    }
    refreshState();
  }

  static LRESULT CALLBACK wndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(w, GWLP_USERDATA));
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (!self) return DefWindowProcW(w, msg, wp, lp);

    switch (msg) {
      case kMsgDrainCmds:
        self->drainCommands();
        return 0;
      case WM_TIMER:
        if (wp == kPtrScheduleTimer) {
          KillTimer(w, kPtrScheduleTimer);
          self->scheduled_deadline = std::numeric_limits<int64_t>::max();
          self->refreshState();
        }
        return 0;
      case WM_SETTINGCHANGE: {
        const bool next_sys = querySystemReducedMotion();
        if (next_sys != self->sys_reduced.exchange(next_sys, std::memory_order_acq_rel)) {
          if (self->visible) self->refreshState();
        }
        return 0;
      }
      default:
        return DefWindowProcW(w, msg, wp, lp);
    }
  }

  void ensureStarted() {
    std::unique_lock lk(mu);
    if (running) {
      cv.wait(lk, [&]() { return ready; });
      return;
    }
    running = true;
    ready = false;
    ui_thread = std::thread([this]() {
      SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
      sys_reduced.store(querySystemReducedMotion(), std::memory_order_release);

      const wchar_t* const kCls = L"DshCuaVirtualPointerClass";
      WNDCLASSEXW wc{};
      wc.cbSize = sizeof(wc);
      wc.lpfnWndProc = &Impl::wndProc;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = kCls;
      RegisterClassExW(&wc);

      HWND w = CreateWindowExW(
          WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
          kCls, L"DSH CUA Pointer", WS_POPUP, 0, 0, kCanvasSize, kCanvasSize,
          nullptr, nullptr, wc.hInstance, nullptr);
      if (w) {
        SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        SetWindowDisplayAffinity(w, WDA_EXCLUDEFROMCAPTURE);
      }
      {
        std::scoped_lock slk(mu);
        tid = GetCurrentThreadId();
        hwnd = w;
        ready = true;
      }
      cv.notify_all();
      if (w) PostMessageW(w, kMsgDrainCmds, 0, 0);

      MSG msg{};
      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      if (w) KillTimer(w, kPtrScheduleTimer);
      releaseSurface();
      if (w) DestroyWindow(w);
      {
        std::scoped_lock slk(mu);
        hwnd = nullptr;
      }
    });
    cv.wait(lk, [&]() { return ready; });
  }

  void stop() {
    std::unique_lock lk(mu);
    if (!running) return;
    cv.wait(lk, [&]() { return ready; });
    const DWORD target_tid = tid;
    running = false;
    std::thread joining = std::move(ui_thread);
    lk.unlock();
    if (target_tid != 0) PostThreadMessageW(target_tid, WM_QUIT, 0, 0);
    if (joining.joinable()) joining.join();
    {
      std::scoped_lock clk(cmd_mu);
      pending_cmds.clear();
    }
  }
};

CuaVirtualPointer::CuaVirtualPointer() : impl_(std::make_unique<Impl>()) {}
CuaVirtualPointer::~CuaVirtualPointer() { shutdown(); }

void CuaVirtualPointer::setReducedMotion(bool reduced) {
  impl_->config_reduced.store(reduced, std::memory_order_release);
  impl_->enqueue({Impl::CmdKind::ReducedChanged, {}, 0, 0, 0.f, 0}, /*only_if_running=*/true);
}

CuaPointerFlightOutcome CuaVirtualPointer::flyTo(std::string_view session_id,
                                                 uintptr_t target_hwnd,
                                                 bool require_foreground,
                                                 int to_x,
                                                 int to_y,
                                                 int drag_ms,
                                                 const CuaUserYieldGuard* yield_guard,
                                                 std::stop_token stop) {
  if (stop.stop_requested()) return CuaPointerFlightOutcome::Cancelled;
  if (yield_guard && (yield_guard->isPaused() || yield_guard->isEmergencyStopped())) {
    return CuaPointerFlightOutcome::UserActive;
  }
  if (require_foreground && target_hwnd != 0 && !targetStillForeground(target_hwnd)) {
    return CuaPointerFlightOutcome::WindowChanged;
  }
  // 小于 80*scale 或被遮蔽的窗口跳过视觉指针动画，绝不阻断真实输入执行
  if (target_hwnd != 0 && !canShowCuaFeedback(target_hwnd)) {
    return CuaPointerFlightOutcome::Arrived;
  }

  impl_->ensureStarted();
  const std::string owner = normalizeOwner(session_id);

  double from_x = static_cast<double>(to_x);
  double from_y = static_cast<double>(to_y);
  {
    std::scoped_lock lk(impl_->pose_mu);
    if (impl_->has_pos) {
      from_x = impl_->cur_x;
      from_y = impl_->cur_y;
    } else {
      POINT cp{};
      if (GetCursorPos(&cp)) {
        from_x = static_cast<double>(cp.x);
        from_y = static_cast<double>(cp.y);
      }
      impl_->has_pos = true;
    }
  }

  const double dist = std::hypot(static_cast<double>(to_x) - from_x, static_cast<double>(to_y) - from_y);
  const double dur_sec = impl_->isReducedMotion() ? 0.0 : pointerDurationSec(dist, drag_ms);

  auto postPose = [&](double x, double y, double ang, int64_t deadline) {
    {
      std::scoped_lock lk(impl_->pose_mu);
      impl_->cur_x = x;
      impl_->cur_y = y;
    }
    impl_->enqueue({Impl::CmdKind::Pose, owner, static_cast<int>(std::lround(x)),
                    static_cast<int>(std::lround(y)), static_cast<float>(ang), deadline});
  };

  if (dur_sec <= 0.01) {
    postPose(static_cast<double>(to_x), static_cast<double>(to_y), 0.0, steadyNowMs() + kPtrHoldMs);
    return CuaPointerFlightOutcome::Arrived;
  }

  // 飞行期间置为无限期持有；异常中断时释放归属触发淡出，正常抵达由后续 postPose 收口至 now + 30s
  struct FlightFinishGuard {
    Impl* impl = nullptr;
    std::string owner;
    bool arrived = false;
    ~FlightFinishGuard() {
      if (!impl || arrived) return;
      impl->enqueue({Impl::CmdKind::HoldOwner, owner, 0, 0, 0.f, 0}, /*only_if_running=*/true);
    }
  } finish_guard{impl_.get(), owner, false};

  const int64_t t0 = steadyNowMs();
  const double dur_ms = dur_sec * 1000.0;
  const double dx = static_cast<double>(to_x) - from_x;
  const double dy = static_cast<double>(to_y) - from_y;

  while (true) {
    if (stop.stop_requested()) return CuaPointerFlightOutcome::Cancelled;
    if (yield_guard && (yield_guard->isPaused() || yield_guard->isEmergencyStopped())) {
      return CuaPointerFlightOutcome::UserActive;
    }
    if (require_foreground && target_hwnd != 0 && !targetStillForeground(target_hwnd)) {
      return CuaPointerFlightOutcome::WindowChanged;
    }
    if (impl_->isReducedMotion()) {
      break;
    }

    const double elapsed = static_cast<double>(steadyNowMs() - t0);
    const double u = std::clamp(elapsed / dur_ms, 0.0, 1.0);
    const double e = pointerEasePosition(u);
    const double sway = std::sin(u * 3.14159265) * std::clamp(dx / 900.0, -0.18, 0.18);
    postPose(from_x + dx * e, from_y + dy * e, sway, std::numeric_limits<int64_t>::max());

    if (u >= 1.0) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }

  finish_guard.arrived = true;
  postPose(static_cast<double>(to_x), static_cast<double>(to_y), 0.0, steadyNowMs() + kPtrHoldMs);
  return CuaPointerFlightOutcome::Arrived;
}

void CuaVirtualPointer::triggerClickRipple(std::string_view session_id, uintptr_t target_hwnd, int at_x, int at_y) {
  if (target_hwnd != 0 && !canShowCuaFeedback(target_hwnd)) return;
  impl_->ensureStarted();
  {
    std::scoped_lock lk(impl_->pose_mu);
    impl_->has_pos = true;
    impl_->cur_x = static_cast<double>(at_x);
    impl_->cur_y = static_cast<double>(at_y);
  }
  impl_->enqueue({Impl::CmdKind::Ripple, normalizeOwner(session_id), at_x, at_y, 0.f, 0});
}

void CuaVirtualPointer::snapPose(std::string_view session_id, uintptr_t target_hwnd, int at_x, int at_y) {
  if (target_hwnd != 0 && !canShowCuaFeedback(target_hwnd)) return;
  impl_->ensureStarted();
  {
    std::scoped_lock lk(impl_->pose_mu);
    impl_->has_pos = true;
    impl_->cur_x = static_cast<double>(at_x);
    impl_->cur_y = static_cast<double>(at_y);
  }
  impl_->enqueue({Impl::CmdKind::Pose, normalizeOwner(session_id), at_x, at_y, 0.f, steadyNowMs() + kPtrHoldMs});
}

void CuaVirtualPointer::clearSession(std::string_view session_id) {
  impl_->enqueue({Impl::CmdKind::ClearSession, normalizeOwner(session_id), 0, 0, 0.f, 0}, /*only_if_running=*/true);
}

void CuaVirtualPointer::fadeOut() {
  impl_->enqueue({Impl::CmdKind::FadeAll, {}, 0, 0, 0.f, 0}, /*only_if_running=*/true);
}

void CuaVirtualPointer::hideImmediate() {
  impl_->enqueue({Impl::CmdKind::HideAll, {}, 0, 0, 0.f, 0}, /*only_if_running=*/true);
}

void CuaVirtualPointer::shutdown() {
  impl_->stop();
}

#else

struct CuaVirtualPointer::Impl {};
CuaVirtualPointer::CuaVirtualPointer() : impl_(std::make_unique<Impl>()) {}
CuaVirtualPointer::~CuaVirtualPointer() = default;
void CuaVirtualPointer::setReducedMotion(bool) {}
CuaPointerFlightOutcome CuaVirtualPointer::flyTo(std::string_view, uintptr_t, bool, int, int, int,
                                                 const CuaUserYieldGuard*, std::stop_token) {
  return CuaPointerFlightOutcome::Arrived;
}
void CuaVirtualPointer::triggerClickRipple(std::string_view, uintptr_t, int, int) {}
void CuaVirtualPointer::snapPose(std::string_view, uintptr_t, int, int) {}
void CuaVirtualPointer::clearSession(std::string_view) {}
void CuaVirtualPointer::fadeOut() {}
void CuaVirtualPointer::hideImmediate() {}
void CuaVirtualPointer::shutdown() {}

#endif

}  // namespace dsh::plugin::cua
