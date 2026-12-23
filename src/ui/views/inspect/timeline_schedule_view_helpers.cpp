#include "ui/views/inspect/timeline_schedule_view_internal.h"

namespace dsh::ui {
namespace timeline_schedule_detail {

uint64_t tsHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  return h;
}

void emitTxt(std::wstring_view txt,
             el::TokenId font,
             el::TokenId col,
             float sz,
             int weight,
             bool tabular,
             int max_lines,
             el::Modifier mod,
             bool ellipsis) {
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

std::wstring formatDateTimeShort(int64_t ms, bool include_sec) {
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

// 复刻 CSS Grid minmax(48px, w_i fr)：迭代锁定不足 min_col_w 的列，余量按权重分配，保证列头与画布 1px 不差
std::array<float, 5> computeScheduleColumnWidths(float avail_w,
                                                 const std::array<float, 5>& weights,
                                                 int num_levels,
                                                 float min_col_w) {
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
                    int max_lines,
                    bool center_h,
                    bool center_v) {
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

void drawScheduleFrameOver(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ScheduleFrameVisual*>(vp);
  const float div_y = std::floor(v.bounds.y + v.header_h) + 0.5f;
  cv.drawLine({v.bounds.x + 0.5f, div_y}, {v.bounds.right() - 0.5f, div_y}, v.border, 1.25f);
  const el::Rect inset{v.bounds.x + 0.625f, v.bounds.y + 0.625f,
                       std::max(0.f, v.bounds.w - 1.25f), std::max(0.f, v.bounds.h - 1.25f)};
  cv.strokeRoundRect(inset, v.radius, v.border, 1.25f);
}


}  // namespace timeline_schedule_detail
}  // namespace dsh::ui
