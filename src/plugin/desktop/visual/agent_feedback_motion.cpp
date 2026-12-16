#include "plugin/desktop/visual/agent_feedback_motion.h"

#include <cmath>

namespace dsh::plugin::visual {

namespace {

constexpr double kPi = 3.14159265358979323846;

RgbaF borderLight(float dist_norm, float strength, RgbaF peak, RgbaF middle, RgbaF base) noexcept {
  if (dist_norm >= 1.f) return {0.f, 0.f, 0.f, 0.f};
  if (dist_norm < 0.35f) return rgbaMix(peak * 0.6f, middle * 0.27f, dist_norm / 0.35f) * strength;
  if (dist_norm < 0.72f) return rgbaMix(middle * 0.27f, base * 0.072f, (dist_norm - 0.35f) / 0.37f) * strength;
  return base * (strength * 0.072f * (1.f - dist_norm) / 0.28f);
}

float distPointSegment(float px, float py, float ax, float ay, float bx, float by) noexcept {
  const float abx = bx - ax;
  const float aby = by - ay;
  const float len2 = abx * abx + aby * aby;
  const float t = (len2 > 1e-6f) ? std::clamp(((px - ax) * abx + (py - ay) * aby) / len2, 0.f, 1.f) : 0.f;
  const float dx = px - (ax + t * abx);
  const float dy = py - (ay + t * aby);
  return std::sqrt(dx * dx + dy * dy);
}

// 余弦平滑往返摆动（模拟原版 KeySpline(0.42, 0, 0.58, 1) AutoReverse Forever 呼吸节奏）
float evalSway(double time_sec, float from, float to, double half_period_sec) noexcept {
  if (half_period_sec <= 1e-4) return from;
  const double cycle = std::fmod(std::max(0.0, time_sec), half_period_sec * 2.0);
  const double u = (cycle <= half_period_sec) ? (cycle / half_period_sec) : (2.0 - cycle / half_period_sec);
  const double ease = 0.5 - 0.5 * std::cos(kPi * std::clamp(u, 0.0, 1.0));
  return from + (to - from) * static_cast<float>(ease);
}

// 将 40 单位艺术画板坐标映射到 21px 显示逻辑坐标（严格对齐 FeedbackPointer.cs MatrixTransform(0.525, 0.075)）
constexpr Vec2F mapArtPoint(float ax, float ay) noexcept {
  return {0.525f * ax + 0.075f, 0.525f * ay + 0.075f};
}

}  // namespace

float borderShadow(float depth, float blur) noexcept {
  const float x = std::max(0.f, depth) * 1.41421356f / blur;
  const float t = 1.f / (1.f + 0.3275911f * x);
  const float poly = t * (0.254829592f +
                          t * (-0.284496736f +
                               t * (1.421413741f + t * (-1.453152027f + t * 1.061405429f))));
  return 0.5f * poly * std::exp(-x * x);
}

// 完整复刻 BorderColor.h border_glow：包含圆角截除面积的二维高斯补偿
float borderGlow(float ex, float ey, float depth, float radius, float blur) noexcept {
  const float farther = std::max(ex, ey);
  if (farther >= 3.f * blur) {
    return borderShadow(depth, blur);
  }
  const float fit = clip01(2.f - radius / (1.5f * blur));
  const float u = 0.25f * blur * blur + 0.0145f * radius * radius;
  const float v = 0.25f * blur * blur + 0.0558f * radius * radius;
  const float p = ex + ey - 0.4467f * radius;
  const float q = ex - ey;
  const float cutout = 0.03416f * radius * radius / std::sqrt(std::max(1e-6f, u * v)) *
                       std::exp(-0.25f * (p * p / u + q * q / v));
  const float nearer = depth + fit * (std::min(ex, ey) - depth);
  return 1.f - (1.f - borderShadow(nearer, blur)) * (1.f - borderShadow(farther, blur)) + fit * cutout;
}

float borderProgress(float seconds) noexcept {
  if (seconds <= 0.f) return 0.f;
  if (seconds >= 1.3f) return 0.5f;
  float lo = 0.f;
  float hi = 1.f;
  const float target = seconds / 1.3f;
  for (int i = 0; i < 20; ++i) {
    const float t = 0.5f * (lo + hi);
    if (t * (0.84f + t * (1.42f * t - 1.26f)) < target) lo = t;
    else hi = t;
  }
  const float eased = 0.5f * (lo + hi);
  return 0.5f * eased * eased * (3.f - 2.f * eased);
}

float borderArrival(float arc) noexcept {
  const float v = std::clamp(1.f - 2.f * clip01(0.5f + 2.f * arc), -1.f, 1.f);
  const float t = 0.5f - std::sin(std::asin(v) / 3.f);
  return 1.3f * t * (0.84f + t * (1.42f * t - 1.26f));
}

BorderFrameMetrics makeBorderMetrics(float logical_w,
                                     float logical_h,
                                     float radius,
                                     float scale,
                                     float seconds) noexcept {
  BorderFrameMetrics m;
  m.w = std::max(1.f, logical_w);
  m.h = std::max(1.f, logical_h);
  m.radius = std::clamp(radius, 0.f, std::min(m.w, m.h) * 0.5f);
  m.scale = std::max(0.5f, scale);
  m.seconds = std::max(0.f, seconds);
  m.settled = (m.seconds >= kBorderEntranceSec);
  m.progress = m.settled ? 0.5f : borderProgress(m.seconds);
  const float diag = std::sqrt(m.w * m.w + m.h * m.h);
  m.inv_d0 = 1.f / std::max(1.f, 0.36f * diag);
  m.inv_d1 = 1.f / std::max(1.f, 0.38f * diag);
  m.inv_d2 = 1.f / std::max(1.f, 0.30f * diag);
  m.inv_diag_sq = 1.f / std::max(1.f, m.w * m.w + m.h * m.h);
  m.turn = std::max(0.f, m.radius - 1.5f);
  m.span_x = std::max(1.f, m.w - 3.f - 2.f * m.turn);
  m.span_y = std::max(1.f, m.h - 3.f - 2.f * m.turn);
  m.quarter = 1.57079633f * m.turn;
  m.outline = std::max(1.f, 2.f * (m.span_x + m.span_y) + 4.f * m.quarter);
  m.stroke_base_mask = m.settled ? 1.f : smoothStep(0.f, 0.05f, m.seconds);
  m.spread = std::max(0.f, m.progress - 0.25f);
  return m;
}

RgbaF evalBorderPixel(float x, float y, const BorderFrameMetrics& m) noexcept {
  const float ex = std::min(x, m.w - x);
  const float ey = std::min(y, m.h - y);
  const float dx = m.radius - ex;
  const float dy = m.radius - ey;
  const float mdx = std::max(dx, 0.f);
  const float mdy = std::max(dy, 0.f);
  const float depth = m.radius - std::sqrt(mdx * mdx + mdy * mdy) - std::min(std::max(dx, dy), 0.f);
  const float cov = clip01(0.5f + depth * m.scale);
  if (cov <= 0.f) return {0.f, 0.f, 0.f, 0.f};

  // 三层圆角高斯内发光（bloom）
  const RgbaF bloom = rgbaOver(
      kBorderMid * (0.6f * borderGlow(ex, ey, depth, m.radius, 12.f)),
      rgbaOver(kBorderMid * (0.27f * borderGlow(ex, ey, depth, m.radius, 14.4f)),
               kBorderBase * (0.6f * borderGlow(ex, ey, depth, m.radius, 24.f))));

  // 四角不对称环境微光（sheen），提升玻璃受光层次感
  RgbaF sheen = borderLight(std::hypot(x - 0.14f * m.w, y - 0.06f * m.h) * m.inv_d0,
                            0.72f, kBorderAccent, kBorderMid, kBorderBase);
  sheen = rgbaOver(borderLight(std::hypot(x - 0.86f * m.w, y - 0.94f * m.h) * m.inv_d1,
                               0.64f, kBorderAccent, kBorderMid, kBorderBase),
                   sheen);
  sheen = rgbaOver(borderLight(std::hypot(x - 0.90f * m.w, y - 0.18f * m.h) * m.inv_d2,
                               0.42f, kBorderMid, kBorderMid, kBorderBase),
                   sheen);
  sheen = rgbaOver(borderLight(std::hypot(x - 0.12f * m.w, y - 0.84f * m.h) * m.inv_d2,
                               0.36f, kBorderMid, kBorderMid, kBorderBase),
                   sheen);

  const float mask = std::max(
      clip01(0.5f + (2.5f - depth) * m.scale),
      1.f - (1.f - borderGlow(ex, ey, depth, m.radius, 34.8f)) *
                (1.f - 0.9f * borderGlow(ex, ey, depth, m.radius, 15.66f)));

  const float u = (x * m.w + y * m.h) * m.inv_diag_sq;
  RgbaF rim;
  if (u < 0.28f) rim = rgbaMix(kBorderAccent * 0.72f, kBorderMid * 0.54f, u / 0.28f);
  else if (u < 0.50f) rim = rgbaMix(kBorderMid * 0.54f, kBorderBase * 0.432f, (u - 0.28f) / 0.22f);
  else if (u < 0.74f) rim = rgbaMix(kBorderBase * 0.432f, kBorderMid * 0.552f, (u - 0.50f) / 0.24f);
  else rim = rgbaMix(kBorderMid * 0.552f, kBorderAccent * 0.69f, (u - 0.74f) / 0.26f);

  const RgbaF stroke = rim * clip01(0.5f + (3.f - depth) * m.scale);
  const RgbaF glow = rgbaOver(sheen * mask, bloom);
  if (m.settled) {
    return rgbaOver(stroke, glow) * cov;
  }

  // 入场双向扫光：先由左右中点向顶/底中心描边，再向四角反向铺开光晕与三层脉冲浪涌
  const float cx = std::abs(x - 0.5f * m.w);
  const float cy = std::abs(y - 0.5f * m.h);
  float along = cx;
  if (cx > 0.5f * m.span_x && cy > 0.5f * m.span_y) {
    along = 0.5f * m.span_x + m.turn * std::atan2(cx - 0.5f * m.span_x, cy - 0.5f * m.span_y);
  } else if (ex + 1e-4f < ey) {
    along = 0.5f * m.span_x + m.quarter + std::max(0.f, 0.5f * m.span_y - cy);
  }
  const float arc = std::min(0.25f, along / m.outline);
  float stroke_mask = m.stroke_base_mask;
  if (m.progress < 0.25f) {
    stroke_mask *= smoothStep(-6.f, 6.f, (m.progress - 0.25f + arc) * m.outline + 7.f);
  }

  // 对角线处平滑混合边沿光晕前沿，消除四角扫光折痕
  const float edge_sum = std::max(1e-4f, ex + ey);
  const float front = std::min(
      0.25f,
      (cx + (m.quarter + ex + ey - 3.f - 2.f * m.turn) * smoothStep(-0.5f, 0.5f, (ey - ex) / edge_sum)) /
          m.outline);
  float glow_mask = 0.f;
  if (m.spread > 0.f) {
    glow_mask = smoothStep(-28.f, 28.f, (m.spread - front) * m.outline + 40.f);
    glow_mask += (1.f - glow_mask) * smoothStep(0.242f, 0.25f, m.spread);
  }
  const float age = (m.seconds - borderArrival(front)) / 0.7f;
  const float pulse = smoothStep(0.f, 0.16f, age) * (1.f - smoothStep(0.28f, 1.f, age));
  const RgbaF surge = rgbaOver(
      kBorderAccent * (0.26f * borderGlow(ex, ey, depth, m.radius, 18.f)),
      rgbaOver(kBorderMid * (0.42f * borderGlow(ex, ey, depth, m.radius, 34.f)),
               kBorderBase * (0.56f * borderGlow(ex, ey, depth, m.radius, 54.f))));
  return rgbaOver(stroke * stroke_mask, rgbaOver(glow * glow_mask, surge * (0.96f * pulse))) * cov;
}

double pointerDurationSec(double distance, int drag_ms, double max_sec) noexcept {
  if (distance < 0.5) return 0.0;
  const double cap = std::max(0.06, max_sec);
  if (drag_ms > 0) return std::clamp(static_cast<double>(drag_ms) / 1000.0, 0.06, cap);
  const double raw = 0.4 * std::clamp(0.45 + 0.55 * std::sqrt(distance / 320.0), 0.4, 1.65);
  return std::min(cap, raw);
}

PointerEase pointerEase(double u) noexcept {
  u = std::clamp(u, 0.0, 1.0);
  double s = u;
  for (int i = 0; i < 8; ++i) {
    const double dx = std::max(0.08, 0.6 - 1.2 * s + 3.0 * s * s);
    s = std::clamp(s - (s * (0.6 + s * (s - 0.6)) - u) / dx, 0.0, 1.0);
  }
  const double dx = std::max(0.08, 0.6 - 1.2 * s + 3.0 * s * s);
  const double dy = 6.0 * s * (1.0 - s);
  return {
      s * s * (3.0 - 2.0 * s),
      dy / dx,
      ((6.0 - 12.0 * s) * dx - dy * (6.0 * s - 1.2)) / (dx * dx * dx),
  };
}

// 240Hz 弹簧阻尼物理轨迹积分（对齐 PointerMotion.cs Trajectory）
std::vector<PointerSample> simulatePointerTrajectory(double from_x,
                                                     double from_y,
                                                     double to_x,
                                                     double to_y,
                                                     double duration_sec,
                                                     double init_angle,
                                                     double init_spin,
                                                     double init_axial) {
  std::vector<PointerSample> samples;
  if (duration_sec <= 1e-4) {
    samples.push_back({0.0, to_x, to_y, 0.0, 0.0, 1.0});
    return samples;
  }
  constexpr double kStep = 1.0 / 240.0;
  const double dx = to_x - from_x;
  const double dy = to_y - from_y;
  double angle = init_angle;
  double spin = init_spin;
  double axial = init_axial;
  samples.reserve(static_cast<size_t>((duration_sec + 0.25) * 240.0) + 4u);
  samples.push_back({0.0, from_x, from_y, angle, spin, axial});

  while (true) {
    const double time = static_cast<double>(samples.size()) * kStep;
    const bool moving = (time - kStep) < duration_sec;
    const double u = std::min(1.0, time / duration_sec);
    const PointerEase e = pointerEase(u);
    const double speed = moving ? (e.velocity / duration_sec) : 0.0;
    const double accel = moving ? (e.acceleration / (duration_sec * duration_sec)) : 0.0;
    const double axis = angle + kPi * 0.25;
    const double drive = (-dx * std::sin(axis) + dy * std::cos(axis)) * (-0.065 * speed - 0.0015 * accel);
    const double restore = 20.0 + 380.0 * std::pow(u, 1.5);
    spin += kStep * (drive - restore * std::tanh(angle / 0.06) - 12.0 * spin);
    if (moving && angle * spin < 0.0) {
      const double cap = 2.0 * std::abs(angle) / std::max(kStep, duration_sec - time);
      spin = std::clamp(spin, -cap, cap);
    }
    const double turned = angle + kStep * spin;
    const bool crossed = (angle != 0.0 && angle * turned <= 0.0 && std::abs(drive) <= restore);
    const bool settled = (!moving && std::abs(turned) < 0.0005 && std::abs(spin) < 0.005);
    if (crossed || settled) {
      angle = 0.0;
      spin = 0.0;
    } else {
      angle = turned;
    }
    const double forward = -speed * (dx * std::cos(axis) + dy * std::sin(axis));
    const double stretch = 1.0 + std::tanh(forward * 0.00072 / 0.5) * (forward >= 0.0 ? 0.5 : (0.5 * 2.0 / 3.0));
    axial += (stretch - axial) * (1.0 - std::exp(-kStep / 0.020));
    if (!moving && std::abs(axial - 1.0) < 0.0005) axial = 1.0;

    const bool rest = (!moving && angle == 0.0 && spin == 0.0 && axial == 1.0);
    if (rest || time > duration_sec + 0.5) {
      samples.push_back({time, to_x, to_y, 0.0, 0.0, 1.0});
      return samples;
    }
    samples.push_back({time, from_x + dx * e.position, from_y + dy * e.position, angle, spin, axial});
  }
}

PointerSample samplePointerTrajectory(const std::vector<PointerSample>& samples, double time_sec) noexcept {
  if (samples.empty()) return {};
  const auto idx = static_cast<size_t>(
      std::clamp<int64_t>(static_cast<int64_t>(std::llround(time_sec * 240.0)), 0,
                          static_cast<int64_t>(samples.size() - 1)));
  return samples[idx];
}

float pointerPressDurationSec(int click_count, float hold_sec) noexcept {
  if (hold_sec > 0.f) return 0.075f + hold_sec + 0.17f;
  return (click_count >= 2) ? (0.075f + 0.06f + 0.0585f + 0.17f) : (0.075f + 0.17f);
}

// 解析求值原版 PointerMotion.Press：支持单击、双击、长按（下压微缩 + 45°内陷 + 冰蓝扫光 + 弹性回弹）
PointerPressSample evalPointerPress(float elapsed_sec, int click_count, float hold_sec) noexcept {
  PointerPressSample out;
  const float total = pointerPressDurationSec(click_count, hold_sec);
  if (elapsed_sec < 0.f || elapsed_sec > total) return out;

  const bool is_hold = (hold_sec > 0.f);
  out.glow_band = is_hold ? 0.58f : 0.38f;

  auto sweep = [&](float time, float begin, float len) {
    const float u = clip01((time - begin) / std::max(1e-4f, len));
    out.glow_opacity = 0.42f * std::pow(std::max(0.f, std::sin(static_cast<float>(kPi) * u)), 1.4f);
    out.glow_center = -0.7f * out.glow_band + u * (1.f + 1.4f * out.glow_band);
  };
  auto downCurve = [](float from_s, float t) -> float {
    return from_s + (0.84f - from_s) * (1.f - std::pow(1.f - clip01(t), 2.2f));
  };
  auto upCurve = [](float from_s, float rest_s, float rebound, float t) -> float {
    const float ct = clip01(t);
    const float e = 1.f - std::pow(1.f - ct, 3.f);
    return from_s + (rest_s - from_s) * e + rebound * std::sin(static_cast<float>(kPi) * ct) * (1.f - ct) * 2.2f;
  };
  auto dipOf = [](float scale) -> float { return std::max(0.f, 1.2f * (1.f - scale) / 0.16f); };

  if (is_hold) {
    if (elapsed_sec <= 0.075f) {
      const float t = elapsed_sec / 0.075f;
      out.scale = downCurve(1.f, t);
      out.dip = dipOf(out.scale);
      out.glow_opacity = 0.26f * t;
      out.glow_center = 0.18f;
    } else if (elapsed_sec <= 0.075f + hold_sec) {
      const float ht = elapsed_sec - 0.075f;
      const float pulse = std::sin(5.2f * ht);
      out.scale = 0.84f;
      out.dip = 1.2f;
      out.glow_opacity = 0.26f * (0.88f + 0.12f * pulse);
      out.glow_center = 0.18f;
      out.halo_radius = 10.5f * (1.f + 0.1f * pulse);
    } else {
      const float t = (elapsed_sec - 0.075f - hold_sec) / 0.17f;
      out.scale = upCurve(0.84f, 1.f, 0.05f, t);
      out.dip = 1.2f * (1.f - (1.f - std::pow(1.f - clip01(t), 3.f)));
      out.glow_opacity = 0.315f * std::pow(1.f - clip01(t), 1.35f);
      out.glow_center = 0.18f + 1.12f * clip01(t);
    }
    return out;
  }

  if (click_count >= 2) {
    if (elapsed_sec <= 0.075f) {
      out.scale = downCurve(1.f, elapsed_sec / 0.075f);
      out.dip = dipOf(out.scale);
      sweep(elapsed_sec, 0.f, 0.135f);
    } else if (elapsed_sec <= 0.135f) {
      const float t = (elapsed_sec - 0.075f) / 0.06f;
      out.scale = upCurve(0.84f, 0.952f, 0.f, t);
      out.dip = dipOf(out.scale);
      sweep(elapsed_sec, 0.f, 0.135f);
    } else if (elapsed_sec <= 0.1935f) {
      const float t = (elapsed_sec - 0.135f) / 0.0585f;
      out.scale = downCurve(0.952f, t);
      out.dip = dipOf(out.scale);
      sweep(elapsed_sec, 0.135f, 0.2285f);
    } else {
      const float t = (elapsed_sec - 0.1935f) / 0.17f;
      out.scale = upCurve(0.84f, 1.f, 0.05f, t);
      out.dip = 1.2f * (1.f - (1.f - std::pow(1.f - clip01(t), 3.f)));
      sweep(elapsed_sec, 0.135f, 0.2285f);
    }
    return out;
  }

  // 单击（245ms：75ms 下压 + 170ms 弹性回弹，冰蓝高光贯穿扫过）
  if (elapsed_sec <= 0.075f) {
    out.scale = downCurve(1.f, elapsed_sec / 0.075f);
    out.dip = dipOf(out.scale);
  } else {
    const float t = (elapsed_sec - 0.075f) / 0.17f;
    out.scale = upCurve(0.84f, 1.f, 0.05f, t);
    out.dip = 1.2f * (1.f - (1.f - std::pow(1.f - clip01(t), 3.f)));
  }
  sweep(elapsed_sec, 0.f, 0.245f);
  return out;
}

PointerRippleSample evalPointerRipple(float u, float size_scale) noexcept {
  u = clip01(u);
  const float fade = (u < 0.08f) ? (u / 0.08f) : std::pow(1.f - (u - 0.08f) / 0.92f, 1.55f);
  const float radius = 3.f + (21.f * size_scale - 3.f) * (1.f - std::pow(1.f - u, 3.2f));
  const float fill = std::pow(std::max(0.f, 1.f - 1.45f * u), 1.8f);
  return {radius, clip01(fade), clip01(fill)};
}

std::vector<PointerContact> pointerContacts(int click_count) {
  if (click_count < 1) return {};
  if (click_count == 1) return {{0.075, 1.0}};
  return {{0.075, 1.0}, {0.075 + 0.06 + 0.0585, 1.25}};
}

PointerAuraPose evalPointerAura(double time_sec) noexcept {
  return {
      evalSway(time_sec, 0.965f, 1.035f, 2.73),
      evalSway(time_sec, 2.17f, 4.03f, 5.71),
      evalSway(time_sec, 3.41f, 5.27f, 5.42),
  };
}

const std::array<PointerQuadSeg, 4>& pointerOutlineQuads() noexcept {
  // 对齐 FeedbackPointer.cs SVG 轮廓：M1.833,4.652 Q0,0 4.652,1.833 L27.883,10.984 Q33,13 27.945,15.167
  // L21.941,17.739 Q19,19 17.739,21.941 L15.167,27.945 Q13,33 10.984,27.883 Z
  static const std::array<PointerQuadSeg, 4> kQuads = {{
      {mapArtPoint(1.833f, 4.652f), mapArtPoint(0.f, 0.f), mapArtPoint(4.652f, 1.833f)},
      {mapArtPoint(27.883f, 10.984f), mapArtPoint(33.f, 13.f), mapArtPoint(27.945f, 15.167f)},
      {mapArtPoint(21.941f, 17.739f), mapArtPoint(19.f, 19.f), mapArtPoint(17.739f, 21.941f)},
      {mapArtPoint(15.167f, 27.945f), mapArtPoint(13.f, 33.f), mapArtPoint(10.984f, 27.883f)},
  }};
  return kQuads;
}

const std::vector<Vec2F>& pointerOutlinePolygon() noexcept {
  static const std::vector<Vec2F> kPoly = []() {
    std::vector<Vec2F> pts;
    const auto& quads = pointerOutlineQuads();
    constexpr int kSub = 8;
    pts.reserve(quads.size() * (kSub + 1));
    for (const auto& q : quads) {
      for (int i = 0; i <= kSub; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kSub);
        const float inv = 1.f - t;
        pts.push_back({
            inv * inv * q.start.x + 2.f * inv * t * q.ctrl.x + t * t * q.end.x,
            inv * inv * q.start.y + 2.f * inv * t * q.ctrl.y + t * t * q.end.y,
        });
      }
    }
    return pts;
  }();
  return kPoly;
}

float sdPointerOutline(float rx, float ry) noexcept {
  const auto& pts = pointerOutlinePolygon();
  const size_t n = pts.size();
  bool inside = false;
  float min_d = 1e9f;
  for (size_t i = 0, j = n - 1; i < n; j = i++) {
    min_d = std::min(min_d, distPointSegment(rx, ry, pts[j].x, pts[j].y, pts[i].x, pts[i].y));
    const bool cond = ((pts[i].y > ry) != (pts[j].y > ry)) &&
                      (rx < (pts[j].x - pts[i].x) * (ry - pts[i].y) / ((pts[j].y - pts[i].y) + 1e-9f) + pts[i].x);
    if (cond) inside = !inside;
  }
  return inside ? -min_d : min_d;
}

}  // namespace dsh::plugin::visual
