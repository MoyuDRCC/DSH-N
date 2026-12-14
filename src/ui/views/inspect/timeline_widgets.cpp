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

// 绘制 180° 平滑旋转的右上箭头（对齐原版 .timeline-dock-action svg 180ms ease）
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
  bool suppress_highlight = false;
};

void drawDockBarSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DockBarSurfaceVisual*>(vp);
  cv.drawShadow(v.bounds, 10.f, 16.f, 0.f, 4.f, v.shadow);
  cv.fillRoundRect(v.bounds, 10.f, v.bg);
  // 使用引擎 60fps hoverT/activeT 平滑插值，并在悬停右侧草稿移除按钮时抑制整条高亮（对齐 .timeline-dock-remove:hover~.timeline-dock-highlight）
  if (!v.suppress_highlight) {
    if (v.activeT > 0.01f) {
      cv.fillRoundRect(v.bounds, 10.f, v.active_bg.scaleAlpha(v.activeT));
    } else if (v.hoverT > 0.01f) {
      cv.fillRoundRect(v.bounds, 10.f, v.hover_bg.scaleAlpha(v.hoverT));
    }
  }
  cv.strokeRoundRect(v.bounds, 10.f, v.border, 0.5f);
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

// 托管时间线 UI 状态库：按会话索引浏览/展开/草稿状态，在会话销毁时显式回收
class TimelineUiStore {
public:
  static TimelineUiStore& shared() {
    static TimelineUiStore instance;
    return instance;
  }
  TimelineSessionUiState& get(const std::string& sid) { return states_[sid]; }
  void erase(const std::string& sid) { states_.erase(sid); }
  void resetToActiveRoot(const std::string& sid) {
    auto& st = states_[sid];
    st.selected_tree_id.clear();
    st.active_tab = 0;
    st.detail_stack_tasks.clear();
    st.detail_stack_reports.clear();
    st.pending_restore_scroll = -1.f;
  }

private:
  std::unordered_map<std::string, TimelineSessionUiState> states_;
};

TimelineSessionUiState& timelineSessionUiState(const std::string& session_id) {
  return TimelineUiStore::shared().get(session_id);
}

void disposeTimelineSessionUiState(const std::string& session_id) {
  TimelineUiStore::shared().erase(session_id);
}

void resetTimelineSessionToActiveRoot(const std::string& session_id) {
  TimelineUiStore::shared().resetToActiveRoot(session_id);
}

void cleanupTimelineStateForRemovedTree(TimelineSessionUiState& ui, const std::string& tree_id) {
  if (ui.selected_tree_id == tree_id) ui.selected_tree_id.clear();
  ui.collapsed_by_tree.erase(tree_id);
  auto eraseMatching = [&](std::vector<TimelineDetailPage>& stack) {
    stack.erase(std::remove_if(stack.begin(), stack.end(),
                               [&](const TimelineDetailPage& pg) { return pg.target.tree_id == tree_id; }),
                stack.end());
  };
  eraseMatching(ui.detail_stack_tasks);
  eraseMatching(ui.detail_stack_reports);
  const std::string draft_prefix = "T:" + tree_id + ":";
  for (auto it = ui.annotation_drafts.begin(); it != ui.annotation_drafts.end(); ) {
    if (it->first.starts_with(draft_prefix)) it = ui.annotation_drafts.erase(it);
    else ++it;
  }
  if (ui.plan_control_error_tree == tree_id) {
    ui.plan_control_error.clear();
    ui.plan_control_error_tree.clear();
    ui.plan_control_error_status.clear();
    ui.plan_control_error_stamp = 0;
  }
}

void renderTimelineHelpIcon(std::wstring_view tip,
                            const DshPalette& pal,
                            float box_size,
                            el::Placement placement) {
  if (tip.empty()) return;
  auto pop_open = el::ui::UseState(false);
  const bool is_pop = pop_open.get();

  el::ui::PopoverProps pp;
  pp.placement = placement;
  pp.trigger = el::ui::PopoverTrigger::Click;
  pp.onOpenChange = [pop_open](bool next) mutable { pop_open.set(next); };
  pp.showArrow = false;
  pp.autoClose = true;
  pp.menuSurface = true;
  pp.width = 300.f;
  pp.anchorMargin = 6.f;
  pp.paddingX = 10.f;
  pp.paddingY = 8.f;
  pp.radius = 10.f;

  el::ui::Popover(
      pp,
      [&]() {
        renderDshTooltip(tip, placement, [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedWidth(box_size).fixedHeight(box_size).alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
              is_pop ? pal.bg_hover : el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f, {},
              [&]() { renderDshIcon(DshIcon::HelpCircle, 14.f, pal.text_tertiary); });
        }, {}, 200, is_pop);
      },
      [&]() {
        emitSmallTxt(tip, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 12.f, 400, false, 0);
      });
}

void openTimelineTreeOrTask(IUiHostBridge& bridge,
                            const std::string& session_id,
                            const std::string& tree_id,
                            const std::string& task_id,
                            bool toggle_if_same_tree) {
  auto& st = timelineSessionUiState(session_id);
  const bool dock_showing_timeline = bridge.isDockTabVisible(L"timeline");
  const bool same_root_view = dock_showing_timeline && task_id.empty() &&
                              st.active_tab == 0 && st.detail_stack_tasks.empty() &&
                              (tree_id.empty() || st.selected_tree_id.empty() || st.selected_tree_id == tree_id);
  if (toggle_if_same_tree && same_root_view) {
    bridge.toggleDockTab(L"timeline", bridge.isEnglish() ? L"Timeline" : L"时间线");
    return;
  }
  if (!tree_id.empty()) st.selected_tree_id = tree_id;
  st.active_tab = 0;
  st.detail_stack_tasks.clear();
  if (!task_id.empty() && !tree_id.empty()) {
    st.detail_stack_tasks.push_back({{TimelineDetailTarget::Kind::Task, tree_id, task_id}, 0.f});
  }
  bridge.openDockTab(L"timeline", bridge.isEnglish() ? L"Timeline" : L"时间线");
  bridge.requestRecompose();
}

std::wstring formatTimelineProgressPct(double value_0_to_1, int decimals) {
  const int d = std::clamp(decimals, 0, 3);
  const double v = std::clamp(value_0_to_1, 0.0, 1.0);
  double pct = v * 100.0;
  if (v < 1.0) {
    const double cap = 100.0 - std::pow(10.0, -d);
    pct = std::min(pct, cap);
  }
  char buf[32]{};
  std::snprintf(buf, sizeof(buf), "%.*f", d, pct);
  return utf::utf8ToWide(buf);
}

std::wstring formatTimelineWeight(double weight) {
  char buf[32]{};
  std::snprintf(buf, sizeof(buf), "%.2f", weight);
  std::string s(buf);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = (s.back() == '.');
    s.pop_back();
    if (dot) break;
  }
  return utf::utf8ToWide(s);
}

std::wstring formatTimelineDuration(int64_t ms, bool english) {
  if (ms < 1000) return english ? L"<1s" : L"<1秒";
  const int64_t sec = ms / 1000;
  if (sec < 60) return std::to_wstring(sec) + (english ? L"s" : L"秒");
  const int64_t mins = sec / 60;
  const int64_t rem_s = sec % 60;
  if (mins < 60) {
    if (rem_s == 0) return std::to_wstring(mins) + (english ? L"m" : L"分钟");
    return std::to_wstring(mins) + (english ? L"m " : L"分 ") + std::to_wstring(rem_s) + (english ? L"s" : L"秒");
  }
  const int64_t hrs = mins / 60;
  const int64_t rem_m = mins % 60;
  if (hrs < 24) {
    if (rem_m == 0) return std::to_wstring(hrs) + (english ? L"h" : L"小时");
    return std::to_wstring(hrs) + (english ? L"h " : L"小时 ") + std::to_wstring(rem_m) + (english ? L"m" : L"分");
  }
  const int64_t days = hrs / 24;
  const int64_t rem_h = hrs % 24;
  if (rem_h == 0) return std::to_wstring(days) + (english ? L"d" : L"天");
  return std::to_wstring(days) + (english ? L"d " : L"天 ") + std::to_wstring(rem_h) + (english ? L"h" : L"小时");
}

std::wstring formatTimelinePeriod(int64_t ms, bool english) {
  if (ms >= 86400000) return formatTimelineWeight(static_cast<double>(ms) / 86400000.0) + (english ? L"d" : L"天");
  if (ms >= 3600000) return formatTimelineWeight(static_cast<double>(ms) / 3600000.0) + (english ? L"h" : L"小时");
  if (ms >= 60000) return formatTimelineWeight(static_cast<double>(ms) / 60000.0) + (english ? L"m" : L"分");
  return std::to_wstring(std::max<int64_t>(1, ms / 1000)) + (english ? L"s" : L"秒");
}

std::wstring localizeTimelineStatus(std::string_view status, bool english) {
  const std::string st = normSt(status);
  if (st == "done") return english ? L"Done" : L"已完成";
  if (st == "active") return english ? L"Active" : L"进行中";
  if (st == "blocked") return english ? L"Blocked" : L"已阻塞";
  if (st == "paused") return english ? L"Paused" : L"已暂停";
  if (st == "retired") return english ? L"Removed from plan" : L"已移出计划";
  return english ? L"Pending" : L"待开始";
}

// 统一状态胶囊标签（对齐原版 Tag.module.css：圆角胶囊、无边框、10-12% 浅语义底色）
void emitTimelineStatusTag(std::string_view status, bool english) {
  const std::string st = normSt(status);
  const std::wstring label = localizeTimelineStatus(st, english);
  el::ui::TagProps tp;
  tp.text = label;
  tp.size = el::ControlSize::Sm;
  tp.round = true;
  tp.bordered = false;
  tp.effect = el::ui::TagEffect::Light;
  if (st == "done") {
    tp.type = 1;  // Success
  } else if (st == "active") {
    tp.type = 4;  // Info / Primary
  } else if (st == "blocked") {
    tp.type = 2;  // Warning
  } else if (st == "retired") {
    tp.type = 0;  // Quiet（柔和弱化色，避免 Plain 模式的实心卡片白底在悬停行上露馅）
    tp.color = el::Tok::color(el::Tk::kColorTextPlaceholder);
  } else {
    tp.type = 0;  // Neutral (pending / paused)
  }
  el::ui::Tag(tp);
}

el::Color timelineStatusColor(std::string_view status, const DshPalette& pal) noexcept {
  const std::string st = normSt(status);
  if (st == "done") return pal.success;
  if (st == "active") return pal.accent;
  if (st == "blocked") return pal.warning;
  if (st == "paused") return pal.text_secondary;
  return pal.text_secondary;
}

el::Color timelinePriorityColor(std::string_view priority, const DshPalette& pal) noexcept {
  if (priority == "P0") return pal.danger;
  if (priority == "P1") return pal.warning;
  if (priority == "P2") return pal.accent;
  return pal.text_secondary;
}

el::Color timelineLevelColor(int level, const DshPalette& pal) noexcept {
  switch (std::clamp(level, 0, 4)) {
    case 0: return pal.accent;
    case 1: return pal.success;
    case 2: return el::Color(0xFF8B5CF6u);  // 紫色（对齐原版 --dsw-alias-state-done-primary）
    case 3: return pal.warning;
    default: return pal.danger;
  }
}

void renderTimelineProgressBar(const TimelineNodeMeasure& measure,
                               float height,
                               int decimals,
                               bool segmented,
                               bool allow_flow,
                               bool english,
                               bool dark_theme,
                               const DshPalette& pal,
                               el::Modifier mod,
                               bool block_row_click) {
  auto tw_st = el::ui::UseState(std::make_shared<SegmentedBarTween>());
  auto tw = tw_st.peek();

  if (!segmented && (tw->hovered_seg != -1 || tw->dismissed || tw->expanded)) {
    ++tw->hover_gen;
    tw->hovered_seg = -1;
    tw->expanded = false;
    tw->dismissed = false;
  }

  const double target_done = segmented ? measure.parts.done.fraction : measure.progress;
  const double target_active = segmented ? measure.parts.active.fraction : 0.0;
  const double target_pending = segmented ? measure.parts.pending.fraction : 0.0;
  const double target_blocked = segmented ? measure.parts.blocked.fraction : 0.0;

  // 组装两阶段悬停分项提示文本（对齐原版 Progress.tsx：立即显摘要，500ms 展开任务标题列表）
  auto describePart = [&](int idx) -> std::wstring {
    const plugin::TimelineProgressPart* p = nullptr;
    if (idx == 0) p = &measure.parts.done;
    else if (idx == 1) p = &measure.parts.active;
    else if (idx == 2) p = &measure.parts.pending;
    else p = &measure.parts.blocked;
    const std::wstring pct = (idx == 0) ? formatTimelineProgressPct(p->fraction, decimals)
                                        : formatRawPct(p->fraction, decimals);
    if (english) {
      static constexpr const wchar_t* kEnLabels[4] = {
          L"Completed work: ", L"Active work: ", L"Work to start: ", L"Blocked work: "};
      return std::wstring(kEnLabels[idx]) + std::to_wstring(p->leaves) + L" (" + pct + L"%)";
    }
    static constexpr const wchar_t* kZhLabels[4] = {
        L" 项已完成的工作 (", L" 项进行中的工作 (", L" 项待开始的工作 (", L" 项阻塞的工作 ("};
    return std::to_wstring(p->leaves) + kZhLabels[idx] + pct + L"%)";
  };

  std::wstring tip;
  if (segmented) {
    const int hseg = tw->hovered_seg;
    auto appendTitles = [&](const plugin::TimelineProgressPart& p) {
      const size_t limit = (p.leaves > 6) ? 5u : 6u;
      const size_t n = std::min(p.titles.size(), limit);
      for (size_t i = 0; i < n; ++i) {
        const std::wstring clean = collapseWhitespaceW(utf::utf8ToWide(p.titles[i]));
        if (!clean.empty()) tip += L"\n- " + clean;
      }
      if (p.leaves > 6) tip += L"\n- ...";
    };
    if (hseg >= 0 && hseg <= 3) {
      tip = describePart(hseg);
      if (tw->expanded) {
        const plugin::TimelineProgressPart& part =
            (hseg == 0) ? measure.parts.done
            : (hseg == 1 ? measure.parts.active : (hseg == 2 ? measure.parts.pending : measure.parts.blocked));
        appendTitles(part);
      }
    } else {
      tip = describePart(0) + L"\n" + describePart(1) + L"\n" + describePart(2) + L"\n" + describePart(3);
    }
  }

  auto emitBar = [&]() {
    el::ui::PaintBoxProps pb;
    // Stack 内部 Leaf 节点不会自动响应 fillMaxSize，需显式按父约束铺满尺寸，防止进度条塌缩为 0×0
    pb.measure = [](const el::Constraints& c) -> el::Size {
      return {el::isFinite(c.maxW) ? c.maxW : 0.f, el::isFinite(c.maxH) ? c.maxH : 0.f};
    };
    pb.paint = [tw, target_done, target_active, target_pending, target_blocked, segmented, allow_flow,
                st_str = measure.status, dark_theme, pal](el::Canvas& cv, const el::Rect& r) {
      if (r.w <= 1.f || r.h <= 1.f) return;
      const double now_ms = el::animationNowMs();
      const double dt_ms = (tw->last_paint_ms > 0.0) ? std::clamp(now_ms - tw->last_paint_ms, 0.0, 100.0) : 16.0;
      tw->last_paint_ms = now_ms;
      const bool reduced = el::isReducedMotion();
      bool need_frame = false;

      // 320ms cubic-bezier(0.2, 0.8, 0.2, 1) 段宽补间
      if (!tw->inited || reduced) {
        tw->inited = true;
        tw->done = tw->from_done = tw->to_done = target_done;
        tw->active = tw->from_active = tw->to_active = target_active;
        tw->pending = tw->from_pending = tw->to_pending = target_pending;
        tw->blocked = tw->from_blocked = tw->to_blocked = target_blocked;
        tw->running = false;
      } else if (std::abs(target_done - tw->to_done) > 1e-4 ||
                 std::abs(target_active - tw->to_active) > 1e-4 ||
                 std::abs(target_pending - tw->to_pending) > 1e-4 ||
                 std::abs(target_blocked - tw->to_blocked) > 1e-4) {
        tw->from_done = tw->done;
        tw->from_active = tw->active;
        tw->from_pending = tw->pending;
        tw->from_blocked = tw->blocked;
        tw->to_done = target_done;
        tw->to_active = target_active;
        tw->to_pending = target_pending;
        tw->to_blocked = target_blocked;
        tw->start_ms = now_ms;
        tw->running = true;
      }
      if (tw->running) {
        const float t = static_cast<float>(std::clamp((now_ms - tw->start_ms) / 320.0, 0.0, 1.0));
        const float p = el::CubicBezier{0.2f, 0.8f, 0.2f, 1.f}.eval(t);
        tw->done = tw->from_done + (tw->to_done - tw->from_done) * p;
        tw->active = tw->from_active + (tw->to_active - tw->from_active) * p;
        tw->pending = tw->from_pending + (tw->to_pending - tw->from_pending) * p;
        tw->blocked = tw->from_blocked + (tw->to_blocked - tw->from_blocked) * p;
        if (t >= 1.f) tw->running = false;
        else need_frame = true;
      }

      // 分段 120ms 悬停亮度与内边框插值
      if (segmented) {
        for (int k = 0; k < 4; ++k) {
          const float goal = (tw->hovered_seg == k) ? 1.f : 0.f;
          if (reduced) {
            tw->seg_hov_t[static_cast<size_t>(k)] = goal;
          } else {
            const float cur = tw->seg_hov_t[static_cast<size_t>(k)];
            const float step = static_cast<float>(dt_ms / 120.0);
            if (cur < goal) {
              tw->seg_hov_t[static_cast<size_t>(k)] = std::min(goal, cur + step);
              need_frame = true;
            } else if (cur > goal) {
              tw->seg_hov_t[static_cast<size_t>(k)] = std::max(goal, cur - step);
              need_frame = true;
            }
          }
        }
      }

      const float rad = r.h * 0.5f;
      cv.fillRoundRect(r, rad, pal.bg_subtle);
      cv.pushRoundRectClip(r, rad);

      if (!segmented) {
        // 非分段模式：180ms 填充色平滑过渡
        const el::Color desired_col = timelineStatusColor(st_str, pal);
        if (!tw->col_inited || reduced) {
          tw->col_inited = true;
          tw->fill_col = tw->from_col = tw->to_col = desired_col;
          tw->col_running = false;
        } else if (!(desired_col == tw->to_col)) {
          tw->from_col = tw->fill_col;
          tw->to_col = desired_col;
          tw->col_start_ms = now_ms;
          tw->col_running = true;
        }
        if (tw->col_running) {
          const float ct = static_cast<float>(std::clamp((now_ms - tw->col_start_ms) / 180.0, 0.0, 1.0));
          const float cp = el::CubicBezier{0.25f, 0.1f, 0.25f, 1.f}.eval(ct);
          tw->fill_col = tw->from_col.mix(tw->to_col, cp);
          if (ct >= 1.f) tw->col_running = false;
          else need_frame = true;
        }
        const float fw = static_cast<float>(std::clamp(tw->done, 0.0, 1.0)) * r.w;
        if (fw > 0.5f) {
          cv.fillRoundRect(el::Rect{r.x, r.y, fw, r.h}, rad, tw->fill_col);
        }
      } else {
        // 严格对齐原版四态绘制顺序与端点圆角：done（绿）→ active（蓝）→ pending（画布底）→ blocked（135° 斜纹靠最右）
        float cx = r.x;
        const float w_done = static_cast<float>(std::clamp(tw->done, 0.0, 1.0)) * r.w;
        const float w_act = static_cast<float>(std::clamp(tw->active, 0.0, 1.0)) * r.w;
        const float w_pend = static_cast<float>(std::clamp(tw->pending, 0.0, 1.0)) * r.w;
        const float w_blk = static_cast<float>(std::clamp(tw->blocked, 0.0, 1.0)) * r.w;
        const bool tip_is_done = (w_act <= 0.5f);

        auto highlightColor = [&](el::Color base, float ht) -> el::Color {
          if (ht <= 0.01f) return base;
          return base.adjustLightness((dark_theme ? 0.07f : 0.05f) * ht);
        };

        if (w_done > 0.5f) {
          const el::Rect dr{cx, r.y, w_done, r.h};
          const el::Corners dc{rad, tip_is_done ? rad : 0.f, tip_is_done ? rad : 0.f, rad};
          const float ht = tw->seg_hov_t[0];
          cv.fillRoundRect(dr, dc, highlightColor(pal.success, ht));
          if (ht > 0.02f) cv.strokeRoundRect(dr, dc, pal.text_primary.withAlpha(ht), 1.f);
          cx += w_done;
        }
        if (w_act > 0.5f) {
          const el::Rect ar{cx, r.y, w_act, r.h};
          const el::Corners ac{0.f, rad, rad, 0.f};
          const float ht = tw->seg_hov_t[1];
          cv.fillRoundRect(ar, ac, highlightColor(pal.accent, ht));
          if (ht > 0.02f) cv.strokeRoundRect(ar, ac, pal.text_primary.withAlpha(ht), 1.f);
          cx += w_act;
        }
        if (w_pend > 0.5f) {
          const el::Rect pr{cx, r.y, w_pend, r.h};
          const float ht = tw->seg_hov_t[2];
          cv.fillRect(pr, highlightColor(pal.bg_canvas, ht));
          if (ht > 0.02f) cv.strokeRoundRect(pr, 0.f, pal.text_primary.withAlpha(ht), 1.f);
          cx += w_pend;
        }
        if (w_blk > 0.5f) {
          // 135° 斜纹阻塞段居最右侧（对齐原版 repeating-linear-gradient(135deg, ... 0 3px, bg 3px 6px)）
          const el::Rect br{cx, r.y, std::max(0.f, r.right() - cx), r.h};
          const el::Corners bc{0.f, rad, rad, 0.f};
          const float ht = tw->seg_hov_t[3];
          cv.pushRoundRectClip(br, bc);
          cv.fillRect(br, highlightColor(pal.bg_canvas, ht));
          const el::Color stripe = pal.text_secondary.withAlpha((dark_theme ? 0.30f : 0.24f) + 0.12f * ht);
          for (float sx = br.x - br.h; sx < br.right() + br.h; sx += 6.f) {
            cv.drawLine({sx, br.y + br.h}, {sx + br.h, br.y}, stripe, 2.5f);
          }
          cv.popClip();
          if (ht > 0.02f) cv.strokeRoundRect(br, bc, pal.text_primary.withAlpha(ht), 1.f);
        }
      }

      // 统一单通道 3s 线性 100° 斜向白光流光扫过（仅 active 状态且未开启减弱动效时触发；保留暗色清透白光增强）
      const float work_w = static_cast<float>(std::clamp(segmented ? (tw->done + tw->active) : tw->done, 0.0, 1.0)) * r.w;
      if (allow_flow && st_str == "active" && work_w > 4.f && !reduced) {
        const float phase = static_cast<float>(std::fmod(now_ms, 3000.0) / 3000.0);
        const float band_w = std::max(28.f, work_w * 0.45f);
        const float bx = r.x - band_w + phase * (work_w + band_w);
        cv.pushRoundRectClip(el::Rect{r.x, r.y, work_w, r.h}, rad);
        const el::Rect strip{bx, r.y, band_w, r.h};
        const el::Color hi = el::Color(0xFFFFFFFFu).withAlpha(dark_theme ? 0.30f : 0.45f);
        el::LinearGradient grad;
        // 100° 斜向高光带（tan(10°) ≈ 0.176）
        grad.start = {strip.x, strip.y};
        grad.end = {strip.right(), strip.y + strip.w * 0.176f};
        grad.stops[0] = {0.15f, hi.withAlpha(0.f)};
        grad.stops[1] = {0.50f, hi};
        grad.stops[2] = {0.85f, hi.withAlpha(0.f)};
        grad.count = 3;
        cv.fillRectGradient(strip, grad);
        cv.popClip();
        need_frame = true;
      }

      cv.popClip();
      cv.strokeRoundRect(r, rad, pal.border_l1, 0.5f);
      if (need_frame) el::requestPaintFrame();
    };

    auto selectSegment = [tw](int seg) {
      if (tw->hovered_seg == seg && !tw->dismissed) return;
      tw->hovered_seg = seg;
      tw->expanded = false;
      tw->dismissed = false;
      const uint64_t gen = ++tw->hover_gen;
      el::requestCompose();
      if (seg >= 0) {
        std::weak_ptr<SegmentedBarTween> weak_tw = tw;
        el::postDelayed(0.5, [weak_tw, gen]() {
          if (auto p = weak_tw.lock(); p && p->hover_gen == gen && p->hovered_seg >= 0 && !p->dismissed) {
            p->expanded = true;
            el::requestCompose();
          }
        });
      }
    };
    auto clearSegment = [tw]() {
      if (tw->hovered_seg == -1 && !tw->dismissed && !tw->expanded) return;
      ++tw->hover_gen;
      tw->hovered_seg = -1;
      tw->expanded = false;
      tw->dismissed = false;
      el::requestCompose();
    };

    el::EmitSpec spec;
    spec.kind = el::ComponentKind::Box;
    spec.layout = el::LayoutKind::Stack;
    spec.focusable = segmented;
    spec.hitTestable = segmented || block_row_click;
    if (segmented || block_row_click) {
      spec.onEvent = [tw, selectSegment, clearSegment, target_done, target_active, target_pending, target_blocked,
                      segmented, block_row_click](el::Event& ev) mutable -> bool {
        const double fracs[4] = {target_done, target_active, target_pending, target_blocked};
        auto segAtX = [&](float x, float w) -> int {
          const double frac = std::clamp(static_cast<double>(x / w), 0.0, 1.0);
          if (frac < target_done) return 0;
          if (frac < target_done + target_active) return 1;
          if (frac < target_done + target_active + target_pending) return 2;
          return 3;
        };
        if (block_row_click && ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (segmented && ev.bounds.w > 1.f) {
            selectSegment(segAtX(ev.pos.x, ev.bounds.w));
          }
          ev.stop();
          return true;
        }
        if (block_row_click && ev.type == el::EventType::PointerUp && ev.button == 0) {
          ev.stop();
          return true;
        }
        if (!segmented) return false;
        if (ev.type == el::EventType::PointerLeave || ev.type == el::EventType::FocusOut) {
          clearSegment();
          return false;
        }
        if (ev.type == el::EventType::FocusIn) {
          for (int k = 0; k < 4; ++k) {
            if (fracs[k] > 1e-6) { selectSegment(k); break; }
          }
          return false;
        }
        if (ev.type == el::EventType::PointerMove && ev.bounds.w > 1.f) {
          selectSegment(segAtX(ev.pos.x, ev.bounds.w));
          return false;
        }
        if (ev.type == el::EventType::KeyDown) {
          if (ev.vk == el::Key::kEscape) {
            ++tw->hover_gen;
            tw->hovered_seg = -1;
            tw->expanded = false;
            tw->dismissed = true;
            el::requestCompose();
            ev.stop();
            return true;
          }
          if (ev.vk == el::Key::kLeft || ev.vk == el::Key::kRight) {
            std::vector<int> vis;
            for (int k = 0; k < 4; ++k) if (fracs[k] > 1e-6) vis.push_back(k);
            if (!vis.empty()) {
              int cur_idx = -1;
              for (int i = 0; i < static_cast<int>(vis.size()); ++i) {
                if (vis[static_cast<size_t>(i)] == tw->hovered_seg) { cur_idx = i; break; }
              }
              const int dir = (ev.vk == el::Key::kRight) ? 1 : -1;
              const int next = (cur_idx < 0)
                  ? (dir == 1 ? 0 : static_cast<int>(vis.size()) - 1)
                  : (cur_idx + dir + static_cast<int>(vis.size())) % static_cast<int>(vis.size());
              selectSegment(vis[static_cast<size_t>(next)]);
              ev.stop();
              return true;
            }
          }
        }
        return false;
      };
    }
    el::Emit(spec, el::Mod().fillMaxSize(), [&]() { el::ui::PaintBox(pb, el::Mod().fillMaxSize()); });
  };

  // 外层容器承载调用方的布局修饰符（如 Row 内的 growWeight / fixedWidth），避免 Tooltip 包装节点吃掉弹性宽度导致进度条塌缩为 0px
  el::ui::Box(std::move(mod).fixedHeight(height), [&]() {
    renderDshTooltip(tip, el::Placement::AboveCenter, emitBar, {}, 80, !(segmented && !tip.empty() && !tw->dismissed));
  });
}

void renderTimelineTaskDock(IUiHostBridge& bridge,
                            const std::shared_ptr<plugin::TimelineService>& svc,
                            const DshPalette& pal) {
  const std::string& sid = bridge.activeSessionId();
  if (!svc || sid.empty()) return;
  const auto snap = svc->snapshot();
  auto it = snap->by_session.find(sid);
  if (it == snap->by_session.end() || it->second.trees.empty()) return;

  const auto& view = it->second;
  const plugin::TimelineTreeView* tree = nullptr;
  for (const auto& tr : view.trees) {
    if (tr.id == view.active_tree_id) { tree = &tr; break; }
  }
  if (!tree) tree = &view.trees.back();
  const TimelineNodeMeasure overall = timelineTreeMeasure(*tree);

  const bool en = bridge.isEnglish();
  const bool dark = bridge.isDarkTheme();
  const auto& ui_st = timelineSessionUiState(sid);
  const bool showing_this_tree =
      bridge.isDockTabVisible(L"timeline") && ui_st.active_tab == 0 && ui_st.detail_stack_tasks.empty() &&
      (ui_st.selected_tree_id.empty() || ui_st.selected_tree_id == tree->id);
  const bool is_draft = !view.has_turn && bridge.isSessionIdleForDraft();

  el::ui::Key(tlHash("timeline_task_dock:" + sid + ":" + tree->id), [&]() {
    auto remove_hot = el::ui::UseState(false);
    auto remove_failed = el::ui::UseState(false);

    auto vis = std::make_shared<DockBarSurfaceVisual>();
    vis->bg = pal.bg_elevated;
    vis->hover_bg = pal.bg_hover;
    vis->active_bg = pal.bg_active;
    vis->border = pal.border_l1;
    vis->shadow = dark ? el::Color(0x45000000u) : el::Color(0x160F1115u);
    vis->suppress_highlight = remove_hot.get();

    el::EmitSpec spec;
    spec.kind = el::ComponentKind::Box;
    spec.layout = el::LayoutKind::Row;
    spec.visual = vis;
    spec.draw = drawDockBarSurface;
    spec.interactionPaint = el::InteractionPaintPolicy::Animated;
    spec.hitTestable = true;
    spec.onEvent = el::ui::makeClickHandler([&bridge, sid, tid = tree->id]() {
      openTimelineTreeOrTask(bridge, sid, tid, {}, true);
    });

    // 对齐原版 TaskDock.tsx：左右微缩进 12px 的 36px 单行胶囊条（标题 + 8px 分段进度条 + 百分比 + 180° 旋转切换按钮）
    el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 0.f), [&]() {
      el::Emit(
          spec,
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(36.f)
              .padding(12.f, 4.f, 5.f, 4.f)
              .gapSize(10.f)
              .alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          [&]() {
            const std::wstring title_w = utf::utf8ToWide(tree->title);
            renderDshTooltip(title_w, el::Placement::AboveStart, [&]() {
              emitSmallTxt(title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 500, false, 1,
                           el::Mod().maxSize(180.f, 20.f));
            }, {}, 500);

            renderTimelineProgressBar(overall, 8.f, snap->progress_decimals, snap->segmented_progress,
                                      true, en, dark, pal,
                                      el::Mod().growWeight(1.f).minSize(24.f, 8.f));

            emitSmallTxt(formatTimelineProgressPct(overall.progress, snap->progress_decimals) + L"%",
                         el::Tk::kFontBase, el::Tk::kColorTextSecondary, 13.f, 400, true);

            renderDshTooltip(
                showing_this_tree ? (en ? L"Hide task tree" : L"收起任务树")
                                  : (en ? L"Open task tree" : L"打开任务树"),
                el::Placement::AboveEnd,
                [&]() {
                  auto arrow_vis = std::make_shared<RotatingArrowVisual>();
                  arrow_vis->angle_deg = 0.f;
                  arrow_vis->color = pal.text_secondary;
                  el::EmitSpec as;
                  as.kind = el::ComponentKind::Box;
                  as.hitTestable = false;
                  as.transition.mask = el::kTransTransform;
                  as.transition.durationMs = 180;
                  as.transition.curve = el::Easing::EaseOut;
                  as.visual = arrow_vis;
                  as.draw = drawRotatingOpenArrow;
                  el::ui::Box(
                      el::Mod().fixedWidth(28.f).fixedHeight(28.f).radius(14.f)
                          .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                      [&]() {
                        el::Emit(as,
                                 el::Mod()
                                     .fixedWidth(16.f)
                                     .fixedHeight(16.f)
                                     .rotate(showing_this_tree ? 180.f : 0.f)
                                     .transformOrigin(0.5f, 0.5f),
                                 [&]() {});
                      });
                }, {}, 500);

            if (is_draft) {
              const std::wstring rm_tip = remove_failed.get()
                  ? (en ? L"Could not remove the task tree. Try again." : L"未能移除任务树，请重试")
                  : (en ? L"Remove imported task tree" : L"移除导入的任务树");
              renderDshTooltip(rm_tip, el::Placement::AboveEnd, [&]() {
                el::EventFn rm_ev = [&bridge, svc, sid, tid = tree->id, en, remove_hot, remove_failed](
                                        el::Event& ev) mutable -> bool {
                  if (ev.type == el::EventType::PointerEnter) {
                    remove_hot.set(true);
                    return false;
                  }
                  if (ev.type == el::EventType::PointerLeave) {
                    remove_hot.set(false);
                    return false;
                  }
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ev.stop();
                    return true;
                  }
                  if (ev.type == el::EventType::PointerUp && ev.button == 0) {
                    ev.stop();
                    const auto res = svc->removeTree(sid, tid, true);
                    if (!res.removed || !res.error.empty()) {
                      remove_failed.set(true);
                      bridge.showToast(en ? L"Could not remove the task tree. Try again." : L"未能移除任务树，请重试", true);
                    } else {
                      remove_failed.set(false);
                      cleanupTimelineStateForRemovedTree(timelineSessionUiState(sid), tid);
                    }
                    bridge.requestRecompose();
                    return true;
                  }
                  return false;
                };
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 14.f, el::Color(0u), 0.f,
                    std::move(rm_ev),
                    [&]() { renderVecIcon(L"close", 13.f, pal.text_secondary); });
              }, {}, 300);
            }
          });
    });
  });
}

TimelineTaskReceiptSummary extractTimelineTaskReceiptSummary(const ChatDisplayItem& item, int decimals) {
  TimelineTaskReceiptSummary out;
  if (!item.hasToolMeta()) return out;
  const nlohmann::json m = item.parseToolMeta();
  if (!m.is_object() || !m.contains("timeline") || !m["timeline"].is_object()) return out;
  const auto& rc = m["timeline"];
  out.valid = true;
  out.tree_id = rc.value("tree", std::string{});
  out.title = utf::utf8ToWide(rc.value("title", std::string{"Task Plan"}));
  const std::wstring before_s = formatTimelineProgressPct(std::clamp(rc.value("before", 0.0), 0.0, 1.0), decimals) + L"%";
  const std::wstring after_s = formatTimelineProgressPct(std::clamp(rc.value("after", 0.0), 0.0, 1.0), decimals) + L"%";
  out.change_text = (before_s == after_s) ? after_s : (before_s + L" → " + after_s);
  return out;
}

bool renderTimelineTaskCard(IUiHostBridge& bridge,
                            const std::shared_ptr<plugin::TimelineService>& svc,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            const nlohmann::json* pre_parsed_meta) {
  nlohmann::json parsed_storage;
  const nlohmann::json* meta_ptr = pre_parsed_meta;
  if (!meta_ptr || !meta_ptr->is_object()) {
    if (!item.hasToolMeta()) return false;
    parsed_storage = item.parseToolMeta();
    meta_ptr = &parsed_storage;
  }
  const nlohmann::json& m = *meta_ptr;
  if (!m.is_object() || m.empty()) return false;
  const std::string ctype = item.tool_card_type.empty() ? m.value("cardType", std::string{}) : item.tool_card_type;
  const bool has_receipt = m.contains("timeline") && m["timeline"].is_object();
  if (ctype != "timeline" && ctype != "timeline_report" && !has_receipt) return false;

  const bool en = bridge.isEnglish();
  const std::string& sid = bridge.activeSessionId();
  const int decimals = svc ? svc->snapshot()->progress_decimals : 2;

  if (!has_receipt) {
    // 兼容旧版未含 timeline receipt 的阶段报告或老记录
    const size_t cnt = (m.contains("tasks") && m["tasks"].is_array()) ? m["tasks"].size() : 0;
    const std::wstring hdr = (ctype == "timeline_report")
        ? (en ? L"Milestone Report" : L"阶段里程碑报告")
        : (en ? (L"Timeline updated (" + std::to_wstring(cnt) + L" tasks)")
              : (L"时间线更新 (" + std::to_wstring(cnt) + L" 项任务)"));
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_sidebar).border(pal.border_card, 0.5f)
            .radius(12.f).padding(14.f, 10.f).gapSize(4.f),
        [&]() {
          emitSmallTxt(hdr, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 500);
          if (const std::string s = m.value("summary", std::string{}); !s.empty()) {
            emitSmallTxt(utf::utf8ToWide(s), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.f);
          }
        });
    return true;
  }

  const auto& rc = m["timeline"];
  const std::string tree_id = rc.value("tree", std::string{});
  const std::wstring title_w = utf::utf8ToWide(rc.value("title", std::string{"Task Plan"}));
  const std::wstring branch_w =
      (rc.contains("branch") && rc["branch"].is_string()) ? utf::utf8ToWide(rc["branch"].get<std::string>()) : std::wstring{};
  const int64_t at_ms = rc.value("at", int64_t{0});
  const int64_t prev_ms = (rc.contains("previousAt") && rc["previousAt"].is_number_integer()) ? rc["previousAt"].get<int64_t>() : 0;
  const double before = std::clamp(rc.value("before", 0.0), 0.0, 1.0);
  const double after = std::clamp(rc.value("after", 0.0), 0.0, 1.0);
  const size_t total = static_cast<size_t>(std::max(0, rc.value("total", 0)));
  const std::wstring before_s = formatTimelineProgressPct(before, decimals);
  const std::wstring after_s = formatTimelineProgressPct(after, decimals);
  const bool pct_changed = (before_s != after_s);
  const bool increased = (after > before + 1e-6);

  // 对齐原版 TaskCard.tsx .timeline-task-card：bg-sidebar 底、0.5px 边框、26px 前后大号进度对比、可点击直达单任务详情
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_sidebar)
          .border(pal.border_card, 0.5f)
          .radius(12.f)
          .padding(0.f, 12.f, 0.f, 0.f)
          .clipContent(),
      [&]() {
        // 顶栏：Timeline 专属图标 + 任务树标题 + 26px 数字 / 13px % 前后对比 + 右上角跳转按钮
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(14.f, 0.f).gapSize(10.f).alignItems(el::Align::Center),
            [&]() {
              el::ui::Row(el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center).clipContent(), [&]() {
                renderDshIcon(DshIcon::Timeline, 14.f, pal.text_secondary);
                renderDshTooltip(title_w, el::Placement::AboveStart, [&]() {
                  emitSmallTxt(title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 500, false, 1,
                               el::Mod().growWeight(1.f));
                }, {}, 500);
              });

              el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::End), [&]() {
                if (pct_changed) {
                  el::ui::Row(el::Mod().alignItems(el::Align::End).gapSize(1.f), [&]() {
                    emitSmallTxt(before_s, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 26.f, 500, true);
                    el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 3.f), [&]() {
                      emitSmallTxt(L"%", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 13.f, 400);
                    });
                  });
                  el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 7.f), [&]() {
                    renderVecIcon(L"chevron-right", 12.f, pal.text_tertiary);
                  });
                }
                el::ui::Row(el::Mod().alignItems(el::Align::End).gapSize(1.f), [&]() {
                  emitSmallTxt(after_s, el::Tk::kFontBase,
                               increased ? el::Tk::kColorSuccess : el::Tk::kColorTextPrimary, 26.f, 500, true);
                  el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 3.f), [&]() {
                    emitSmallTxt(L"%", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 13.f, 400);
                  });
                });
              });

              renderDshTooltip(en ? L"Open task tree" : L"打开任务树", el::Placement::AboveEnd, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedWidth(24.f).fixedHeight(24.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([&bridge, sid, tree_id]() {
                      openTimelineTreeOrTask(bridge, sid, tree_id);
                    }),
                    [&]() {
                      auto av = std::make_shared<RotatingArrowVisual>();
                      av->angle_deg = 0.f;
                      av->color = pal.text_tertiary;
                      el::EmitSpec as; as.kind = el::ComponentKind::Box; as.visual = av; as.draw = drawRotatingOpenArrow;
                      el::Emit(as, el::Mod().fixedWidth(14.f).fixedHeight(14.f), [&]() {});
                    });
              }, {}, 400);
            });

        // 元信息行：分支名 + 精确分钟级间隔文案（对齐原版 TaskCard.tsx:64-73）
        std::wstring time_meta = formatClockHHMM(at_ms);
        if (prev_ms > 0 && at_ms >= prev_ms) {
          const int64_t mins = (at_ms - prev_ms) / 60000;
          const int64_t hrs = mins / 60;
          const int64_t rem_m = mins % 60;
          std::wstring dur;
          if (mins < 1) {
            dur = en ? L"< 1 min" : L"< 1 分钟";
          } else {
            if (hrs > 0) dur += std::to_wstring(hrs) + (en ? L" hour" : L" 小时");
            if (rem_m > 0) {
              if (!dur.empty()) dur += L" ";
              dur += std::to_wstring(rem_m) + (en ? L" min" : L" 分钟");
            }
          }
          time_meta += en ? (L" · " + dur + L" since the last task tree update")
                          : (L" · 距离上次更新任务树 " + dur);
        }
        if (!branch_w.empty() || !time_meta.empty()) {
          el::ui::Row(
              el::Mod().fillMaxWidth().padding(14.f, 2.f, 14.f, 10.f).gapSize(8.f).alignItems(el::Align::Center),
              [&]() {
                emitSmallTxt(branch_w, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, false, 1,
                             el::Mod().growWeight(1.f));
                if (!time_meta.empty()) {
                  emitSmallTxt(time_meta, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, true);
                }
              });
        } else {
          el::ui::Box(el::Mod().fixedHeight(8.f));
        }

        // 任务变更明细行（32px 最小行高 + 0.5px 分隔线 + 点击直达右侧面板对应任务详情）
        if (rc.contains("tasks") && rc["tasks"].is_array() && !rc["tasks"].empty()) {
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
          el::ui::Column(el::Mod().fillMaxWidth().padding(8.f, 4.f, 8.f, 6.f), [&]() {
            const auto& arr = rc["tasks"];
            for (size_t i = 0; i < arr.size(); ++i) {
              const auto& tk = arr[i];
              if (!tk.is_object()) continue;
              if (i > 0) el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
              const std::string tk_id = tk.value("id", std::string{});
              const std::string tk_st = normSt(tk.value("status", std::string{"pending"}));
              const std::wstring tk_title = utf::utf8ToWide(tk.value("title", tk_id));
              const std::wstring tk_note = utf::utf8ToWide(tk.value("note", std::string{}));
              const std::wstring tb = formatTimelineProgressPct(tk.value("before", 0.0), decimals);
              const std::wstring ta = formatTimelineProgressPct(tk.value("after", 0.0), decimals);

              el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                const std::wstring row_tip = tk_title + L"\n" + localizeTimelineStatus(tk_st, en) +
                                             (tk_note.empty() ? std::wstring{} : (L" · " + tk_note));
                renderDshTooltip(row_tip, el::Placement::AboveCenter, [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fillMaxWidth().minSize(0.f, 32.f).padding(6.f, 5.f).gapSize(8.f)
                          .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                      el::ui::makeClickHandler([&bridge, sid, tree_id, tk_id]() {
                        openTimelineTreeOrTask(bridge, sid, tree_id, tk_id);
                      }),
                      [&]() {
                        el::ui::Box(
                            el::Mod().fixedWidth(14.f).fixedHeight(14.f)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() {
                              if (tk_st == "done") {
                                renderDshIcon(DshIcon::CheckMark, 13.f, pal.success.mix(pal.text_primary, 0.30f));
                              } else if (tk_st == "active") {
                                renderVecIcon(L"clock", 13.f, pal.accent);
                              } else {
                                el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f)
                                                .border(timelineStatusColor(tk_st, pal), 1.f));
                              }
                            });

                        el::ui::Row(el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center).clipContent(), [&]() {
                          emitSmallTxt(tk_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 12.f, 400, false, 1,
                                       tk_note.empty() ? el::Mod().growWeight(1.f) : el::Mod().maxSize(240.f, 18.f));
                          if (!tk_note.empty()) {
                            emitSmallTxt(tk_note, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, false, 1,
                                         el::Mod().growWeight(1.f));
                          }
                        });

                        if (tk_st == "blocked" || tk_st == "paused" || tk_st == "retired") {
                          el::ui::Box(
                              el::Mod().padding(4.f, 1.f).radius(4.f)
                                  .background(tk_st == "blocked" ? pal.warning.withAlpha(0.16f) : el::Color(0u)),
                              [&]() {
                                emitSmallTxt(localizeTimelineStatus(tk_st, en), el::Tk::kFontBase,
                                             tk_st == "blocked" ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary, 10.f);
                              });
                        }

                        el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                          if (tb != ta) {
                            emitSmallTxt(tb + L"%", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, true);
                            renderVecIcon(L"chevron-right", 10.f, pal.text_tertiary);
                          }
                          emitSmallTxt(ta + L"%", el::Tk::kFontBase, el::Tk::kColorTextPrimary, 11.f, 400, true);
                        });
                      });
                }, {}, 500);
              });
            }
          });
        }

        if (rc.contains("tasks") && rc["tasks"].is_array() && total > rc["tasks"].size()) {
          const size_t more = total - rc["tasks"].size();
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fillMaxWidth().fixedHeight(32.f).gapSize(6.f)
                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 0.f, el::Color(0u), 0.f,
              el::ui::makeClickHandler([&bridge, sid, tree_id]() {
                openTimelineTreeOrTask(bridge, sid, tree_id);
              }),
              [&]() {
                const std::wstring mlbl = en ? (L"Open task tree · " + std::to_wstring(more) + L" more changes")
                                             : (L"打开任务树 · 另有 " + std::to_wstring(more) + L" 项更新");
                emitSmallTxt(mlbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f);
                auto av = std::make_shared<RotatingArrowVisual>();
                av->angle_deg = 0.f;
                av->color = pal.text_secondary;
                el::EmitSpec as;
                as.kind = el::ComponentKind::Box;
                as.visual = av;
                as.draw = drawRotatingOpenArrow;
                el::Emit(as, el::Mod().fixedWidth(14.f).fixedHeight(14.f), [&]() {});
              });
        }
      });
  return true;
}

}  // namespace dsh::ui
