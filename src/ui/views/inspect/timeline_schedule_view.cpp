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
#include <unordered_map>

namespace dsh::ui {
namespace {

constexpr int64_t kMinuteMs = 60000;
constexpr int64_t kHourMs = 3600000;
constexpr int64_t kDayMs = 86400000;
constexpr int64_t kHistoryMs = 7 * kDayMs;
constexpr float kRulerW = 52.f;
constexpr float kScrollbarW = 6.f;
constexpr float kMinColW = 48.f;

uint64_t tsHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  return h;
}

void emitTxt(std::wstring_view txt,
             el::TokenId font,
             el::TokenId col,
             float sz,
             int weight = 400,
             bool tabular = false,
             int max_lines = 0,
             el::Modifier mod = {},
             bool ellipsis = true) {
  el::FontSpec fs = el::Tok::font(font);
  fs.size = sz;
  fs.weight = weight;
  fs.lineHeight = 0.f;
  fs.tabularNums = tabular;
  el::ui::TextProps tp{txt, font, col};
  tp.fontSpec = &fs;
  if (max_lines > 0) {
    tp.maxLines = max_lines;
    tp.ellipsis = ellipsis;
    if (max_lines == 1) tp.wrap = false;
  }
  el::ui::Text(tp, std::move(mod));
}

std::wstring formatDateTimeShort(int64_t ms, bool include_sec = false) {
  if (ms <= 0) return {};
  std::time_t tt = static_cast<std::time_t>(ms / 1000);
  std::tm lt{};
#ifdef _WIN32
  localtime_s(&lt, &tt);
#else
  localtime_r(&tt, &lt);
#endif
  wchar_t buf[40]{};
  if (include_sec) {
    std::swprintf(buf, std::size(buf), L"%02d/%02d %02d:%02d:%02d",
                  lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
  } else {
    std::swprintf(buf, std::size(buf), L"%02d/%02d %02d:%02d",
                  lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
  }
  return buf;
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

std::wstring formatTickShort(int64_t ms, int64_t anchor_ms, double visible_ms) {
  std::time_t tt = static_cast<std::time_t>(ms / 1000);
  std::time_t ta = static_cast<std::time_t>(anchor_ms / 1000);
  std::tm lt{}, la{};
#ifdef _WIN32
  localtime_s(&lt, &tt);
  localtime_s(&la, &ta);
#else
  localtime_r(&tt, &lt);
  localtime_r(&ta, &la);
#endif
  wchar_t buf[24]{};
  if (visible_ms >= static_cast<double>(kDayMs)) {
    std::swprintf(buf, std::size(buf), L"%02d/%02d", lt.tm_mon + 1, lt.tm_mday);
  } else if (lt.tm_yday != la.tm_yday || lt.tm_year != la.tm_year) {
    std::swprintf(buf, std::size(buf), L"%02d/%02d %02d:%02d", lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
  } else {
    std::swprintf(buf, std::size(buf), L"%02d:%02d", lt.tm_hour, lt.tm_min);
  }
  return buf;
}

// 7 档对数缩放阶梯（对齐原版 Schedule.tsx scaleAt / zoomFor）
double scaleAtZoom(double z, float viewport_h) {
  const std::array<double, 7> stops = {2.0, 24.0, 120.0, 360.0, 1200.0, 3600.0, static_cast<double>(viewport_h) * 60.0};
  const double pos = std::clamp(z, 0.0, static_cast<double>(stops.size() - 1));
  const size_t lo = static_cast<size_t>(std::floor(pos));
  const size_t hi = std::min(stops.size() - 1, static_cast<size_t>(std::ceil(pos)));
  if (lo == hi) return stops[lo];
  return stops[lo] * std::pow(stops[hi] / stops[lo], pos - static_cast<double>(lo));
}

double zoomForPixels(double px_per_hour, float viewport_h) {
  const std::array<double, 7> stops = {2.0, 24.0, 120.0, 360.0, 1200.0, 3600.0, static_cast<double>(viewport_h) * 60.0};
  for (size_t i = 0; i < stops.size(); ++i) {
    if (stops[i] >= px_per_hour) {
      if (i == 0) return 0.0;
      const double lo = stops[i - 1], hi = stops[i];
      return static_cast<double>(i - 1) + std::log(px_per_hour / lo) / std::log(hi / lo);
    }
  }
  return static_cast<double>(stops.size() - 1);
}

int64_t chooseTickStepMs(double px_per_hour, float min_spacing_px) {
  static constexpr int64_t kSteps[] = {
      kMinuteMs, 2 * kMinuteMs, 5 * kMinuteMs, 10 * kMinuteMs, 15 * kMinuteMs, 30 * kMinuteMs,
      kHourMs, 2 * kHourMs, 4 * kHourMs, 6 * kHourMs, 12 * kHourMs, kDayMs, 2 * kDayMs};
  const double ms_needed = (static_cast<double>(min_spacing_px) / std::max(0.1, px_per_hour)) * static_cast<double>(kHourMs);
  for (int64_t s : kSteps) {
    if (static_cast<double>(s) >= ms_needed) return s;
  }
  return 2 * kDayMs;
}

struct ScheduleHitBlock {
  el::Rect rect;  // 相对 PaintBox 本地坐标
  std::string report_id;
  int level = 0;
  bool needs_focus = false;
  int64_t start_ms = 0;
  int64_t end_ms = 0;
};

struct FitResult {
  double zoom = 0.0;
  double scroll_ms = 0.0;
};

struct ScheduleBlockSpan {
  std::string id;
  int level = 0;
  int64_t start_ms = 0;
  int64_t end_ms = 0;
};

// 异步交互（缩放按钮/列头聚焦/画布滚轮与拖拽）共享的值语义快照，杜绝跨 compose 悬垂栈引用
struct ScheduleNavCtx {
  std::string sid;
  std::vector<ScheduleBlockSpan> blocks;
  std::vector<int64_t> spans;
  std::string last_received;
  int num_levels = 1;
  int64_t anchor = 0;
  int64_t live_anchor = 0;
  bool past_live_window = false;
  float viewport_h = 420.f;
  float content_fs = 13.f;
  double min_px_per_hour = 1.0;
  double total_h = 420.0;
  double cur_off = 0.0;
};

void captureScheduleHistorySnapshot(TimelineSessionUiState& ui, const std::string& last_received) {
  if (!ui.has_history_report) {
    ui.has_history_report = true;
    ui.history_report_id = last_received;
  }
}

void clearScheduleHistorySnapshot(TimelineSessionUiState& ui) {
  ui.anchor_ms = 0;
  ui.has_history_report = false;
  ui.history_report_id.clear();
}

// 3 邻居中位时长 + 亚分钟可读缩放密度计算（严格对齐 Schedule.tsx:85-123 windowFor）
FitResult computeScheduleWindowFor(const ScheduleNavCtx& ctx,
                                   int lvl,
                                   const std::string& target_id,
                                   int64_t at,
                                   double near_ms) {
  std::vector<const ScheduleBlockSpan*> candidates;
  const ScheduleBlockSpan* target = nullptr;
  for (const auto& r : ctx.blocks) {
    if (!target_id.empty() && r.id == target_id) target = &r;
    if (r.level == lvl && r.end_ms > at - kHistoryMs && r.start_ms < at) {
      candidates.push_back(&r);
    }
  }
  const ScheduleBlockSpan* nearest = target;
  if (!nearest) {
    double best_dist = 1e30;
    for (const auto* r : candidates) {
      const double d = std::max({static_cast<double>(r->start_ms) - near_ms,
                                 near_ms - static_cast<double>(r->end_ms), 0.0});
      if (d < best_dist) { best_dist = d; nearest = r; }
    }
  }
  int pos = -1;
  for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
    if (candidates[static_cast<size_t>(i)] == nearest) { pos = i; break; }
  }
  std::vector<int64_t> durations;
  if (!candidates.empty()) {
    const int first = std::max(0, std::min(pos - 1, static_cast<int>(candidates.size()) - 3));
    const int end_i = std::min(static_cast<int>(candidates.size()), first + 3);
    for (int i = first; i < end_i; ++i) {
      durations.push_back(candidates[static_cast<size_t>(i)]->end_ms - candidates[static_cast<size_t>(i)]->start_ms);
    }
    std::sort(durations.begin(), durations.end());
  }
  const int64_t span = (lvl >= 0 && lvl < ctx.num_levels && lvl < static_cast<int>(ctx.spans.size()))
                           ? ctx.spans[static_cast<size_t>(lvl)]
                           : (ctx.spans.empty() ? kMinuteMs : ctx.spans[0]);
  const int64_t median_or_span = durations.empty() ? span : durations[durations.size() / 2];
  const int64_t typical = std::max<int64_t>(kMinuteMs, target ? (target->end_ms - target->start_ms) : median_or_span);
  const double fitted = (static_cast<double>(ctx.viewport_h) * static_cast<double>(kHourMs)) /
                        (static_cast<double>(typical) * 4.0);
  const double readable = (!target || (target->end_ms - target->start_ms) >= kMinuteMs)
      ? 0.0
      : (static_cast<double>(ctx.content_fs) * 8.0 * static_cast<double>(kHourMs)) /
            static_cast<double>(std::max<int64_t>(1, target->end_ms - target->start_ms));
  const double density = std::clamp(std::max(fitted, readable),
                                    ctx.min_px_per_hour, static_cast<double>(ctx.viewport_h) * 60.0);
  const double next_th = (static_cast<double>(kHistoryMs) / static_cast<double>(kHourMs)) * density;
  const int64_t focus_end = nearest ? nearest->end_ms : at;
  const double end_y = next_th * (1.0 - static_cast<double>(std::clamp(focus_end, at - kHistoryMs, at) - (at - kHistoryMs)) /
                                            static_cast<double>(kHistoryMs));
  const double next_off = std::clamp(end_y - static_cast<double>(ctx.viewport_h) * 0.08,
                                     0.0, std::max(0.0, next_th - static_cast<double>(ctx.viewport_h)));
  return {zoomForPixels(density, ctx.viewport_h), (next_off / std::max(1.0, next_th)) * static_cast<double>(kHistoryMs)};
}

void applyScheduleZoomAt(IUiHostBridge& bridge, const ScheduleNavCtx& ctx,
                         double next_zoom, double pointer_y, double base_off) {
  auto& ui = timelineSessionUiState(ctx.sid);
  const double z = std::clamp(next_zoom, 0.0, 6.0);
  const double at_ms = static_cast<double>(ctx.anchor) -
                       ((base_off + pointer_y) / std::max(1.0, ctx.total_h)) * static_cast<double>(kHistoryMs);
  const double next_pph = std::max(scaleAtZoom(z, ctx.viewport_h), ctx.min_px_per_hour);
  const double next_th = std::max<double>(ctx.viewport_h,
                                          (static_cast<double>(kHistoryMs) / static_cast<double>(kHourMs)) * next_pph);
  const double next_off = std::clamp(((static_cast<double>(ctx.anchor) - at_ms) / static_cast<double>(kHistoryMs)) * next_th - pointer_y,
                                     0.0, std::max(0.0, next_th - static_cast<double>(ctx.viewport_h)));
  const bool pinned = (ui.anchor_ms != 0) || (next_off > 0.5);
  ui.zoom = z;
  ui.scroll_ms = (next_off / std::max(1.0, next_th)) * static_cast<double>(kHistoryMs);
  if (pinned) {
    ui.anchor_ms = ctx.anchor;
    captureScheduleHistorySnapshot(ui, ctx.last_received);
  } else {
    clearScheduleHistorySnapshot(ui);
  }
  bridge.requestRecompose();
}

void applyScheduleFocusColumn(IUiHostBridge& bridge, const ScheduleNavCtx& ctx,
                              int lvl, const std::string& target_id) {
  auto& ui = timelineSessionUiState(ctx.sid);
  const int64_t next_anchor = (target_id.empty() && !ctx.past_live_window) ? ctx.live_anchor : ctx.anchor;
  const double near_ms = static_cast<double>(ctx.anchor) -
                         ((ctx.cur_off + static_cast<double>(ctx.viewport_h) * 0.35) / std::max(1.0, ctx.total_h)) *
                             static_cast<double>(kHistoryMs);
  const FitResult fitted = computeScheduleWindowFor(ctx, lvl, target_id, next_anchor, near_ms);
  const bool pinned = (ui.anchor_ms != 0) || (fitted.scroll_ms > 0.5);
  ui.focused_level = lvl;
  ui.zoom = fitted.zoom;
  ui.scroll_ms = fitted.scroll_ms;
  if (pinned) {
    ui.anchor_ms = next_anchor;
    captureScheduleHistorySnapshot(ui, ctx.last_received);
  } else {
    clearScheduleHistorySnapshot(ui);
  }
  bridge.requestRecompose();
}

struct ScheduleRuntime {
  std::vector<ScheduleHitBlock> hits;
  std::string hovered_id;
  bool hovered_needs_focus = false;
  std::string pressed_id;

  // 120ms 卡片悬停背景插值（纯绘制态，不触发组件树重组）
  std::unordered_map<std::string, float> block_hov_t;
  double last_paint_ms = 0.0;

  // 右侧 5px 原生风格竖向滚动条交互状态
  bool sb_hovered = false;
  bool sb_dragging = false;
  float sb_drag_start_y = 0.f;
  double sb_drag_start_off = 0.0;
  el::Rect sb_track_local{};
  el::Rect sb_thumb_local{};

  // 外层横向滚动节点引用与位置一次性恢复标志
  el::NodeRef hscroll_ref{};
  bool hscroll_restored = false;
};

// 复刻 CSS Grid minmax(48px, w_i fr)：迭代锁定不足 min_col_w 的列，余量按权重分配，保证列头与画布 1px 不差
std::array<float, 5> computeScheduleColumnWidths(float avail_w,
                                                 const std::array<float, 5>& weights,
                                                 int num_levels,
                                                 float min_col_w = kMinColW) {
  std::array<float, 5> widths{};
  if (num_levels <= 0) return widths;
  std::array<bool, 5> locked{};
  float remaining = std::max(0.f, avail_w);
  for (int pass = 0; pass < num_levels; ++pass) {
    float weight_sum = 0.f;
    for (int i = 0; i < num_levels; ++i) {
      if (!locked[static_cast<size_t>(i)]) {
        weight_sum += std::max(0.01f, weights[static_cast<size_t>(i)]);
      }
    }
    if (weight_sum <= 0.f) break;
    bool any_new_lock = false;
    for (int i = 0; i < num_levels; ++i) {
      if (locked[static_cast<size_t>(i)]) continue;
      const float share = remaining * (std::max(0.01f, weights[static_cast<size_t>(i)]) / weight_sum);
      if (share < min_col_w) {
        widths[static_cast<size_t>(i)] = min_col_w;
        locked[static_cast<size_t>(i)] = true;
        remaining = std::max(0.f, remaining - min_col_w);
        any_new_lock = true;
      }
    }
    if (!any_new_lock) {
      for (int i = 0; i < num_levels; ++i) {
        if (!locked[static_cast<size_t>(i)]) {
          widths[static_cast<size_t>(i)] =
              remaining * (std::max(0.01f, weights[static_cast<size_t>(i)]) / weight_sum);
        }
      }
      break;
    }
  }
  return widths;
}

// 按本地日历边界（localtime_s + mktime）逆序生成刻度时间戳，避免 UTC+8 等时区出现 8 小时整日偏移
std::vector<int64_t> generateLocalTicks(int64_t top_ts, int64_t bot_ts, int64_t step_ms) {
  std::vector<int64_t> out;
  if (step_ms <= 0 || top_ts < bot_ts) return out;
  std::time_t tt = static_cast<std::time_t>(std::max<int64_t>(0, top_ts) / 1000);
  std::tm lt{};
#ifdef _WIN32
  localtime_s(&lt, &tt);
#else
  localtime_r(&tt, &lt);
#endif
  if (step_ms < kHourMs) {
    const int step_min = std::max(1, static_cast<int>(step_ms / kMinuteMs));
    lt.tm_sec = 0;
    lt.tm_min = (lt.tm_min / step_min) * step_min;
    lt.tm_isdst = -1;
    std::time_t cur_t = std::mktime(&lt);
    int64_t cur_ms = static_cast<int64_t>(cur_t) * 1000;
    while (cur_ms >= bot_ts && out.size() < 256) {
      if (cur_ms <= top_ts) out.push_back(cur_ms);
      lt.tm_min -= step_min;
      lt.tm_isdst = -1;
      cur_t = std::mktime(&lt);
      if (cur_t < 0) break;
      const int64_t next_ms = static_cast<int64_t>(cur_t) * 1000;
      if (next_ms >= cur_ms) break;
      cur_ms = next_ms;
    }
  } else if (step_ms < kDayMs) {
    const int step_hr = std::max(1, static_cast<int>(step_ms / kHourMs));
    lt.tm_sec = 0;
    lt.tm_min = 0;
    lt.tm_hour = (lt.tm_hour / step_hr) * step_hr;
    lt.tm_isdst = -1;
    std::time_t cur_t = std::mktime(&lt);
    int64_t cur_ms = static_cast<int64_t>(cur_t) * 1000;
    while (cur_ms >= bot_ts && out.size() < 256) {
      if (cur_ms <= top_ts) out.push_back(cur_ms);
      lt.tm_hour -= step_hr;
      lt.tm_isdst = -1;
      cur_t = std::mktime(&lt);
      if (cur_t < 0) break;
      const int64_t next_ms = static_cast<int64_t>(cur_t) * 1000;
      if (next_ms >= cur_ms) break;
      cur_ms = next_ms;
    }
  } else {
    const int step_days = std::max(1, static_cast<int>(step_ms / kDayMs));
    lt.tm_sec = 0;
    lt.tm_min = 0;
    lt.tm_hour = 0;
    lt.tm_isdst = -1;
    std::time_t cur_t = std::mktime(&lt);
    int64_t cur_ms = static_cast<int64_t>(cur_t) * 1000;
    while (cur_ms >= bot_ts && out.size() < 256) {
      if (cur_ms <= top_ts) out.push_back(cur_ms);
      lt.tm_mday -= step_days;
      lt.tm_isdst = -1;
      cur_t = std::mktime(&lt);
      if (cur_t < 0) break;
      const int64_t next_ms = static_cast<int64_t>(cur_t) * 1000;
      if (next_ms >= cur_ms) break;
      cur_ms = next_ms;
    }
  }
  return out;
}

void drawCanvasText(el::Canvas& cv,
                    const std::wstring& text,
                    const el::Rect& box,
                    const el::FontSpec& font,
                    el::Color color,
                    bool wrap,
                    bool ellipsis,
                    int max_lines = 0,
                    bool center_h = false,
                    bool center_v = false) {
  if (text.empty() || box.w <= 2.f || box.h <= 2.f) return;
  auto* sh = el::shaperOrNull();
  if (!sh) return;
  const el::TextLayout* tl = sh->layout(text, font, box.w, wrap, ellipsis);
  if (!tl) return;
  if (max_lines > 0 && wrap && tl->lineCount() > max_lines && text.size() > 1) {
    size_t lo = 1, hi = text.size();
    const el::TextLayout* best = nullptr;
    while (lo <= hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (mid > 0 && mid < text.size() && text[mid - 1] >= 0xD800 && text[mid - 1] <= 0xDBFF) {
        if (mid > 1) --mid;
      }
      const el::TextLayout* cand = sh->layout(text.substr(0, mid) + L"…", font, box.w, true, false);
      if (cand && cand->lineCount() <= max_lines) {
        best = cand;
        lo = mid + 1;
      } else {
        if (mid == 0) break;
        hi = mid - 1;
      }
    }
    if (best) {
      tl = best;
    } else {
      tl = sh->layout(L"…", font, box.w, false, true);
      if (!tl) return;
    }
  }
  const float dx = center_h ? (box.x + (box.w - tl->width()) * 0.5f) : box.x;
  const float dy = center_v ? (box.y + (box.h - tl->height()) * 0.5f) : box.y;
  cv.pushClip(box);
  cv.drawText(*tl, {dx, dy}, color);
  cv.popClip();
}

struct ReturnNowBtnVisual : el::VisualBase {
  el::Color bg;
  el::Color hover_bg;
  el::Color border;
  el::Color shadow;
};

void drawReturnNowBtn(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ReturnNowBtnVisual*>(vp);
  cv.drawShadow(v.bounds, 24.f, 16.f, 0.f, 3.f, v.shadow);
  cv.fillRoundRect(v.bounds, 24.f, v.bg.mix(v.hover_bg, v.hoverT));
  cv.strokeRoundRect(v.bounds, 24.f, v.border, 0.5f);
}

// 按 CSS Color 4 premultiplied sRGB 规则计算 color-mix(in srgb, c1 w1, c2 (1 - w1))
el::Color colorMixSrgb(el::Color c1, float w1, el::Color c2) noexcept {
  const float p1 = std::clamp(w1, 0.f, 1.f);
  const float p2 = 1.f - p1;
  const float a1 = static_cast<float>(c1.a()) / 255.f;
  const float a2 = static_cast<float>(c2.a()) / 255.f;
  const float a = a1 * p1 + a2 * p2;
  if (a <= 1e-5f) return el::Color(0u);
  auto ch = [&](uint32_t v1, uint32_t v2) -> uint32_t {
    const float premul = (static_cast<float>(v1) * a1 * p1 + static_cast<float>(v2) * a2 * p2) / a;
    return static_cast<uint32_t>(std::clamp(std::lround(premul), 0L, 255L));
  };
  const uint32_t oa = static_cast<uint32_t>(std::clamp(std::lround(a * 255.f), 0L, 255L));
  const uint32_t or_ = ch(c1.r(), c2.r());
  const uint32_t og = ch(c1.g(), c2.g());
  const uint32_t ob = ch(c1.b(), c2.b());
  return el::Color((oa << 24) | (or_ << 16) | (og << 8) | ob);
}

el::Color scheduleLevelColor(int level, bool dark, const DshPalette& pal) noexcept {
  if (std::clamp(level, 0, 4) == 2) {
    return dark ? el::Color(0xFFA78BFAu) : el::Color(0xFF7C3AEDu);
  }
  return timelineLevelColor(level, pal);
}

// 顶层自绘时间轴圆角外框与表头分割线（确保 1.25px --timeline-border 四角闭合且不被子元素盖掉）
struct ScheduleFrameVisual : el::VisualBase {
  el::Color border;
  float header_h = 38.f;
  float radius = 12.f;
};

void drawScheduleFrameOver(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ScheduleFrameVisual*>(vp);
  const float div_y = std::floor(v.bounds.y + v.header_h) + 0.5f;
  cv.drawLine({v.bounds.x + 0.5f, div_y}, {v.bounds.right() - 0.5f, div_y}, v.border, 1.25f);
  const el::Rect inset{v.bounds.x + 0.625f, v.bounds.y + 0.625f,
                       std::max(0.f, v.bounds.w - 1.25f), std::max(0.f, v.bounds.h - 1.25f)};
  cv.strokeRoundRect(inset, v.radius, v.border, 1.25f);
}

}  // namespace

// ---- 倒序可缩放多层级时间轴标尺（对齐原版 Schedule.tsx + TimeScale.ts）----
void renderTimelineScheduleTab(IUiHostBridge& bridge,
                               const plugin::SessionTimelineView& view,
                               const plugin::TimelineSnapshot& snap,
                               TimelineSessionUiState& ui,
                               std::function<void(const std::string& report_id)> on_open_report,
                               const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  const bool dark = bridge.isDarkTheme();
  const float content_fs = bridge.contentFontSizePx();

  if (!snap.reports_enabled) {
    el::ui::Box(
        el::Mod().fillMaxWidth().background(pal.text_secondary.withAlpha(0.05f))
            .border(pal.text_secondary.withAlpha(0.25f), 1.f).radius(12.f).padding(12.f, 10.f),
        [&]() {
          emitTxt(en ? L"Timed reports are off. Turn them on in Timeline settings on the plugin page."
                     : L"定时报告已关闭，可在插件详情页的时间线设置里重新开启",
                  el::Tk::kFontBase, el::Tk::kColorTextSecondary, content_fs * 0.9f);
        });
  }
  if (!view.error.empty()) {
    el::ui::Box(
        el::Mod().fillMaxWidth().background(pal.danger.withAlpha(0.06f))
            .border(pal.danger.withAlpha(0.28f), 1.f).radius(12.f).padding(12.f, 10.f),
        [&]() {
          const std::wstring msg =
              (en ? L"Report failed. It retries automatically while the session is active. "
                  : L"报告生成失败，会话运行时会自动重试 ") +
              utf::utf8ToWide(view.error);
          emitTxt(msg, el::Tk::kFontBase, el::Tk::kColorDanger, content_fs * 0.9f);
        });
  }

  // 按 session_id Key 隔离局部动画与视口测量状态，防止切换会话发生列宽补间串台
  el::ui::Key(tsHash("tl_sched:" + view.session_id), [&]() {
    auto rt_st = el::ui::UseState(std::make_shared<ScheduleRuntime>());
    auto hview_w = el::ui::UseState(0.f);
    auto cursor_ver = el::ui::UseState(0);
    (void)cursor_ver.get();
    auto rt = rt_st.peek();

    // 1) 层级列定义：取配置周期与历史报告最高层级的并集，超出配置层级标记为历史列（空心圆点）
    std::vector<int64_t> configured = snap.report_periods_ms;
    if (configured.empty()) configured = {900000, 3600000, 14400000};
    int max_level = static_cast<int>(configured.size()) - 1;
    for (const auto& r : view.reports) max_level = std::max(max_level, std::clamp(r.level, 0, 4));
    const int num_levels = std::clamp(max_level + 1, 1, 5);

    std::vector<int64_t> spans(static_cast<size_t>(num_levels), kMinuteMs);
    for (int i = 0; i < num_levels; ++i) {
      if (i < static_cast<int>(configured.size())) {
        spans[static_cast<size_t>(i)] = configured[static_cast<size_t>(i)];
      } else {
        for (auto rit = view.reports.rbegin(); rit != view.reports.rend(); ++rit) {
          if (rit->level == i) {
            spans[static_cast<size_t>(i)] = (rit->period_ms > 0)
                ? rit->period_ms
                : std::max<int64_t>(kMinuteMs, rit->end_ms - rit->start_ms);
            break;
          }
        }
      }
    }

    // 2) 分钟取整锚点 + 7 天窗口 + 历史新报告快照（严格对齐 Schedule.tsx:51-73）
    const int64_t clock_now = (nowEpochMs() / kMinuteMs) * kMinuteMs;
    int64_t live_anchor = clock_now;
    for (const auto& r : view.reports) {
      if (r.end_ms < clock_now + kMinuteMs && r.end_ms > live_anchor) live_anchor = r.end_ms;
    }
    const int64_t anchor = (ui.anchor_ms > 0) ? ui.anchor_ms : live_anchor;
    const bool past_live_window = (anchor <= live_anchor - kHistoryMs);

    std::vector<const plugin::TimelineReportEntry*> blocks;
    blocks.reserve(view.reports.size());
    for (const auto& r : view.reports) blocks.push_back(&r);
    std::sort(blocks.begin(), blocks.end(),
              [](const plugin::TimelineReportEntry* a, const plugin::TimelineReportEntry* b) {
                return a->end_ms > b->end_ms;
              });

    std::vector<const plugin::TimelineReportEntry*> available;
    for (const auto* r : blocks) {
      if (r->end_ms > anchor - kHistoryMs && r->start_ms < anchor) available.push_back(r);
    }
    const plugin::TimelineReportEntry* latest = nullptr;
    for (const auto* r : blocks) {
      if (r->end_ms <= live_anchor) { latest = r; break; }
    }

    const std::string last_received = view.reports.empty() ? std::string{} : view.reports.back().id;
    const bool has_new_reports = ui.has_history_report && !last_received.empty() &&
                                 ui.history_report_id != last_received;

    int first_level = 0;
    for (int i = 0; i < num_levels; ++i) {
      bool any = false;
      for (const auto* r : available) if (r->level == i) { any = true; break; }
      if (any) { first_level = i; break; }
    }
    const bool can_collapse = (num_levels > 1);
    const int active_level = (ui.focused_level == -1 && can_collapse)
                                 ? -1
                                 : ((ui.focused_level >= 0 && ui.focused_level < num_levels) ? ui.focused_level : first_level);

    // 动态视口高度 clamp(55vh, 280px, 560px)（对齐 timeline.css:200）
    const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 760.f;
    const float viewport_h = std::clamp(std::floor(win_h * 0.55f), 280.f, 560.f);
    const double min_px_per_hour = static_cast<double>(viewport_h) / (static_cast<double>(kHistoryMs) / static_cast<double>(kHourMs));

    auto nav_ctx = std::make_shared<ScheduleNavCtx>();
    nav_ctx->sid = view.session_id;
    nav_ctx->blocks.reserve(blocks.size());
    for (const auto* r : blocks) nav_ctx->blocks.push_back({r->id, r->level, r->start_ms, r->end_ms});
    nav_ctx->spans = spans;
    nav_ctx->last_received = last_received;
    nav_ctx->num_levels = num_levels;
    nav_ctx->anchor = anchor;
    nav_ctx->live_anchor = live_anchor;
    nav_ctx->past_live_window = past_live_window;
    nav_ctx->viewport_h = viewport_h;
    nav_ctx->content_fs = content_fs;
    nav_ctx->min_px_per_hour = min_px_per_hour;

    double eff_zoom = ui.zoom;
    double eff_scroll_ms = ui.scroll_ms;
    if (eff_zoom < 0.0) {
      const FitResult init = computeScheduleWindowFor(*nav_ctx, active_level >= 0 ? active_level : first_level,
                                                      {}, anchor, static_cast<double>(anchor) - ui.scroll_ms);
      eff_zoom = init.zoom;
      eff_scroll_ms = init.scroll_ms;
      // 报告到达后自动持久化一次初始适配，但不冻结实时锚点
      if (!available.empty()) {
        ui.zoom = eff_zoom;
        ui.scroll_ms = eff_scroll_ms;
      }
    }

    const double px_per_hour = std::max(scaleAtZoom(eff_zoom, viewport_h), min_px_per_hour);
    const double total_h = std::max<double>(viewport_h, (static_cast<double>(kHistoryMs) / static_cast<double>(kHourMs)) * px_per_hour);
    const double max_off = std::max(0.0, total_h - static_cast<double>(viewport_h));

    // followLatest：未冻结锚点且已有自动偏移时，随新报告持续追踪最新报告顶边 8% 视口处
    const bool follow_latest = (ui.anchor_ms == 0 && ui.zoom >= 0.0 && ui.scroll_ms > 0.0);
    double raw_pos = 0.0;
    if (follow_latest) {
      const int64_t latest_end = available.empty() ? anchor : available.front()->end_ms;
      const double end_frac = static_cast<double>(anchor - std::clamp(latest_end, anchor - kHistoryMs, anchor)) /
                              static_cast<double>(kHistoryMs);
      raw_pos = end_frac * total_h - static_cast<double>(viewport_h) * 0.08;
    } else {
      raw_pos = (eff_scroll_ms / static_cast<double>(kHistoryMs)) * total_h;
    }
    const double cur_off = std::clamp(raw_pos, 0.0, max_off);
    nav_ctx->total_h = total_h;
    nav_ctx->cur_off = cur_off;

    // 5 路固定槽位 UseTweenFloat（210ms cubic-bezier(0.2, 0.8, 0.2, 1), affectsLayout=true）同步驱动列头与画布列宽
    el::TweenOptions col_opt;
    col_opt.durationMs = 210;
    col_opt.curve = el::CubicBezier{0.2f, 0.8f, 0.2f, 1.f};
    col_opt.affectsLayout = true;
    std::array<float, 5> anim_col_w{};
    for (int i = 0; i < 5; ++i) {
      const float goal = (i < num_levels && i == active_level) ? 12.f : 1.f;
      anim_col_w[static_cast<size_t>(i)] = el::ui::UseTweenFloat(goal, col_opt);
    }

    // 顶部提示文案（严格对齐原版 .timeline-scroll-hint：通栏次文字色 0.85em + 14px 底距）
    el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 0.f, 0.f, 2.f), [&]() {
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = content_fs * 0.85f;
      hf.lineHeight = content_fs * 0.85f * 1.5f;
      el::ui::TextProps tp{
          en ? L"Time runs down, newest first · Scroll for earlier reports · Ctrl/⌘ + scroll to zoom"
             : L"竖轴是时间，越往下越早 · 滚动查看更早的报告 · 按住 Ctrl/⌘ 滚动可缩放",
          el::Tk::kFontBase, el::Tk::kColorTextSecondary};
      tp.fontSpec = &hf;
      el::ui::Text(tp, el::Mod().fillMaxWidth());
    });

    // 外层视口 Stack：承载横向滚动表格 + 始终锚定右下角的「↑ 回到现在」浮层按钮
    const el::Color timeline_border = colorMixSrgb(pal.text_secondary, 0.35f, pal.border_l1);
    const float min_table_w = kRulerW + static_cast<float>(num_levels) * kMinColW + kScrollbarW;
    const bool has_hview = (hview_w.get() > 1.f);
    const float table_w = has_hview ? std::max(min_table_w, hview_w.get()) : std::max(min_table_w, 348.f);
    const float header_avail_w = std::max(0.f, table_w - kScrollbarW - kRulerW);
    const std::array<float, 5> col_widths = computeScheduleColumnWidths(header_avail_w, anim_col_w, num_levels, kMinColW);
    constexpr float kHeaderH = 38.f;
    const float total_frame_h = kHeaderH + 1.f + viewport_h + 2.f;

    el::NodeRef hscroll_ref{};
    renderTimelineEnterFade(tsHash("tl_sched_fade:" + view.session_id), 150, [&]() {
    el::ui::Stack(el::Mod().fillMaxWidth().fixedHeight(total_frame_h), [&]() {
      el::ui::ScrollProps hsp;
      hsp.axis = el::Orientation::Horizontal;
      hsp.showBar = true;
      hsp.gutter = el::ScrollbarGutter::Overlay;
      hscroll_ref = el::ui::Scroll(hsp, el::Mod().fillMaxSize(), [&]() {
        el::Modifier table_mod = has_hview
            ? el::Mod().fixedWidth(table_w).fixedHeight(total_frame_h)
            : el::Mod().fillMaxWidth().minSize(min_table_w, total_frame_h).fixedHeight(total_frame_h);
        auto fvis = std::make_shared<ScheduleFrameVisual>();
        fvis->border = timeline_border;
        fvis->header_h = kHeaderH;
        fvis->radius = 12.f;
        el::EmitSpec fspec;
        fspec.kind = el::ComponentKind::Box;
        fspec.layout = el::LayoutKind::Column;
        fspec.visual = fvis;
        fspec.drawOver = drawScheduleFrameOver;
        el::Emit(
            fspec,
            std::move(table_mod).radius(12.f).clipContent().background(pal.bg_canvas),
            [&]() {
              // 粘性多层级列头（使用与画布相同的 computeScheduleColumnWidths，零额外分隔线占宽确保 1px 精准对齐）
              el::ui::Row(
                  el::Mod().fillMaxWidth().fixedHeight(kHeaderH).background(pal.bg_canvas)
                      .padding(0.f, 0.f, kScrollbarW, 0.f).alignItems(el::Align::Center),
                  [&]() {
                    el::ui::Box(el::Mod().fixedWidth(kRulerW).fillMaxHeight()
                                    .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                [&]() {
                                  emitTxt(en ? L"Time" : L"时间", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 10.f);
                                });
                    for (int i = 0; i < num_levels; ++i) {
                      const bool focused = (active_level == i);
                      const bool is_hist = (i >= static_cast<int>(configured.size()));
                      const el::Color lc = scheduleLevelColor(i, dark, pal);
                      const float cw = col_widths[static_cast<size_t>(i)];
                      const std::wstring tip = (can_collapse && focused)
                          ? std::wstring(en ? L"Show all columns equally" : L"等宽显示所有列")
                          : (is_hist ? std::wstring(en ? L"Interval at the time" : L"当时的报告间隔") : std::wstring{});

                      struct HeaderDividerVis : el::VisualBase {
                        el::Color col;
                        el::Color focus_bar;
                      };
                      auto hdiv = std::make_shared<HeaderDividerVis>();
                      hdiv->col = pal.border_l1;
                      hdiv->focus_bar = focused ? lc : el::Color(0u);
                      el::EmitSpec hspec;
                      hspec.kind = el::ComponentKind::Box;
                      hspec.layout = el::LayoutKind::Stack;
                      hspec.visual = hdiv;
                      hspec.drawOver = [](const void* vp, el::Canvas& cv) {
                        const auto& v = *static_cast<const HeaderDividerVis*>(vp);
                        const float x = std::floor(v.bounds.x) + 0.5f;
                        cv.drawLine({x, v.bounds.y}, {x, v.bounds.bottom()}, v.col, 0.5f);
                        // 对齐原版 box-shadow: inset 0 -2px var(--timeline-level)，不占布局高度保持文字绝对垂直居中
                        if (v.focus_bar.a() > 0) {
                          cv.fillRect({v.bounds.x, v.bounds.bottom() - 2.f, v.bounds.w, 2.f}, v.focus_bar);
                        }
                      };

                      el::Emit(hspec, el::Mod().fixedWidth(cw).fillMaxHeight(), [&]() {
                        renderDshTooltip(tip, el::Placement::AboveCenter, [&]() {
                          renderHoverSurface(
                              el::LayoutKind::Row,
                              el::Mod().fixedWidth(cw).fixedHeight(kHeaderH).padding(2.f, 0.f).gapSize(5.f)
                                  .clipContent().alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              focused ? pal.bg_canvas.mix(lc, 0.05f) : el::Color(0u),
                              focused ? pal.bg_canvas.mix(lc, 0.09f) : pal.bg_hover,
                              0.f, el::Color(0u), 0.f,
                              el::ui::makeClickHandler([&bridge, nav_ctx, i, active_level, can_collapse]() {
                                auto& sess_ui = timelineSessionUiState(nav_ctx->sid);
                                if (can_collapse && active_level == i) {
                                  sess_ui.focused_level = -1;
                                  bridge.requestRecompose();
                                } else {
                                  applyScheduleFocusColumn(bridge, *nav_ctx, i, {});
                                }
                              }),
                              [&]() {
                                // 历史列使用空心圆点（对齐 button[data-history=true] .timeline-level-dot）
                                el::Modifier dot_mod = el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f);
                                if (is_hist) dot_mod.border(lc, 1.f);
                                else dot_mod.background(lc);
                                el::ui::Box(std::move(dot_mod));
                                emitTxt(formatTimelinePeriod(spans[static_cast<size_t>(i)], en), el::Tk::kFontBase,
                                        focused ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary,
                                        11.f, 500, false, 1, {}, false);
                              });
                        }, {}, 300, tip.empty());
                      });
                    }
                  });
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f));

              // 纯视口双精度时间轴画布 + 右侧 5px 原生风格竖向拖拽滚动条
              el::ui::PaintBoxProps pb;
              // Stack 内部 Leaf 节点需按父约束返回尺寸，避免画布塌缩为 0×0
              pb.measure = [](const el::Constraints& c) -> el::Size {
                return {el::isFinite(c.maxW) ? c.maxW : 0.f, el::isFinite(c.maxH) ? c.maxH : 0.f};
              };
              pb.paint = [rt, anim_col_w, available, num_levels, active_level, anchor, cur_off, total_h, max_off,
                          px_per_hour, eff_zoom, viewport_h, content_fs, en, dark, pal, is_live = (ui.anchor_ms == 0)](
                             el::Canvas& cv, const el::Rect& r) {
                rt->hits.clear();
                cv.fillRect(r, pal.bg_canvas);
                const float content_w = std::max(0.f, r.w - kScrollbarW);
                if (content_w <= kRulerW + 20.f || r.h <= 10.f) return;

                const double now_anim = el::animationNowMs();
                const double dt_ms = (rt->last_paint_ms > 0.0) ? std::clamp(now_anim - rt->last_paint_ms, 0.0, 100.0) : 16.0;
                rt->last_paint_ms = now_anim;
                const bool reduced = el::isReducedMotion();
                bool need_frame = false;

                auto timeToY = [&](int64_t ts) -> float {
                  const double frac = static_cast<double>(anchor - std::clamp(ts, anchor - kHistoryMs, anchor)) /
                                      static_cast<double>(kHistoryMs);
                  return r.y + static_cast<float>(frac * total_h - cur_off);
                };
                auto yToTime = [&](float y_local) -> int64_t {
                  const double frac = std::clamp((cur_off + static_cast<double>(y_local)) / std::max(1.0, total_h), 0.0, 1.0);
                  return anchor - static_cast<int64_t>(frac * static_cast<double>(kHistoryMs));
                };

                const int64_t top_ts = yToTime(0.f);
                const int64_t bot_ts = yToTime(r.h);
                const double vis_ms = (static_cast<double>(viewport_h) / std::max(0.1, px_per_hour)) * static_cast<double>(kHourMs);

                // 1) 最底层：先铺聚焦列 2% 柔和底色（对齐 DOM 层级：列背景 < 刻度线 < 不透明卡片 < 现在线）
                const float avail_w = std::max(0.f, content_w - kRulerW);
                const std::array<float, 5> canvas_widths = computeScheduleColumnWidths(avail_w, anim_col_w, num_levels, kMinColW);
                const el::Color major_line_col = colorMixSrgb(pal.text_secondary, 0.35f, pal.border_l1);
                const el::Color minor_line_col = pal.border_l1.scaleAlpha(0.55f);
                {
                  float fx = r.x + kRulerW;
                  for (int lvl = 0; lvl < num_levels; ++lvl) {
                    const float cw = canvas_widths[static_cast<size_t>(lvl)];
                    if (lvl == active_level) {
                      const el::Color lc = scheduleLevelColor(lvl, dark, pal);
                      cv.fillRect({fx, r.y, cw, r.h}, pal.bg_canvas.mix(lc, 0.02f));
                    }
                    fx += cw;
                  }
                }

                // 2) 中间层：全宽主/次刻度横线 + 正文字体 tabular-nums 标尺标签 + 列竖分割线
                const float major_spacing = content_fs * 8.f;
                const float minor_spacing = content_fs * 3.f;
                const int64_t major_step = chooseTickStepMs(px_per_hour, major_spacing);
                const int64_t minor_step = chooseTickStepMs(px_per_hour, minor_spacing);

                el::FontSpec major_tf = el::Tok::font(el::Tk::kFontBase);
                major_tf.size = 9.f;
                major_tf.weight = 500;
                major_tf.tabularNums = true;

                el::FontSpec minor_tf = el::Tok::font(el::Tk::kFontBase);
                minor_tf.size = 9.f;
                minor_tf.weight = 400;
                minor_tf.tabularNums = true;

                const std::vector<int64_t> raw_major = generateLocalTicks(top_ts, bot_ts, major_step);
                std::vector<std::pair<int64_t, float>> major_ticks;
                float prev_major_y = -1e9f;
                for (int64_t t : raw_major) {
                  const float y = std::floor(timeToY(t)) + 0.5f;
                  if (y < r.y + 6.f || y > r.bottom() - 6.f) continue;
                  if (y - prev_major_y < major_spacing * 0.65f) continue;
                  prev_major_y = y;
                  major_ticks.push_back({t, y});
                }

                // 次刻度全宽线（inset-inline: 0）与 45px 宽实底标签（右端露出 4px 标尺连接短线）
                if (minor_step > 0 && minor_step < major_step) {
                  const std::vector<int64_t> raw_minor = generateLocalTicks(top_ts, bot_ts, minor_step);
                  float prev_minor_y = -1e9f;
                  for (int64_t t : raw_minor) {
                    bool is_major = false;
                    for (const auto& [mt, _] : major_ticks) {
                      if (mt == t) { is_major = true; break; }
                    }
                    if (is_major) continue;
                    const float y = std::floor(timeToY(t)) + 0.5f;
                    if (y < r.y + 6.f || y > r.bottom() - 6.f) continue;
                    if (y - prev_minor_y < minor_spacing * 0.65f) continue;
                    bool near_major = false;
                    for (const auto& [_, my] : major_ticks) {
                      if (std::abs(my - y) <= content_fs * 1.6f) { near_major = true; break; }
                    }
                    if (near_major) continue;
                    prev_minor_y = y;
                    cv.drawLine({r.x, y}, {r.x + content_w, y}, minor_line_col, 0.5f);
                    const std::wstring lbl = formatTickShort(t, anchor, vis_ms);
                    cv.fillRect({r.x + 2.f, y - 6.5f, 46.f, 13.f}, pal.bg_canvas);
                    drawCanvasText(cv, lbl, {r.x + 3.f, y - 7.5f, 45.f, 15.f},
                                   minor_tf, pal.text_tertiary, false, true, 0, false, true);
                  }
                }

                // 主刻度全宽线与醒目时间标签（对齐 .timeline-tick-major）
                for (const auto& [t, y] : major_ticks) {
                  cv.drawLine({r.x, y}, {r.x + content_w, y}, major_line_col, 0.5f);
                  const std::wstring lbl = formatTickShort(t, anchor, vis_ms);
                  cv.fillRect({r.x + 2.f, y - 6.5f, 46.f, 13.f}, pal.bg_canvas);
                  drawCanvasText(cv, lbl, {r.x + 3.f, y - 7.5f, 45.f, 15.f},
                                 major_tf, pal.text_primary, false, true, 0, false, true);
                }

                // 3) 上层：各列竖分割线与 100% 不透明混色实底报告卡片（完全遮盖背后网格线，杜绝横线穿字）
                float col_x = r.x + kRulerW;

                el::FontSpec card_tf = el::Tok::font(el::Tk::kFontBase);
                card_tf.size = content_fs;
                card_tf.lineHeight = content_fs * 1.5f;
                el::FontSpec card_time_f = el::Tok::font(el::Tk::kFontBase);
                card_time_f.size = content_fs * 0.8f;
                card_time_f.tabularNums = true;

                for (int lvl = 0; lvl < num_levels; ++lvl) {
                  const float cw = canvas_widths[static_cast<size_t>(lvl)];
                  const el::Color lc = scheduleLevelColor(lvl, dark, pal);
                  cv.drawLine({std::floor(col_x) + 0.5f, r.y}, {std::floor(col_x) + 0.5f, r.bottom()}, pal.border_l1, 0.5f);

                  for (const auto* rep : available) {
                    if (rep->level != lvl) continue;
                    const float y0 = timeToY(std::min(anchor, rep->end_ms));
                    const float y1 = timeToY(rep->start_ms);
                    if (y1 < r.y - 2.f || y0 > r.bottom() + 2.f) continue;

                    const float vis_y0 = std::max(r.y, y0);
                    const float vis_y1 = std::min(r.bottom(), std::max(y0 + 1.f, y1));
                    const float bh = std::max(1.f, y1 - y0);
                    const float vis_h = std::max(0.f, vis_y1 - vis_y0);
                    const el::Rect br{col_x + 3.f, y0, std::max(8.f, cw - 6.f), bh};
                    const el::Rect hit_local{br.x - r.x, vis_y0 - r.y, br.w, std::max(3.f, vis_h)};

                    const bool no_act = (rep->source == "no-activity");
                    const bool hov = (rt->hovered_id == rep->id);

                    // 120ms 悬停底色平滑插值
                    float& ht = rt->block_hov_t[rep->id];
                    const float h_goal = hov ? 1.f : 0.f;
                    if (reduced) {
                      ht = h_goal;
                    } else if (std::abs(ht - h_goal) > 1e-3f) {
                      const float step = static_cast<float>(dt_ms / 120.0);
                      ht = (ht < h_goal) ? std::min(h_goal, ht + step) : std::max(h_goal, ht - step);
                      need_frame = true;
                    }

                    // 对齐 Schedule.tsx:360-368 整行预算密度与 needsFocus 判定
                    const float time_h = content_fs * 0.8f * 1.4f;
                    const int lines = static_cast<int>(std::floor((vis_h - 14.f - time_h - 4.f) / (content_fs * 1.5f)));
                    const bool is_full = (lines > 0);
                    const bool is_compact = (!is_full && vis_h >= content_fs * 1.5f + 4.f);
                    const bool is_bar = (!is_full && !is_compact);

                    const double rep_dur = static_cast<double>(std::max<int64_t>(1, rep->end_ms - rep->start_ms));
                    const double readable_pph = (static_cast<double>(content_fs) * 8.0 * static_cast<double>(kHourMs)) / rep_dur;
                    const double readable_z = zoomForPixels(readable_pph, viewport_h);
                    const bool needs_focus = (rep->level != active_level) ||
                                             (is_bar && eff_zoom < readable_z - 0.001 && eff_zoom < 5.999);

                    // 100% 不透明混色卡片实底（对齐 timeline.css:212,227,347：8% 静息 → 13% 悬停，完整遮蔽背后网格线）
                    const float mix_t = (dark ? 0.10f : 0.08f) + (dark ? 0.06f : 0.05f) * ht;
                    const el::Color no_act_base = dark ? pal.bg_surface : pal.bg_subtle;
                    const el::Color bg = no_act
                        ? no_act_base.mix(pal.bg_canvas.mix(pal.text_primary, 0.06f), ht * 0.5f)
                        : pal.bg_canvas.mix(lc, mix_t);
                    const el::Color accent_bar = no_act ? major_line_col.scaleAlpha(0.65f) : lc;
                    const el::Color border_col = no_act
                        ? major_line_col.scaleAlpha(0.55f)
                        : colorMixSrgb(lc, 0.35f, pal.border_l1);
                    const float rad = is_bar ? 1.f : 5.f;

                    cv.pushClip({col_x, r.y, cw, r.h});
                    // 圆角裁切内部同时填充不透明实底与 3px 左侧竖条，消除左上/左下直角尖角露头
                    cv.pushRoundRectClip(br, rad);
                    cv.fillRoundRect(br, rad, bg);
                    cv.fillRect({br.x, br.y, 3.f, br.h}, accent_bar);

                    // 响应式列宽断点（<=56px 居中显示 ↗；<=96px 隐藏时间行；full 整行截断；compact 单行；bar 居中显示 ⋯）
                    const bool ultra_narrow = (cw <= 56.f);
                    const bool hide_time = (cw <= 96.f);
                    if (is_bar) {
                      // 亚分钟极扁条：圆角框内居中绘制 ⋯，避免极小 vis_h 下被字框垂直二次裁切
                      const float mid_y = vis_y0 + vis_h * 0.5f;
                      const float box_h = std::max(14.f, vis_h);
                      const el::Rect mr{br.x + 3.f, mid_y - box_h * 0.5f - 1.f, std::max(0.f, br.w - 3.f), box_h};
                      el::FontSpec mark_tf = card_tf;
                      mark_tf.size = 14.f;
                      mark_tf.lineHeight = 0.f;
                      drawCanvasText(cv, L"⋯", mr, mark_tf, pal.text_secondary, false, false, 0, true, true);
                    } else if (ultra_narrow) {
                      const el::Rect or_box{br.x + 3.f, vis_y0 + 2.f, std::max(0.f, br.w - 3.f), std::max(0.f, vis_h - 4.f)};
                      el::FontSpec open_tf = card_tf;
                      open_tf.size = 14.f;
                      open_tf.lineHeight = 0.f;
                      drawCanvasText(cv, L"↗", or_box, open_tf, pal.text_secondary, false, false, 0, true, false);
                    } else {
                      const std::wstring excerpt = utf::utf8ToWide(
                          !rep->highlights.empty() ? rep->highlights.front() : rep->summary);
                      if (is_full) {
                        const float pad_x = hide_time ? 5.f : 8.f;
                        const float pad_y = hide_time ? 4.f : 6.f;
                        const el::Rect cr{br.x + 3.f + pad_x, vis_y0 + pad_y,
                                          std::max(0.f, br.w - 3.f - pad_x * 2.f), std::max(0.f, vis_h - pad_y * 2.f)};
                        if (!hide_time) {
                          const int64_t dur = std::max<int64_t>(0, rep->end_ms - rep->start_ms);
                          const std::wstring dur_s = (dur < 1000) ? (en ? L"<1s" : L"不到 1 秒")
                                                                  : formatTimelineDuration(dur, en);
                          const std::wstring meta = formatClockHHMM(rep->end_ms) + L" · " + dur_s;
                          drawCanvasText(cv, meta, {cr.x, cr.y, cr.w, time_h + 2.f}, card_time_f, pal.text_secondary, false, true);
                          const float body_y = cr.y + time_h + 4.f;
                          const float body_h = std::max(0.f, std::min(cr.bottom() - body_y, static_cast<float>(lines) * content_fs * 1.5f));
                          drawCanvasText(cv, excerpt, {cr.x, body_y, cr.w, body_h},
                                         card_tf, no_act ? pal.text_secondary : pal.text_primary, true, true, lines);
                        } else {
                          const float body_h = std::max(0.f, std::min(cr.h, static_cast<float>(lines) * content_fs * 1.5f));
                          drawCanvasText(cv, excerpt, {cr.x, cr.y, cr.w, body_h},
                                         card_tf, no_act ? pal.text_secondary : pal.text_primary, true, true, lines);
                        }
                      } else {
                        const el::Rect cr{br.x + 9.f, vis_y0 + 2.f, std::max(0.f, br.w - 14.f), std::max(0.f, vis_h - 4.f)};
                        el::FontSpec single_tf = card_tf;
                        single_tf.lineHeight = 0.f;
                        drawCanvasText(cv, excerpt, cr, single_tf,
                                       no_act ? pal.text_secondary : pal.text_primary, false, true, 0, false, true);
                      }
                    }
                    cv.popClip();  // popRoundRectClip(br)
                    if (!is_bar) {
                      cv.strokeRoundRect(br, rad, border_col, 0.5f);
                    }
                    cv.popClip();  // popClip(column)

                    rt->hits.push_back({hit_local, rep->id, lvl, needs_focus, rep->start_ms, rep->end_ms});
                  }
                  col_x += cw;
                }

                // 4) 顶层：随画布滚动的「现在 / 历史 · MM/DD HH:MM」锚点标签与标尺顶线（51px 宽，kFontBase 9px/12px 普通体）
                const float now_y = timeToY(anchor);
                if (now_y >= r.y - 40.f && now_y <= r.bottom()) {
                  el::FontSpec now_tf = minor_tf;
                  now_tf.size = 9.f;
                  now_tf.weight = 400;
                  now_tf.lineHeight = 12.f;
                  const std::wstring now_lbl = (is_live ? (en ? L"Now" : L"现在") : (en ? L"History" : L"历史")) +
                                               std::wstring(L" · ") + formatDateTimeShort(anchor);
                  float tag_h = 26.f;
                  if (auto* sh = el::shaperOrNull()) {
                    if (const auto* ntl = sh->layout(now_lbl, now_tf, kRulerW - 5.f, true, false)) {
                      tag_h = std::max(24.f, ntl->height() + 6.f);
                    }
                  }
                  const el::Rect tag_bg{r.x, now_y + 1.f, kRulerW - 1.f, tag_h};
                  cv.fillRect(tag_bg, pal.bg_canvas);
                  cv.drawLine({r.x, now_y + 0.5f}, {r.x + kRulerW - 1.f, now_y + 0.5f}, pal.accent, 1.f);
                  drawCanvasText(cv, now_lbl, {r.x + 2.5f, now_y + 3.f, kRulerW - 5.f, tag_h - 4.f},
                                 now_tf, pal.accent, true, false);
                }

                // 4) 右侧 5px 原生风格竖向滚动条（可拖拽、可点轨道跳页）
                rt->sb_track_local = {r.w - kScrollbarW, 0.f, kScrollbarW, r.h};
                if (max_off > 0.5) {
                  const float ratio = static_cast<float>(std::clamp(static_cast<double>(viewport_h) / total_h, 0.0, 1.0));
                  const float thumb_h = std::max(24.f, r.h * ratio);
                  const float travel = std::max(1.f, r.h - thumb_h);
                  const float thumb_y = static_cast<float>(cur_off / max_off) * travel;
                  rt->sb_thumb_local = {r.w - kScrollbarW + 0.5f, thumb_y, 5.f, thumb_h};
                  const float alpha = (rt->sb_dragging || rt->sb_hovered) ? 0.58f : 0.28f;
                  cv.fillRoundRect({r.x + rt->sb_thumb_local.x, r.y + rt->sb_thumb_local.y,
                                    rt->sb_thumb_local.w, rt->sb_thumb_local.h},
                                   2.5f, pal.text_secondary.withAlpha(alpha));
                } else {
                  rt->sb_thumb_local = {};
                }

                if (need_frame) el::requestPaintFrame();
              };

              el::EmitSpec canvas_spec;
              canvas_spec.kind = el::ComponentKind::Box;
              canvas_spec.layout = el::LayoutKind::Stack;
              canvas_spec.focusable = true;
              canvas_spec.customFocusRing = true;  // 时间轴全区画布内部自绘选中块，外沿不再叠加根焦环
              canvas_spec.hitTestable = true;
              canvas_spec.onEvent = [&bridge, rt, nav_ctx, cursor_ver, eff_zoom, max_off,
                                     on_open_report](el::Event& ev) mutable -> bool {
                auto& sess_ui = timelineSessionUiState(nav_ctx->sid);
                auto hitAt = [&](el::Point p) -> const ScheduleHitBlock* {
                  for (auto it = rt->hits.rbegin(); it != rt->hits.rend(); ++it) {
                    if (it->rect.contains(p)) return &(*it);
                  }
                  return nullptr;
                };
                auto applyVerticalOffset = [&](double next_off) {
                  const double clamped = std::clamp(next_off, 0.0, max_off);
                  sess_ui.zoom = eff_zoom;
                  sess_ui.scroll_ms = (clamped / std::max(1.0, nav_ctx->total_h)) * static_cast<double>(kHistoryMs);
                  const bool pinned = (sess_ui.scroll_ms > 0.5) || nav_ctx->past_live_window;
                  if (pinned) {
                    sess_ui.anchor_ms = nav_ctx->anchor;
                    captureScheduleHistorySnapshot(sess_ui, nav_ctx->last_received);
                  } else {
                    clearScheduleHistorySnapshot(sess_ui);
                  }
                  bridge.requestRecompose();
                };

                // 滚动条拖拽处理
                if (rt->sb_dragging) {
                  if (ev.type == el::EventType::PointerMove) {
                    const float travel = std::max(1.f, rt->sb_track_local.h - rt->sb_thumb_local.h);
                    const double delta = static_cast<double>(ev.pos.y - rt->sb_drag_start_y) / static_cast<double>(travel) * max_off;
                    applyVerticalOffset(rt->sb_drag_start_off + delta);
                    ev.stop();
                    return true;
                  }
                  if (ev.type == el::EventType::PointerUp) {
                    rt->sb_dragging = false;
                    el::requestRedraw();
                    ev.stop();
                    return true;
                  }
                }

                if (ev.type == el::EventType::PointerMove) {
                  const bool on_sb = (max_off > 0.5 && rt->sb_track_local.contains(ev.pos));
                  if (on_sb != rt->sb_hovered) {
                    rt->sb_hovered = on_sb;
                    el::requestRedraw();
                  }
                  const auto* h = on_sb ? nullptr : hitAt(ev.pos);
                  const std::string next_id = h ? h->report_id : std::string{};
                  const bool next_nf = h ? h->needs_focus : false;
                  if (next_id != rt->hovered_id || next_nf != rt->hovered_needs_focus) {
                    const bool cursor_changed = (next_id.empty() != rt->hovered_id.empty()) ||
                                                (next_nf != rt->hovered_needs_focus);
                    rt->hovered_id = next_id;
                    rt->hovered_needs_focus = next_nf;
                    el::requestRedraw();
                    if (cursor_changed) cursor_ver.set(cursor_ver.peek() + 1);
                  }
                  return false;
                }
                if (ev.type == el::EventType::PointerLeave) {
                  rt->pressed_id.clear();
                  if (rt->sb_hovered) { rt->sb_hovered = false; el::requestRedraw(); }
                  if (!rt->hovered_id.empty()) {
                    rt->hovered_id.clear();
                    rt->hovered_needs_focus = false;
                    el::requestRedraw();
                    cursor_ver.set(cursor_ver.peek() + 1);
                  }
                  return false;
                }
                if (ev.type == el::EventType::Wheel && ev.wheel != 0.f) {
                  if (ev.ctrl) {
                    const double pointer_y = std::clamp(static_cast<double>(ev.pos.y), 0.0, static_cast<double>(nav_ctx->viewport_h));
                    applyScheduleZoomAt(bridge, *nav_ctx, eff_zoom + static_cast<double>(ev.wheel) * 0.45,
                                        pointer_y, nav_ctx->cur_off);
                    ev.stop();
                    return true;
                  }
                  // 对齐 .timeline-scroll overscroll-behavior: contain：可滚动时在上下边界也消费滚轮事件，避免带动外层面板滚动
                  if (max_off > 0.5) {
                    const double next_off = std::clamp(nav_ctx->cur_off - static_cast<double>(ev.wheel) * 48.0, 0.0, max_off);
                    if (std::abs(next_off - nav_ctx->cur_off) > 0.25) {
                      applyVerticalOffset(next_off);
                    }
                    ev.stop();
                    return true;
                  }
                  return false;
                }
                // 统一经 Char 响应 +/-/= 缩放，避免 Windows 下 KeyDown + Char 同时触发导致一次按键跳 2 级
                if (ev.type == el::EventType::Char) {
                  if (ev.ch == L'+' || ev.ch == L'=') {
                    applyScheduleZoomAt(bridge, *nav_ctx, eff_zoom + 1.0,
                                        static_cast<double>(nav_ctx->viewport_h) * 0.5, nav_ctx->cur_off);
                    ev.stop();
                    return true;
                  }
                  if (ev.ch == L'-') {
                    applyScheduleZoomAt(bridge, *nav_ctx, eff_zoom - 1.0,
                                        static_cast<double>(nav_ctx->viewport_h) * 0.5, nav_ctx->cur_off);
                    ev.stop();
                    return true;
                  }
                }
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  if (max_off > 0.5 && rt->sb_track_local.contains(ev.pos)) {
                    if (rt->sb_thumb_local.contains(ev.pos)) {
                      rt->sb_dragging = true;
                      rt->sb_drag_start_y = ev.pos.y;
                      rt->sb_drag_start_off = nav_ctx->cur_off;
                    } else {
                      const float travel = std::max(1.f, rt->sb_track_local.h - rt->sb_thumb_local.h);
                      const double ratio = std::clamp(static_cast<double>(ev.pos.y - rt->sb_thumb_local.h * 0.5f) /
                                                          static_cast<double>(travel), 0.0, 1.0);
                      applyVerticalOffset(ratio * max_off);
                    }
                    ev.stop();
                    return true;
                  }
                  if (const auto* h = hitAt(ev.pos)) {
                    rt->pressed_id = h->report_id;
                    ev.stop();
                    return true;
                  }
                }
                if (ev.type == el::EventType::PointerUp && ev.button == 0 && !rt->pressed_id.empty()) {
                  const std::string down_id = rt->pressed_id;
                  rt->pressed_id.clear();
                  if (const auto* h = hitAt(ev.pos); h && h->report_id == down_id) {
                    if (h->needs_focus) {
                      applyScheduleFocusColumn(bridge, *nav_ctx, h->level, h->report_id);
                    } else {
                      if (rt->hscroll_ref.valid()) sess_ui.schedule_scroll_left = el::nodeScrollOffsetX(rt->hscroll_ref);
                      if (on_open_report) on_open_report(h->report_id);
                    }
                    ev.stop();
                    return true;
                  }
                }
                return false;
              };

              const el::CursorShape canvas_cursor = rt->hovered_id.empty()
                  ? el::CursorShape::Arrow
                  : (rt->hovered_needs_focus ? el::CursorShape::ZoomIn : el::CursorShape::Hand);
              el::Emit(canvas_spec,
                       el::Mod().fillMaxWidth().fixedHeight(viewport_h).cursorShape(canvas_cursor),
                       [&]() { el::ui::PaintBox(pb, el::Mod().fillMaxSize()); });
            });
      });

      // 右下角悬浮「↑ 回到现在」胶囊按钮（150ms 淡入 + 柔和投影，Row 右下对齐防止宽度被拉伸）
      if (ui.anchor_ms != 0 || cur_off > 1.0) {
        el::EmitSpec wrap;
        wrap.kind = el::ComponentKind::Box;
        wrap.layout = el::LayoutKind::Row;
        wrap.hitTestable = false;
        el::Emit(wrap,
                 el::Mod().fillMaxSize().padding(0.f, 0.f, 18.f, 12.f)
                     .alignItems(el::Align::End).justifyContent(el::Justify::End),
                 [&]() {
                   renderTimelineEnterFade(tsHash("tl_ret_now:" + view.session_id), 150, [&]() {
                     auto rvis = std::make_shared<ReturnNowBtnVisual>();
                     rvis->bg = pal.bg_canvas;
                     rvis->hover_bg = pal.bg_hover;
                     rvis->border = pal.border_l1;
                     rvis->shadow = pal.text_primary.withAlpha(dark ? 0.35f : 0.12f);
                     el::EmitSpec rspec;
                     rspec.kind = el::ComponentKind::Box;
                     rspec.layout = el::LayoutKind::Row;
                     rspec.visual = rvis;
                     rspec.draw = drawReturnNowBtn;
                     rspec.interactionPaint = el::InteractionPaintPolicy::Animated;
                     rspec.hitTestable = true;
                     rspec.onEvent = el::ui::makeClickHandler([&bridge, sid = nav_ctx->sid, eff_zoom]() {
                       auto& sess_ui = timelineSessionUiState(sid);
                       clearScheduleHistorySnapshot(sess_ui);
                       sess_ui.scroll_ms = 0.0;
                       sess_ui.zoom = eff_zoom;
                       bridge.requestRecompose();
                     });
                     el::Emit(rspec,
                              el::Mod().padding(12.f, 7.f).gapSize(6.f).alignItems(el::Align::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              [&]() {
                                emitTxt(L"↑", el::Tk::kFontBase, el::Tk::kColorTextPrimary, 11.f, 400);
                                emitTxt(has_new_reports
                                            ? (en ? L"New reports · Back to now" : L"有新报告 · 回到现在")
                                            : (en ? L"Back to now" : L"回到现在"),
                                        el::Tk::kFontBase, el::Tk::kColorTextPrimary, 11.f, 400);
                              });
                   }, el::Mod().alignItems(el::Align::End));
                 });
      }
    });
    }, el::Mod().fillMaxWidth());

    rt->hscroll_ref = hscroll_ref;

    // 布局后同步横向视口宽度与横向滚动位置持久化（按 sid 查询状态，避免异步回调悬垂引用）
    el::detail::postAfterLayout([hscroll_ref, hview_w, sid = view.session_id, rt]() mutable {
      el::Rect r{};
      if (el::nodeRect(hscroll_ref, &r) && r.w > 1.f) {
        if (std::abs(r.w - hview_w.peek()) > 0.5f) {
          hview_w.set(r.w);
        }
        auto& sess_ui = timelineSessionUiState(sid);
        if (!rt->hscroll_restored) {
          rt->hscroll_restored = true;
          if (sess_ui.schedule_scroll_left > 0.5f) {
            el::setScrollOffsetX(hscroll_ref, sess_ui.schedule_scroll_left);
          }
        } else {
          sess_ui.schedule_scroll_left = el::nodeScrollOffsetX(hscroll_ref);
        }
      }
    });

    // 7 天窗口内无报告空态（1.5px 虚线框，对齐原版 .timeline-empty，提供跳转最近一份历史报告按钮）
    if (available.empty()) {
      renderTimelineDashedEmptyBox(
          pal,
          el::Mod().fillMaxWidth().padding(16.f, 24.f).gapSize(8.f).alignItems(el::Align::Center),
          [&]() {
            emitTxt(en ? L"No reports in this range." : L"此时间范围内没有报告",
                    el::Tk::kFontBase, el::Tk::kColorTextSecondary, content_fs * 0.85f);
            if (latest) {
              el::ui::ButtonProps jb{en ? L"Jump to last report" : L"跳转到最后一份报告"};
              jb.size = el::ControlSize::Sm;
              jb.onClick = [&bridge, sid = view.session_id, lvl = latest->level,
                            next_anchor = std::max(latest->end_ms, latest->start_ms + 1),
                            last_received]() {
                auto& sess_ui = timelineSessionUiState(sid);
                sess_ui.focused_level = lvl;
                sess_ui.anchor_ms = next_anchor;
                captureScheduleHistorySnapshot(sess_ui, last_received);
                sess_ui.scroll_ms = 0.0;
                sess_ui.zoom = -1.0;
                bridge.requestRecompose();
              };
              el::ui::Button(jb);
            }
          });
    }
  });
}

}  // namespace dsh::ui
