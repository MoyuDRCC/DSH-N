#pragma once

#include "ui/views/inspect/timeline_views.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <unordered_set>

namespace dsh::ui {
namespace {

constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

uint64_t tlHash(std::string_view s) noexcept {
  uint64_t h = kFnvOffset;
  for (unsigned char c : s) { h ^= c; h *= kFnvPrime; }
  return h;
}

std::string normSt(std::string_view raw) {
  if (raw == "completed" || raw == "done") return "done";
  if (raw == "in_progress" || raw == "active") return "active";
  if (raw == "blocked") return "blocked";
  if (raw == "paused") return "paused";
  if (raw == "retired" || raw == "skipped") return "retired";
  return "pending";
}

std::wstring formatClockHHMM(int64_t ms) {
  if (ms <= 0) return {};
  std::time_t tt = static_cast<std::time_t>(ms / 1000);
  std::tm lt{};
#ifdef _WIN32
  localtime_s(&lt, &tt);
#else
  localtime_r(&tt, &lt);
#endif
  wchar_t buf[16]{};
  std::swprintf(buf, std::size(buf), L"%02d:%02d", lt.tm_hour, lt.tm_min);
  return buf;
}

struct SegmentedBarTween {
  double done = 0.0, active = 0.0, pending = 0.0, blocked = 0.0;
  double from_done = 0.0, from_active = 0.0, from_pending = 0.0, from_blocked = 0.0;
  double to_done = 0.0, to_active = 0.0, to_pending = 0.0, to_blocked = 0.0;
  double start_ms = 0.0;
  bool inited = false;
  bool running = false;

  // 非分段条 180ms 状态色平滑过渡
  el::Color fill_col{};
  el::Color from_col{};
  el::Color to_col{};
  double col_start_ms = 0.0;
  bool col_inited = false;
  bool col_running = false;

  // 分段 120ms 悬停亮度与边框过渡 + 500ms 两阶段任务清单提示状态
  std::array<float, 4> seg_hov_t{0.f, 0.f, 0.f, 0.f};
  double last_paint_ms = 0.0;
  int hovered_seg = -1;  // 0=done, 1=active, 2=pending, 3=blocked
  bool expanded = false;
  bool dismissed = false;
  uint64_t hover_gen = 0;
};

std::wstring collapseWhitespaceW(std::wstring_view raw) {
  std::wstring out;
  out.reserve(raw.size());
  bool in_space = false;
  for (wchar_t ch : raw) {
    if (std::iswspace(static_cast<wint_t>(ch))) {
      if (!out.empty()) in_space = true;
    } else {
      if (in_space) {
        out.push_back(L' ');
        in_space = false;
      }
      out.push_back(ch);
    }
  }
  return out;
}

std::wstring formatRawPct(double fraction, int decimals) {
  const int d = std::clamp(decimals, 0, 3);
  const double pct = std::clamp(fraction, 0.0, 1.0) * 100.0;
  char buf[32]{};
  std::snprintf(buf, sizeof(buf), "%.*f", d, pct);
  return utf::utf8ToWide(buf);
}

// 绘制 180° 平滑旋转的右上箭头（180ms ease）
struct RotatingArrowVisual : el::VisualBase {
  float angle_deg = 0.f;
  el::Color color;
};

void drawRotatingOpenArrow(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const RotatingArrowVisual*>(vp);
  const float cx = v.bounds.x + v.bounds.w * 0.5f;
  const float cy = v.bounds.y + v.bounds.h * 0.5f;
  const float rad = v.angle_deg * 3.14159265f / 180.f;
  const float cs = std::cos(rad), sn = std::sin(rad);
  auto rot = [&](float x, float y) -> el::Point {
    return {cx + x * cs - y * sn, cy + x * sn + y * cs};
  };
  // 简洁右上箭头（↗），旋转 180° 后变为左下收起箭头（↙）
  const float r = 4.2f;
  cv.drawLine(rot(-r, r), rot(r, -r), v.color, 1.4f);
  cv.drawLine(rot(-1.f, -r), rot(r, -r), v.color, 1.4f);
  cv.drawLine(rot(r, -r), rot(r, 1.f), v.color, 1.4f);
}

struct DockBarSurfaceVisual : el::VisualBase {
  el::Color bg;
  el::Color hover_bg;
  el::Color active_bg;
  el::Color border;
  el::Color shadow;
  float blur_sigma = 0.f;
  bool suppress_highlight = false;
};

// 菜单面毛玻璃胶囊条：面板投影 + 菜单面等效背景 + 0.5px 发丝线 + 悬停/按压淡底（圆角 9）
void drawDockBarSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DockBarSurfaceVisual*>(vp);
  cv.drawShadow(v.bounds, 9.f, 16.f, 0.f, 4.f, v.shadow);
  if (v.blur_sigma > 0.5f) {
    cv.fillBackdropBlur(v.bounds, 9.f, v.blur_sigma, 1.5f, v.bg);
  } else {
    cv.fillRoundRect(v.bounds, 9.f, v.bg);
  }
  // 使用引擎 60fps hoverT/activeT 平滑插值，并在悬停右侧草稿移除按钮时抑制整条高亮
  if (!v.suppress_highlight) {
    if (v.activeT > 0.01f) {
      cv.fillRoundRect(v.bounds, 9.f, v.active_bg.scaleAlpha(v.activeT));
    } else if (v.hoverT > 0.01f) {
      cv.fillRoundRect(v.bounds, 9.f, v.hover_bg.scaleAlpha(v.hoverT));
    }
  }
  cv.strokeRoundRect(v.bounds, 9.f, v.border, 0.5f);
}

void emitSmallTxt(std::wstring_view txt,
                  el::TokenId font,
                  el::TokenId col,
                  float sz,
                  int weight = 400,
                  bool tabular = false,
                  int max_lines = 0,
                  el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  fs.size = sz;
  fs.weight = weight;
  fs.lineHeight = 0.f;
  fs.tabularNums = tabular;
  el::ui::TextProps tp{txt, font, col};
  tp.fontSpec = &fs;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

}  // namespace
}  // namespace dsh::ui
