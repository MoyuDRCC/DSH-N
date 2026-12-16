#include "ui/views/shell/browser_visual_overlay.h"

#include "base/utf.h"
#include "el/ui.h"
#include "ui/theme/motion_primitives.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>

namespace dsh::ui {

namespace {

constexpr int64_t kBrowserBorderHoldMs = 30'000;
constexpr int64_t kBrowserPointerHoldMs = 20'000;
constexpr int64_t kScanDurationMs = 520;
constexpr int64_t kScrollFxDurationMs = 540;
constexpr int64_t kKeyHudDurationMs = 880;
constexpr int64_t kStatusHoldMs = 4'500;
constexpr double kMaxBrowserFlightSec = 0.42;
constexpr float kInvSqrt2 = 0.70710678f;
constexpr float kRadToDeg = 57.2957795f;

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::string normalizeOwner(std::string_view sid) {
  return sid.empty() ? std::string("__default__") : std::string(sid);
}

el::Color rgbaToEl(plugin::visual::RgbaF c, float alpha_mul = 1.f) noexcept {
  const auto ch = [](float v) -> uint32_t {
    return static_cast<uint32_t>(std::lround(plugin::visual::clip01(v) * 255.f));
  };
  return el::Color((ch(c.a * alpha_mul) << 24) | (ch(c.r) << 16) | (ch(c.g) << 8) | ch(c.b));
}

// 将共享核中 4 段精确二次贝塞尔轮廓转为硬件矢量 el::Path（尖端位于局部原点 (0,0)）
const el::Path& sharedPointerPath() {
  static const el::Path kPath = []() {
    el::Path p;
    const auto& quads = plugin::visual::pointerOutlineQuads();
    p.moveTo(quads[0].start.x, quads[0].start.y);
    for (size_t i = 0; i < quads.size(); ++i) {
      const auto& q = quads[i];
      if (i > 0) p.lineTo(q.start.x, q.start.y);
      // 二次贝塞尔精确升阶为三次贝塞尔：C1 = P0 + 2/3*(Q - P0), C2 = P2 + 2/3*(Q - P2)
      const float c1x = q.start.x + (2.f / 3.f) * (q.ctrl.x - q.start.x);
      const float c1y = q.start.y + (2.f / 3.f) * (q.ctrl.y - q.start.y);
      const float c2x = q.end.x + (2.f / 3.f) * (q.ctrl.x - q.end.x);
      const float c2y = q.end.y + (2.f / 3.f) * (q.ctrl.y - q.end.y);
      p.cubicTo(c1x, c1y, c2x, c2y, q.end.x, q.end.y);
    }
    p.close();
    return p;
  }();
  return kPath;
}

std::wstring formatActionTitle(plugin::BrowserVisualAction act, const std::wstring& label, bool english) {
  std::wstring verb;
  switch (act) {
    case plugin::BrowserVisualAction::Navigate:
      verb = english ? L"Navigating" : L"正在打开";
      break;
    case plugin::BrowserVisualAction::Snapshot:
      verb = english ? L"Reading page" : L"读取页面结构";
      break;
    case plugin::BrowserVisualAction::Click:
      verb = english ? L"Clicking" : L"点击";
      break;
    case plugin::BrowserVisualAction::Type:
      verb = english ? L"Typing" : L"输入";
      break;
    case plugin::BrowserVisualAction::PressKey:
      verb = english ? L"Key" : L"按键";
      break;
    case plugin::BrowserVisualAction::Scroll:
      verb = english ? L"Scrolling" : L"滚动页面";
      break;
    case plugin::BrowserVisualAction::Wait:
      verb = english ? L"Waiting" : L"等待元素";
      break;
    case plugin::BrowserVisualAction::Eval:
      verb = english ? L"Running script" : L"执行脚本";
      break;
  }
  if (label.empty()) return verb;
  return verb + L" · " + label;
}

// 硬件矢量绘制视口钴蓝流光边框（对齐 BorderColor.h 配色、四角柔光与 1.3s 双向扫光入场）
void drawViewportGlowBorder(el::Canvas& cv,
                            const el::Rect& r,
                            float entrance_sec,
                            float master_alpha,
                            bool animated,
                            float corner_radius) {
  using namespace plugin::visual;
  if (master_alpha <= 0.01f || r.w < 24.f || r.h < 24.f) return;

  const float sec = animated ? std::min(kBorderEntranceSec, std::max(0.f, entrance_sec)) : kBorderEntranceSec;
  const bool settled = (sec >= kBorderEntranceSec);
  const float progress = settled ? 0.5f : borderProgress(sec);
  const float spread = std::max(0.f, progress - 0.25f);
  const float stroke_vis = settled ? 1.f : smoothStep(0.f, 0.05f, sec);
  const float glow_vis = settled ? 1.f : smoothStep(0.f, 0.25f, spread);

  const el::Color col_base = rgbaToEl(kBorderBase);
  const el::Color col_mid = rgbaToEl(kBorderMid);
  const el::Color col_accent = rgbaToEl(kBorderAccent);

  // 1. 四边多层内发光（模拟 BorderColor.h 的 12px / 24px 柔光带，零 CPU 光栅化）
  const float bloom_alpha = master_alpha * (0.28f + 0.72f * glow_vis);
  if (bloom_alpha > 0.01f) {
    const float band = std::min({26.f, r.w * 0.22f, r.h * 0.22f});
    const el::Color edge_mid = col_mid.withAlpha(0.24f * bloom_alpha);
    const el::Color edge_base = col_base.withAlpha(0.11f * bloom_alpha);
    const el::Color clear = col_base.withAlpha(0.f);

    auto drawEdgeGlow = [&](const el::Rect& er, el::Point p0, el::Point p1) {
      el::LinearGradient g;
      g.start = p0;
      g.end = p1;
      g.stops[0] = {0.f, edge_mid};
      g.stops[1] = {0.42f, edge_base};
      g.stops[2] = {1.f, clear};
      g.count = 3;
      cv.fillRectGradient(er, g);
    };
    drawEdgeGlow({r.x, r.y, r.w, band}, {r.x, r.y}, {r.x, r.y + band});
    drawEdgeGlow({r.x, r.bottom() - band, r.w, band}, {r.x, r.bottom()}, {r.x, r.bottom() - band});
    drawEdgeGlow({r.x, r.y, band, r.h}, {r.x, r.y}, {r.x + band, r.y});
    drawEdgeGlow({r.right() - band, r.y, band, r.h}, {r.right(), r.y}, {r.right() - band, r.y});
  }

  // 2. 四角微光高光（对齐 BorderColor.h sheen 左上/右下主光源）
  if (bloom_alpha > 0.02f) {
    const float corner_s = std::min({72.f, r.w * 0.35f, r.h * 0.35f});
    el::LinearGradient tl;
    tl.start = {r.x, r.y};
    tl.end = {r.x + corner_s, r.y + corner_s};
    tl.stops[0] = {0.f, col_accent.withAlpha(0.22f * bloom_alpha)};
    tl.stops[1] = {0.5f, col_mid.withAlpha(0.06f * bloom_alpha)};
    tl.stops[2] = {1.f, col_base.withAlpha(0.f)};
    tl.count = 3;
    cv.fillRectGradient({r.x, r.y, corner_s, corner_s}, tl);

    el::LinearGradient br;
    br.start = {r.right(), r.bottom()};
    br.end = {r.right() - corner_s, r.bottom() - corner_s};
    br.stops[0] = {0.f, col_accent.withAlpha(0.20f * bloom_alpha)};
    br.stops[1] = {0.5f, col_mid.withAlpha(0.05f * bloom_alpha)};
    br.stops[2] = {1.f, col_base.withAlpha(0.f)};
    br.count = 3;
    cv.fillRectGradient({r.right() - corner_s, r.bottom() - corner_s, corner_s, corner_s}, br);
  }

  // 3. 外缘渐变描边（入场期从左右中点向顶底中心合拢，稳态呈对角线钴蓝流光）
  if (stroke_vis > 0.01f) {
    const float sa = master_alpha * stroke_vis;
    el::LinearGradient rim;
    rim.start = {r.x, r.y};
    rim.end = {r.right(), r.bottom()};
    rim.stops[0] = {0.f, col_accent.withAlpha(0.86f * sa)};
    rim.stops[1] = {0.35f, col_mid.withAlpha(0.68f * sa)};
    rim.stops[2] = {0.68f, col_base.withAlpha(0.56f * sa)};
    rim.stops[3] = {1.f, col_accent.withAlpha(0.82f * sa)};
    rim.count = 4;

    if (settled || progress >= 0.25f) {
      const float rim_rad = std::max(2.f, corner_radius - 1.25f);
      cv.strokeRoundRectGradient(r.inset(1.25f), rim_rad, rim, 2.5f);
    } else {
      // 入场前 0.65s：描边沿左右两侧向四角和顶底中心推进
      const float frac = clip01(progress / 0.25f);
      const float side_h = r.h * 0.5f * std::min(1.f, frac * 1.45f);
      const float top_w = r.w * 0.5f * clip01((frac - 0.35f) / 0.65f);
      const float cy = r.y + r.h * 0.5f;
      const el::Color lc = col_accent.withAlpha(0.88f * sa);
      cv.drawLine({r.x + 1.25f, cy - side_h}, {r.x + 1.25f, cy + side_h}, lc, 2.5f);
      cv.drawLine({r.right() - 1.25f, cy - side_h}, {r.right() - 1.25f, cy + side_h}, lc, 2.5f);
      if (top_w > 1.f) {
        cv.drawLine({r.x, r.y + 1.25f}, {r.x + top_w, r.y + 1.25f}, lc, 2.5f);
        cv.drawLine({r.right() - top_w, r.y + 1.25f}, {r.right(), r.y + 1.25f}, lc, 2.5f);
        cv.drawLine({r.x, r.bottom() - 1.25f}, {r.x + top_w, r.bottom() - 1.25f}, lc, 2.5f);
        cv.drawLine({r.right() - top_w, r.bottom() - 1.25f}, {r.right(), r.bottom() - 1.25f}, lc, 2.5f);
      }
    }

    // 入场脉冲高光前沿（surge）：0.55s ~ 1.85s 之间一圈柔亮微光轻闪
    if (!settled && sec > 0.45f && sec < 1.95f) {
      const float u = clip01((sec - 0.45f) / 1.5f);
      const float pulse = smoothStep(0.f, 0.22f, u) * (1.f - smoothStep(0.35f, 1.f, u));
      if (pulse > 0.01f) {
        const float surge_rad = std::max(2.f, corner_radius - 2.5f);
        cv.strokeRoundRect(r.inset(2.5f), surge_rad, col_accent.withAlpha(0.38f * pulse * master_alpha), 5.f);
      }
    }
  }
}

// 硬件矢量绘制目标 DOM 元素高亮框（圆角柔光 + 轻微入场缩放；按舞台缩放系数精确映射）
void drawElementSpotlight(el::Canvas& cv,
                          const el::Rect& vp,
                          float display_scale,
                          const BrowserSpotlightFx& sp,
                          int64_t now_ms,
                          bool animated) {
  if (sp.start_ms <= 0 || sp.w <= 1.f || sp.h <= 1.f) return;
  const int64_t elapsed = now_ms - sp.start_ms;
  if (elapsed < 0 || elapsed >= sp.duration_ms) return;
  const float u = static_cast<float>(elapsed) / static_cast<float>(std::max<int64_t>(1, sp.duration_ms));
  const float fade_in = animated ? plugin::visual::smoothStep(0.f, 0.14f, u) : 1.f;
  const float fade_out = 1.f - plugin::visual::smoothStep(0.55f, 1.f, u);
  const float alpha = fade_in * fade_out;
  if (alpha <= 0.01f) return;

  const float pad = animated ? (3.5f + 4.f * (1.f - fade_in)) : 3.f;
  el::Rect box{
      vp.x + sp.x * display_scale - pad,
      vp.y + sp.y * display_scale - pad,
      sp.w * display_scale + pad * 2.f,
      sp.h * display_scale + pad * 2.f,
  };
  box = box.intersect(vp.inset(2.f));
  if (box.w < 4.f || box.h < 4.f) return;

  const float rad = std::min({6.f, box.w * 0.25f, box.h * 0.25f});
  const el::Color accent = rgbaToEl(plugin::visual::kBorderAccent);
  const el::Color mid = rgbaToEl(plugin::visual::kBorderMid);

  // 外层柔光晕 + 浅色填底 + 清晰边框（输入框额外带柔和呼吸描边）
  cv.strokeRoundRect(box.inset(-1.5f), rad + 1.5f, accent.withAlpha(0.24f * alpha), 4.f);
  cv.fillRoundRect(box, rad, accent.withAlpha((sp.is_input ? 0.11f : 0.14f) * alpha));
  cv.strokeRoundRect(box, rad, mid.withAlpha(0.88f * alpha), sp.is_input ? 2.f : 1.75f);
}

// 语义快照雷达扫描光带（自上而下轻扫 520ms）
void drawSnapshotScanSweep(el::Canvas& cv, const el::Rect& vp, int64_t scan_start_ms, int64_t now_ms, bool animated) {
  if (!animated || scan_start_ms <= 0) return;
  const int64_t elapsed = now_ms - scan_start_ms;
  if (elapsed < 0 || elapsed >= kScanDurationMs) return;
  const float u = static_cast<float>(elapsed) / static_cast<float>(kScanDurationMs);
  const float eased = 1.f - std::pow(1.f - u, 2.2f);
  const float env = plugin::visual::smoothStep(0.f, 0.12f, u) * (1.f - plugin::visual::smoothStep(0.75f, 1.f, u));
  const float band_h = std::clamp(vp.h * 0.22f, 48.f, 128.f);
  const float head_y = vp.y + eased * (vp.h + band_h * 0.4f);

  const el::Color accent = rgbaToEl(plugin::visual::kBorderAccent);
  const el::Rect band_r{vp.x, head_y - band_h, vp.w, band_h};
  el::LinearGradient grad;
  grad.start = {vp.x, band_r.y};
  grad.end = {vp.x, band_r.bottom()};
  grad.stops[0] = {0.f, accent.withAlpha(0.f)};
  grad.stops[1] = {0.72f, accent.withAlpha(0.08f * env)};
  grad.stops[2] = {0.96f, accent.withAlpha(0.22f * env)};
  grad.stops[3] = {1.f, el::Color::rgb(0xE6F3FFu).withAlpha(0.45f * env)};
  grad.count = 4;
  cv.fillRectGradient(band_r, grad);
  cv.drawLine({vp.x, head_y}, {vp.right(), head_y}, el::Color::rgb(0xB8DCFFu).withAlpha(0.62f * env), 1.5f);
}

// 滚动方向微流向指示（双 chevron 波纹沿滚动方向轻推）
void drawScrollIndicator(el::Canvas& cv,
                         const el::Rect& vp,
                         float display_scale,
                         const BrowserScrollFx& sf,
                         int64_t now_ms,
                         bool animated) {
  if (sf.start_ms <= 0) return;
  const int64_t elapsed = now_ms - sf.start_ms;
  if (elapsed < 0 || elapsed >= kScrollFxDurationMs) return;
  const float u = static_cast<float>(elapsed) / static_cast<float>(kScrollFxDurationMs);
  const float alpha = plugin::visual::smoothStep(0.f, 0.15f, u) * (1.f - plugin::visual::smoothStep(0.45f, 1.f, u));
  if (alpha <= 0.01f) return;

  const float len = std::hypot(sf.dx, sf.dy);
  if (len < 1e-3f) return;
  const float nx = sf.dx / len;
  const float ny = sf.dy / len;
  const float px = -ny;
  const float py = nx;
  const float pad_x = std::min(28.f, vp.w * 0.5f);
  const float pad_y = std::min(28.f, vp.h * 0.5f);
  const float lo_x = vp.x + pad_x;
  const float hi_x = std::max(lo_x, vp.right() - pad_x);
  const float lo_y = vp.y + pad_y;
  const float hi_y = std::max(lo_y, vp.bottom() - pad_y);
  const float cx = std::clamp(vp.x + sf.x * display_scale, lo_x, hi_x);
  const float cy = std::clamp(vp.y + sf.y * display_scale, lo_y, hi_y);
  const float travel = animated ? (u * 18.f) : 0.f;

  const el::Color col = rgbaToEl(plugin::visual::kBorderAccent).withAlpha(0.85f * alpha);
  cv.fillEllipse({cx - 16.f, cy - 16.f, 32.f, 32.f}, rgbaToEl(plugin::visual::kBorderBase).withAlpha(0.16f * alpha));
  for (int i = 0; i < 2; ++i) {
    const float off = travel + static_cast<float>(i) * 7.f - 6.f;
    const float hx = cx + nx * off;
    const float hy = cy + ny * off;
    const float a_mul = (i == 0) ? 0.65f : 1.f;
    const el::Point tip{hx + nx * 5.f, hy + ny * 5.f};
    const el::Point wing1{hx - nx * 2.f + px * 6.f, hy - ny * 2.f + py * 6.f};
    const el::Point wing2{hx - nx * 2.f - px * 6.f, hy - ny * 2.f - py * 6.f};
    cv.drawLine(wing1, tip, col.scaleAlpha(a_mul), 2.f);
    cv.drawLine(wing2, tip, col.scaleAlpha(a_mul), 2.f);
  }
}

// 底部居中快捷键毛玻璃胶囊（如 Enter / Ctrl + A）
void drawKeyHudPill(el::Canvas& cv, const el::Rect& vp, const BrowserKeyHudFx& hud, int64_t now_ms, bool animated) {
  if (hud.start_ms <= 0 || hud.text.empty()) return;
  const int64_t elapsed = now_ms - hud.start_ms;
  if (elapsed < 0 || elapsed >= kKeyHudDurationMs) return;
  el::TextShaper* shaper = el::shaperOrNull();
  if (!shaper) return;

  const float u = static_cast<float>(elapsed) / static_cast<float>(kKeyHudDurationMs);
  const float fade_in = animated ? plugin::visual::smoothStep(0.f, 0.12f, u) : 1.f;
  const float fade_out = 1.f - plugin::visual::smoothStep(0.68f, 1.f, u);
  const float alpha = fade_in * fade_out;
  if (alpha <= 0.01f) return;

  el::FontSpec font;
  font.size = 12.f;
  font.weight = 600;
  const el::TextLayout* tl = shaper->layout(hud.text, font, std::max(80.f, vp.w - 48.f), false, true);
  if (!tl) return;

  const float pw = tl->width() + 24.f;
  const float ph = 28.f;
  const float lift = animated ? ((1.f - fade_in) * 8.f - plugin::visual::smoothStep(0.68f, 1.f, u) * 6.f) : 0.f;
  const el::Rect pill{vp.x + (vp.w - pw) * 0.5f, vp.bottom() - ph - 18.f + lift, pw, ph};

  cv.fillRoundRect(pill, 14.f, el::Color::argbV(212, 0x0F172Au).scaleAlpha(alpha));
  cv.strokeRoundRect(pill, 14.f, rgbaToEl(plugin::visual::kBorderAccent).withAlpha(0.55f * alpha), 1.f);
  cv.drawText(*tl, {pill.x + 12.f, pill.y + (ph - tl->height()) * 0.5f},
              el::Color::rgb(0xF0F6FFu).withAlpha(alpha));
}

// 右上角微型“AI 操控中”实时状态胶囊（完全点击穿透）
void drawTopStatusPill(el::Canvas& cv,
                       const el::Rect& vp,
                       const std::wstring& text,
                       int64_t now_ms,
                       float alpha,
                       bool animated) {
  if (text.empty() || alpha <= 0.02f || vp.w < 160.f) return;
  el::TextShaper* shaper = el::shaperOrNull();
  if (!shaper) return;

  el::FontSpec font;
  font.size = 11.5f;
  font.weight = 500;
  const float max_tw = std::clamp(vp.w * 0.55f, 80.f, 240.f);
  const el::TextLayout* tl = shaper->layout(text, font, max_tw, false, true);
  if (!tl) return;

  const float pw = tl->width() + 30.f;
  const float ph = 24.f;
  const el::Rect pill{vp.right() - pw - 12.f, vp.y + 10.f, pw, ph};

  cv.fillRoundRect(pill, 12.f, el::Color::argbV(204, 0x0F172Au).scaleAlpha(alpha));
  cv.strokeRoundRect(pill, 12.f, rgbaToEl(plugin::visual::kBorderAccent).withAlpha(0.50f * alpha), 1.f);

  // 动态钴蓝脉冲圆点
  const float pulse = animated ? (0.5f + 0.5f * std::sin(static_cast<float>(now_ms) * 0.006f)) : 0.75f;
  const float dx = pill.x + 11.f;
  const float dy = pill.y + ph * 0.5f;
  const float halo_r = 4.f + 2.5f * pulse;
  cv.fillEllipse({dx - halo_r, dy - halo_r, halo_r * 2.f, halo_r * 2.f},
                 rgbaToEl(plugin::visual::kBorderAccent).withAlpha(0.28f * pulse * alpha));
  cv.fillEllipse({dx - 3.f, dy - 3.f, 6.f, 6.f}, rgbaToEl(plugin::visual::kBorderAccent).withAlpha(alpha));

  cv.drawText(*tl, {pill.x + 20.f, pill.y + (ph - tl->height()) * 0.5f},
              el::Color::rgb(0xEAF2FFu).withAlpha(alpha));
}

// 硬件矢量绘制原地扩散涟漪 + 物理虚拟鼠标指针（100% 复刻 FeedbackPointer.cs 变换链与高光扫过）
void drawRipplesAndPointer(el::Canvas& cv,
                           const el::Rect& vp,
                           float display_scale,
                           float tip_x,
                           float tip_y,
                           float angle_rad,
                           float axial,
                           const plugin::visual::PointerPressSample& press,
                           bool still_pressed,
                           const plugin::visual::PointerAuraPose& aura_pose,
                           const std::vector<BrowserRippleFx>& ripples,
                           int64_t now_ms,
                           float pointer_alpha,
                           bool animated) {
  using namespace plugin::visual;
  const int64_t ripple_ms = static_cast<int64_t>(kPointerRippleSec * 1000.f);

  // 1. 先画留在原地的点击涟漪（置于指针下方）
  for (const auto& rp : ripples) {
    if (now_ms < rp.start_ms) continue;
    const float cx = vp.x + rp.x * display_scale;
    const float cy = vp.y + rp.y * display_scale;
    const el::Color ring_col = rp.secondary_tint ? el::Color::rgb(0x9E7CEBu) : el::Color::rgb(0x4E85D3u);
    const el::Color soft_col = rp.secondary_tint ? el::Color::rgb(0xC6B2F8u) : el::Color::rgb(0x8EBFF8u);
    const el::Color fill_col = rp.secondary_tint ? el::Color::rgb(0xB496F5u) : el::Color::rgb(0x6AA3E9u);

    if (rp.static_still || !animated) {
      if (now_ms - rp.start_ms >= kPointerStillClickMs) continue;
      constexpr float kR = 15.5f;
      const el::Rect cr{cx - kR, cy - kR, kR * 2.f, kR * 2.f};
      cv.fillEllipse(cr, fill_col.withAlpha(0.08f));
      cv.strokeRoundRect(cr, kR, soft_col.withAlpha(0.16f), 3.4f);
      cv.strokeRoundRect(cr, kR, ring_col.withAlpha(0.46f), 1.3f);
    } else {
      const int64_t elp = now_ms - rp.start_ms;
      if (elp >= ripple_ms) continue;
      const float u = static_cast<float>(elp) / static_cast<float>(ripple_ms);
      const auto s = evalPointerRipple(u, rp.size_scale);
      const el::Rect cr{cx - s.radius, cy - s.radius, s.radius * 2.f, s.radius * 2.f};
      if (s.fill_alpha > 0.01f) {
        cv.fillEllipse(cr, fill_col.withAlpha(0.12f * s.fill_alpha));
      }
      if (s.ring_alpha > 0.01f) {
        cv.strokeRoundRect(cr, s.radius, soft_col.withAlpha(0.18f * s.ring_alpha), 3.4f);
        cv.strokeRoundRect(cr, s.radius, ring_col.withAlpha(0.56f * s.ring_alpha), 1.35f);
      }
    }
  }

  if (pointer_alpha <= 0.01f) return;
  const float px = vp.x + tip_x * display_scale;
  const float py = vp.y + tip_y * display_scale;

  // 2. 光标背后三层高斯柔化呼吸光晕（借助硬件 drawShadow 真实高斯模糊，消除浅色网页上的硬椭圆边缘）
  {
    const float ab = animated ? aura_pose.breathe_scale : 1.f;
    const float aura_a = (still_pressed ? 0.54f : 0.415f) * pointer_alpha;
    auto drawSoftAura = [&](float ox, float oy, float rx, float ry, float blur, el::Color col, float a) {
      const float cx = px + 8.5f + ox;
      const float cy = py + 9.0f + oy;
      const float sx = rx * ab;
      const float sy = ry * ab;
      const el::Rect ar{cx - sx, cy - sy, sx * 2.f, sy * 2.f};
      cv.drawShadow(ar, std::min(sx, sy), blur, 0.f, 0.f, col.withAlpha(a * aura_a), false);
    };
    drawSoftAura(0.f, 0.f, 12.f, 10.5f, 22.f, el::Color::rgb(0x6AA3E9u), 0.34f);
    drawSoftAura(animated ? aura_pose.drift1_x : 3.1f, -0.5f, 9.f, 8.f, 16.f, el::Color::rgb(0x4E85D3u), 0.42f);
    drawSoftAura(-4.5f, animated ? aura_pose.drift2_y : 4.34f, 6.5f, 6.f, 12.f, el::Color::rgb(0x8EBFF8u), 0.36f);
  }

  // 3. 长按呼吸光环（halo）
  if (animated && press.halo_radius > 0.5f) {
    const float hr = press.halo_radius;
    const el::Rect hrect{px - hr, py - hr, hr * 2.f, hr * 2.f};
    cv.fillEllipse(hrect, el::Color::rgb(0x6AA3E9u).withAlpha((20.f / 255.f) * pointer_alpha));
    cv.strokeRoundRect(hrect, hr, el::Color::rgb(0x4E85D3u).withAlpha((82.f / 255.f) * pointer_alpha), 1.25f);
  }

  // 4. 精确复刻 FeedbackPointer.cs 组合变换链：
  //    Rotate(-45°) -> Scale(axial, 1) -> Rotate(45°) -> Scale(press) -> Rotate(angle) -> Translate(dip) -> Translate(tip)
  const float eff_axial = std::clamp(animated ? axial : 1.f, 0.6f, 1.55f);
  const float eff_scale = std::clamp(still_pressed ? 0.89f : (animated ? press.scale : 1.f), 0.72f, 1.15f);
  const float eff_angle_deg = animated ? (angle_rad * kRadToDeg) : 0.f;
  const float dip_xy = (still_pressed ? 0.85f : (animated ? press.dip : 0.f)) * kInvSqrt2;

  const el::Mat3x2 xform =
      el::Mat3x2::rotateAbout(-45.f, {0.f, 0.f}) *
      el::Mat3x2::scaleAbout(eff_axial, 1.f, {0.f, 0.f}) *
      el::Mat3x2::rotateAbout(45.f, {0.f, 0.f}) *
      el::Mat3x2::scaleAbout(eff_scale, eff_scale, {0.f, 0.f}) *
      el::Mat3x2::rotateAbout(eff_angle_deg, {0.f, 0.f}) *
      el::Mat3x2::translate(px + dip_xy, py + dip_xy);

  const el::Path& arrow = sharedPointerPath();
  cv.pushTransform(xform);

  // 微投影
  cv.pushTransform(el::Mat3x2::translate(0.f, 0.9f));
  cv.fillPath(arrow, el::Color::rgb(0x050E23u).withAlpha(0.20f * pointer_alpha));
  cv.popTransform();

  // 柔白描边（对齐 2.8 * 0.525 艺术缩放后外露 ~1px 精细白边）+ 钴蓝主体渐变填充
  const el::Color rim_col = still_pressed ? el::Color::rgb(0xFFFFFFu) : el::Color::rgb(0xF0F6FFu);
  cv.strokePath(arrow, rim_col.withAlpha(0.98f * pointer_alpha), 2.0f);

  el::LinearGradient fill_grad;
  fill_grad.start = {0.5f, 0.5f};
  fill_grad.end = {14.8f, 17.4f};
  fill_grad.stops[0] = {0.f, (still_pressed ? el::Color::rgb(0x2F64BDu) : el::Color::rgb(0x2855A1u)).withAlpha(pointer_alpha)};
  fill_grad.stops[1] = {0.6f, (still_pressed ? el::Color::rgb(0x4386E5u) : el::Color::rgb(0x3972CBu)).withAlpha(pointer_alpha)};
  fill_grad.stops[2] = {1.f, (still_pressed ? el::Color::rgb(0x71B1FFu) : el::Color::rgb(0x6096E4u)).withAlpha(pointer_alpha)};
  fill_grad.count = 3;
  cv.fillPathGradient(arrow, fill_grad);

  // 点击按压冰蓝斜向高光扫过（glint）或减动闪光
  if (still_pressed) {
    el::LinearGradient fl;
    fl.start = {0.f, 0.f};
    fl.end = {13.6f, 13.6f};
    fl.stops[0] = {0.f, el::Color::rgb(0xE6F3FFu).withAlpha(0.36f * pointer_alpha)};
    fl.stops[1] = {0.55f, el::Color::rgb(0xB8DCFFu).withAlpha(0.28f * pointer_alpha)};
    fl.stops[2] = {1.f, el::Color::rgb(0x9CCBFFu).withAlpha(0.16f * pointer_alpha)};
    fl.count = 3;
    cv.fillPathGradient(arrow, fl);
  } else if (animated && press.glow_opacity > 0.01f) {
    const float c = press.glow_center * 14.f;
    const float b = press.glow_band * 14.f;
    const float ga = press.glow_opacity * pointer_alpha;
    el::LinearGradient sheen;
    sheen.start = {c - b, c - b};
    sheen.end = {c + b, c + b};
    sheen.stops[0] = {0.f, el::Color::rgb(0x9CCBFFu).withAlpha(0.f)};
    sheen.stops[1] = {0.5f, el::Color::rgb(0xE6F3FFu).withAlpha(ga)};
    sheen.stops[2] = {1.f, el::Color::rgb(0x9CCBFFu).withAlpha(0.f)};
    sheen.count = 3;
    cv.fillPathGradient(arrow, sheen);
  }

  cv.popTransform();
}

}  // namespace

int64_t applyBrowserVisualCue(BrowserVisualState& st,
                              std::string_view session_id,
                              const plugin::BrowserVisualCue& cue,
                              double zoom_factor,
                              bool viewport_visible,
                              bool reduced_motion) {
  const int64_t now = steadyNowMs();
  const std::string owner = normalizeOwner(session_id);
  const float zoom = static_cast<float>(std::clamp(zoom_factor, 0.25, 5.0));
  const bool animated = !reduced_motion;

  // 点亮或续期视口流光边框（首次点亮记录入场起点，淡出中重燃从冻结帧平滑接续）
  const bool border_was_gone = !st.border_presence.hasOwners() && !st.border_presence.fade_end.has_value();
  if (border_was_gone) {
    st.border_appear_ms = now;
    st.border_was_fading = false;
  } else if (st.border_was_fading) {
    st.border_appear_ms = now - static_cast<int64_t>(st.border_frozen_sec * 1000.f);
    st.border_was_fading = false;
  }
  st.border_presence.hold(owner, now + kBrowserBorderHoldMs);

  // 更新状态胶囊语义文案
  st.last_action = cue.action;
  st.status_label = utf::utf8ToWide(cue.label);
  st.status_until_ms = now + kStatusHoldMs;

  if (cue.action == plugin::BrowserVisualAction::Navigate || cue.action == plugin::BrowserVisualAction::Scroll) {
    st.spotlight.start_ms = 0;  // 页面跳转或滚动时立即撤除旧高亮框，避免错位
  }

  if (cue.action == plugin::BrowserVisualAction::Snapshot) {
    st.scan_start_ms = now;
  } else if (cue.action == plugin::BrowserVisualAction::PressKey && !cue.label.empty()) {
    st.key_hud.text = utf::utf8ToWide(cue.label);
    st.key_hud.start_ms = now;
  } else if (cue.action == plugin::BrowserVisualAction::Scroll) {
    st.scroll_fx.x = static_cast<float>(cue.x) * zoom;
    st.scroll_fx.y = static_cast<float>(cue.y) * zoom;
    st.scroll_fx.dx = static_cast<float>(cue.scroll_dx);
    st.scroll_fx.dy = static_cast<float>(cue.scroll_dy);
    st.scroll_fx.start_ms = now;
  }

  if (cue.has_rect && cue.rect_w > 0.5 && cue.rect_h > 0.5) {
    st.spotlight.x = static_cast<float>(cue.rect_x) * zoom;
    st.spotlight.y = static_cast<float>(cue.rect_y) * zoom;
    st.spotlight.w = static_cast<float>(cue.rect_w) * zoom;
    st.spotlight.h = static_cast<float>(cue.rect_h) * zoom;
    st.spotlight.start_ms = now;
    st.spotlight.duration_ms = (cue.action == plugin::BrowserVisualAction::Type) ? 1'200 : 780;
    st.spotlight.is_input = (cue.action == plugin::BrowserVisualAction::Type);
  }

  int64_t wait_ms = 0;
  if (cue.has_point) {
    const float tx = static_cast<float>(cue.x) * zoom;
    const float ty = static_cast<float>(cue.y) * zoom;
    if (st.aura_epoch_ms == 0) st.aura_epoch_ms = now;
    st.pointer_presence.hold(owner, now + kBrowserPointerHoldMs);

    // 读取指针当前即时位置与姿态，确保连续动作无跳变
    float from_x = tx;
    float from_y = ty;
    double init_angle = 0.0, init_spin = 0.0, init_axial = 1.0;
    if (st.has_pointer_pos) {
      if (!st.trajectory.empty() && st.flight_dur_sec > 0.0) {
        const double elp = static_cast<double>(now - st.flight_start_ms) * 0.001;
        const auto cur = plugin::visual::samplePointerTrajectory(st.trajectory, elp);
        from_x = static_cast<float>(cur.x);
        from_y = static_cast<float>(cur.y);
        init_angle = cur.angle;
        init_spin = cur.spin;
        init_axial = cur.axial;
      } else {
        from_x = st.cur_x;
        from_y = st.cur_y;
        init_angle = st.cur_angle;
        init_spin = st.cur_spin;
        init_axial = st.cur_axial;
      }
    } else {
      st.has_pointer_pos = true;
    }

    const double dist = std::hypot(static_cast<double>(tx - from_x), static_cast<double>(ty - from_y));
    const double dur_sec = (animated && viewport_visible)
                               ? plugin::visual::pointerDurationSec(dist, 0, kMaxBrowserFlightSec)
                               : 0.0;
    st.cur_x = tx;
    st.cur_y = ty;

    if (dur_sec > 0.01) {
      st.trajectory = plugin::visual::simulatePointerTrajectory(
          from_x, from_y, tx, ty, dur_sec, init_angle, init_spin, init_axial);
      st.flight_start_ms = now;
      st.flight_dur_sec = dur_sec;
    } else {
      st.trajectory.clear();
      st.flight_dur_sec = 0.0;
      st.cur_angle = 0.0;
      st.cur_spin = 0.0;
      st.cur_axial = 1.0;
    }

    const int64_t arrive_ms = now + static_cast<int64_t>(std::llround(dur_sec * 1000.0));
    const bool is_click_like =
        (cue.action == plugin::BrowserVisualAction::Click || cue.action == plugin::BrowserVisualAction::Type);
    if (is_click_like) {
      const bool secondary = (!cue.button.empty() && cue.button != "left");
      const int clicks = std::max(1, cue.click_count);
      st.press_start_ms = arrive_ms;
      st.press_clicks = clicks;
      st.press_still = !animated;
      st.press_secondary = secondary;
      if (!animated) {
        st.ripples.clear();
        st.ripples.push_back({tx, ty, arrive_ms, 1.f, true, secondary});
      } else {
        // 对齐原版 Contacts：到达后 75ms 按压触底瞬间爆发涟漪；双击 193.5ms 触发 1.25x 第二圈
        st.ripples.push_back({tx, ty, arrive_ms + 75, 1.f, false, secondary});
        if (clicks >= 2) {
          st.ripples.push_back({tx, ty, arrive_ms + 193, 1.25f, false, secondary});
        }
        // 清理过期涟漪并防止极端连点堆积
        if (st.ripples.size() > 8) {
          st.ripples.erase(st.ripples.begin(), st.ripples.begin() + static_cast<ptrdiff_t>(st.ripples.size() - 8));
        }
      }
      if (cue.wait_for_flight && viewport_visible && animated) {
        // 同步等待指针抵达并按压触底瞬间再派发真实 CDP 点击，实现眼见手到
        wait_ms = std::clamp<int64_t>(static_cast<int64_t>(std::llround(dur_sec * 1000.0)) + 75, 0, 480);
      }
    }
  }

  return wait_ms;
}

void clearBrowserVisualSession(BrowserVisualState& st, std::string_view session_id) {
  const std::string owner = normalizeOwner(session_id);
  st.border_presence.release(owner);
  st.pointer_presence.release(owner);
  st.status_until_ms = std::min(st.status_until_ms, steadyNowMs() + 600);
}

bool hasActiveBrowserVisual(const BrowserVisualState& st) noexcept {
  const int64_t now = steadyNowMs();
  const bool animated = !el::isReducedMotion();
  if (st.border_presence.peek(now, animated).stage != plugin::visual::PresenceStage::Gone) return true;
  if (st.pointer_presence.peek(now, animated).stage != plugin::visual::PresenceStage::Gone) return true;
  if (st.scan_start_ms > 0 && now - st.scan_start_ms < kScanDurationMs) return true;
  if (st.spotlight.start_ms > 0 && now - st.spotlight.start_ms < st.spotlight.duration_ms) return true;
  if (st.scroll_fx.start_ms > 0 && now - st.scroll_fx.start_ms < kScrollFxDurationMs) return true;
  if (st.key_hud.start_ms > 0 && now - st.key_hud.start_ms < kKeyHudDurationMs) return true;
  return !st.ripples.empty();
}

void renderBrowserVisualOverlay(const std::shared_ptr<BrowserVisualState>& st,
                                bool english,
                                el::WebViewVirtualViewport virtual_vp,
                                float corner_radius) {
  if (!st || !hasActiveBrowserVisual(*st)) return;
  auto tick = usePaintTick();
  el::ui::PaintBoxProps pb;
  pb.measure = [](const el::Constraints& c) -> el::Size {
    return {c.availableWidth(), c.availableHeight()};
  };
  pb.paint = [st, tick, english, virtual_vp, corner_radius](el::Canvas& cv, const el::Rect& r) {
    if (r.w < 24.f || r.h < 24.f) return;
    const el::WebViewStageLayout stage = el::computeWebViewStageLayout(r, virtual_vp);
    const el::Rect vr = stage.stageDip;
    const float ds = stage.displayScale;
    const int64_t now = steadyNowMs();
    const bool animated = !el::isReducedMotion();
    bool need_fast_tick = false;
    bool need_idle_tick = false;

    // 1. 评估边框归属与淡出冻结帧
    const auto border_phase = st->border_presence.evaluate(now, animated);
    if (border_phase.stage == plugin::visual::PresenceStage::Fading) {
      if (!st->border_was_fading) {
        st->border_frozen_sec =
            animated ? std::min(plugin::visual::kBorderEntranceSec,
                                static_cast<float>(now - st->border_appear_ms) * 0.001f)
                     : plugin::visual::kBorderEntranceSec;
        st->border_was_fading = true;
      }
      need_fast_tick = true;
    } else if (border_phase.stage == plugin::visual::PresenceStage::Shown) {
      st->border_was_fading = false;
    }

    // 仅在需要圆角贴合的流光边框与扫描光带阶段按需启用圆角裁剪，其余高亮与 60fps 指针走零离屏层轴对齐裁剪
    const bool round_clip = (stage.emulated && corner_radius > 0.5f);
    const bool scan_active = (st->scan_start_ms > 0 && now - st->scan_start_ms < kScanDurationMs);
    if (st->scan_start_ms > 0 && !scan_active) st->scan_start_ms = 0;

    if (border_phase.stage == plugin::visual::PresenceStage::Gone) {
      if (st->toolbar_badge_mounted) {
        st->toolbar_badge_mounted = false;
        el::requestCompose();
      }
      if (scan_active) {
        if (round_clip) cv.pushRoundRectClip(vr, el::Corners(corner_radius));
        else cv.pushClip(vr);
        drawSnapshotScanSweep(cv, vr, st->scan_start_ms, now, animated);
        if (animated) need_fast_tick = true;
        cv.popClip();
      }
    } else {
      const float bsec =
          !animated ? plugin::visual::kBorderEntranceSec
                    : (border_phase.stage == plugin::visual::PresenceStage::Fading
                           ? st->border_frozen_sec
                           : std::min(plugin::visual::kBorderEntranceSec,
                                      static_cast<float>(now - st->border_appear_ms) * 0.001f));
      if (animated && border_phase.stage == plugin::visual::PresenceStage::Shown &&
          bsec < plugin::visual::kBorderEntranceSec) {
        need_fast_tick = true;
      }
      if (round_clip) cv.pushRoundRectClip(vr, el::Corners(corner_radius));
      else cv.pushClip(vr);
      drawViewportGlowBorder(cv, vr, bsec, border_phase.opacity, animated, corner_radius);
      if (scan_active) {
        drawSnapshotScanSweep(cv, vr, st->scan_start_ms, now, animated);
        if (animated) need_fast_tick = true;
      }
      cv.popClip();
    }

    // 2. 目标元素高亮框、滚动流向指示、点击涟漪与物理虚拟指针（零离屏层轴对齐裁剪）
    cv.pushClip(vr);

    if (st->spotlight.start_ms > 0) {
      if (now - st->spotlight.start_ms < st->spotlight.duration_ms) {
        drawElementSpotlight(cv, vr, ds, st->spotlight, now, animated);
        need_fast_tick = true;
      } else {
        st->spotlight.start_ms = 0;
      }
    }

    if (st->scroll_fx.start_ms > 0) {
      if (now - st->scroll_fx.start_ms < kScrollFxDurationMs) {
        drawScrollIndicator(cv, vr, ds, st->scroll_fx, now, animated);
        need_fast_tick = true;
      } else {
        st->scroll_fx.start_ms = 0;
      }
    }

    // 3. 清理过期涟漪并评估指针物理轨迹与按压状态
    const int64_t ripple_ms = static_cast<int64_t>(plugin::visual::kPointerRippleSec * 1000.f);
    for (auto it = st->ripples.begin(); it != st->ripples.end();) {
      const int64_t dur = (it->static_still || !animated) ? plugin::visual::kPointerStillClickMs : ripple_ms;
      if (now >= it->start_ms + dur) {
        it = st->ripples.erase(it);
      } else {
        need_fast_tick = true;
        ++it;
      }
    }

    const auto ptr_phase = st->pointer_presence.evaluate(now, animated);
    if (ptr_phase.stage == plugin::visual::PresenceStage::Fading) need_fast_tick = true;

    float tip_x = st->cur_x;
    float tip_y = st->cur_y;
    float angle_rad = 0.f;
    float axial = 1.f;
    if (ptr_phase.stage != plugin::visual::PresenceStage::Gone && st->has_pointer_pos) {
      if (animated && !st->trajectory.empty() && st->flight_dur_sec > 0.0) {
        const double elp = static_cast<double>(now - st->flight_start_ms) * 0.001;
        const auto smp = plugin::visual::samplePointerTrajectory(st->trajectory, elp);
        tip_x = static_cast<float>(smp.x);
        tip_y = static_cast<float>(smp.y);
        angle_rad = static_cast<float>(smp.angle);
        axial = static_cast<float>(smp.axial);
        if (elp < st->trajectory.back().time) {
          need_fast_tick = true;
        } else {
          st->trajectory.clear();
          st->flight_dur_sec = 0.0;
          st->cur_angle = 0.0;
          st->cur_spin = 0.0;
          st->cur_axial = 1.0;
        }
      }

      plugin::visual::PointerPressSample press_s;
      bool still_pressed = false;
      if (st->press_start_ms > 0 && now >= st->press_start_ms) {
        const int64_t elp_ms = now - st->press_start_ms;
        if (st->press_still || !animated) {
          if (elp_ms < plugin::visual::kPointerStillClickMs) {
            still_pressed = true;
            need_fast_tick = true;
          } else {
            st->press_start_ms = 0;
          }
        } else {
          const float dur_sec = plugin::visual::pointerPressDurationSec(st->press_clicks, 0.f);
          const float elp_sec = static_cast<float>(elp_ms) * 0.001f;
          if (elp_sec < dur_sec) {
            press_s = plugin::visual::evalPointerPress(elp_sec, st->press_clicks, 0.f);
            need_fast_tick = true;
          } else {
            st->press_start_ms = 0;
          }
        }
      } else if (st->press_start_ms > now) {
        need_fast_tick = true;
      }

      const double aura_sec = static_cast<double>(now - st->aura_epoch_ms) * 0.001;
      const auto aura_pose = plugin::visual::evalPointerAura(aura_sec);
      drawRipplesAndPointer(cv, vr, ds, tip_x, tip_y, angle_rad, axial, press_s, still_pressed, aura_pose,
                            st->ripples, now, ptr_phase.opacity, animated);
      if (animated && ptr_phase.stage == plugin::visual::PresenceStage::Shown) {
        need_idle_tick = true;
      }
    } else if (!st->ripples.empty()) {
      drawRipplesAndPointer(cv, vr, ds, tip_x, tip_y, 0.f, 1.f, {}, false, {}, st->ripples, now, 0.f, animated);
    }

    cv.popClip();

    // 4. 快捷键胶囊与右上角实时状态胶囊锚定外层容器，确保窄手机或缩放桌面舞台中始终完整可读
    cv.pushClip(r);
    if (st->key_hud.start_ms > 0) {
      if (now - st->key_hud.start_ms < kKeyHudDurationMs) {
        drawKeyHudPill(cv, r, st->key_hud, now, animated);
        need_fast_tick = true;
      } else {
        st->key_hud.start_ms = 0;
      }
    }

    if (border_phase.stage != plugin::visual::PresenceStage::Gone && st->status_until_ms > now) {
      const float rem = static_cast<float>(st->status_until_ms - now);
      const float s_alpha = border_phase.opacity * std::min(1.f, rem / 450.f);
      const std::wstring title = formatActionTitle(st->last_action, st->status_label, english);
      drawTopStatusPill(cv, r, title, now, s_alpha, animated);
      if (animated) need_idle_tick = true;
      if (rem < 500.f) need_fast_tick = true;
    }

    cv.popClip();

    // 活跃动效 60fps，待机呼吸 20fps（对齐原版 FeedbackPointer 降频节能），静默后完全 0Hz 停帧
    if (need_fast_tick) {
      schedulePaintTick(tick, r, 0.f, 1.0 / 60.0);
    } else if (need_idle_tick) {
      schedulePaintTick(tick, r, 0.f, 1.0 / 20.0);
    } else if (border_phase.stage == plugin::visual::PresenceStage::Shown ||
               ptr_phase.stage == plugin::visual::PresenceStage::Shown) {
      // 减动模式或稳态等待超时：按低频检查归属过期以触发淡出
      schedulePaintTick(tick, r, 0.f, 0.5);
    }
  };
  el::ui::PaintBox(pb, el::Mod().fillMaxSize());
}

void renderBrowserToolbarAgentBadge(const std::shared_ptr<BrowserVisualState>& st,
                                    bool english,
                                    bool compact) {
  if (!st) return;
  const int64_t now = steadyNowMs();
  const bool animated = !el::isReducedMotion();
  // DComp 模式下只读 peek 避免与视口 PaintBox 交叉推进状态；HWND 回退无视口叠层时由此处推进过期清理
  const auto phase = compact ? st->border_presence.peek(now, animated) : st->border_presence.evaluate(now, animated);
  if (phase.stage == plugin::visual::PresenceStage::Gone) {
    st->toolbar_badge_mounted = false;
    return;
  }
  st->toolbar_badge_mounted = true;
  const bool active = (phase.stage == plugin::visual::PresenceStage::Shown);
  const el::Color cobalt = rgbaToEl(plugin::visual::kBorderAccent);

  // HWND 回退无视口 PaintBox 驱动时，通过轻量节流绘制钩子在淡出归零瞬间自动收起顶栏徽章
  auto badge_tick = usePaintTick();
  el::ui::Row(
      el::Mod()
          .fixedHeight(22.f)
          .padding(compact ? 6.f : 7.f, 0.f)
          .gapSize(5.f)
          .radius(11.f)
          .background(cobalt.withAlpha((active ? 0.14f : 0.08f) * phase.opacity))
          .border(cobalt.withAlpha((active ? 0.42f : 0.22f) * phase.opacity), 1.f)
          .alignItems(el::Align::Center),
      [&]() {
        if (!compact) {
          el::ui::PaintBoxProps watcher;
          watcher.paint = [st, badge_tick](el::Canvas&, const el::Rect& rr) {
            const auto p = st->border_presence.evaluate(steadyNowMs(), !el::isReducedMotion());
            if (p.stage == plugin::visual::PresenceStage::Gone) {
              if (st->toolbar_badge_mounted) {
                st->toolbar_badge_mounted = false;
                el::requestCompose();
              }
            } else if (p.stage == plugin::visual::PresenceStage::Fading) {
              schedulePaintTick(badge_tick, rr, 0.f, 1.0 / 20.0);
            } else {
              schedulePaintTick(badge_tick, rr, 0.f, 0.4);
            }
          };
          el::ui::PaintBox(watcher, el::Mod().fixedWidth(0.f).fixedHeight(0.f));
        }
        renderStatusPulseDot(6.f, cobalt.withAlpha(phase.opacity), active);
        std::wstring label;
        if (compact) {
          label = L"AI";
        } else {
          label = english ? L"AI Control" : L"AI 操控中";
          if (active && st->status_until_ms > now && !st->status_label.empty()) {
            label = formatActionTitle(st->last_action, st->status_label, english);
            if (label.size() > 18) label = label.substr(0, 17) + L"…";
          }
        }
        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
        tf.size = 11.f;
        tf.weight = compact ? 600 : 500;
        el::ui::TextProps tp;
        tp.content = label;
        tp.fontSpec = &tf;
        tp.color = el::Tk::kColorTextPrimary;
        tp.maxLines = 1;
        el::ui::Text(tp, el::Mod().maxSize(compact ? 24.f : 140.f, 18.f));
      });
}

}  // namespace dsh::ui
