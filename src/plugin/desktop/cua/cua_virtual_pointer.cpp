#include "plugin/desktop/cua/cua_virtual_pointer.h"

#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_border_overlay.h"
#include "plugin/desktop/visual/agent_feedback_motion.h"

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
#include <vector>

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr UINT kMsgDrainCmds = WM_APP + 121;
constexpr UINT_PTR kPtrScheduleTimer = 1;
constexpr int64_t kPtrHoldMs = visual::kPointerHoldMs;
constexpr int64_t kStillClickMs = visual::kPointerStillClickMs;
constexpr int kLogicalCanvasSize = 96;
constexpr int kLogicalTipOffset = 38;  // 指针尖端在逻辑 96x96 画板中的锚点，容纳光晕与 1.25x 双击涟漪
constexpr float kInvSqrt2 = 0.70710678f;

float queryMonitorScaleAtPoint(int screen_x, int screen_y) noexcept {
  using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
  static GetDpiForMonitorFn s_fn = []() -> GetDpiForMonitorFn {
    HMODULE mod = LoadLibraryW(L"shcore.dll");
    return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
  }();
  if (s_fn) {
    POINT pt{screen_x, screen_y};
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    UINT dx = 0, dy = 0;
    if (mon && SUCCEEDED(s_fn(mon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx > 0) {
      return std::clamp(static_cast<float>(dx) / 96.f, 1.f, 3.f);
    }
  }
  return 1.f;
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

struct ActiveRipple {
  int64_t start_ms = 0;
  float size_scale = 1.f;
  bool static_still = false;
};

}  // namespace

struct CuaVirtualPointer::Impl {
  enum class CmdKind : uint8_t { Pose, Click, ClearSession, FadeAll, HideAll, ReducedChanged };
  struct Cmd {
    CmdKind kind = CmdKind::HideAll;
    std::string owner;
    int x = 0;
    int y = 0;
    float angle = 0.f;
    float axial = 1.f;
    int click_count = 1;
    int hold_ms = 0;
    int64_t deadline = 0;
  };

  std::mutex lifecycle_mu;
  std::mutex mu;
  std::condition_variable cv;
  std::thread ui_thread;
  DWORD tid = 0;
  HWND hwnd = nullptr;
  bool running = false;
  bool ready = false;
  bool shut_down = false;

  std::atomic<bool> config_reduced{false};
  std::atomic<bool> sys_reduced{false};

  // 共享当前位置、姿态与点击状态（供连续 flyTo 平滑承接及客户端投屏画布指针叠加读取）
  std::mutex pose_mu;
  bool has_pos = false;
  bool cast_visible = false;
  uintptr_t cur_target_hwnd = 0;
  std::string cur_owner;
  int64_t cast_hold_until_ms = 0;
  double cur_x = 0.0;
  double cur_y = 0.0;
  double cur_angle = 0.0;
  double cur_spin = 0.0;
  double cur_axial = 1.0;
  uint64_t pose_seq = 0;
  uint64_t click_seq = 0;
  int64_t click_at_ms = 0;
  int click_count = 1;
  int click_hold_ms = 0;

  std::mutex cmd_mu;
  std::vector<Cmd> pending_cmds;

  // 以下状态仅在覆层窗口线程内访问
  visual::FeedbackPresence presence;
  bool visible = false;
  int64_t aura_epoch_ms = 0;
  int64_t scheduled_deadline = std::numeric_limits<int64_t>::max();
  int last_x = 0;
  int last_y = 0;
  float last_angle = 0.f;
  float last_axial = 1.f;

  // 点击按压与多涟漪状态（支持双击连出两圈涟漪、长按呼吸光环、减动静态高亮帧）
  int64_t press_start_ms = 0;
  int press_clicks = 1;
  float press_hold_sec = 0.f;
  bool press_still = false;
  std::vector<ActiveRipple> ripples;

  // 持久复用的按 DPI 适配的分层位图缓冲（静态/纯淡出帧零像素重绘，仅调整 SourceConstantAlpha）
  HDC cached_dc = nullptr;
  HBITMAP cached_dib = nullptr;
  HGDIOBJ cached_old = nullptr;
  uint8_t* cached_bits = nullptr;
  int cached_size = 0;
  bool has_baked = false;
  int baked_scale_q = 0;
  int baked_angle_q = 0;
  int baked_axial_q = 0;
  int baked_aura_q = 0;
  bool baked_still = false;
  bool baked_has_fx = false;
  int last_canvas_px = kLogicalCanvasSize;
  int last_tip_px = kLogicalTipOffset;

  // 清理投屏叠加指针快照（按可选 owner 过滤，避免在目标窗口切换或释放时残留旧涟漪）
  void resetCastPointer(std::string_view owner_filter = {}) {
    std::scoped_lock lk(pose_mu);
    if (!owner_filter.empty() && cur_owner != owner_filter) return;
    cast_visible = false;
    cur_target_hwnd = 0;
    cast_hold_until_ms = 0;
    click_at_ms = 0;
    click_hold_ms = 0;
    ++pose_seq;
  }

  bool isReducedMotion() const noexcept {
    return config_reduced.load(std::memory_order_acquire) || sys_reduced.load(std::memory_order_acquire);
  }

  void enqueue(Cmd cmd) {
    // 严格遵守锁序 lifecycle_mu -> mu -> cmd_mu：持 mu 期间完成入队与异步 PostMessageW，消除与 stop()/DestroyWindow 的 TOCTOU 竞态
    std::scoped_lock lk(mu);
    if (!hwnd) return;
    {
      std::scoped_lock clk(cmd_mu);
      pending_cmds.push_back(std::move(cmd));
    }
    PostMessageW(hwnd, kMsgDrainCmds, 0, 0);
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
    cached_size = 0;
    has_baked = false;
  }

  bool ensureSurface(HDC screen_dc, int size_px) noexcept {
    if (cached_dc && cached_dib && cached_bits && cached_size == size_px) return true;
    releaseSurface();
    HDC dc = CreateCompatibleDC(screen_dc);
    if (!dc) return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size_px;
    bi.bmiHeader.biHeight = -size_px;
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
    cached_size = size_px;
    has_baked = false;
    return true;
  }

  // 光栅化按 Per-Monitor DPI 缩放的指针帧：柔和三层呼吸光晕 + 涟漪/光环 + 物理变换贝塞尔箭头 + 按压高光扫过
  void paintPointer(int screen_x,
                    int screen_y,
                    float angle_rad,
                    float axial,
                    const visual::PointerPressSample& press,
                    bool still_pressed,
                    const visual::PointerAuraPose& aura_pose,
                    bool animated,
                    bool fading,
                    const std::vector<std::pair<visual::PointerRippleSample, bool>>& active_ripples,
                    float master_alpha) {
    if (!hwnd) return;
    const float dpi_scale = queryMonitorScaleAtPoint(screen_x, screen_y);
    const int canvas_px = std::clamp(static_cast<int>(std::ceil(kLogicalCanvasSize * dpi_scale)), 64, 320);
    const int tip_px = static_cast<int>(std::lround(kLogicalTipOffset * dpi_scale));
    last_canvas_px = canvas_px;
    last_tip_px = tip_px;

    HDC screen_dc = GetDC(nullptr);
    if (!ensureSurface(screen_dc, canvas_px)) {
      if (screen_dc) ReleaseDC(nullptr, screen_dc);
      return;
    }

    const float eff_angle = animated ? angle_rad : 0.f;
    const float eff_axial = std::clamp(animated ? axial : 1.f, 0.55f, 1.6f);
    const bool has_fx = !active_ripples.empty() || press.glow_opacity > 1e-3f || press.halo_radius > 0.5f ||
                        std::abs(press.scale - 1.f) > 1e-3f || press.dip > 1e-3f;
    const int scale_q = static_cast<int>(std::lround(dpi_scale * 100.f));
    const int angle_q = static_cast<int>(std::lround(eff_angle * 1000.f));
    const int axial_q = static_cast<int>(std::lround(eff_axial * 1000.f));
    const int aura_q = animated ? static_cast<int>(std::lround(aura_pose.breathe_scale * 2000.f + aura_pose.drift1_x * 200.f)) : 0;

    // 淡出冻结帧或减动静态姿态且无动态涟漪/按压时直接复用位图缓存，零像素光栅化
    const bool skip_bake = has_baked && !has_fx && !baked_has_fx && cached_size == canvas_px &&
                           baked_scale_q == scale_q && baked_still == still_pressed &&
                           (fading || (!animated && baked_angle_q == angle_q && baked_axial_q == axial_q) ||
                            (baked_angle_q == angle_q && baked_axial_q == axial_q && baked_aura_q == aura_q));

    if (!skip_bake) {
      const float inv_scale_dpi = 1.f / dpi_scale;
      const float inv_axial = 1.f / eff_axial;
      const float eff_scale = std::clamp(still_pressed ? 0.89f : (animated ? press.scale : 1.f), 0.7f, 1.15f);
      const float inv_scale = 1.f / eff_scale;
      const float eff_dip = (still_pressed ? 0.85f : (animated ? press.dip : 0.f)) * kInvSqrt2;
      const float bright = still_pressed ? 1.18f : 1.f;
      const float aura_alpha = still_pressed ? 0.54f : 0.415f;
      const float cs = std::cos(-eff_angle);
      const float sn = std::sin(-eff_angle);

      const float ab = animated ? aura_pose.breathe_scale : 1.f;
      const float a0x = 8.5f;
      const float a0y = 9.0f;
      const float a1x = 8.5f + (animated ? aura_pose.drift1_x : 3.1f);
      const float a1y = 9.0f - 0.5f;
      const float a2x = 8.5f - 6.0f;
      const float a2y = 9.0f + (animated ? aura_pose.drift2_y : 4.34f);

      auto* px = cached_bits;
      for (int iy = 0; iy < canvas_px; ++iy) {
        const float ly = static_cast<float>(iy - tip_px) * inv_scale_dpi;
        for (int ix = 0; ix < canvas_px; ++ix) {
          const float lx = static_cast<float>(ix - tip_px) * inv_scale_dpi;
          float out_r = 0.f, out_g = 0.f, out_b = 0.f, out_a = 0.f;
          auto blendOver = [&](float sr, float sg, float sb, float sa) {
            if (sa <= 0.f) return;
            const float inv = 1.f - sa;
            out_r = sr * sa + inv * out_r;
            out_g = sg * sa + inv * out_g;
            out_b = sb * sa + inv * out_b;
            out_a = sa + inv * out_a;
          };

          // 1. 底层柔和蓝白呼吸光晕（3 层高斯近似椭圆）
          {
            auto addAura = [&](float cx, float cy, float rx_r, float ry_r, float r_c, float g_c, float b_c, float peak) {
              const float nx = (lx - cx) / (rx_r * ab);
              const float ny = (ly - cy) / (ry_r * ab);
              const float d2 = nx * nx + ny * ny;
              if (d2 < 3.6f) {
                const float g = std::exp(-d2 * 1.45f) * peak * aura_alpha;
                blendOver(r_c, g_c, b_c, g);
              }
            };
            addAura(a0x, a0y, 26.f, 23.f, 106.f / 255.f, 163.f / 255.f, 233.f / 255.f, 0.16f);
            addAura(a1x, a1y, 20.f, 17.f, 78.f / 255.f, 133.f / 255.f, 211.f / 255.f, 0.30f);
            addAura(a2x, a2y, 16.f, 14.5f, 142.f / 255.f, 191.f / 255.f, 248.f / 255.f, 0.24f);
          }

          const float tip_dist = std::hypot(lx, ly);

          // 2. 点击涟漪（双层柔边+清晰环+径向柔光填充；减动态显示 15.5px 静态圈）
          for (const auto& [rp, is_still] : active_ripples) {
            if (is_still) {
              constexpr float kStillR = 15.5f;
              if (tip_dist < kStillR) {
                const float u = tip_dist / kStillR;
                const float fa = (u < 0.7f) ? (0.068f + (0.036f - 0.068f) * (u / 0.7f))
                                            : (0.036f * (1.f - (u - 0.7f) / 0.3f));
                blendOver(106.f / 255.f, 163.f / 255.f, 233.f / 255.f, fa);
              }
              const float soft_ring = visual::clip01(1.f - std::abs(tip_dist - kStillR) / 2.2f);
              blendOver(142.f / 255.f, 191.f / 255.f, 248.f / 255.f, soft_ring * 0.14f);
              const float crisp_ring = visual::clip01(1.f - std::abs(tip_dist - kStillR) / 1.1f);
              blendOver(78.f / 255.f, 133.f / 255.f, 211.f / 255.f, crisp_ring * 0.44f);
            } else {
              if (rp.fill_alpha > 1e-3f && tip_dist < rp.radius) {
                const float u = tip_dist / std::max(1.f, rp.radius);
                const float fa = (u < 0.7f ? (0.08f * (1.f - u * 0.5f)) : (0.04f * (1.f - (u - 0.7f) / 0.3f))) *
                                 rp.fill_alpha;
                blendOver(106.f / 255.f, 163.f / 255.f, 233.f / 255.f, fa);
              }
              const float soft_ring = visual::clip01(1.f - std::abs(tip_dist - rp.radius) / 2.4f);
              blendOver(142.f / 255.f, 191.f / 255.f, 248.f / 255.f, soft_ring * 0.16f * rp.ring_alpha);
              const float crisp_ring = visual::clip01(1.f - std::abs(tip_dist - rp.radius) / 1.15f);
              blendOver(78.f / 255.f, 133.f / 255.f, 211.f / 255.f, crisp_ring * 0.48f * rp.ring_alpha);
            }
          }

          // 3. 长按呼吸光环（halo）
          if (animated && press.halo_radius > 0.5f) {
            if (tip_dist < press.halo_radius) {
              blendOver(106.f / 255.f, 163.f / 255.f, 233.f / 255.f, 20.f / 255.f);
            }
            const float hr = visual::clip01(1.f - std::abs(tip_dist - press.halo_radius) / 1.25f);
            blendOver(78.f / 255.f, 133.f / 255.f, 211.f / 255.f, hr * (82.f / 255.f));
          }

          // 4. 物理逆变换到指针局部坐标系：扣 dip → 逆旋转 → 逆按压缩放 → 沿 45° 对称轴逆拉伸
          const float dx = lx - eff_dip;
          const float dy = ly - eff_dip;
          const float rx0 = (dx * cs - dy * sn) * inv_scale;
          const float ry0 = (dx * sn + dy * cs) * inv_scale;
          const float u45 = (rx0 + ry0) * kInvSqrt2 * inv_axial;
          const float v45 = (-rx0 + ry0) * kInvSqrt2;
          const float px_loc = (u45 - v45) * kInvSqrt2;
          const float py_loc = (u45 + v45) * kInvSqrt2;

          if (px_loc >= -5.f && px_loc <= 22.f && py_loc >= -5.f && py_loc <= 22.f) {
            const float sd = visual::sdPointerOutline(px_loc, py_loc);
            const float sd_sh = visual::sdPointerOutline(px_loc, py_loc - 0.8f);
            if (sd_sh < 3.0f) {
              const float sh_a = visual::clip01((3.0f - sd_sh) / 3.8f) * 0.22f;
              blendOver(5.f / 255.f, 14.f / 255.f, 35.f / 255.f, sh_a);
            }
            if (sd < 1.55f) {
              const float rim_cov = visual::clip01((1.55f - sd) * dpi_scale);
              blendOver(std::min(1.f, 240.f / 255.f * bright), std::min(1.f, 246.f / 255.f * bright), 1.f,
                        rim_cov * 0.98f);
            }
            if (sd < 0.25f) {
              const float fill_cov = visual::clip01((0.25f - sd) * dpi_scale);
              const float gt = visual::clip01((px_loc * 0.85f + py_loc) / 26.f);
              float fr = 0.f, fg = 0.f, fb = 0.f;
              if (gt < 0.6f) {
                const float k = gt / 0.6f;
                fr = (40.f + (57.f - 40.f) * k) / 255.f;
                fg = (85.f + (114.f - 85.f) * k) / 255.f;
                fb = (161.f + (203.f - 161.f) * k) / 255.f;
              } else {
                const float k = (gt - 0.6f) / 0.4f;
                fr = (57.f + (96.f - 57.f) * k) / 255.f;
                fg = (114.f + (150.f - 114.f) * k) / 255.f;
                fb = (203.f + (228.f - 203.f) * k) / 255.f;
              }
              blendOver(std::min(1.f, fr * bright), std::min(1.f, fg * bright), std::min(1.f, fb * bright), fill_cov);

              const float diag_t = visual::clip01((px_loc + py_loc) / 27.f);
              if (still_pressed) {
                const float fa = (1.f - 0.45f * diag_t) * 0.36f * fill_cov;
                blendOver(230.f / 255.f, 243.f / 255.f, 1.f, fa);
              } else if (animated && press.glow_opacity > 1e-3f) {
                const float dist_band = std::abs(diag_t - press.glow_center) / std::max(0.1f, press.glow_band);
                if (dist_band < 1.f) {
                  const float band_w = std::pow(1.f - dist_band, 1.5f);
                  blendOver(230.f / 255.f, 243.f / 255.f, 1.f, band_w * press.glow_opacity * fill_cov);
                }
              }
            }
          }

          const size_t off = (static_cast<size_t>(iy) * static_cast<size_t>(canvas_px) + static_cast<size_t>(ix)) * 4u;
          px[off + 0] = static_cast<uint8_t>(std::lround(visual::clip01(out_b) * 255.f));
          px[off + 1] = static_cast<uint8_t>(std::lround(visual::clip01(out_g) * 255.f));
          px[off + 2] = static_cast<uint8_t>(std::lround(visual::clip01(out_r) * 255.f));
          px[off + 3] = static_cast<uint8_t>(std::lround(visual::clip01(out_a) * 255.f));
        }
      }
      has_baked = true;
      baked_scale_q = scale_q;
      baked_angle_q = angle_q;
      baked_axial_q = axial_q;
      baked_aura_q = aura_q;
      baked_still = still_pressed;
      baked_has_fx = has_fx;
    }

    POINT dst_pt{screen_x - tip_px, screen_y - tip_px};
    SIZE dst_sz{canvas_px, canvas_px};
    POINT src_pt{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = static_cast<BYTE>(std::lround(visual::clip01(master_alpha) * 255.f));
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
    presence.resetImmediate();
    press_start_ms = 0;
    press_still = false;
    ripples.clear();
  }

  void refreshState() {
    if (!hwnd) return;
    const int64_t now = steadyNowMs();
    const bool animated = !isReducedMotion();
    const auto phase = presence.evaluate(now, animated);
    if (phase.stage == visual::PresenceStage::Gone) {
      hideNow();
      return;
    }
    if (aura_epoch_ms == 0) aura_epoch_ms = now;

    // 评估当前按压微动效
    visual::PointerPressSample press_sample;
    bool still_pressed = false;
    bool active_anim = (phase.stage == visual::PresenceStage::Fading);
    int64_t next = presence.nextUpdate(now);

    if (press_start_ms > 0) {
      const int64_t elapsed_ms = now - press_start_ms;
      if (press_still || !animated) {
        if (elapsed_ms >= kStillClickMs) {
          press_start_ms = 0;
          press_still = false;
        } else {
          still_pressed = true;
          next = std::min(next, press_start_ms + kStillClickMs);
        }
      } else {
        const float dur_sec = visual::pointerPressDurationSec(press_clicks, press_hold_sec);
        const float elapsed_sec = static_cast<float>(elapsed_ms) * 0.001f;
        if (elapsed_sec >= dur_sec) {
          press_start_ms = 0;
        } else {
          press_sample = visual::evalPointerPress(elapsed_sec, press_clicks, press_hold_sec);
          active_anim = true;
        }
      }
    }

    // 评估所有活跃点击涟漪（支持双击第二圈延迟触底后自动激活）
    std::vector<std::pair<visual::PointerRippleSample, bool>> draw_ripples;
    const int64_t ripple_ms = static_cast<int64_t>(visual::kPointerRippleSec * 1000.f);
    for (auto it = ripples.begin(); it != ripples.end();) {
      if (it->static_still || !animated) {
        if (now - it->start_ms >= kStillClickMs) {
          it = ripples.erase(it);
          continue;
        }
        draw_ripples.push_back({{}, true});
        next = std::min(next, it->start_ms + kStillClickMs);
        ++it;
      } else {
        if (now < it->start_ms) {
          next = std::min(next, it->start_ms);
          ++it;
          continue;
        }
        const int64_t elapsed = now - it->start_ms;
        if (elapsed >= ripple_ms) {
          it = ripples.erase(it);
          continue;
        }
        const float u = static_cast<float>(elapsed) / static_cast<float>(ripple_ms);
        draw_ripples.push_back({visual::evalPointerRipple(u, it->size_scale), false});
        active_anim = true;
        ++it;
      }
    }

    const double aura_sec = static_cast<double>(now - aura_epoch_ms) * 0.001;
    const auto aura_pose = visual::evalPointerAura(aura_sec);
    const bool fading = (phase.stage == visual::PresenceStage::Fading);
    paintPointer(last_x, last_y, last_angle, last_axial, press_sample, still_pressed, aura_pose, animated,
                 fading, draw_ripples, phase.opacity);
    if (!visible) {
      ShowWindow(hwnd, SW_SHOWNOACTIVATE);
      visible = true;
    }
    SetWindowPos(hwnd, HWND_TOPMOST, last_x - last_tip_px, last_y - last_tip_px, last_canvas_px, last_canvas_px,
                 SWP_NOACTIVATE);

    // 活跃动画 60fps；静止待机时对齐原版 20fps（50ms）轻呼吸，减动态仅按事件截止时间唤醒
    if (active_anim) {
      next = std::min(next, now + 16);
    } else if (animated && phase.stage == visual::PresenceStage::Shown) {
      next = std::min(next, now + 50);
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
          last_axial = c.axial;
          presence.hold(c.owner, c.deadline);
          break;
        case CmdKind::Click: {
          last_x = c.x;
          last_y = c.y;
          last_angle = 0.f;
          last_axial = 1.f;
          press_start_ms = now;
          press_clicks = std::max(1, c.click_count);
          press_hold_sec = (c.hold_ms > 0) ? (static_cast<float>(c.hold_ms) * 0.001f) : 0.f;
          press_still = isReducedMotion();
          if (press_still) {
            ripples.clear();
            ripples.push_back({now, 1.f, true});
          } else {
            // 第一圈涟漪立即扩散，双击第二圈按原版间隔 118.5ms 后放大 1.25x 触发
            ripples.push_back({now, 1.f, false});
            if (press_clicks >= 2 && press_hold_sec <= 0.f) {
              ripples.push_back({now + 118, 1.25f, false});
            }
          }
          presence.hold(c.owner, now + kPtrHoldMs);
          break;
        }
        case CmdKind::ClearSession:
          presence.release(c.owner);
          break;
        case CmdKind::FadeAll:
          presence.releaseAll();
          break;
        case CmdKind::HideAll:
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
    std::scoped_lock life_lk(lifecycle_mu);
    std::unique_lock lk(mu);
    if (shut_down) return;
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
          kCls, L"DSH CUA Pointer", WS_POPUP, 0, 0, kLogicalCanvasSize, kLogicalCanvasSize,
          nullptr, nullptr, wc.hInstance, nullptr);
      if (!w) {
        // 窗口创建失败时未建立线程消息队列，立即标记就绪退出，防止 stop() 投递 WM_QUIT 丢失死锁
        {
          std::scoped_lock slk(mu);
          tid = 0;
          hwnd = nullptr;
          ready = true;
        }
        cv.notify_all();
        return;
      }
      SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
      SetWindowDisplayAffinity(w, WDA_EXCLUDEFROMCAPTURE);
      {
        std::scoped_lock slk(mu);
        tid = GetCurrentThreadId();
        hwnd = w;
        ready = true;
      }
      cv.notify_all();
      PostMessageW(w, kMsgDrainCmds, 0, 0);

      MSG msg{};
      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      // 先清零共享句柄再销毁窗口，防止并发 enqueue 向已销毁/复用的 HWND 投递消息
      {
        std::scoped_lock slk(mu);
        hwnd = nullptr;
        tid = 0;
      }
      KillTimer(w, kPtrScheduleTimer);
      releaseSurface();
      DestroyWindow(w);
    });
    cv.wait(lk, [&]() { return ready; });
  }

  void stop() {
    std::scoped_lock life_lk(lifecycle_mu);
    std::unique_lock lk(mu);
    shut_down = true;
    if (!running) return;
    cv.wait(lk, [&]() { return ready; });
    const DWORD target_tid = tid;
    std::thread joining = std::move(ui_thread);
    lk.unlock();
    if (target_tid != 0) PostThreadMessageW(target_tid, WM_QUIT, 0, 0);
    if (joining.joinable()) joining.join();
    {
      std::scoped_lock slk(mu);
      running = false;
      ready = false;
      tid = 0;
      hwnd = nullptr;
    }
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
  impl_->enqueue({Impl::CmdKind::ReducedChanged});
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
  if (yield_guard && yield_guard->isEmergencyStopped()) {
    return CuaPointerFlightOutcome::Cancelled;
  }
  if (yield_guard && yield_guard->isPaused()) {
    return CuaPointerFlightOutcome::UserActive;
  }
  if (require_foreground && target_hwnd != 0 && !targetStillForeground(target_hwnd)) {
    return CuaPointerFlightOutcome::WindowChanged;
  }
  if (target_hwnd != 0 && !canShowCuaFeedback(target_hwnd)) {
    return CuaPointerFlightOutcome::Arrived;
  }

  impl_->ensureStarted();
  const std::string owner = normalizeOwner(session_id);

  double from_x = static_cast<double>(to_x);
  double from_y = static_cast<double>(to_y);
  double init_angle = 0.0, init_spin = 0.0, init_axial = 1.0;
  {
    std::scoped_lock lk(impl_->pose_mu);
    if (impl_->has_pos) {
      from_x = impl_->cur_x;
      from_y = impl_->cur_y;
      init_angle = impl_->cur_angle;
      init_spin = impl_->cur_spin;
      init_axial = impl_->cur_axial;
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
  const double dur_sec = impl_->isReducedMotion() ? 0.0 : visual::pointerDurationSec(dist, drag_ms, 2.0);

  auto postPose = [&](double x, double y, double ang, double spin, double ax, int64_t deadline) {
    {
      std::scoped_lock lk(impl_->pose_mu);
      if (impl_->cur_target_hwnd != target_hwnd) {
        // 切换目标窗口时清除上一窗口的点击涟漪，避免幽灵涟漪跨投屏窗闪现
        impl_->click_at_ms = 0;
        impl_->click_hold_ms = 0;
      }
      impl_->has_pos = true;
      impl_->cast_visible = true;
      impl_->cur_target_hwnd = target_hwnd;
      impl_->cur_owner = owner;
      impl_->cast_hold_until_ms = deadline;
      impl_->cur_x = x;
      impl_->cur_y = y;
      impl_->cur_angle = ang;
      impl_->cur_spin = spin;
      impl_->cur_axial = ax;
      ++impl_->pose_seq;
    }
    impl_->enqueue({Impl::CmdKind::Pose, owner, static_cast<int>(std::lround(x)),
                    static_cast<int>(std::lround(y)), static_cast<float>(ang), static_cast<float>(ax), 1, 0,
                    deadline});
  };

  if (dur_sec <= 0.01) {
    postPose(static_cast<double>(to_x), static_cast<double>(to_y), 0.0, 0.0, 1.0, steadyNowMs() + kPtrHoldMs);
    return CuaPointerFlightOutcome::Arrived;
  }

  struct FlightFinishGuard {
    Impl* impl = nullptr;
    std::string owner;
    bool arrived = false;
    ~FlightFinishGuard() {
      if (!impl || arrived) return;
      impl->resetCastPointer(owner);
      impl->enqueue({Impl::CmdKind::ClearSession, owner});
    }
  } finish_guard{impl_.get(), owner, false};

  // 使用与原版 PointerMotion.cs 对齐的 240Hz 弹簧阻尼物理轨迹
  const auto trajectory =
      visual::simulatePointerTrajectory(from_x, from_y, static_cast<double>(to_x), static_cast<double>(to_y),
                                        dur_sec, init_angle, init_spin, init_axial);
  const int64_t t0 = steadyNowMs();

  while (true) {
    if (stop.stop_requested()) return CuaPointerFlightOutcome::Cancelled;
    if (yield_guard && yield_guard->isEmergencyStopped()) {
      return CuaPointerFlightOutcome::Cancelled;
    }
    if (yield_guard && yield_guard->isPaused()) {
      return CuaPointerFlightOutcome::UserActive;
    }
    if (require_foreground && target_hwnd != 0 && !targetStillForeground(target_hwnd)) {
      return CuaPointerFlightOutcome::WindowChanged;
    }
    if (impl_->isReducedMotion()) break;

    const double elapsed_sec = static_cast<double>(steadyNowMs() - t0) * 0.001;
    const auto s = visual::samplePointerTrajectory(trajectory, elapsed_sec);
    postPose(s.x, s.y, s.angle, s.spin, s.axial, std::numeric_limits<int64_t>::max());

    if (elapsed_sec >= dur_sec) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }

  finish_guard.arrived = true;
  postPose(static_cast<double>(to_x), static_cast<double>(to_y), 0.0, 0.0, 1.0, steadyNowMs() + kPtrHoldMs);
  return CuaPointerFlightOutcome::Arrived;
}

void CuaVirtualPointer::triggerClickRipple(std::string_view session_id,
                                           uintptr_t target_hwnd,
                                           int at_x,
                                           int at_y,
                                           int click_count,
                                           int hold_ms) {
  if (target_hwnd != 0 && !canShowCuaFeedback(target_hwnd)) return;
  impl_->ensureStarted();
  const int64_t now = steadyNowMs();
  const std::string owner = normalizeOwner(session_id);
  {
    std::scoped_lock lk(impl_->pose_mu);
    impl_->has_pos = true;
    impl_->cast_visible = true;
    impl_->cur_target_hwnd = target_hwnd;
    impl_->cur_owner = owner;
    impl_->cast_hold_until_ms = now + kPtrHoldMs;
    impl_->cur_x = static_cast<double>(at_x);
    impl_->cur_y = static_cast<double>(at_y);
    impl_->cur_angle = 0.0;
    impl_->cur_spin = 0.0;
    impl_->cur_axial = 1.0;
    ++impl_->pose_seq;
    ++impl_->click_seq;
    impl_->click_at_ms = now;
    impl_->click_count = std::max(1, click_count);
    impl_->click_hold_ms = std::max(0, hold_ms);
  }
  impl_->enqueue({Impl::CmdKind::Click, owner, at_x, at_y, 0.f, 1.f,
                  std::max(1, click_count), std::max(0, hold_ms), 0});
}

void CuaVirtualPointer::snapPose(std::string_view session_id, uintptr_t target_hwnd, int at_x, int at_y) {
  if (target_hwnd != 0 && !canShowCuaFeedback(target_hwnd)) return;
  impl_->ensureStarted();
  const int64_t deadline = steadyNowMs() + kPtrHoldMs;
  const std::string owner = normalizeOwner(session_id);
  {
    std::scoped_lock lk(impl_->pose_mu);
    if (impl_->cur_target_hwnd != target_hwnd) {
      impl_->click_at_ms = 0;
      impl_->click_hold_ms = 0;
    }
    impl_->has_pos = true;
    impl_->cast_visible = true;
    impl_->cur_target_hwnd = target_hwnd;
    impl_->cur_owner = owner;
    impl_->cast_hold_until_ms = deadline;
    impl_->cur_x = static_cast<double>(at_x);
    impl_->cur_y = static_cast<double>(at_y);
    impl_->cur_angle = 0.0;
    impl_->cur_spin = 0.0;
    impl_->cur_axial = 1.0;
    ++impl_->pose_seq;
  }
  impl_->enqueue({Impl::CmdKind::Pose, owner, at_x, at_y, 0.f, 1.f, 1, 0, deadline});
}

CuaCastPointerSnapshot CuaVirtualPointer::queryCastPointer(uintptr_t target_hwnd) const {
  CuaCastPointerSnapshot out;
  if (target_hwnd == 0) return out;
  const int64_t now = steadyNowMs();
  double px = 0.0, py = 0.0, ang = 0.0;
  {
    std::scoped_lock lk(impl_->pose_mu);
    if (!impl_->cast_visible || impl_->cur_target_hwnd != target_hwnd) return out;
    if (impl_->cast_hold_until_ms > 0 && impl_->cast_hold_until_ms != std::numeric_limits<int64_t>::max() &&
        now > impl_->cast_hold_until_ms) {
      return out;
    }
    px = impl_->cur_x;
    py = impl_->cur_y;
    ang = impl_->cur_angle;
    out.pose_seq = impl_->pose_seq;
    out.click_seq = impl_->click_seq;
    out.click_count = impl_->click_count;
    out.hold_ms = impl_->click_hold_ms;
    if (impl_->click_at_ms > 0) {
      const int64_t age = now - impl_->click_at_ms;
      const int64_t max_age = std::max<int64_t>(480, static_cast<int64_t>(impl_->click_hold_ms) + 380);
      if (age >= 0 && age <= max_age) out.click_age_ms = age;
    }
  }
  HWND hwnd = reinterpret_cast<HWND>(target_hwnd);
  if (!IsWindow(hwnd) || IsIconic(hwnd)) return out;
  RECT rc{};
  if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
    if (!GetWindowRect(hwnd, &rc)) return out;
  }
  const double w = static_cast<double>(rc.right - rc.left);
  const double h = static_cast<double>(rc.bottom - rc.top);
  if (w < 8.0 || h < 8.0) return out;
  const double nx = (px - static_cast<double>(rc.left)) / w;
  const double ny = (py - static_cast<double>(rc.top)) / h;
  if (nx < -0.05 || nx > 1.05 || ny < -0.05 || ny > 1.05) return out;
  out.visible = true;
  out.norm_x = std::clamp(nx, 0.0, 1.0);
  out.norm_y = std::clamp(ny, 0.0, 1.0);
  out.angle_rad = static_cast<float>(ang);
  out.reduced_motion = impl_->isReducedMotion();
  return out;
}

void CuaVirtualPointer::clearSession(std::string_view session_id) {
  const std::string owner = normalizeOwner(session_id);
  impl_->resetCastPointer(owner);
  impl_->enqueue({Impl::CmdKind::ClearSession, owner});
}

void CuaVirtualPointer::fadeOut() {
  impl_->resetCastPointer();
  impl_->enqueue({Impl::CmdKind::FadeAll});
}

void CuaVirtualPointer::hideImmediate() {
  impl_->resetCastPointer();
  impl_->enqueue({Impl::CmdKind::HideAll});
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
void CuaVirtualPointer::triggerClickRipple(std::string_view, uintptr_t, int, int, int, int) {}
void CuaVirtualPointer::snapPose(std::string_view, uintptr_t, int, int) {}
CuaCastPointerSnapshot CuaVirtualPointer::queryCastPointer(uintptr_t) const { return {}; }
void CuaVirtualPointer::clearSession(std::string_view) {}
void CuaVirtualPointer::fadeOut() {}
void CuaVirtualPointer::hideImmediate() {}
void CuaVirtualPointer::shutdown() {}

#endif

}  // namespace dsh::plugin::cua
