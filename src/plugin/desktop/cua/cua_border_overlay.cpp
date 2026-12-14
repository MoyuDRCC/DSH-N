#include "plugin/desktop/cua/cua_border_overlay.h"

#include "base/log.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <dwmapi.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr UINT kMsgDrainCmds = WM_APP + 101;
constexpr UINT kMsgRefresh = WM_APP + 102;
constexpr UINT_PTR kScheduleTimerId = 1;
constexpr int64_t kGlowHoldMs = 60'000;
constexpr int64_t kFadeOutMs = 1'000;
constexpr double kEntranceSec = 2.0;
constexpr int64_t kResizeThrottleMs = 32;
constexpr DWORD kDwmWindowCornerPreference = 33;

struct RgbaF {
  float r = 0.f, g = 0.f, b = 0.f, a = 0.f;
};

inline RgbaF operator*(RgbaF c, float s) noexcept { return {c.r * s, c.g * s, c.b * s, c.a * s}; }
inline RgbaF borderOver(RgbaF f, RgbaF b) noexcept {
  const float inv = 1.f - f.a;
  return {f.r + inv * b.r, f.g + inv * b.g, f.b + inv * b.b, f.a + inv * b.a};
}
inline RgbaF borderMix(RgbaF a, RgbaF b, float u) noexcept {
  return {a.r + (b.r - a.r) * u, a.g + (b.g - a.g) * u, a.b + (b.b - a.b) * u, a.a + (b.a - a.a) * u};
}
inline float clip01(float v) noexcept { return std::clamp(v, 0.f, 1.f); }
inline float smoothStep(float e0, float e1, float x) noexcept {
  const float t = clip01((x - e0) / std::max(1e-5f, e1 - e0));
  return t * t * (3.f - 2.f * t);
}

// 严格对齐原版 BorderColor.h 钴蓝高亮光晕（仅在边缘带内求值，中心透明区零像素计算）
float borderShadow(float depth, float blur) noexcept {
  const float x = std::max(0.f, depth) * 1.41421356f / blur;
  const float t = 1.f / (1.f + 0.3275911f * x);
  const float poly = t * (0.254829592f +
                          t * (-0.284496736f +
                               t * (1.421413741f + t * (-1.453152027f + t * 1.061405429f))));
  return 0.5f * poly * std::exp(-x * x);
}

float borderProgress(float seconds) noexcept {
  if (seconds >= 1.3f) return 0.5f;
  float lo = 0.f, hi = 1.f;
  const float target = seconds / 1.3f;
  for (int i = 0; i < 16; ++i) {
    const float t = 0.5f * (lo + hi);
    if (t * (0.84f + t * (1.42f * t - 1.26f)) < target) lo = t;
    else hi = t;
  }
  const float eased = 0.5f * (lo + hi);
  return 0.5f * eased * eased * (3.f - 2.f * eased);
}

bool querySystemReducedMotion() noexcept {
  BOOL anim = TRUE;
  if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0)) {
    return anim == FALSE;
  }
  return false;
}

float queryMonitorScale(HWND target) noexcept {
  using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
  static GetDpiForMonitorFn s_fn = []() -> GetDpiForMonitorFn {
    HMODULE mod = LoadLibraryW(L"shcore.dll");
    return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
  }();
  if (s_fn) {
    HMONITOR mon = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
    UINT dx = 0, dy = 0;
    if (mon && SUCCEEDED(s_fn(mon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx > 0) {
      return static_cast<float>(dx) / 96.f;
    }
  }
  const UINT dpi = GetDpiForWindow(target);
  return dpi > 0 ? static_cast<float>(dpi) / 96.f : 1.f;
}

bool queryFeedbackBounds(HWND target, RECT& out_rc, float& out_scale) noexcept {
  if (!target || !IsWindow(target) || !IsWindowVisible(target) || IsIconic(target)) return false;
  int cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(target, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
    return false;
  }
  if (FAILED(DwmGetWindowAttribute(target, DWMWA_EXTENDED_FRAME_BOUNDS, &out_rc, sizeof(out_rc)))) {
    if (!GetWindowRect(target, &out_rc)) return false;
  }
  out_scale = queryMonitorScale(target);
  const double w = static_cast<double>(out_rc.right - out_rc.left);
  const double h = static_cast<double>(out_rc.bottom - out_rc.top);
  return out_scale > 0.f && w >= 80.0 * out_scale && h >= 80.0 * out_scale && w <= 8192.0 && h <= 8192.0;
}

float resolveCornerRadius(HWND target, const RECT& r, float logical_w, float logical_h) noexcept {
  if (IsZoomed(target)) return 0.f;
  HMONITOR mon = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon && GetMonitorInfoW(mon, &mi) && EqualRect(&mi.rcMonitor, &r)) {
    return 0.f;
  }
  int pref = 0;
  float radius = 0.f;
  if (SUCCEEDED(DwmGetWindowAttribute(target, kDwmWindowCornerPreference, &pref, sizeof(pref)))) {
    if (pref == 1 /*DWMWCP_DONOTROUND*/) radius = 0.f;
    else if (pref == 3 /*DWMWCP_ROUNDSMALL*/) radius = 4.f;
    else radius = 8.f;
  }
  return std::min(radius, std::min(logical_w, logical_h) * 0.5f);
}

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 对齐原版 WindowFeedback.cs PlaceAbove：将覆层精确紧贴锚点窗口正上方，避免盲目 TOPMOST 压盖其他前景窗
void placeAbove(HWND overlay, HWND anchor, bool top, const RECT& r, std::optional<RECT>& prev_rect) noexcept {
  if (!overlay) return;
  const bool overlay_top = (GetWindowLongPtrW(overlay, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
  if (overlay_top != top) {
    SetWindowPos(overlay, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  }
  HWND above = GetWindow(anchor, GW_HWNDPREV);
  const bool same_rect = prev_rect.has_value() && EqualRect(&(*prev_rect), &r);
  if (above != overlay || !same_rect || !IsWindowVisible(overlay)) {
    HWND after = above;
    if (!top && above != nullptr && (GetWindowLongPtrW(above, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
      after = HWND_TOP;
    }
    if (top && above == nullptr) {
      after = HWND_TOPMOST;
    }
    UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER;
    if (above == overlay) flags |= SWP_NOZORDER;
    SetWindowPos(overlay, after, r.left, r.top, r.right - r.left, r.bottom - r.top, flags);
    prev_rect = r;
  }
}

// 对齐原版 Presence.cs：多会话归属持有 + 最后一个归属离场后的 1.0s 淡出状态机
enum class PresenceStage : uint8_t { Shown, Fading, Gone };

struct PresencePhase {
  PresenceStage stage = PresenceStage::Gone;
  float opacity = 0.f;
};

struct Presence {
  std::unordered_map<std::string, int64_t> owners;
  bool shown = false;
  std::optional<int64_t> fade_end;

  void hold(const std::string& owner, int64_t deadline) { owners[owner] = deadline; }
  void release(const std::string& owner) { owners.erase(owner); }
  void releaseAll() { owners.clear(); }

  int64_t nextUpdate(int64_t now) const noexcept {
    if (!owners.empty()) {
      int64_t latest = std::numeric_limits<int64_t>::min();
      for (const auto& [_, deadline] : owners) {
        if (deadline > latest) latest = deadline;
      }
      return latest;
    }
    if (fade_end.has_value()) {
      return std::min(now + 16, *fade_end);
    }
    return std::numeric_limits<int64_t>::max();
  }

  PresencePhase at(int64_t now, bool fades) {
    for (auto it = owners.begin(); it != owners.end();) {
      if (it->second <= now) it = owners.erase(it);
      else ++it;
    }
    if (!owners.empty()) {
      shown = true;
      fade_end.reset();
      return {PresenceStage::Shown, 1.f};
    }
    if (shown && fades) {
      fade_end = now + kFadeOutMs;
    }
    shown = false;
    if (!fades || !fade_end.has_value() || now >= *fade_end) {
      fade_end.reset();
      return {PresenceStage::Gone, 0.f};
    }
    const float op = static_cast<float>(*fade_end - now) / static_cast<float>(kFadeOutMs);
    return {PresenceStage::Fading, clip01(op)};
  }
};

struct BorderSurface {
  HWND target_hwnd = nullptr;
  DWORD target_pid = 0;
  HWND overlay_hwnd = nullptr;
  Presence lit;
  int64_t appear_ms = 0;
  float frozen_sec = 0.f;
  bool was_fading = false;
  std::optional<RECT> prev_rect;
  int64_t last_resize_bake_ms = 0;
  bool pending_resize_rebake = false;

  // 持久复用的 GDI 分层表面缓冲（稳态与淡出阶段零像素重绘，仅改 SourceConstantAlpha）
  HDC cached_dc = nullptr;
  HBITMAP cached_dib = nullptr;
  HGDIOBJ cached_old = nullptr;
  uint8_t* cached_bits = nullptr;
  int cached_w = 0;
  int cached_h = 0;
  int cached_scale_q = 0;
  int cached_radius_q = -1;
  bool baked_settled = false;

  void releaseDib() noexcept {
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
    cached_w = 0;
    cached_h = 0;
    cached_scale_q = 0;
    cached_radius_q = -1;
    baked_settled = false;
  }

  void dispose() noexcept {
    releaseDib();
    if (overlay_hwnd) {
      DestroyWindow(overlay_hwnd);
      overlay_hwnd = nullptr;
    }
    prev_rect.reset();
  }

  bool ensureDib(HDC screen_dc, int w, int h) noexcept {
    if (cached_dc && cached_dib && cached_bits && cached_w == w && cached_h == h) return true;
    releaseDib();
    HDC dc = CreateCompatibleDC(screen_dc);
    if (!dc) return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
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
    std::fill_n(static_cast<uint8_t*>(bits), static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, uint8_t{0});
    cached_dc = dc;
    cached_dib = dib;
    cached_old = SelectObject(dc, dib);
    cached_bits = static_cast<uint8_t*>(bits);
    cached_w = w;
    cached_h = h;
    baked_settled = false;
    return true;
  }

  void renderFrame(const RECT& r, float scale, float radius, float seconds, float master_alpha) noexcept {
    if (!overlay_hwnd) return;
    const int w = static_cast<int>(r.right - r.left);
    const int h = static_cast<int>(r.bottom - r.top);
    if (w < 32 || h < 32 || w > 8192 || h > 8192) return;

    HDC screen_dc = GetDC(nullptr);
    if (!ensureDib(screen_dc, w, h)) {
      if (screen_dc) ReleaseDC(nullptr, screen_dc);
      return;
    }

    const int scale_q = static_cast<int>(std::lround(scale * 100.f));
    const int radius_q = static_cast<int>(std::lround(radius * 10.f));
    const bool settled = (seconds >= static_cast<float>(kEntranceSec));

    if (settled && baked_settled && cached_scale_q == scale_q && cached_radius_q == radius_q) {
      POINT dst_pt{r.left, r.top};
      SIZE dst_sz{w, h};
      POINT src_pt{0, 0};
      BLENDFUNCTION bf{};
      bf.BlendOp = AC_SRC_OVER;
      bf.SourceConstantAlpha = static_cast<BYTE>(std::lround(clip01(master_alpha) * 255.f));
      bf.AlphaFormat = AC_SRC_ALPHA;
      UpdateLayeredWindow(overlay_hwnd, screen_dc, &dst_pt, &dst_sz, cached_dc, &src_pt, 0, &bf, ULW_ALPHA);
      if (screen_dc) ReleaseDC(nullptr, screen_dc);
      return;
    }

    auto* px = cached_bits;
    const float wf = static_cast<float>(w) / scale;
    const float hf = static_cast<float>(h) / scale;
    const int band = std::min({w / 2, h / 2, static_cast<int>(std::ceil(34.f * scale))});

    const RgbaF kBase{42.f / 255.f, 102.f / 255.f, 217.f / 255.f, 1.f};
    const RgbaF kMid{64.f / 255.f, 130.f / 255.f, 237.f / 255.f, 1.f};
    const RgbaF kAccent{107.f / 255.f, 169.f / 255.f, 250.f / 255.f, 1.f};
    const float inv_diag_sq = 1.f / std::max(1.f, wf * wf + hf * hf);
    const float turn = std::max(0.f, radius - 1.5f);
    const float span_x = std::max(1.f, wf - 3.f - 2.f * turn);
    const float span_y = std::max(1.f, hf - 3.f - 2.f * turn);
    const float quarter = 1.57079633f * turn;
    const float outline = std::max(1.f, 2.f * (span_x + span_y) + 4.f * quarter);
    const float progress = settled ? 0.5f : borderProgress(seconds);
    const float spread = std::max(0.f, progress - 0.25f);
    const float stroke_base_mask = settled ? 1.f : smoothStep(0.f, 0.05f, seconds);

    auto evalPixel = [&](int ix, int iy) {
      const size_t off = (static_cast<size_t>(iy) * static_cast<size_t>(w) + static_cast<size_t>(ix)) * 4u;
      const float x = (static_cast<float>(ix) + 0.5f) / scale;
      const float y = (static_cast<float>(iy) + 0.5f) / scale;
      const float ex = std::min(x, wf - x);
      const float ey = std::min(y, hf - y);
      const float dx = radius - ex;
      const float dy = radius - ey;
      const float mdx = std::max(dx, 0.f);
      const float mdy = std::max(dy, 0.f);
      const float depth = radius - std::sqrt(mdx * mdx + mdy * mdy) - std::min(std::max(dx, dy), 0.f);
      const float cov = clip01(0.5f + depth * scale);
      if (cov <= 0.f) {
        px[off + 0] = px[off + 1] = px[off + 2] = px[off + 3] = 0;
        return;
      }

      const float glow_cov = 1.f - (1.f - borderShadow(std::max(0.f, depth), 12.f)) *
                                       (1.f - 0.5f * borderShadow(std::max(0.f, depth), 24.f));
      const RgbaF bloom = borderOver(kMid * (0.52f * borderShadow(depth, 12.f)),
                                     kBase * (0.48f * glow_cov));

      const float u = (x * wf + y * hf) * inv_diag_sq;
      RgbaF rim;
      if (u < 0.28f) rim = borderMix(kAccent * 0.72f, kMid * 0.54f, u / 0.28f);
      else if (u < 0.50f) rim = borderMix(kMid * 0.54f, kBase * 0.432f, (u - 0.28f) / 0.22f);
      else if (u < 0.74f) rim = borderMix(kBase * 0.432f, kMid * 0.552f, (u - 0.50f) / 0.24f);
      else rim = borderMix(kMid * 0.552f, kAccent * 0.69f, (u - 0.74f) / 0.26f);

      const RgbaF stroke = rim * clip01(0.5f + (3.f - depth) * scale);
      RgbaF out;
      if (settled) {
        out = borderOver(stroke, bloom) * cov;
      } else {
        const float cx = std::abs(x - 0.5f * wf);
        const float cy = std::abs(y - 0.5f * hf);
        float along = cx;
        if (cx > 0.5f * span_x && cy > 0.5f * span_y) {
          along = 0.5f * span_x + turn * std::atan2(cx - 0.5f * span_x, cy - 0.5f * span_y);
        } else if (ex + 1e-4f < ey) {
          along = 0.5f * span_x + quarter + std::max(0.f, 0.5f * span_y - cy);
        }
        const float arc = std::min(0.25f, along / outline);
        float sm = stroke_base_mask;
        if (progress < 0.25f) sm *= smoothStep(-6.f, 6.f, (progress - 0.25f + arc) * outline + 7.f);
        float gm = 0.f;
        if (spread > 0.f) {
          gm = smoothStep(-28.f, 28.f, (spread - arc) * outline + 40.f);
          gm += (1.f - gm) * smoothStep(0.242f, 0.25f, spread);
        }
        const float age = std::max(0.f, (seconds - 0.65f - arc * 2.2f) / 0.7f);
        const float pulse = smoothStep(0.f, 0.16f, age) * (1.f - smoothStep(0.28f, 1.f, age));
        const RgbaF surge = kAccent * (0.42f * borderShadow(depth, 22.f) * pulse);
        out = borderOver(stroke * sm, borderOver(bloom * gm, surge)) * cov;
      }

      px[off + 0] = static_cast<uint8_t>(std::lround(clip01(out.b) * 255.f));
      px[off + 1] = static_cast<uint8_t>(std::lround(clip01(out.g) * 255.f));
      px[off + 2] = static_cast<uint8_t>(std::lround(clip01(out.r) * 255.f));
      px[off + 3] = static_cast<uint8_t>(std::lround(clip01(out.a) * 255.f));
    };

    for (int y = 0; y < h; ++y) {
      if (y < band || y >= h - band) {
        for (int x = 0; x < w; ++x) evalPixel(x, y);
      } else {
        for (int x = 0; x < band; ++x) evalPixel(x, y);
        for (int x = std::max(band, w - band); x < w; ++x) evalPixel(x, y);
      }
    }
    cached_scale_q = scale_q;
    cached_radius_q = radius_q;
    baked_settled = settled;

    POINT dst_pt{r.left, r.top};
    SIZE dst_sz{w, h};
    POINT src_pt{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = static_cast<BYTE>(std::lround(clip01(master_alpha) * 255.f));
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(overlay_hwnd, screen_dc, &dst_pt, &dst_sz, cached_dc, &src_pt, 0, &bf, ULW_ALPHA);
    if (screen_dc) ReleaseDC(nullptr, screen_dc);
  }
};

constexpr const wchar_t* kCtrlClassName = L"DshCuaBorderCtrlClass";
constexpr const wchar_t* kSurfaceClassName = L"DshCuaBorderSurfaceClass";

LRESULT CALLBACK surfaceWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCHITTEST) return HTTRANSPARENT;
  if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

bool canShowCuaFeedback(uintptr_t target_hwnd) noexcept {
  RECT rc{};
  float scale = 0.f;
  return queryFeedbackBounds(reinterpret_cast<HWND>(target_hwnd), rc, scale);
}

struct CuaBorderOverlay::Impl {
  enum class CmdKind : uint8_t { Show, ClearSession, FadeTarget, SetReducedMotion, HideAll };
  struct Cmd {
    CmdKind kind = CmdKind::HideAll;
    HWND target = nullptr;
    std::string session_id;
    bool flag = false;
  };

  static inline thread_local Impl* t_active = nullptr;

  std::mutex mu;
  std::condition_variable cv;
  std::thread ui_thread;
  DWORD tid = 0;
  HWND ctrl_hwnd = nullptr;
  bool running = false;
  bool ready = false;

  std::mutex cmd_mu;
  std::vector<Cmd> pending_cmds;

  // 以下状态仅在覆层消息线程内访问（config_reduced_motion 为原子量以支持启动前预设）
  std::atomic<bool> config_reduced_motion{false};
  bool sys_reduced_motion = false;
  bool refresh_posted = false;
  int64_t scheduled_deadline = std::numeric_limits<int64_t>::max();
  std::unordered_map<HWND, BorderSurface> surfaces;
  std::unordered_map<DWORD, std::array<HWINEVENTHOOK, 4>> pid_hooks;
  std::unordered_set<DWORD> warned_hook_pids;

  bool animated() const noexcept {
    return !config_reduced_motion.load(std::memory_order_acquire) && !sys_reduced_motion;
  }

  void enqueue(Cmd cmd, bool only_if_running = false) {
    HWND target_ctrl = nullptr;
    {
      std::scoped_lock lk(mu);
      target_ctrl = ctrl_hwnd;
    }
    if (only_if_running && !target_ctrl) return;
    {
      std::scoped_lock lk(cmd_mu);
      pending_cmds.push_back(std::move(cmd));
    }
    if (target_ctrl) PostMessageW(target_ctrl, kMsgDrainCmds, 0, 0);
  }

  void scheduleCoalescedRefresh() noexcept {
    if (!ctrl_hwnd || refresh_posted) return;
    refresh_posted = true;
    PostMessageW(ctrl_hwnd, kMsgRefresh, 0, 0);
  }

  bool ensurePidHooks(DWORD pid) {
    if (pid_hooks.contains(pid)) return true;
    constexpr std::array<std::pair<DWORD, DWORD>, 4> kRanges = {{
        {0x8001, 0x800B},  // Destroy through LocationChange
        {0x8017, 0x8018},  // Cloak / Uncloak
        {0x0016, 0x0017},  // MinimizeStart / MinimizeEnd
        {0x0003, 0x0003},  // Foreground
    }};
    std::array<HWINEVENTHOOK, 4> handles{};
    bool ok = true;
    for (size_t i = 0; i < kRanges.size(); ++i) {
      handles[i] = SetWinEventHook(kRanges[i].first, kRanges[i].second, nullptr, &Impl::winEventProc, pid, 0,
                                   WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      if (!handles[i]) {
        ok = false;
        if (warned_hook_pids.insert(pid).second) {
          std::ostringstream ss;
          ss << "NATIVE_TRACKING_HOOK: SetWinEventHook failed for pid=" << pid << " events=0x" << std::hex
             << kRanges[i].first << "-0x" << kRanges[i].second << " err=" << std::dec << GetLastError();
          DSH_LOG_WARN("cua.border", ss.str());
        }
        break;
      }
    }
    if (!ok) {
      for (HWINEVENTHOOK h : handles) {
        if (h) UnhookWinEvent(h);
      }
      return false;
    }
    pid_hooks.emplace(pid, handles);
    return true;
  }

  void pruneUnusedPidHooks() {
    for (auto it = pid_hooks.begin(); it != pid_hooks.end();) {
      const DWORD pid = it->first;
      bool used = false;
      for (const auto& [_, surf] : surfaces) {
        if (surf.target_pid == pid) {
          used = true;
          break;
        }
      }
      if (!used) {
        for (HWINEVENTHOOK h : it->second) {
          if (h) UnhookWinEvent(h);
        }
        it = pid_hooks.erase(it);
      } else {
        ++it;
      }
    }
  }

  BorderSurface* ensureSurface(HWND target) {
    DWORD pid = 0;
    if (!target || GetWindowThreadProcessId(target, &pid) == 0 || pid == 0) return nullptr;
    auto it = surfaces.find(target);
    if (it != surfaces.end()) {
      if (it->second.target_pid == pid) return &it->second;
      it->second.dispose();
      surfaces.erase(it);
    }
    if (!ensurePidHooks(pid)) return nullptr;

    HWND overlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                   kSurfaceClassName, L"DSH CUA Border", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                   GetModuleHandleW(nullptr), nullptr);
    if (!overlay) return nullptr;
    SetWindowDisplayAffinity(overlay, WDA_EXCLUDEFROMCAPTURE);

    BorderSurface surf;
    surf.target_hwnd = target;
    surf.target_pid = pid;
    surf.overlay_hwnd = overlay;
    surf.appear_ms = steadyNowMs();
    auto [ins, _] = surfaces.emplace(target, std::move(surf));
    return &ins->second;
  }

  bool updateSurface(BorderSurface& s, int64_t now, bool is_animated) {
    DWORD cur_pid = 0;
    const bool is_current = (GetWindowThreadProcessId(s.target_hwnd, &cur_pid) != 0 && cur_pid == s.target_pid);
    RECT rc{};
    float scale = 0.f;
    const bool drawable = is_current && queryFeedbackBounds(s.target_hwnd, rc, scale);
    const PresencePhase phase = s.lit.at(now, is_animated && drawable);
    if (phase.stage == PresenceStage::Gone) return false;

    if (!drawable) {
      if (s.overlay_hwnd && IsWindowVisible(s.overlay_hwnd)) {
        ShowWindow(s.overlay_hwnd, SW_HIDE);
      }
      s.prev_rect.reset();
      return is_current;
    }

    const int w = static_cast<int>(rc.right - rc.left);
    const int h = static_cast<int>(rc.bottom - rc.top);
    const bool size_changed = (s.cached_w != w || s.cached_h != h);
    const bool top = (GetWindowLongPtrW(s.target_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;

    // 淡出期间保持当前冻结帧，若淡出中重新被点亮则从该帧顺畅续播
    if (phase.stage == PresenceStage::Fading) {
      if (!s.was_fading) {
        s.frozen_sec = is_animated
                           ? std::min(static_cast<float>(kEntranceSec), static_cast<float>(now - s.appear_ms) / 1000.f)
                           : static_cast<float>(kEntranceSec);
        s.was_fading = true;
      }
    } else if (s.was_fading) {
      s.appear_ms = now - static_cast<int64_t>(s.frozen_sec * 1000.f);
      s.was_fading = false;
    }

    const float sec =
        !is_animated ? static_cast<float>(kEntranceSec)
                     : (phase.stage == PresenceStage::Fading
                            ? s.frozen_sec
                            : std::min(static_cast<float>(kEntranceSec), static_cast<float>(now - s.appear_ms) / 1000.f));

    if (size_changed && s.cached_w > 0 && (now - s.last_resize_bake_ms) < kResizeThrottleMs) {
      s.pending_resize_rebake = true;
      placeAbove(s.overlay_hwnd, s.target_hwnd, top, rc, s.prev_rect);
      return true;
    }

    if (size_changed) {
      s.last_resize_bake_ms = now;
      s.pending_resize_rebake = false;
    } else {
      s.pending_resize_rebake = false;
    }

    const float radius = resolveCornerRadius(s.target_hwnd, rc, static_cast<float>(w) / scale, static_cast<float>(h) / scale);
    s.renderFrame(rc, scale, radius, sec, phase.opacity);
    placeAbove(s.overlay_hwnd, s.target_hwnd, top, rc, s.prev_rect);
    return true;
  }

  void rearmScheduleTimer(int64_t now) {
    if (!ctrl_hwnd) return;
    int64_t next = std::numeric_limits<int64_t>::max();
    const bool is_animated = animated();
    for (const auto& [_, s] : surfaces) {
      next = std::min(next, s.lit.nextUpdate(now));
      if (is_animated && !s.was_fading && s.overlay_hwnd && IsWindowVisible(s.overlay_hwnd)) {
        const int64_t entrance_end = s.appear_ms + static_cast<int64_t>(kEntranceSec * 1000.0);
        if (now < entrance_end) {
          next = std::min(next, std::min(now + 16, entrance_end));
        }
      }
      if (s.pending_resize_rebake) {
        next = std::min(next, s.last_resize_bake_ms + kResizeThrottleMs);
      }
    }
    if (next == scheduled_deadline) return;
    KillTimer(ctrl_hwnd, kScheduleTimerId);
    scheduled_deadline = next;
    if (next == std::numeric_limits<int64_t>::max()) return;
    const UINT delay_ms = static_cast<UINT>(std::clamp<int64_t>(next - now, 1, 60'000));
    SetTimer(ctrl_hwnd, kScheduleTimerId, delay_ms, nullptr);
  }

  void refreshAll() {
    const int64_t now = steadyNowMs();
    const bool is_animated = animated();
    for (auto it = surfaces.begin(); it != surfaces.end();) {
      if (!updateSurface(it->second, now, is_animated)) {
        it->second.dispose();
        it = surfaces.erase(it);
      } else {
        ++it;
      }
    }
    pruneUnusedPidHooks();
    scheduled_deadline = std::numeric_limits<int64_t>::max();
    rearmScheduleTimer(now);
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
        case CmdKind::Show: {
          BorderSurface* s = ensureSurface(c.target);
          if (s) {
            const std::string owner = c.session_id.empty() ? std::string("__default__") : c.session_id;
            s->lit.hold(owner, now + kGlowHoldMs);
          }
          break;
        }
        case CmdKind::ClearSession: {
          const std::string owner = c.session_id.empty() ? std::string("__default__") : c.session_id;
          for (auto& [_, s] : surfaces) {
            s.lit.release(owner);
          }
          break;
        }
        case CmdKind::FadeTarget: {
          if (c.target == nullptr) {
            for (auto& [_, s] : surfaces) s.lit.releaseAll();
          } else if (auto it = surfaces.find(c.target); it != surfaces.end()) {
            it->second.lit.releaseAll();
          }
          break;
        }
        case CmdKind::SetReducedMotion:
          config_reduced_motion.store(c.flag, std::memory_order_release);
          break;
        case CmdKind::HideAll:
          for (auto& [_, s] : surfaces) s.dispose();
          surfaces.clear();
          break;
      }
    }
    refreshAll();
  }

  static void CALLBACK winEventProc(HWINEVENTHOOK /*hook*/,
                                    DWORD event_id,
                                    HWND hwnd,
                                    LONG id_object,
                                    LONG id_child,
                                    DWORD /*event_thread*/,
                                    DWORD /*event_time*/) {
    auto* self = t_active;
    if (!self || id_object != OBJID_WINDOW || id_child != CHILDID_SELF) return;
    auto it = self->surfaces.find(hwnd);
    if (it == self->surfaces.end()) return;
    if (event_id == EVENT_OBJECT_DESTROY) {
      it->second.dispose();
      self->surfaces.erase(it);
    }
    self->scheduleCoalescedRefresh();
  }

  static LRESULT CALLBACK ctrlWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
      case kMsgDrainCmds:
        self->drainCommands();
        return 0;
      case kMsgRefresh:
        self->refresh_posted = false;
        self->refreshAll();
        return 0;
      case WM_TIMER:
        if (wp == kScheduleTimerId) {
          KillTimer(hwnd, kScheduleTimerId);
          self->scheduled_deadline = std::numeric_limits<int64_t>::max();
          self->refreshAll();
        }
        return 0;
      case WM_SETTINGCHANGE: {
        const bool next_sys = querySystemReducedMotion();
        if (next_sys != self->sys_reduced_motion) {
          self->sys_reduced_motion = next_sys;
          self->scheduleCoalescedRefresh();
        }
        return 0;
      }
      default:
        return DefWindowProcW(hwnd, msg, wp, lp);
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
      t_active = this;
      sys_reduced_motion = querySystemReducedMotion();

      HINSTANCE hinst = GetModuleHandleW(nullptr);
      WNDCLASSEXW cwc{};
      cwc.cbSize = sizeof(cwc);
      cwc.lpfnWndProc = &Impl::ctrlWndProc;
      cwc.hInstance = hinst;
      cwc.lpszClassName = kCtrlClassName;
      RegisterClassExW(&cwc);

      WNDCLASSEXW swc{};
      swc.cbSize = sizeof(swc);
      swc.lpfnWndProc = &surfaceWndProc;
      swc.hInstance = hinst;
      swc.lpszClassName = kSurfaceClassName;
      RegisterClassExW(&swc);

      // 使用不可见顶层 WS_POPUP 作为控制窗（而非 HWND_MESSAGE），以确保能接收系统广播 WM_SETTINGCHANGE
      HWND ctrl = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCtrlClassName, L"DSH CUA Border Ctrl",
                                  WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hinst, nullptr);
      if (ctrl) {
        SetWindowLongPtrW(ctrl, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
      }
      {
        std::scoped_lock slk(mu);
        tid = GetCurrentThreadId();
        ctrl_hwnd = ctrl;
        ready = true;
      }
      cv.notify_all();
      if (ctrl) PostMessageW(ctrl, kMsgDrainCmds, 0, 0);

      MSG msg{};
      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }

      if (ctrl) KillTimer(ctrl, kScheduleTimerId);
      for (auto& [_, s] : surfaces) s.dispose();
      surfaces.clear();
      for (auto& [_, arr] : pid_hooks) {
        for (HWINEVENTHOOK h : arr) {
          if (h) UnhookWinEvent(h);
        }
      }
      pid_hooks.clear();
      if (ctrl) DestroyWindow(ctrl);
      t_active = nullptr;
      {
        std::scoped_lock slk(mu);
        ctrl_hwnd = nullptr;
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

CuaBorderOverlay::CuaBorderOverlay() : impl_(std::make_unique<Impl>()) {}
CuaBorderOverlay::~CuaBorderOverlay() { shutdown(); }

void CuaBorderOverlay::setReducedMotion(bool reduced) {
  impl_->config_reduced_motion.store(reduced, std::memory_order_release);
  impl_->enqueue({Impl::CmdKind::SetReducedMotion, nullptr, {}, reduced}, /*only_if_running=*/true);
}

void CuaBorderOverlay::showForWindow(uintptr_t target_hwnd, std::string_view session_id) {
  if (target_hwnd == 0) return;
  impl_->ensureStarted();
  impl_->enqueue({Impl::CmdKind::Show, reinterpret_cast<HWND>(target_hwnd), std::string(session_id), false});
}

void CuaBorderOverlay::clearSession(std::string_view session_id) {
  impl_->enqueue({Impl::CmdKind::ClearSession, nullptr, std::string(session_id), false}, /*only_if_running=*/true);
}

void CuaBorderOverlay::fadeOutIfTarget(uintptr_t target_hwnd) {
  impl_->enqueue({Impl::CmdKind::FadeTarget, reinterpret_cast<HWND>(target_hwnd), {}, false}, /*only_if_running=*/true);
}

void CuaBorderOverlay::hideImmediate() {
  impl_->enqueue({Impl::CmdKind::HideAll, nullptr, {}, false}, /*only_if_running=*/true);
}

void CuaBorderOverlay::shutdown() {
  impl_->stop();
}

#else

bool canShowCuaFeedback(uintptr_t) noexcept { return true; }

struct CuaBorderOverlay::Impl {};
CuaBorderOverlay::CuaBorderOverlay() : impl_(std::make_unique<Impl>()) {}
CuaBorderOverlay::~CuaBorderOverlay() = default;
void CuaBorderOverlay::setReducedMotion(bool) {}
void CuaBorderOverlay::showForWindow(uintptr_t, std::string_view) {}
void CuaBorderOverlay::clearSession(std::string_view) {}
void CuaBorderOverlay::fadeOutIfTarget(uintptr_t) {}
void CuaBorderOverlay::hideImmediate() {}
void CuaBorderOverlay::shutdown() {}

#endif

}  // namespace dsh::plugin::cua
