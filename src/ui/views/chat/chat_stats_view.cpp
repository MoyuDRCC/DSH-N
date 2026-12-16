#include "ui/views/chat/chat_stats_view.h"

#include "base/utf.h"
#include "ui/model/stats_projector.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

constexpr float kColScopeW = 112.f;
constexpr float kColToolsW = 192.f;
constexpr float kColInputW = 74.f;
constexpr float kColCacheW = 58.f;
constexpr float kColOutputW = 70.f;
constexpr float kColThinkW = 66.f;
constexpr float kColTtftW = 62.f;
constexpr float kColTimeW = 94.f;

enum class StatsContextMode : uint8_t { Latest = 0, Cumulative = 1 };

struct CachedToolPill {
  std::wstring label;
  ToolPillTone tone = ToolPillTone::Other;
  bool has_error = false;
};

struct CachedTurnDerived {
  int error_count = 0;
  int64_t max_step_dur = 0;
  std::vector<CachedToolPill> tool_pills;
  std::vector<int> step_errors;
};

// 派生统计缓存：按会话 ID、统计快照代数与轮次数复用，避免滚动/悬停/空闲重绘帧重复聚合与排序
struct StatsDerivedCache {
  std::string sid;
  uint64_t stats_gen = 0;
  size_t turns_size = 0;
  bool valid = false;

  int total_errors = 0;
  int64_t max_turn_dur = 0;
  std::vector<CachedTurnDerived> turns;
};

struct StatsViewUiState {
  std::string seen_sid;
  bool default_all_open = false;
  bool default_all_closed = false;
  bool show_totals = true;
  StatsContextMode context_mode = StatsContextMode::Latest;
  std::unordered_map<int, bool> open_turns;
  std::unordered_set<uint64_t> open_steps;
  StatsDerivedCache derived;
};

uint64_t makeStepKey(int turn, int step) noexcept {
  return (static_cast<uint64_t>(static_cast<uint32_t>(turn)) << 32) |
         static_cast<uint64_t>(static_cast<uint32_t>(step));
}

// 8 色调工具胶囊色板（复用 ToolPillTone 枚举，明暗双主题自适应）
el::Color colorForToolTone(ToolPillTone tone, const DshPalette& pal, bool dark) noexcept {
  switch (tone) {
    case ToolPillTone::Read:     return pal.accent;
    case ToolPillTone::Edit:     return pal.warning;
    case ToolPillTone::Shell:    return dark ? el::Color(0xFF818CF8u) : el::Color(0xFF4F46E5u);
    case ToolPillTone::Search:   return pal.success;
    case ToolPillTone::Web:      return dark ? el::Color(0xFF38BDF8u) : el::Color(0xFF0284C7u);
    case ToolPillTone::Subagent: return dark ? el::Color(0xFFA78BFAu) : el::Color(0xFF7C3AEDu);
    case ToolPillTone::Mcp:      return dark ? el::Color(0xFFF472B6u) : el::Color(0xFFDB2777u);
    case ToolPillTone::Other:    return pal.text_tertiary;
  }
  return pal.text_tertiary;
}

std::wstring formatTokensCompact(int64_t tokens) {
  if (tokens <= 0) return L"—";
  wchar_t buf[32]{};
  if (tokens >= 1'000'000) {
    std::swprintf(buf, std::size(buf), L"%.1fM", static_cast<double>(tokens) / 1'000'000.0);
    return buf;
  }
  if (tokens >= 10'000) {
    std::swprintf(buf, std::size(buf), L"%.1fK", static_cast<double>(tokens) / 1000.0);
    return buf;
  }
  if (tokens >= 1000) {
    std::swprintf(buf, std::size(buf), L"%.2fK", static_cast<double>(tokens) / 1000.0);
    return buf;
  }
  return std::to_wstring(tokens);
}

std::wstring formatDurationCompact(int64_t ms) {
  if (ms <= 0) return L"—";
  wchar_t buf[32]{};
  if (ms >= 60'000) {
    const int64_t mins = ms / 60'000;
    const int64_t secs = (ms % 60'000) / 1000;
    std::swprintf(buf, std::size(buf), L"%lldm%02llds", static_cast<long long>(mins), static_cast<long long>(secs));
    return buf;
  }
  if (ms >= 1000) {
    std::swprintf(buf, std::size(buf), L"%.1fs", static_cast<double>(ms) / 1000.0);
    return buf;
  }
  return std::to_wstring(ms) + L"ms";
}

void emitCellText(std::wstring_view text,
                  el::TokenId font,
                  el::TokenId col,
                  float size = 12.f,
                  int weight = 400,
                  el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  fs.size = size;
  fs.weight = weight;
  fs.lineHeight = 16.f;
  el::ui::TextProps tp{text, font, col};
  tp.fontSpec = &fs;
  tp.maxLines = 1;
  tp.ellipsis = true;
  el::ui::Text(tp, std::move(mod));
}

// 渲染单个 8 色工具胶囊（圆点 + 工具名/计数）
void renderToolPill(std::wstring_view label,
                    ToolPillTone tone,
                    bool is_error,
                    const DshPalette& pal,
                    bool dark) {
  const el::Color dot_col = is_error ? pal.danger : colorForToolTone(tone, pal, dark);
  const el::Color bg_col = is_error ? pal.danger.withAlpha(0.12f) : pal.bg_subtle;
  const el::Color bd_col = is_error ? pal.danger.withAlpha(0.45f) : pal.border_hairline;
  el::ui::Row(
      el::Mod()
          .fixedHeight(19.f)
          .padding(5.f, 0.f)
          .gapSize(4.f)
          .radius(4.f)
          .background(bg_col)
          .border(bd_col, 0.5f)
          .alignItems(el::Align::Center),
      [&]() {
        el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).background(dot_col));
        emitCellText(label, el::Tk::kFontMono,
                     is_error ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary, 10.5f, 500);
      });
}

void renderErrorBadge(int err_count, bool en, const DshPalette& pal) {
  if (err_count <= 0) return;
  const std::wstring txt = en ? (std::to_wstring(err_count) + L" err")
                              : (std::to_wstring(err_count) + L" 错");
  el::ui::Row(
      el::Mod()
          .fixedHeight(19.f)
          .padding(5.f, 0.f)
          .radius(4.f)
          .background(pal.danger.withAlpha(0.16f))
          .border(pal.danger.withAlpha(0.50f), 0.5f)
          .alignItems(el::Align::Center),
      [&]() { emitCellText(txt, el::Tk::kFontMono, el::Tk::kColorDanger, 10.5f, 600); });
}

// 渲染带占比微条的耗时单元格
void renderDurationCell(int64_t dur_ms,
                        int64_t scale_ms,
                        int64_t ttft_ms,
                        bool is_turn,
                        const DshPalette& pal) {
  el::ui::Row(
      el::Mod().fixedWidth(kColTimeW).gapSize(6.f).alignItems(el::Align::Center),
      [&]() {
        const float ratio = (dur_ms > 0 && scale_ms > 0)
                                ? std::clamp(static_cast<float>(dur_ms) / static_cast<float>(scale_ms), 0.04f, 1.f)
                                : 0.f;
        const float ttft_frac = (dur_ms > 0 && ttft_ms > 0 && ttft_ms < dur_ms)
                                    ? std::clamp(static_cast<float>(ttft_ms) / static_cast<float>(dur_ms), 0.08f, 0.85f)
                                    : 0.f;
        el::ui::PaintBoxProps pb;
        pb.paint = [ratio, ttft_frac, is_turn, pal](el::Canvas& cv, const el::Rect& r) {
          const float bh = is_turn ? 8.f : 5.f;
          const float by = r.y + (r.h - bh) * 0.5f;
          cv.fillRoundRect({r.x, by, r.w, bh}, 2.f, pal.bg_subtle);
          if (ratio > 0.f) {
            const float fw = std::max(2.f, r.w * ratio);
            cv.fillRoundRect({r.x, by, fw, bh}, 2.f, pal.accent);
            if (ttft_frac > 0.f) {
              cv.fillRoundRect({r.x, by, std::max(1.5f, fw * ttft_frac), bh}, 2.f, pal.accent.withAlpha(0.45f));
            }
          }
        };
        el::ui::PaintBox(pb, el::Mod().growWeight(1.f).fixedHeight(14.f));
        emitCellText(formatDurationCompact(dur_ms), el::Tk::kFontMono,
                     dur_ms > 0 ? el::Tk::kColorTextPrimary : el::Tk::kColorTextPlaceholder,
                     11.5f, is_turn ? 600 : 400, el::Mod().fixedWidth(44.f));
      });
}

// 计算单轮显示的输入上下文 Token（最新步模式取最后有效步，累计模式取整轮累计）
int64_t resolveTurnInputTokens(const StatsTurnRow& turn, StatsContextMode mode) noexcept {
  if (mode == StatsContextMode::Latest) {
    for (auto it = turn.steps.rbegin(); it != turn.steps.rend(); ++it) {
      const int64_t step_in = it->input_tokens + it->cache_read_tokens + it->cache_write_tokens;
      if (step_in > 0) return step_in;
    }
  }
  return turn.input_tokens + turn.cache_read_tokens + turn.cache_write_tokens;
}

bool isTurnExpanded(const StatsViewUiState& st, int turn_num, int latest_turn) noexcept {
  if (auto it = st.open_turns.find(turn_num); it != st.open_turns.end()) return it->second;
  if (st.default_all_open) return true;
  if (st.default_all_closed) return false;
  return turn_num == latest_turn;
}

struct ToolAggregateEntry {
  std::string name;
  ToolPillTone tone = ToolPillTone::Other;
  int count = 0;
  bool has_error = false;
};

std::vector<ToolAggregateEntry> aggregateTurnTools(const StatsTurnRow& turn, int& out_error_count) {
  std::unordered_map<std::string, size_t> index_by_name;
  std::vector<ToolAggregateEntry> entries;
  out_error_count = 0;
  for (const auto& s : turn.steps) {
    for (const auto& c : s.calls) {
      if (c.is_error) ++out_error_count;
      auto it = index_by_name.find(c.tool_name);
      if (it == index_by_name.end()) {
        index_by_name[c.tool_name] = entries.size();
        entries.push_back({c.tool_name, c.tone, 1, c.is_error});
      } else {
        ++entries[it->second].count;
        entries[it->second].has_error = entries[it->second].has_error || c.is_error;
      }
    }
  }
  std::stable_sort(entries.begin(), entries.end(),
                   [](const ToolAggregateEntry& a, const ToolAggregateEntry& b) { return a.count > b.count; });
  return entries;
}

// 仅当会话 ID、统计快照代数或轮次数变化时重建派生指标，空闲或交互重绘帧直接命中缓存
void ensureStatsDerivedCache(StatsDerivedCache& cache,
                             const std::string& sid,
                             uint64_t stats_gen,
                             const SessionStatsTable& table) {
  if (cache.valid && cache.sid == sid && cache.stats_gen == stats_gen &&
      cache.turns_size == table.turns.size()) {
    return;
  }

  cache.sid = sid;
  cache.stats_gen = stats_gen;
  cache.turns_size = table.turns.size();
  cache.total_errors = 0;
  cache.max_turn_dur = 0;
  cache.turns.clear();
  cache.turns.reserve(table.turns.size());

  for (const auto& turn : table.turns) {
    cache.max_turn_dur = std::max(cache.max_turn_dur, turn.duration_ms);
    CachedTurnDerived td;
    const auto aggs = aggregateTurnTools(turn, td.error_count);
    cache.total_errors += td.error_count;
    td.tool_pills.reserve(aggs.size());
    for (const auto& a : aggs) {
      std::wstring lbl = utf::utf8ToWide(a.name);
      if (a.count > 1) lbl += L" ×" + std::to_wstring(a.count);
      td.tool_pills.push_back({std::move(lbl), a.tone, a.has_error});
    }
    td.step_errors.reserve(turn.steps.size());
    for (const auto& s : turn.steps) {
      td.max_step_dur = std::max(td.max_step_dur, s.duration_ms);
      int serr = 0;
      for (const auto& c : s.calls) {
        if (c.is_error) ++serr;
      }
      td.step_errors.push_back(serr);
    }
    cache.turns.push_back(std::move(td));
  }
  cache.valid = true;
}

void renderStatsToolbar(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        const SessionStatsTable& table,
                        const std::shared_ptr<StatsViewUiState>& st,
                        bool all_open,
                        const std::function<void()>& bump) {
  const bool en = ctrl->isEnglish();
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .minSize(0.f, 36.f)
          .padding(14.f, 6.f)
          .gapSize(12.f)
          .alignItems(el::Align::Center)
          .background(pal.bg_surface),
      [&]() {
        // 全部展开 / 全部折叠
        el::ui::ButtonProps eb;
        eb.label = all_open ? ctrl->tr(L"全部折叠", L"Collapse all")
                            : ctrl->tr(L"全部展开", L"Expand all");
        eb.size = el::ControlSize::Sm;
        eb.disabled = table.turns.empty();
        eb.onClick = [ctrl, st, all_open, bump]() {
          st->open_turns.clear();
          st->open_steps.clear();
          st->default_all_open = !all_open;
          st->default_all_closed = all_open;
          if (!all_open) {
            for (const auto& t : ctrl->sessionStatsTable().turns) {
              for (const auto& s : t.steps) {
                if (!s.calls.empty()) st->open_steps.insert(makeStepKey(t.turn, s.step));
              }
            }
          }
          bump();
        };
        el::ui::Button(eb);

        // 显示汇总行开关
        el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
          emitCellText(ctrl->tr(L"汇总行", L"Totals"), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.f);
          el::ui::SwitchProps sw;
          sw.checked = st->show_totals;
          sw.onChange = [st, bump](bool v) { st->show_totals = v; bump(); };
          el::ui::Switch(sw);
        });

        // 上下文口径切换（最新步 / 累计）
        el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
          emitCellText(ctrl->tr(L"上下文", L"Context"), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.f);
          el::ui::Row(
              el::Mod().padding(2.f).gapSize(2.f).radius(6.f).background(pal.bg_subtle).border(pal.border_hairline, 0.5f),
              [&]() {
                auto emitSeg = [&](StatsContextMode mode, std::wstring_view lbl) {
                  const bool active = (st->context_mode == mode);
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fixedHeight(20.f).padding(8.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      active ? pal.bg_surface : el::Color(0u),
                      active ? pal.bg_surface : pal.bg_hover,
                      4.f, active ? pal.border_card : el::Color(0u), active ? 0.5f : 0.f,
                      el::ui::makeClickHandler([st, mode, bump]() {
                        if (st->context_mode != mode) { st->context_mode = mode; bump(); }
                      }),
                      [&]() {
                        emitCellText(lbl, el::Tk::kFontBase,
                                     active ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary,
                                     11.5f, active ? 600 : 400);
                      });
                };
                emitSeg(StatsContextMode::Latest, ctrl->tr(L"最新", L"Latest"));
                emitSeg(StatsContextMode::Cumulative, ctrl->tr(L"累计", L"Cumulative"));
              });
        });

        el::ui::Box(el::Mod().growWeight(1.f));

        const std::wstring overview =
            en ? (std::to_wstring(table.total_turns) + L" turns · " +
                  std::to_wstring(table.total_steps) + L" steps · " +
                  std::to_wstring(table.total_calls) + L" calls")
               : (std::to_wstring(table.total_turns) + L" 轮 · " +
                  std::to_wstring(table.total_steps) + L" 步 · " +
                  std::to_wstring(table.total_calls) + L" 次工具");
        emitCellText(overview, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder, 11.5f);
      });
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
}

void renderStatsHeaderRow(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(30.f)
          .padding(14.f, 0.f)
          .gapSize(8.f)
          .alignItems(el::Align::Center)
          .background(pal.bg_sidebar),
      [&]() {
        emitCellText(ctrl->tr(L"轮次 / 步骤", L"Scope"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColScopeW));
        emitCellText(ctrl->tr(L"提问 / 模型", L"Prompt / Model"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().growWeight(1.f));
        emitCellText(ctrl->tr(L"工具调用", L"Tools"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColToolsW));
        emitCellText(ctrl->tr(L"输入", L"Input"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColInputW));
        emitCellText(ctrl->tr(L"缓存", L"Cache"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColCacheW));
        emitCellText(ctrl->tr(L"输出", L"Output"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColOutputW));
        emitCellText(ctrl->tr(L"思考", L"Think"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColThinkW));
        emitCellText(L"TTFT", el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColTtftW));
        emitCellText(ctrl->tr(L"耗时", L"Time"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f, 500, el::Mod().fixedWidth(kColTimeW));
      });
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
}

// 吸顶汇总行：展示整场会话总轮次、总步数、总工具调用、各类 Token、缓存命中率、总耗时与平均 TTFT
void renderStickyTotalsRow(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const SessionStatsTable& table,
                           int total_errors) {
  const bool en = ctrl->isEnglish();
  const int64_t total_in = table.input_tokens + table.cache_read_tokens + table.cache_write_tokens;
  const int cache_pct = table.cacheHitPercent();
  const bool low_cache = (total_in > 0 && cache_pct < 50);

  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(34.f)
          .padding(14.f, 0.f)
          .gapSize(8.f)
          .alignItems(el::Align::Center)
          .background(pal.accent_soft),
      [&]() {
        const std::wstring scope_txt =
            std::wstring(ctrl->tr(L"汇总", L"Totals")) + L" · " +
            std::to_wstring(table.total_turns) + (en ? L"T/" : L"轮/") +
            std::to_wstring(table.total_steps) + (en ? L"S" : L"步");
        emitCellText(scope_txt, el::Tk::kFontMono, el::Tk::kColorPrimary, 12.f, 600, el::Mod().fixedWidth(kColScopeW));

        const std::wstring sum_desc =
            (en ? L"Total tokens: " : L"总用量: ") + formatTokensCompact(table.total_tokens) +
            (en ? L" · Avg TTFT: " : L" · 平均 TTFT: ") + formatDurationCompact(table.avg_ttft_ms);
        emitCellText(sum_desc, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f, 500, el::Mod().growWeight(1.f));

        el::ui::Row(el::Mod().fixedWidth(kColToolsW).gapSize(6.f).alignItems(el::Align::Center).clipContent(), [&]() {
          const std::wstring calls_txt =
              std::to_wstring(table.total_calls) + (en ? L" calls" : L" 次调用");
          emitCellText(calls_txt, el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 600);
          renderErrorBadge(total_errors, en, pal);
        });

        emitCellText(formatTokensCompact(total_in), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 600, el::Mod().fixedWidth(kColInputW));
        emitCellText(total_in > 0 ? (std::to_wstring(cache_pct) + L"%") : L"—",
                     el::Tk::kFontMono, low_cache ? warnLabelToken() : el::Tk::kColorTextPrimary,
                     11.5f, 600, el::Mod().fixedWidth(kColCacheW));
        emitCellText(formatTokensCompact(table.output_tokens), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 600, el::Mod().fixedWidth(kColOutputW));
        emitCellText(formatTokensCompact(table.reasoning_tokens), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 600, el::Mod().fixedWidth(kColThinkW));
        emitCellText(formatDurationCompact(table.avg_ttft_ms), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 600, el::Mod().fixedWidth(kColTtftW));
        emitCellText(formatDurationCompact(table.duration_ms), el::Tk::kFontMono, el::Tk::kColorPrimary, 11.5f, 600, el::Mod().fixedWidth(kColTimeW));
      });
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_card));
}

// 渲染第 3 级：Step 下的工具调用明细手风琴（8 色胶囊 + 错误高亮 + 耗时 + 点击跳转轨迹）
void renderStepCallsAccordion(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const StatsStepRow& step,
                              bool dark) {
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .padding(42.f, 4.f, 14.f, 6.f)
          .gapSize(4.f)
          .background(pal.bg_subtle),
      [&]() {
        for (size_t ci = 0; ci < step.calls.size(); ++ci) {
          const auto& c = step.calls[ci];
          el::ui::Key(ci, [&]() {
            const bool clickable = !c.call_id.empty();
            const el::Color rest_bg = c.is_error ? pal.danger.withAlpha(0.08f) : pal.bg_surface;
            const el::Color hover_bg = c.is_error ? pal.danger.withAlpha(0.14f) : pal.bg_hover;
            const el::Color bd = c.is_error ? pal.danger.withAlpha(0.40f) : pal.border_l1;
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(28.f)
                    .padding(8.f, 0.f)
                    .gapSize(8.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(clickable ? el::CursorShape::Hand : el::CursorShape::Arrow),
                rest_bg, hover_bg, 6.f, bd, 0.5f,
                clickable ? el::ui::makeClickHandler([ctrl, cid = c.call_id]() {
                              ctrl->inspectToolCallInTrajectory(cid);
                            })
                          : el::EventFn{},
                [&]() {
                  renderToolPill(c.label, c.tone, c.is_error, pal, dark);
                  if (!c.call_id.empty()) {
                    emitCellText(utf::utf8ToWide(c.call_id), el::Tk::kFontMono,
                                 el::Tk::kColorTextPlaceholder, 11.f, 400, el::Mod().growWeight(1.f));
                  } else {
                    el::ui::Box(el::Mod().growWeight(1.f));
                  }
                  if (c.is_error) {
                    emitCellText(ctrl->tr(L"失败", L"Error"), el::Tk::kFontBase, el::Tk::kColorDanger, 11.f, 600);
                  }
                  emitCellText(formatDurationCompact(c.duration_ms), el::Tk::kFontMono,
                               c.is_error ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary,
                               11.5f, 500, el::Mod().fixedWidth(56.f));
                });
          });
        }
      });
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
}

// 渲染第 2 级：单步指标行
void renderStepRow(const std::shared_ptr<AppController>& ctrl,
                   const DshPalette& pal,
                   int turn_num,
                   const StatsStepRow& step,
                   int step_errs,
                   int64_t max_step_dur,
                   const std::shared_ptr<StatsViewUiState>& st,
                   const std::function<void()>& bump,
                   bool dark) {
  const bool en = ctrl->isEnglish();
  const uint64_t skey = makeStepKey(turn_num, step.step);
  const bool has_calls = !step.calls.empty();
  const bool calls_open = has_calls && st->open_steps.contains(skey);

  const int64_t step_in = step.input_tokens + step.cache_read_tokens + step.cache_write_tokens;
  const int cache_pct = step.cacheHitPercent();
  const bool low_cache = (step_in > 0 && cache_pct < 50);
  const el::Color rest_bg = step_errs > 0 ? pal.danger.withAlpha(0.07f) : pal.bg_canvas;
  const el::Color hover_bg = step_errs > 0 ? pal.danger.withAlpha(0.12f) : pal.bg_hover;

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(30.f)
            .padding(24.f, 0.f, 14.f, 0.f)
            .gapSize(8.f)
            .alignItems(el::Align::Center)
            .cursorShape(has_calls ? el::CursorShape::Hand : el::CursorShape::Arrow),
        rest_bg, hover_bg, 0.f, el::Color(0u), 0.f,
        has_calls ? el::ui::makeClickHandler([st, skey, bump]() {
                      if (!st->open_steps.erase(skey)) st->open_steps.insert(skey);
                      bump();
                    })
                  : el::EventFn{},
        [&]() {
          el::ui::Row(el::Mod().fixedWidth(kColScopeW - 10.f).gapSize(4.f).alignItems(el::Align::Center), [&]() {
            if (has_calls) {
              renderTriangleChevron(calls_open, 10.f, pal.text_tertiary);
            } else {
              el::ui::Box(el::Mod().fixedWidth(10.f).fixedHeight(10.f));
            }
            emitCellText(L"S" + std::to_wstring(step.step), el::Tk::kFontMono,
                         step_errs > 0 ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary, 11.5f, 500);
            if (has_calls) {
              emitCellText(L"·" + std::to_wstring(step.calls.size()), el::Tk::kFontMono,
                           el::Tk::kColorTextPlaceholder, 11.f);
            }
          });

          emitCellText(step.model.empty() ? L"—" : std::wstring_view(step.model),
                       el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 400, el::Mod().growWeight(1.f));

          el::ui::Row(el::Mod().fixedWidth(kColToolsW).gapSize(4.f).alignItems(el::Align::Center).clipContent(), [&]() {
            const size_t show_n = std::min<size_t>(step.calls.size(), 2u);
            for (size_t i = 0; i < show_n; ++i) {
              renderToolPill(step.calls[i].label, step.calls[i].tone, step.calls[i].is_error, pal, dark);
            }
            if (step.calls.size() > show_n) {
              emitCellText(L"+" + std::to_wstring(step.calls.size() - show_n),
                           el::Tk::kFontMono, el::Tk::kColorTextPlaceholder, 10.5f);
            }
            if (step_errs > 0) renderErrorBadge(step_errs, en, pal);
          });

          emitCellText(formatTokensCompact(step_in), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 400, el::Mod().fixedWidth(kColInputW));
          emitCellText(step_in > 0 ? (std::to_wstring(cache_pct) + L"%") : L"—",
                       el::Tk::kFontMono, low_cache ? warnLabelToken() : el::Tk::kColorTextSecondary,
                       11.5f, 400, el::Mod().fixedWidth(kColCacheW));
          emitCellText(formatTokensCompact(step.output_tokens), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 400, el::Mod().fixedWidth(kColOutputW));
          emitCellText(formatTokensCompact(step.reasoning_tokens), el::Tk::kFontMono, el::Tk::kColorTextPlaceholder, 11.5f, 400, el::Mod().fixedWidth(kColThinkW));
          emitCellText(formatDurationCompact(step.ttft_ms), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 400, el::Mod().fixedWidth(kColTtftW));
          renderDurationCell(step.duration_ms, max_step_dur, step.ttft_ms, false, pal);
        });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
    if (calls_open) {
      renderStepCallsAccordion(ctrl, pal, step, dark);
    }
  });
}

// 渲染第 1 级：轮次汇总行及其展开步骤列表
void renderTurnAccordion(const std::shared_ptr<AppController>& ctrl,
                         const DshPalette& pal,
                         const StatsTurnRow& turn,
                         const CachedTurnDerived& derived,
                         int latest_turn,
                         int64_t max_turn_dur,
                         const std::shared_ptr<StatsViewUiState>& st,
                         const std::function<void()>& bump,
                         bool dark) {
  const bool en = ctrl->isEnglish();
  const bool open = isTurnExpanded(*st, turn.turn, latest_turn);
  const int turn_errs = derived.error_count;
  const auto& tool_pills = derived.tool_pills;

  const int64_t shown_in = resolveTurnInputTokens(turn, st->context_mode);
  const int64_t turn_in = turn.input_tokens + turn.cache_read_tokens + turn.cache_write_tokens;
  const int cache_pct = turn.cacheHitPercent();
  const bool low_cache = (turn_in > 0 && cache_pct < 50);
  const el::Color rest_bg = turn_errs > 0 ? pal.danger.withAlpha(0.05f) : pal.bg_surface;
  const el::Color hover_bg = turn_errs > 0 ? pal.danger.withAlpha(0.10f) : pal.bg_hover;

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(36.f)
            .padding(14.f, 0.f)
            .gapSize(8.f)
            .alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        rest_bg, hover_bg, 0.f, el::Color(0u), 0.f,
        el::ui::makeClickHandler([st, tnum = turn.turn, open, bump]() {
          st->open_turns[tnum] = !open;
          bump();
        }),
        [&]() {
          el::ui::Row(el::Mod().fixedWidth(kColScopeW).gapSize(5.f).alignItems(el::Align::Center), [&]() {
            renderTriangleChevron(open, 11.f, pal.text_secondary);
            emitCellText(L"T" + std::to_wstring(turn.turn), el::Tk::kFontMono,
                         turn_errs > 0 ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary, 12.f, 600);
            const std::wstring step_tag = std::to_wstring(turn.steps.size()) + (en ? L"s" : L"步");
            emitCellText(step_tag, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.f);
          });

          emitCellText(turn.prompt_preview.empty() ? ctrl->tr(L"（无用户输入预览）", L"(No prompt preview)")
                                                   : std::wstring_view(turn.prompt_preview),
                       el::Tk::kFontBase, el::Tk::kColorTextPrimary, 12.f, 500, el::Mod().growWeight(1.f));

          el::ui::Row(el::Mod().fixedWidth(kColToolsW).gapSize(4.f).alignItems(el::Align::Center).clipContent(), [&]() {
            const size_t show_n = std::min<size_t>(tool_pills.size(), 2u);
            for (size_t i = 0; i < show_n; ++i) {
              const auto& pill = tool_pills[i];
              renderToolPill(pill.label, pill.tone, pill.has_error, pal, dark);
            }
            if (tool_pills.size() > show_n) {
              emitCellText(L"+" + std::to_wstring(tool_pills.size() - show_n),
                           el::Tk::kFontMono, el::Tk::kColorTextPlaceholder, 10.5f);
            }
            if (turn_errs > 0) renderErrorBadge(turn_errs, en, pal);
          });

          emitCellText(formatTokensCompact(shown_in), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 600, el::Mod().fixedWidth(kColInputW));
          emitCellText(turn_in > 0 ? (std::to_wstring(cache_pct) + L"%") : L"—",
                       el::Tk::kFontMono, low_cache ? warnLabelToken() : el::Tk::kColorTextPrimary,
                       11.5f, 600, el::Mod().fixedWidth(kColCacheW));
          emitCellText(formatTokensCompact(turn.output_tokens), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 600, el::Mod().fixedWidth(kColOutputW));
          emitCellText(formatTokensCompact(turn.reasoning_tokens), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 500, el::Mod().fixedWidth(kColThinkW));
          emitCellText(formatDurationCompact(turn.ttft_ms), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 500, el::Mod().fixedWidth(kColTtftW));
          renderDurationCell(turn.duration_ms, max_turn_dur, turn.ttft_ms, true, pal);
        });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

    if (open) {
      for (size_t si = 0; si < turn.steps.size(); ++si) {
        const auto& s = turn.steps[si];
        const int step_errs = (si < derived.step_errors.size()) ? derived.step_errors[si] : 0;
        el::ui::Key(makeStepKey(turn.turn, s.step), [&]() {
          renderStepRow(ctrl, pal, turn.turn, s, step_errs, derived.max_step_dur, st, bump, dark);
        });
      }
    }
  });
}

}  // namespace

void renderChatStatsView(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  ctrl->ensureSessionStatsLoaded();
  const SessionStatsTable& table = ctrl->sessionStatsTable();
  const bool loading = ctrl->isSessionStatsLoading();
  const bool dark = ctrl->isDarkTheme();

  auto st_state = el::ui::UseState(std::make_shared<StatsViewUiState>());
  auto ui_tick = el::ui::UseState<uint64_t>(0u);
  (void)ui_tick.get();
  auto st = st_state.peek();
  if (st->seen_sid != ctrl->activeSessionId()) {
    st->seen_sid = ctrl->activeSessionId();
    st->open_turns.clear();
    st->open_steps.clear();
    st->default_all_open = false;
    st->default_all_closed = false;
    st->derived.valid = false;
  }
  auto bump = [ui_tick]() mutable { ui_tick.set(ui_tick.peek() + 1u); };

  ensureStatsDerivedCache(st->derived, ctrl->activeSessionId(), ctrl->sessionStatsGeneration(), table);
  const int latest_turn = table.turns.empty() ? 0 : table.turns.back().turn;
  bool all_open = !table.turns.empty();
  for (const auto& t : table.turns) {
    if (!isTurnExpanded(*st, t.turn, latest_turn)) {
      all_open = false;
      break;
    }
  }
  const int64_t max_turn_dur = st->derived.max_turn_dur;
  const int total_errors = st->derived.total_errors;

  el::ui::Column(
      el::Mod().fillMaxWidth().growWeight(1.f).clipContent().background(pal.bg_canvas),
      [&]() {
        renderStatsToolbar(ctrl, pal, table, st, all_open, bump);
        renderStatsHeaderRow(ctrl, pal);

        if (st->show_totals && !table.turns.empty()) {
          renderStickyTotalsRow(ctrl, pal, table, total_errors);
        }

        if (table.turns.empty()) {
          el::ui::Box(
              el::Mod().fillMaxWidth().growWeight(1.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
              [&]() {
                emitCellText(
                    loading ? ctrl->tr(L"正在加载会话统计…", L"Loading session statistics…")
                            : ctrl->tr(L"当前会话暂无统计数据", L"No statistics recorded yet"),
                    el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 13.f);
              });
          return;
        }

        el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 0.f, 0.f, 20.f), [&]() {
            for (size_t ti = 0; ti < table.turns.size(); ++ti) {
              const auto& turn = table.turns[ti];
              const auto& derived = st->derived.turns[ti];
              el::ui::Key(static_cast<uint64_t>(turn.turn), [&]() {
                renderTurnAccordion(ctrl, pal, turn, derived, latest_turn, max_turn_dur, st, bump, dark);
              });
            }
          });
        });
      });
}

}  // namespace dsh::ui
