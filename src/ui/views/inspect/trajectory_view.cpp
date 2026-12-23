#include "ui/views/inspect/inspect_views.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

bool containsInsensitiveUtf8(std::string_view hay, std::string_view needle) {
  if (needle.empty()) return true;
  if (hay.size() < needle.size()) return false;
  auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(), [](char a, char b) {
    const auto ua = static_cast<unsigned char>(a);
    const auto ub = static_cast<unsigned char>(b);
    const char la = (ua >= 'A' && ua <= 'Z') ? static_cast<char>(ua + ('a' - 'A')) : a;
    const char lb = (ub >= 'A' && ub <= 'Z') ? static_cast<char>(ub + ('a' - 'A')) : b;
    return la == lb;
  });
  return it != hay.end();
}

// 语义泳道色板（对齐原版 TrajectoryTimeline.module.css）
el::Color cellKindColor(TrajectoryCellKind kind, bool is_error) {
  if (is_error) return el::Color(0xFFE05252u);
  switch (kind) {
    case TrajectoryCellKind::System:    return el::Color(0xFF81858Cu);
    case TrajectoryCellKind::User:      return el::Color(0xFF4D6BFEu);
    case TrajectoryCellKind::Context:   return el::Color(0xFF3DA86Fu);
    case TrajectoryCellKind::Compacted: return el::Color(0xFFD97706u);
    case TrajectoryCellKind::Assistant: return el::Color(0xFF8B6CE8u);
    case TrajectoryCellKind::Tool:
    case TrajectoryCellKind::SubTool:   return el::Color(0xFFE5953Cu);
    case TrajectoryCellKind::Event:     return el::Color(0xFF81858Cu);
  }
  return el::Color(0xFF81858Cu);
}

DshIcon iconForCellKind(TrajectoryCellKind kind) noexcept {
  switch (kind) {
    case TrajectoryCellKind::System:    return DshIcon::SettingsGear;
    case TrajectoryCellKind::User:      return DshIcon::UserOutline;
    case TrajectoryCellKind::Context:   return DshIcon::InfoCircle;
    case TrajectoryCellKind::Compacted: return DshIcon::CompactCircle;
    case TrajectoryCellKind::Assistant: return DshIcon::Sparkle;
    case TrajectoryCellKind::Tool:
    case TrajectoryCellKind::SubTool:   return DshIcon::WrenchTool;
    case TrajectoryCellKind::Event:     return DshIcon::InfoCircle;
  }
  return DshIcon::InfoCircle;
}

std::wstring_view labelForCellKind(TrajectoryCellKind kind, bool en) noexcept {
  switch (kind) {
    case TrajectoryCellKind::System:    return en ? L"System" : L"系统";
    case TrajectoryCellKind::User:      return en ? L"User" : L"用户";
    case TrajectoryCellKind::Context:   return en ? L"Context" : L"上下文";
    case TrajectoryCellKind::Compacted: return en ? L"Compacted" : L"已压缩";
    case TrajectoryCellKind::Assistant: return en ? L"Assistant" : L"助手";
    case TrajectoryCellKind::Tool:      return en ? L"Tool" : L"工具";
    case TrajectoryCellKind::SubTool:   return en ? L"Sub-tool" : L"子工具";
    case TrajectoryCellKind::Event:     return en ? L"Event" : L"事件";
  }
  return en ? L"Event" : L"事件";
}

// 空格分隔多词全字段检索
bool matchesTrajectoryQuery(const TrajectoryRow& r, std::wstring_view query) {
  if (query.empty()) return true;
  size_t pos = 0;
  while (pos < query.size()) {
    while (pos < query.size() && query[pos] == L' ') ++pos;
    if (pos >= query.size()) break;
    size_t end = query.find(L' ', pos);
    if (end == std::wstring_view::npos) end = query.size();
    const std::wstring_view tok_w = query.substr(pos, end - pos);
    const std::string tok_u8 = utf::wideToUtf8(tok_w);
    const bool hit = containsInsensitiveW(r.summary, tok_w) ||
                     containsInsensitiveW(r.type, tok_w) ||
                     containsInsensitiveW(r.role_tag, tok_w) ||
                     containsInsensitiveW(r.model_badge, tok_w) ||
                     containsInsensitiveUtf8(r.inspector.tool_name, tok_u8) ||
                     containsInsensitiveUtf8(r.inspector.call_id, tok_u8) ||
                     (r.inspector.options_json && containsInsensitiveUtf8(*r.inspector.options_json, tok_u8));
    if (!hit) return false;
    pos = end;
  }
  return true;
}

std::wstring formatDurationShort(int64_t ms) {
  if (ms <= 0) return {};
  if (ms >= 1000) {
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"%.1fs", static_cast<double>(ms) / 1000.0);
    return buf;
  }
  return std::to_wstring(ms) + L"ms";
}

std::wstring formatTokensShort(int64_t tokens) {
  if (tokens <= 0) return {};
  if (tokens >= 1'000'000) {
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"%.1fM", static_cast<double>(tokens) / 1'000'000.0);
    return buf;
  }
  if (tokens >= 1000) {
    wchar_t buf[32]{};
    std::swprintf(buf, std::size(buf), L"%.1fK", static_cast<double>(tokens) / 1000.0);
    return buf;
  }
  return std::to_wstring(tokens);
}

// 计算时间轴条带几何（actual_duration=true 按记录时长，false 为等宽 8px 序列块）
void computeSpanGeometry(const TrajectoryRow& tr, bool actual_duration, float track_w,
                         float& out_x, float& out_w, float& out_norm_s, float& out_norm_e) {
  if (actual_duration) {
    out_norm_s = std::clamp(tr.dur_start, 0.f, 1.f);
    const float nw = std::max(0.002f, tr.dur_width);
    out_norm_e = std::min(1.f, out_norm_s + nw);
    out_x = out_norm_s * track_w;
    out_w = std::max(2.f, std::min(track_w - out_x, nw * track_w) - 1.f);
  } else {
    out_norm_s = std::clamp(tr.rel_start, 0.f, 1.f);
    const float nw = std::max(0.004f, tr.rel_width);
    out_norm_e = std::min(1.f, out_norm_s + nw);
    out_x = out_norm_s * track_w;
    out_w = std::clamp(nw * track_w - 1.5f, 3.f, 8.f);
  }
}

int hitTestTimelineSpan(const std::vector<TrajectoryRow>& rows,
                        bool actual_duration,
                        const el::Rect& r,
                        float local_x,
                        float local_y) {
  if (r.w <= 4.f || r.h <= 4.f || rows.empty()) return -1;
  for (size_t idx = rows.size(); idx-- > 0;) {
    const auto& tr = rows[idx];
    if (tr.level < TrajectoryRow::Level::Cell) continue;
    const int lane = std::clamp(tr.lane, 0, 2);
    float bx = 0.f, bw = 0.f, ns = 0.f, ne = 0.f;
    computeSpanGeometry(tr, actual_duration, r.w, bx, bw, ns, ne);
    const float by = 7.f + static_cast<float>(lane) * 14.f;
    if (local_x >= bx - 2.f && local_x <= bx + bw + 2.f &&
        local_y >= by - 3.f && local_y <= by + 11.f) {
      return static_cast<int>(idx);
    }
  }
  return -1;
}

std::wstring buildBarTooltipText(const TrajectoryRow& tr, bool en) {
  std::wstring tip(labelForCellKind(tr.cell_kind, en));
  if (!tr.summary.empty()) {
    constexpr size_t kMaxSummary = 52;
    tip += L" · ";
    tip += (tr.summary.size() > kMaxSummary) ? (tr.summary.substr(0, kMaxSummary) + L"…") : tr.summary;
  }
  if (tr.duration_ms > 0) tip += L" · " + formatDurationShort(tr.duration_ms);
  if (tr.tokens > 0) tip += L" · " + formatTokensShort(tr.tokens) + L" tok";
  return tip;
}

// 紧凑工具栏幽灵按钮（对齐 TrajectoryToolbar.module.css：h=20, r=8, 松开按键生效）
void renderToolbarGhostBtn(uint64_t key,
                           const DshPalette& pal,
                           std::wstring_view tooltip_txt,
                           bool active,
                           el::Slot content,
                           std::function<void()> on_click) {
  el::ui::Key(key, [&]() {
    renderDshTooltip(
        tooltip_txt, el::Placement::BelowCenter,
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fixedHeight(20.f)
                  .padding(6.f, 0.f)
                  .gapSize(4.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              active ? pal.bg_hover : el::Color(0u),
              pal.bg_hover,
              8.f,
              el::Color(0u),
              0.f,
              el::ui::makeClickHandler(std::move(on_click)),
              std::move(content));
        },
        {}, 350);
  });
}

struct TrajectoryUiState {
  std::string seen_sid;
  uint64_t seen_gen = 0;
  uint64_t seen_focus_rev = 0;
  bool actual_duration = false;  // 默认等宽块，点击「时长」切入实际时长比例（对齐原版）
  std::unordered_set<uint64_t> collapsed_keys;
  bool collapse_sub_calls = false;
  int selected_raw_idx = -1;
  int hovered_bar_idx = -1;
  float hover_local_x = -1.f;
  bool inspector_open = false;   // 默认展示完整台账表，点击行后展开右侧检视面板
  bool scroll_to_selected = false;
  bool range_active = false;
  bool dragging_brush = false;
  float drag_down_x = 0.f;
  float brush_anchor = 0.f;
  float range_min = 0.f;
  float range_max = 1.f;
  el::ui::VirtualListProps::Api vl_api{};
  bool has_vl_api = false;
};

struct TrajectoryFilterResult {
  std::shared_ptr<std::vector<size_t>> visible_indices;
  std::shared_ptr<std::vector<uint8_t>> row_search_matches;
  size_t selected_v_idx = SIZE_MAX;
  bool all_turns_collapsed = false;
  bool all_steps_collapsed = false;
};

// 同步会话切换、越界校准以及来自对话卡片的「在轨迹中查看」定位跳转
void syncTrajectoryUiState(const std::shared_ptr<AppController>& ctrl,
                           const std::vector<TrajectoryRow>& rows,
                           const std::wstring& flt,
                           const std::shared_ptr<TrajectoryUiState>& st) {
  const uint64_t cur_gen = ctrl->chatViewGeneration();
  if (st->seen_sid != ctrl->activeSessionId()) {
    st->seen_sid = ctrl->activeSessionId();
    st->seen_gen = cur_gen;
    st->collapsed_keys.clear();
    st->collapse_sub_calls = false;
    st->selected_raw_idx = -1;
    st->hovered_bar_idx = -1;
    st->hover_local_x = -1.f;
    st->inspector_open = false;
    st->scroll_to_selected = false;
    st->range_active = false;
    st->dragging_brush = false;
    st->range_min = 0.f;
    st->range_max = 1.f;
    st->has_vl_api = false;
  }

  if (st->seen_gen != cur_gen ||
      (st->selected_raw_idx < 0 && !rows.empty()) ||
      (st->selected_raw_idx >= 0 && static_cast<size_t>(st->selected_raw_idx) >= rows.size())) {
    st->seen_gen = cur_gen;
    if (st->hovered_bar_idx >= 0 && static_cast<size_t>(st->hovered_bar_idx) >= rows.size()) {
      st->hovered_bar_idx = -1;
    }
    if (st->selected_raw_idx >= 0 && static_cast<size_t>(st->selected_raw_idx) >= rows.size()) {
      st->selected_raw_idx = rows.empty() ? -1 : static_cast<int>(rows.size() - 1);
    }
    if (st->selected_raw_idx < 0 && !rows.empty()) {
      for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].level == TrajectoryRow::Level::Cell) {
          st->selected_raw_idx = static_cast<int>(i);
          break;
        }
      }
      if (st->selected_raw_idx < 0) st->selected_raw_idx = 0;
    }
  }

  if (st->seen_focus_rev != ctrl->trajectoryFocusRevision() && !rows.empty()) {
    const std::string& target_cid = ctrl->focusedTrajectoryCallId();
    const uint64_t target_seq = ctrl->focusedTrajectorySeq();
    for (size_t i = 0; i < rows.size(); ++i) {
      const bool match_cid = !target_cid.empty() && rows[i].call_id == target_cid;
      const bool match_seq = target_cid.empty() && target_seq > 0 && rows[i].seq == target_seq;
      if (!match_cid && !match_seq) continue;
      st->selected_raw_idx = static_cast<int>(i);
      st->inspector_open = true;
      st->range_active = false;
      if (!flt.empty() && !matchesTrajectoryQuery(rows[i], flt)) {
        ctrl->setTrajectoryFilter(L"");
      }
      if (rows[i].parent_turn_key != 0) st->collapsed_keys.erase(rows[i].parent_turn_key);
      if (rows[i].parent_step_key != 0) st->collapsed_keys.erase(rows[i].parent_step_key);
      if (rows[i].level == TrajectoryRow::Level::SubCell) st->collapse_sub_calls = false;
      st->scroll_to_selected = true;
      st->seen_focus_rev = ctrl->trajectoryFocusRevision();
      break;
    }
  }
}

// 统计轮次/调用折叠态，并按搜索词与时间轴框选区间构建可视索引表
TrajectoryFilterResult buildVisibleTrajectoryIndices(const std::vector<TrajectoryRow>& rows,
                                                     const std::wstring& flt,
                                                     const std::shared_ptr<TrajectoryUiState>& st) {
  TrajectoryFilterResult res;
  res.visible_indices = std::make_shared<std::vector<size_t>>();
  res.visible_indices->reserve(rows.size());
  res.row_search_matches = std::make_shared<std::vector<uint8_t>>(rows.size(), 1u);

  size_t total_turns = 0, collapsed_turns = 0;
  size_t total_steps = 0, collapsed_steps = 0;
  for (const auto& r : rows) {
    if (r.level == TrajectoryRow::Level::TurnGroup && r.group_key != 0) {
      ++total_turns;
      if (st->collapsed_keys.contains(r.group_key)) ++collapsed_turns;
    } else if (r.level == TrajectoryRow::Level::StepGroup && r.group_key != 0) {
      ++total_steps;
      if (st->collapsed_keys.contains(r.group_key)) ++collapsed_steps;
    }
  }
  res.all_turns_collapsed = (total_turns > 0 && collapsed_turns == total_turns);
  res.all_steps_collapsed = (total_steps > 0 && collapsed_steps == total_steps);

  if (!flt.empty()) {
    for (size_t i = 0; i < rows.size(); ++i) {
      (*res.row_search_matches)[i] = matchesTrajectoryQuery(rows[i], flt) ? 1u : 0u;
    }
  }

  const bool filter_active = !flt.empty() || st->range_active;
  if (!filter_active) {
    for (size_t i = 0; i < rows.size(); ++i) {
      const auto& r = rows[i];
      if (r.parent_turn_key != 0 && st->collapsed_keys.contains(r.parent_turn_key)) continue;
      if (r.parent_step_key != 0 && st->collapsed_keys.contains(r.parent_step_key)) continue;
      if (st->collapse_sub_calls && r.level == TrajectoryRow::Level::SubCell) continue;
      if (static_cast<int>(i) == st->selected_raw_idx) res.selected_v_idx = res.visible_indices->size();
      res.visible_indices->push_back(i);
    }
    return res;
  }

  std::vector<uint8_t> leaf_matched(rows.size(), 0u);
  std::unordered_set<uint64_t> active_turns;
  std::unordered_set<uint64_t> active_steps;
  for (size_t i = 0; i < rows.size(); ++i) {
    const auto& r = rows[i];
    if (r.level < TrajectoryRow::Level::Cell) continue;
    if (!flt.empty() && !(*res.row_search_matches)[i]) continue;
    if (st->range_active) {
      float bx = 0.f, bw = 0.f, ns = 0.f, ne = 0.f;
      computeSpanGeometry(r, st->actual_duration, 1000.f, bx, bw, ns, ne);
      if (ne + 0.004f < st->range_min || ns - 0.004f > st->range_max) continue;
    }
    leaf_matched[i] = 1u;
    if (r.parent_turn_key != 0) active_turns.insert(r.parent_turn_key);
    if (r.parent_step_key != 0) active_steps.insert(r.parent_step_key);
  }

  for (size_t i = 0; i < rows.size(); ++i) {
    const auto& r = rows[i];
    if (r.level == TrajectoryRow::Level::TurnGroup) {
      if (!active_turns.contains(r.group_key)) continue;
    } else if (r.level == TrajectoryRow::Level::StepGroup) {
      if (!active_steps.contains(r.group_key)) continue;
      if (flt.empty() && r.parent_turn_key != 0 && st->collapsed_keys.contains(r.parent_turn_key)) continue;
    } else {
      if (!leaf_matched[i]) continue;
      if (flt.empty()) {
        if (r.parent_turn_key != 0 && st->collapsed_keys.contains(r.parent_turn_key)) continue;
        if (r.parent_step_key != 0 && st->collapsed_keys.contains(r.parent_step_key)) continue;
        if (st->collapse_sub_calls && r.level == TrajectoryRow::Level::SubCell) continue;
      }
    }
    if (static_cast<int>(i) == st->selected_raw_idx) res.selected_v_idx = res.visible_indices->size();
    res.visible_indices->push_back(i);
  }
  return res;
}

// 1) 顶部 30px 精简工具栏（时长 / 轮次 / 调用 / 子调用 + 紧凑搜索框）
void renderTrajectoryToolbar(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const std::wstring& flt,
                             const std::shared_ptr<TrajectoryUiState>& st,
                             const TrajectoryFilterResult& filt,
                             const std::function<void()>& bump) {
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .minSize(0.f, 30.f)
          .padding(8.f, 4.f)
          .gapSize(4.f)
          .alignItems(el::Align::Center)
          .background(pal.bg_surface),
      [&]() {
        renderToolbarGhostBtn(
            0x7A01u, pal,
            st->actual_duration ? ctrl->tr(L"使用等宽操作", L"Use equal-width blocks")
                                : ctrl->tr(L"使用实际时长", L"Use actual duration"),
            st->actual_duration,
            [&]() {
              renderDshIcon(DshIcon::CalendarClock, 12.f,
                            st->actual_duration ? pal.text_primary : pal.text_tertiary);
              el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
              f.size = 12.f;
              f.lineHeight = 16.f;
              el::ui::TextProps tp{ctrl->tr(L"时长", L"Duration"), el::Tk::kFontBase,
                                   st->actual_duration ? el::Tk::kColorTextPrimary : el::Tk::kColorTextPlaceholder};
              tp.fontSpec = &f;
              el::ui::Text(tp);
            },
            [st, bump]() {
              // 切换坐标系时清空旧框选区间，避免两套归一化比例错位
              st->actual_duration = !st->actual_duration;
              st->range_active = false;
              st->range_min = 0.f;
              st->range_max = 1.f;
              bump();
            });

        auto emitFoldAction = [&](uint64_t key, std::wstring_view lbl, std::wstring_view tip,
                                  bool collapsed, std::function<void()> cb) {
          renderToolbarGhostBtn(
              key, pal, tip, collapsed,
              [&]() {
                el::FontSpec icf = el::Tok::font(el::Tk::kFontMono);
                icf.size = 13.f;
                icf.lineHeight = 14.f;
                const el::TokenId fg = collapsed ? el::Tk::kColorTextPrimary : el::Tk::kColorTextPlaceholder;
                el::ui::TextProps ip{collapsed ? L"⊞" : L"⊟", el::Tk::kFontMono, fg};
                ip.fontSpec = &icf;
                el::ui::Text(ip);

                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 12.f;
                tf.lineHeight = 16.f;
                el::ui::TextProps tp{lbl, el::Tk::kFontBase, fg};
                tp.fontSpec = &tf;
                el::ui::Text(tp);
              },
              std::move(cb));
        };

        emitFoldAction(
            0x7A02u, ctrl->tr(L"轮次", L"Turns"),
            filt.all_turns_collapsed ? ctrl->tr(L"展开所有轮次", L"Expand all turns")
                                     : ctrl->tr(L"收起所有轮次", L"Collapse all turns"),
            filt.all_turns_collapsed,
            [st, ctrl, collapsed = filt.all_turns_collapsed, bump]() {
              for (const auto& r : ctrl->trajectoryRows()) {
                if (r.level == TrajectoryRow::Level::TurnGroup && r.group_key != 0) {
                  if (collapsed) st->collapsed_keys.erase(r.group_key);
                  else st->collapsed_keys.insert(r.group_key);
                }
              }
              bump();
            });

        emitFoldAction(
            0x7A03u, ctrl->tr(L"调用", L"Calls"),
            filt.all_steps_collapsed ? ctrl->tr(L"展开所有调用", L"Expand all calls")
                                     : ctrl->tr(L"收起所有调用", L"Collapse all calls"),
            filt.all_steps_collapsed,
            [st, ctrl, collapsed = filt.all_steps_collapsed, bump]() {
              for (const auto& r : ctrl->trajectoryRows()) {
                if (r.level == TrajectoryRow::Level::StepGroup && r.group_key != 0) {
                  if (collapsed) st->collapsed_keys.erase(r.group_key);
                  else st->collapsed_keys.insert(r.group_key);
                }
              }
              bump();
            });

        emitFoldAction(
            0x7A04u, ctrl->tr(L"子调用", L"Sub-calls"),
            st->collapse_sub_calls ? ctrl->tr(L"展开所有子调用", L"Expand all sub-calls")
                                   : ctrl->tr(L"收起所有子调用", L"Collapse all sub-calls"),
            st->collapse_sub_calls,
            [st, bump]() {
              st->collapse_sub_calls = !st->collapse_sub_calls;
              bump();
            });

        if (st->range_active) {
          renderToolbarGhostBtn(
              0x7A05u, pal, ctrl->tr(L"清除时间轴框选范围", L"Clear timeline range"), true,
              [&]() {
                el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
                rf.size = 11.5f;
                rf.weight = 500;
                el::ui::TextProps rp{ctrl->tr(L"清除区间 ×", L"Reset range ×"),
                                     el::Tk::kFontBase, el::Tk::kColorPrimary};
                rp.fontSpec = &rf;
                el::ui::Text(rp);
              },
              [st, bump]() {
                st->range_active = false;
                st->range_min = 0.f;
                st->range_max = 1.f;
                bump();
              });
        }

        el::ui::Box(el::Mod().growWeight(1.f));

        // 右侧紧凑搜索框（对齐 TrajectoryToolbar.module.css .search）
        el::ui::InputProps si;
        si.value = flt;
        si.placeholder = ctrl->tr(L"搜索", L"Search");
        si.prefixIcon = L"search";
        si.clearable = true;
        si.size = el::ControlSize::Sm;
        si.onChange = [ctrl](std::wstring v) { ctrl->setTrajectoryFilter(std::move(v)); };
        el::ui::Input(si, el::Mod().fixedWidth(176.f).fixedHeight(24.f));
      });
}

// 2) 全宽 50px 三泳道交互时间轴（悬停竖线走零重组重绘，仅命中变化或框选变动才重组）
void renderTrajectoryTimeline(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const std::vector<TrajectoryRow>& rows,
                              const std::wstring& flt,
                              const std::shared_ptr<TrajectoryUiState>& st,
                              const std::shared_ptr<std::vector<uint8_t>>& row_search_matches,
                              const std::function<void()>& bump) {
  const bool en = ctrl->isEnglish();
  const bool dark = ctrl->isDarkTheme();
  auto tl_box_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});

  std::wstring hover_tip;
  if (!st->dragging_brush && st->hovered_bar_idx >= 0 &&
      static_cast<size_t>(st->hovered_bar_idx) < rows.size()) {
    hover_tip = buildBarTooltipText(rows[static_cast<size_t>(st->hovered_bar_idx)], en);
  }

  el::ui::Row(
      el::Mod().fillMaxWidth().fixedHeight(50.f).background(pal.bg_subtle),
      [&]() {
        // 左侧 44px 三泳道标签列（输入 / 模型 / 工具）
        el::ui::Column(
            el::Mod().fixedWidth(44.f).fillMaxHeight().padding(0.f, 5.f, 4.f, 5.f).gapSize(4.f).alignItems(el::Align::End),
            [&]() {
              for (const wchar_t* ln : {en ? L"Input" : L"输入",
                                        en ? L"Model" : L"模型",
                                        en ? L"Tool" : L"工具"}) {
                el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                lf.size = 10.f;
                lf.lineHeight = 10.f;
                el::ui::TextProps lp{ln, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                lp.fontSpec = &lf;
                el::ui::Text(lp);
              }
            });
        el::ui::Box(el::Mod().fixedWidth(0.5f).fillMaxHeight().background(pal.border_l1));

        el::ui::Box(el::Mod().growWeight(1.f).fillMaxHeight(), [&]() {
          renderDshTooltip(
              hover_tip, el::Placement::BelowCenter,
              [&]() {
                tl_box_ref.mutate() = el::ui::Box(
                    el::Mod().fillMaxSize().cursorShape(el::CursorShape::Hand),
                    [ctrl, st, tl_box_ref, bump](el::Event& ev) mutable -> bool {
                      el::Rect r{};
                      if (!tl_box_ref.peek().valid() || !el::nodeRect(tl_box_ref.peek(), &r) || r.w <= 4.f) {
                        return false;
                      }
                      const float norm_x = std::clamp(ev.pos.x / r.w, 0.f, 1.f);
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        st->dragging_brush = true;
                        st->drag_down_x = ev.pos.x;
                        st->brush_anchor = norm_x;
                        st->range_min = norm_x;
                        st->range_max = norm_x;
                        ev.stop();
                        return true;
                      }
                      if (ev.type == el::EventType::PointerMove) {
                        st->hover_local_x = ev.pos.x;
                        if (st->dragging_brush) {
                          if (std::abs(ev.pos.x - st->drag_down_x) >= 4.f) {
                            st->range_min = std::min(st->brush_anchor, norm_x);
                            st->range_max = std::max(st->brush_anchor, norm_x);
                            st->range_active = (st->range_max - st->range_min) > 0.015f;
                            st->hovered_bar_idx = -1;
                            bump();
                          } else {
                            el::requestRedraw();
                          }
                          return true;
                        }
                        const int prev_hit = st->hovered_bar_idx;
                        const int hit = hitTestTimelineSpan(
                            ctrl->trajectoryRows(), st->actual_duration, r, ev.pos.x, ev.pos.y);
                        st->hovered_bar_idx = hit;
                        // 仅在命中条带变化（需刷新 Tooltip）时触发重组，普通悬停竖线移动走零重组重绘
                        if (hit != prev_hit) bump();
                        else el::requestRedraw();
                        return false;
                      }
                      if (ev.type == el::EventType::PointerLeave) {
                        const bool bar_changed = (st->hovered_bar_idx != -1);
                        const bool line_visible = (st->hover_local_x >= 0.f);
                        st->hovered_bar_idx = -1;
                        st->hover_local_x = -1.f;
                        if (bar_changed) bump();
                        else if (line_visible) el::requestRedraw();
                        return false;
                      }
                      if (ev.type == el::EventType::PointerUp && st->dragging_brush) {
                        st->dragging_brush = false;
                        // 窗口失焦时引擎派发哨兵坐标（< -1e5），直接取消拖拽而不误触发框选或点击
                        if (ev.windowPos.x < -1e5f) {
                          st->range_active = false;
                          bump();
                          return true;
                        }
                        const float drag_dx = ev.pos.x - st->drag_down_x;
                        if (std::abs(drag_dx) < 4.f) {
                          const auto& cur_rows = ctrl->trajectoryRows();
                          const int hit = hitTestTimelineSpan(
                              cur_rows, st->actual_duration, r, ev.pos.x, ev.pos.y);
                          if (hit >= 0 && static_cast<size_t>(hit) < cur_rows.size()) {
                            const auto& target = cur_rows[static_cast<size_t>(hit)];
                            st->selected_raw_idx = hit;
                            st->inspector_open = true;
                            st->scroll_to_selected = true;
                            if (target.parent_turn_key != 0) st->collapsed_keys.erase(target.parent_turn_key);
                            if (target.parent_step_key != 0) st->collapsed_keys.erase(target.parent_step_key);
                            if (target.level == TrajectoryRow::Level::SubCell) st->collapse_sub_calls = false;
                          } else {
                            st->range_active = false;
                          }
                        } else if ((st->range_max - st->range_min) <= 0.015f) {
                          st->range_active = false;
                        }
                        bump();
                        return true;
                      }
                      return false;
                    },
                    [&]() {
                      el::ui::PaintBoxProps tl_pb;
                      tl_pb.paint = [ctrl, pal, st, row_search_matches, has_flt = !flt.empty(), dark](
                                        el::Canvas& cv, const el::Rect& r) {
                        const auto& cur_rows = ctrl->trajectoryRows();
                        // 轮次边界 0.5px 竖线
                        int prev_turn = -1;
                        for (size_t i = 0; i < cur_rows.size(); ++i) {
                          const auto& tr = cur_rows[i];
                          if (tr.level < TrajectoryRow::Level::Cell) continue;
                          float bx = 0.f, bw = 0.f, ns = 0.f, ne = 0.f;
                          computeSpanGeometry(tr, st->actual_duration, r.w, bx, bw, ns, ne);
                          if (prev_turn >= 0 && tr.turn != prev_turn) {
                            cv.drawLine({r.x + bx - 1.f, r.y}, {r.x + bx - 1.f, r.y + r.h},
                                        pal.border_hairline, 0.5f);
                          }
                          prev_turn = tr.turn;
                        }

                        // 绘制 8px 条带（助手请求在时长模式且有有效 TTFT 时区分首 token 等待浅色段 + 解码深色段）
                        for (size_t i = 0; i < cur_rows.size(); ++i) {
                          const auto& tr = cur_rows[i];
                          if (tr.level < TrajectoryRow::Level::Cell) continue;
                          const int lane = std::clamp(tr.lane, 0, 2);
                          float bx = 0.f, bw = 0.f, ns = 0.f, ne = 0.f;
                          computeSpanGeometry(tr, st->actual_duration, r.w, bx, bw, ns, ne);
                          const float px = r.x + bx;
                          const float py = r.y + 7.f + static_cast<float>(lane) * 14.f;
                          const el::Color col = cellKindColor(tr.cell_kind, tr.is_error);

                          float alpha = (tr.cell_kind == TrajectoryCellKind::Assistant ||
                                         tr.cell_kind == TrajectoryCellKind::Tool ||
                                         tr.cell_kind == TrajectoryCellKind::SubTool)
                                            ? 1.f
                                            : 0.80f;
                          if (tr.compacted) alpha *= 0.45f;
                          if (has_flt && i < row_search_matches->size() && !(*row_search_matches)[i]) {
                            alpha = 0.14f;
                          }
                          if (st->range_active && (ne < st->range_min || ns > st->range_max)) {
                            alpha = std::min(alpha, 0.20f);
                          }

                          const bool show_ttft =
                              st->actual_duration && tr.cell_kind == TrajectoryCellKind::Assistant &&
                              !tr.is_error && tr.inspector.ttft_ms > 0 &&
                              tr.duration_ms > tr.inspector.ttft_ms && bw >= 5.f;
                          if (show_ttft) {
                            const float frac = std::clamp(
                                static_cast<float>(tr.inspector.ttft_ms) / static_cast<float>(tr.duration_ms),
                                0.08f, 0.92f);
                            const float tw = bw * frac;
                            cv.fillRoundRect({px, py, bw, 8.f}, 1.f, col.withAlpha(alpha));
                            cv.fillRoundRect({px, py, tw, 8.f}, 1.f, col.withAlpha(alpha * 0.48f));
                          } else {
                            cv.fillRoundRect({px, py, bw, 8.f}, 1.f, col.withAlpha(alpha));
                          }

                          if (static_cast<int>(i) == st->selected_raw_idx) {
                            cv.strokeRoundRect({px - 1.f, py - 1.f, bw + 2.f, 10.f}, 2.f, pal.bg_subtle, 1.f);
                            cv.strokeRoundRect({px - 2.f, py - 2.f, bw + 4.f, 12.f}, 2.5f, pal.accent, 1.25f);
                          } else if (static_cast<int>(i) == st->hovered_bar_idx) {
                            cv.strokeRoundRect({px - 1.5f, py - 1.5f, bw + 3.f, 11.f}, 2.f,
                                               pal.accent.withAlpha(0.8f), 1.f);
                          }
                        }

                        // 框选遮罩与左右边线
                        if (st->range_active) {
                          const float sx = r.x + st->range_min * r.w;
                          const float ex = r.x + st->range_max * r.w;
                          const el::Color dim = pal.bg_surface.withAlpha(dark ? 0.52f : 0.58f);
                          if (sx > r.x) cv.fillRect({r.x, r.y, sx - r.x, r.h}, dim);
                          if (ex < r.x + r.w) cv.fillRect({ex, r.y, (r.x + r.w) - ex, r.h}, dim);
                          cv.fillRect({sx, r.y, std::max(1.f, ex - sx), r.h}, pal.accent.withAlpha(0.10f));
                          cv.drawLine({sx, r.y}, {sx, r.y + r.h}, pal.accent, 1.f);
                          cv.drawLine({ex, r.y}, {ex, r.y + r.h}, pal.accent, 1.f);
                        }

                        // 悬停垂直 2px 蓝色参考线
                        if (st->hover_local_x >= 0.f && !st->dragging_brush) {
                          const float hx = std::clamp(r.x + st->hover_local_x, r.x + 1.f, r.x + r.w - 1.f);
                          cv.fillRect({hx - 1.f, r.y, 2.f, r.h}, pal.accent.withAlpha(0.85f));
                        }
                      };
                      el::ui::PaintBox(tl_pb, el::Mod().fillMaxSize());
                    });
              },
              {}, 120, hover_tip.empty());
        });
      });
}

// 3) 左侧带 30px 吸顶表头的虚拟化树表（点击行展开右侧检查器，松开按键触发）
void renderTrajectoryTablePane(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const std::vector<TrajectoryRow>& rows,
                               const std::shared_ptr<TrajectoryUiState>& st,
                               const TrajectoryFilterResult& filt,
                               const std::function<void()>& bump) {
  const bool en = ctrl->isEnglish();
  const float event_col_w = en ? 118.f : 88.f;

  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(30.f)
          .background(pal.bg_sidebar)
          .padding(8.f, 0.f)
          .gapSize(8.f)
          .alignItems(el::Align::Center),
      [&]() {
        el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
        hf.size = 12.f;
        hf.weight = 500;
        hf.lineHeight = 16.f;

        el::ui::Box(
            el::Mod().fixedWidth(event_col_w).alignItems(el::Align::Center).justifyContent(el::Justify::End),
            [&]() {
              el::ui::TextProps ep{ctrl->tr(L"事件", L"Event"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              ep.fontSpec = &hf;
              el::ui::Text(ep);
            });

        el::ui::TextProps cp{ctrl->tr(L"内容", L"Content"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        cp.fontSpec = &hf;
        el::ui::Text(cp, el::Mod().growWeight(1.f));

        el::ui::TextProps tp{ctrl->tr(L"用量", L"Tokens"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        tp.fontSpec = &hf;
        el::ui::Text(tp, el::Mod().fixedWidth(52.f));

        el::ui::TextProps dp{ctrl->tr(L"耗时", L"Time"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        dp.fontSpec = &hf;
        el::ui::Text(dp, el::Mod().fixedWidth(50.f));
      });
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

  if (filt.visible_indices->empty()) {
    el::ui::Box(
        el::Mod().fillMaxWidth().growWeight(1.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
        [&]() {
          el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
          ef.size = 13.f;
          el::ui::TextProps etp{
              rows.empty() ? ctrl->tr(L"当前会话暂无轨迹事件", L"No trajectory events yet")
                           : ctrl->tr(L"没有匹配的轨迹记录", L"No matching trajectory records"),
              el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          etp.fontSpec = &ef;
          el::ui::Text(etp);
        });
    return;
  }

  const auto visible_indices = filt.visible_indices;
  const size_t selected_v_idx = filt.selected_v_idx;

  el::ui::VirtualListProps tvl;
  tvl.itemCount = visible_indices->size();
  tvl.itemSize = 30.f;
  tvl.overscan = 10;
  tvl.itemKey = [visible_indices](size_t v_idx) -> uint64_t {
    return v_idx < visible_indices->size() ? (static_cast<uint64_t>((*visible_indices)[v_idx]) + 1u) : 0u;
  };
  tvl.onReady = [st, selected_v_idx](const el::ui::VirtualListProps::Api& api) {
    st->vl_api = api;
    st->has_vl_api = true;
    if (st->scroll_to_selected && selected_v_idx != SIZE_MAX) {
      st->scroll_to_selected = false;
      if (api.scrollToIndexSmooth) api.scrollToIndexSmooth(selected_v_idx, 200);
      else if (api.scrollToIndex) api.scrollToIndex(selected_v_idx);
    }
  };
  tvl.item = [ctrl, pal, visible_indices, st, bump, event_col_w, en](size_t v_idx) {
    const auto& cur_rows = ctrl->trajectoryRows();
    if (v_idx >= visible_indices->size()) return;
    const size_t raw_i = (*visible_indices)[v_idx];
    if (raw_i >= cur_rows.size()) return;
    const auto& tr = cur_rows[raw_i];
    const bool is_selected = (static_cast<int>(raw_i) == st->selected_raw_idx);
    const bool is_turn = (tr.level == TrajectoryRow::Level::TurnGroup);
    const bool is_step = (tr.level == TrajectoryRow::Level::StepGroup);
    const bool is_group = is_turn || is_step;
    const bool is_sub = (tr.level == TrajectoryRow::Level::SubCell);
    const bool group_open = !st->collapsed_keys.contains(tr.group_key);

    const el::Color rest_bg =
        is_selected ? pal.bg_active
                    : (is_turn ? pal.bg_subtle.withAlpha(0.55f) : el::Color(0u));
    const el::Color kind_col = cellKindColor(tr.cell_kind, tr.is_error);

    el::ui::Column(el::Mod().fillMaxWidth().fixedHeight(30.f), [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod()
              .fillMaxWidth()
              .growWeight(1.f)
              .padding(8.f, 0.f)
              .gapSize(8.f)
              .alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          rest_bg, is_selected ? pal.bg_active : pal.bg_hover, 0.f,
          el::Color(0u), 0.f,
          el::ui::makeClickHandler([st, raw_i, bump]() {
            st->selected_raw_idx = static_cast<int>(raw_i);
            st->inspector_open = true;
            bump();
          }),
          [&]() {
            // 左侧事件列（轮次轨 + 树折叠箭头 + 13px 语义图标 + 精炼类型标签）
            el::ui::Row(
                el::Mod().fixedWidth(event_col_w).fillMaxHeight().gapSize(4.f).alignItems(el::Align::Center),
                [&]() {
                  el::ui::Box(el::Mod()
                                  .fixedWidth(2.f)
                                  .fixedHeight(is_turn ? 16.f : 30.f)
                                  .radius(1.f)
                                  .background(is_turn ? pal.accent.withAlpha(0.55f)
                                                      : pal.border_hairline));

                  el::ui::Box(el::Mod().growWeight(1.f));

                  if (is_group) {
                    el::ui::Row(
                        el::Mod()
                            .fixedWidth(18.f)
                            .fixedHeight(18.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center)
                            .cursorShape(el::CursorShape::Hand),
                        el::ui::makeClickHandler([st, gkey = tr.group_key, bump]() {
                          if (gkey == 0) return;
                          if (st->collapsed_keys.contains(gkey)) st->collapsed_keys.erase(gkey);
                          else st->collapsed_keys.insert(gkey);
                          bump();
                        }),
                        [&]() { renderSpringChevron(group_open, 10.5f, pal.text_tertiary, true); });
                  }

                  if (!is_group) {
                    renderDshIcon(iconForCellKind(tr.cell_kind), 13.f,
                                  tr.is_error ? pal.danger
                                              : (is_sub ? pal.text_tertiary : kind_col));
                  }

                  const std::wstring evt_lbl =
                      is_turn ? (en ? (L"Turn " + std::to_wstring(tr.turn))
                                    : (L"第 " + std::to_wstring(tr.turn) + L" 轮"))
                              : (is_step ? (tr.request_num > 0 ? (L"#" + std::to_wstring(tr.request_num))
                                                               : tr.role_tag)
                                         : std::wstring(labelForCellKind(tr.cell_kind, en)));
                  el::FontSpec ef = el::Tok::font(is_step ? el::Tk::kFontMono : el::Tk::kFontBase);
                  ef.size = 12.f;
                  ef.weight = is_turn ? 500 : 400;
                  el::ui::TextProps ep{
                      evt_lbl,
                      is_step ? el::Tk::kFontMono : el::Tk::kFontBase,
                      tr.is_error ? el::Tk::kColorDanger
                                  : (is_turn ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary)};
                  ep.fontSpec = &ef;
                  ep.maxLines = 1;
                  ep.ellipsis = true;
                  el::ui::Text(ep);
                });

            // 内容预览列
            el::ui::Row(
                el::Mod()
                    .growWeight(1.f)
                    .padding(is_sub ? 14.f : 0.f, 0.f, 0.f, 0.f)
                    .gapSize(6.f)
                    .alignItems(el::Align::Center),
                [&]() {
                  if (tr.compacted) {
                    el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                    cf.size = 11.f;
                    el::ui::TextProps cp{ctrl->tr(L"[已压缩]", L"[compacted]"),
                                         el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    cp.fontSpec = &cf;
                    el::ui::Text(cp);
                  }

                  const bool is_tool_row =
                      !is_group && (tr.cell_kind == TrajectoryCellKind::Tool ||
                                    tr.cell_kind == TrajectoryCellKind::SubTool);
                  el::FontSpec sf = el::Tok::font(is_tool_row ? el::Tk::kFontMono : el::Tk::kFontBase);
                  sf.size = 12.f;
                  sf.weight = is_turn ? 500 : 400;
                  el::ui::TextProps sump{
                      tr.summary,
                      is_tool_row ? el::Tk::kFontMono : el::Tk::kFontBase,
                      tr.compacted ? el::Tk::kColorTextPlaceholder
                                   : (tr.is_error ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary)};
                  sump.fontSpec = &sf;
                  sump.maxLines = 1;
                  sump.ellipsis = true;
                  el::ui::Text(sump, el::Mod().growWeight(1.f));
                });

            // 右侧对齐用量与耗时列
            el::ui::Box(el::Mod().fixedWidth(52.f), [&]() {
              if (tr.tokens > 0) {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontMono);
                tf.size = 11.5f;
                tf.tabularNums = true;
                const std::wstring tok_w = formatTokensShort(tr.tokens);
                el::ui::TextProps tp{tok_w, el::Tk::kFontMono,
                                     el::Tk::kColorTextPlaceholder};
                tp.fontSpec = &tf;
                el::ui::Text(tp);
              }
            });
            el::ui::Box(el::Mod().fixedWidth(50.f), [&]() {
              if (tr.duration_ms > 0) {
                el::FontSpec df = el::Tok::font(el::Tk::kFontMono);
                df.size = 11.5f;
                df.tabularNums = true;
                const std::wstring dur_w = formatDurationShort(tr.duration_ms);
                el::ui::TextProps dp{dur_w, el::Tk::kFontMono,
                                     el::Tk::kColorTextSecondary};
                dp.fontSpec = &df;
                el::ui::Text(dp);
              }
            });
          });
      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
    });
  };

  el::ui::Key(ctrl->sessionSwitchSeq() ^ 0x72A1EC70ULL, [&]() {
    el::ui::VirtualList(tvl, el::Mod().fillMaxWidth().growWeight(1.f));
  });
}

}  // namespace

void renderTrajectoryTab(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto& rows = ctrl->trajectoryRows();
  const std::wstring& flt = ctrl->trajectoryFilter();

  auto st_holder = el::ui::UseState(std::make_shared<TrajectoryUiState>());
  auto repaint_rev = el::ui::UseState<uint64_t>(0u);
  (void)repaint_rev.get();
  auto st = st_holder.peek();
  std::function<void()> bump = [repaint_rev]() mutable { repaint_rev.set(repaint_rev.peek() + 1u); };

  syncTrajectoryUiState(ctrl, rows, flt, st);
  const TrajectoryFilterResult filt = buildVisibleTrajectoryIndices(rows, flt, st);

  if (st->scroll_to_selected && filt.selected_v_idx != SIZE_MAX && st->has_vl_api) {
    st->scroll_to_selected = false;
    if (st->vl_api.scrollToIndexSmooth) st->vl_api.scrollToIndexSmooth(filt.selected_v_idx, 200);
    else if (st->vl_api.scrollToIndex) st->vl_api.scrollToIndex(filt.selected_v_idx);
  }

  // 全宽无留白三段结构（对齐原版 views.module.css：Toolbar + 50px Timeline + Split Table/Inspector）
  el::ui::Column(
      el::Mod().fillMaxWidth().growWeight(1.f).background(pal.bg_surface).clipContent(),
      [&]() {
        // React 座位：conversation.trajectory.images（轨迹视图图片区）
        ctrl->uiPluginHost().renderSeat(pal, "conversation.trajectory.images", 36.f);
        renderTrajectoryToolbar(ctrl, pal, flt, st, filt, bump);
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

        renderTrajectoryTimeline(ctrl, pal, rows, flt, st, filt.row_search_matches, bump);
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

        // 始终保留外层 Splitter 以在开关右侧检查器时保持左侧 VirtualList 滚动位置不丢失
        const float pane_w = resolveCenterPaneWidth(ctrl);
        const bool has_valid_sel =
            st->inspector_open && st->selected_raw_idx >= 0 &&
            static_cast<size_t>(st->selected_raw_idx) < rows.size();
        const float ins_default_w = std::clamp(pane_w * 0.44f, 260.f, 440.f);
        const float ins_min_w = std::min(260.f, std::max(180.f, pane_w * 0.36f));
        const float tbl_min_w = std::min(260.f, std::max(160.f, pane_w * 0.40f));

        el::ui::SplitterProps split;
        split.direction = el::Orientation::Horizontal;
        el::ui::Splitter(
            split,
            [&]() {
              el::ui::SplitterPanel({0.f, tbl_min_w, 0.f, false}, [&]() {
                renderTrajectoryTablePane(ctrl, pal, rows, st, filt, bump);
              });

              if (has_valid_sel) {
                el::ui::SplitterPanel({ins_default_w, ins_min_w, 720.f, true}, [&]() {
                  renderTrajectoryInspectorPane(
                      ctrl,
                      rows[static_cast<size_t>(st->selected_raw_idx)],
                      pal,
                      [st, bump]() {
                        st->inspector_open = false;
                        bump();
                      });
                });
              }
            },
            el::Mod().fillMaxWidth().growWeight(1.f));
      });
}

}  // namespace dsh::ui
