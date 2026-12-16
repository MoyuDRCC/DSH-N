#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace dsh::plugin::visual {

// 预乘线性 RGBA 颜色（供边框像素核与指针动效计算共享，零平台/UI 依赖）
struct RgbaF {
  float r = 0.f;
  float g = 0.f;
  float b = 0.f;
  float a = 0.f;
};

inline constexpr RgbaF operator*(RgbaF c, float s) noexcept { return {c.r * s, c.g * s, c.b * s, c.a * s}; }

inline constexpr RgbaF rgbaOver(RgbaF f, RgbaF b) noexcept {
  const float inv = 1.f - f.a;
  return {f.r + inv * b.r, f.g + inv * b.g, f.b + inv * b.b, f.a + inv * b.a};
}

inline constexpr RgbaF rgbaMix(RgbaF a, RgbaF b, float u) noexcept {
  return {a.r + (b.r - a.r) * u, a.g + (b.g - a.g) * u, a.b + (b.b - a.b) * u, a.a + (b.a - a.a) * u};
}

inline float clip01(float v) noexcept { return std::clamp(v, 0.f, 1.f); }

inline float smoothStep(float e0, float e1, float x) noexcept {
  const float t = clip01((x - e0) / std::max(1e-5f, e1 - e0));
  return t * t * (3.f - 2.f * t);
}

// 对齐原版 DSH BorderColor.h / FeedbackPointer.cs 统一钴蓝视觉常量
inline constexpr RgbaF kBorderBase{42.f / 255.f, 102.f / 255.f, 217.f / 255.f, 1.f};
inline constexpr RgbaF kBorderMid{64.f / 255.f, 130.f / 255.f, 237.f / 255.f, 1.f};
inline constexpr RgbaF kBorderAccent{107.f / 255.f, 169.f / 255.f, 250.f / 255.f, 1.f};

inline constexpr float kBorderEntranceSec = 2.0f;
inline constexpr int64_t kBorderHoldMs = 60'000;
inline constexpr int64_t kPointerHoldMs = 30'000;
inline constexpr int64_t kFadeOutMs = 1'000;
inline constexpr float kPointerRippleSec = 0.68f;
inline constexpr int64_t kPointerStillClickMs = 200;
inline constexpr float kPointerGripSec = 0.2f;

// 多会话归属持有与 1.0s 线性淡出状态机（对齐原版 Presence.cs，供边框与虚拟指针共用）
enum class PresenceStage : uint8_t { Shown, Fading, Gone };

struct PresencePhase {
  PresenceStage stage = PresenceStage::Gone;
  float opacity = 0.f;
};

struct FeedbackPresence {
  std::unordered_map<std::string, int64_t> owners;
  bool shown = false;
  std::optional<int64_t> fade_end;

  void hold(const std::string& owner, int64_t deadline_ms) { owners[owner] = deadline_ms; }
  void release(const std::string& owner) { owners.erase(owner); }
  void releaseAll() { owners.clear(); }
  void resetImmediate() {
    owners.clear();
    shown = false;
    fade_end.reset();
  }
  bool hasOwners() const noexcept { return !owners.empty(); }

  int64_t nextUpdate(int64_t now_ms) const noexcept {
    if (!owners.empty()) {
      int64_t latest = std::numeric_limits<int64_t>::min();
      for (const auto& [_, deadline] : owners) {
        if (deadline > latest) latest = deadline;
      }
      return latest;
    }
    if (fade_end.has_value()) {
      return std::min(now_ms + 16, *fade_end);
    }
    return std::numeric_limits<int64_t>::max();
  }

  // 只读快照评估（不修改内部 owners/shown/fade_end，供多处 UI 安全查询而不干扰状态推进）
  PresencePhase peek(int64_t now_ms, bool fades, int64_t fade_ms = kFadeOutMs) const noexcept {
    bool any_live = false;
    for (const auto& [_, deadline] : owners) {
      if (deadline > now_ms) {
        any_live = true;
        break;
      }
    }
    if (any_live) return {PresenceStage::Shown, 1.f};
    if (!fades) return {PresenceStage::Gone, 0.f};
    const int64_t eff_fade_end = fade_end.value_or(shown ? (now_ms + fade_ms) : 0);
    if (eff_fade_end <= now_ms) return {PresenceStage::Gone, 0.f};
    const float op = static_cast<float>(eff_fade_end - now_ms) / static_cast<float>(std::max<int64_t>(1, fade_ms));
    return {PresenceStage::Fading, clip01(op)};
  }

  PresencePhase evaluate(int64_t now_ms, bool fades, int64_t fade_ms = kFadeOutMs) {
    for (auto it = owners.begin(); it != owners.end();) {
      if (it->second <= now_ms) it = owners.erase(it);
      else ++it;
    }
    if (!owners.empty()) {
      shown = true;
      fade_end.reset();
      return {PresenceStage::Shown, 1.f};
    }
    if (shown && fades) {
      fade_end = now_ms + fade_ms;
    }
    shown = false;
    if (!fades || !fade_end.has_value() || now_ms >= *fade_end) {
      fade_end.reset();
      return {PresenceStage::Gone, 0.f};
    }
    const float op = static_cast<float>(*fade_end - now_ms) / static_cast<float>(std::max<int64_t>(1, fade_ms));
    return {PresenceStage::Fading, clip01(op)};
  }
};

// ---- 边框光晕着色核（严格对齐原版 BorderColor.h） ----

float borderShadow(float depth, float blur) noexcept;
float borderGlow(float ex, float ey, float depth, float radius, float blur) noexcept;
float borderProgress(float seconds) noexcept;
float borderArrival(float arc) noexcept;

struct BorderFrameMetrics {
  float w = 0.f;
  float h = 0.f;
  float radius = 0.f;
  float scale = 1.f;
  float seconds = kBorderEntranceSec;
  float progress = 0.5f;
  float inv_d0 = 0.f;
  float inv_d1 = 0.f;
  float inv_d2 = 0.f;
  float inv_diag_sq = 0.f;
  float turn = 0.f;
  float span_x = 0.f;
  float span_y = 0.f;
  float quarter = 0.f;
  float outline = 1.f;
  float stroke_base_mask = 1.f;
  float spread = 0.25f;
  bool settled = true;
};

BorderFrameMetrics makeBorderMetrics(float logical_w, float logical_h, float radius, float scale, float seconds) noexcept;
RgbaF evalBorderPixel(float x, float y, const BorderFrameMetrics& m) noexcept;

// ---- 虚拟指针运动学与点击动效核（严格对齐原版 PointerMotion.cs & FeedbackPointer.cs） ----

struct PointerEase {
  double position = 0.0;
  double velocity = 0.0;
  double acceleration = 0.0;
};

struct PointerSample {
  double time = 0.0;
  double x = 0.0;
  double y = 0.0;
  double angle = 0.0;  // 顺时针偏转弧度
  double spin = 0.0;
  double axial = 1.0;  // 沿 45° 对称轴的弹性拉伸系数
};

struct PointerPressSample {
  float scale = 1.f;
  float dip = 0.f;          // 沿 45° 对称轴的内陷距离（px）
  float glow_opacity = 0.f; // 箭身冰蓝高光不透明度
  float glow_center = 0.f;  // 渐变扫光中心 [0..1]
  float glow_band = 0.38f;  // 渐变扫光半宽
  float halo_radius = 0.f;  // 长按呼吸光环半径（0 表示隐藏）
};

struct PointerRippleSample {
  float radius = 3.f;
  float ring_alpha = 0.f;
  float fill_alpha = 0.f;
};

struct PointerContact {
  double at_sec = 0.075;
  double size_scale = 1.0;
};

struct PointerAuraPose {
  float breathe_scale = 1.f;
  float drift1_x = 3.1f;
  float drift2_y = 4.34f;
};

struct Vec2F {
  float x = 0.f;
  float y = 0.f;
};

// 二次贝塞尔轮廓段（4 段平滑闭环精确表达原版 FeedbackPointer 箭头形状）
struct PointerQuadSeg {
  Vec2F start;
  Vec2F ctrl;
  Vec2F end;
};

double pointerDurationSec(double distance, int drag_ms = 0, double max_sec = 2.0) noexcept;
PointerEase pointerEase(double u) noexcept;

std::vector<PointerSample> simulatePointerTrajectory(double from_x,
                                                     double from_y,
                                                     double to_x,
                                                     double to_y,
                                                     double duration_sec,
                                                     double init_angle = 0.0,
                                                     double init_spin = 0.0,
                                                     double init_axial = 1.0);
PointerSample samplePointerTrajectory(const std::vector<PointerSample>& samples, double time_sec) noexcept;

float pointerPressDurationSec(int click_count, float hold_sec = 0.f) noexcept;
PointerPressSample evalPointerPress(float elapsed_sec, int click_count, float hold_sec = 0.f) noexcept;
PointerRippleSample evalPointerRipple(float u, float size_scale = 1.f) noexcept;
std::vector<PointerContact> pointerContacts(int click_count);
PointerAuraPose evalPointerAura(double time_sec) noexcept;

// 指针显示坐标系下的圆润轮廓（尖端对齐原点 (0,0)，尺寸约 21px 逻辑像素）
const std::array<PointerQuadSeg, 4>& pointerOutlineQuads() noexcept;
const std::vector<Vec2F>& pointerOutlinePolygon() noexcept;
float sdPointerOutline(float rx, float ry) noexcept;

}  // namespace dsh::plugin::visual
