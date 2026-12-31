#include "ui/views/chat/chat_views.h"

#include "base/utf.h"
#include "ui/views/chat/composer_prompts_view.h"
#include "ui/views/chat/hero_controls_view.h"
#include "ui/views/chat/hero_whale_view.h"
#include "ui/surface/slot_surface.h"
#include "ui/views/chat/session_panel_view.h"
#include "ui/views/settings/settings_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

namespace dsh::ui {

namespace {

// 紧凑 Token 数量格式化（517 / 12.2K / 517K / 1.2M）
std::wstring formatCompactTokens(int64_t value) {
  if (value < 0) value = 0;
  auto fmtScaled = [](double v, wchar_t suffix) -> std::wstring {
    wchar_t buf[32]{};
    if (v >= 100.0) {
      std::swprintf(buf, 32, L"%lld%lc", static_cast<long long>(std::llround(v)), suffix);
    } else {
      const double r = std::round(v * 10.0) / 10.0;
      const double w = std::floor(r);
      if (std::fabs(r - w) < 1e-6) {
        std::swprintf(buf, 32, L"%lld%lc", static_cast<long long>(w), suffix);
      } else {
        std::swprintf(buf, 32, L"%.1f%lc", r, suffix);
      }
    }
    return buf;
  };
  if (value < 1000) return std::to_wstring(value);
  if (value < 1'000'000) return fmtScaled(static_cast<double>(value) / 1000.0, L'K');
  return fmtScaled(static_cast<double>(value) / 1'000'000.0, L'M');
}

// 精确千分位整数格式化
std::wstring formatExactTokens(int64_t value) {
  if (value < 0) value = 0;
  const std::wstring raw = std::to_wstring(value);
  std::wstring out;
  out.reserve(raw.size() + raw.size() / 3);
  const size_t n = raw.size();
  for (size_t i = 0; i < n; ++i) {
    if (i > 0 && (n - i) % 3 == 0) out.push_back(L',');
    out.push_back(raw[i]);
  }
  return out;
}

std::wstring replaceToken(std::wstring out, std::wstring_view token, std::wstring_view value) {
  const size_t pos = out.find(token);
  if (pos != std::wstring::npos) out.replace(pos, token.size(), value);
  return out;
}

// 耗时格式化
std::wstring formatCompactDuration(int64_t ms, const std::shared_ptr<AppController>& ctrl) {
  const double sec = std::max(0.0, static_cast<double>(ms) / 1000.0);
  if (sec < 60.0) {
    const double r = std::round(sec * 10.0) / 10.0;
    const double w = std::floor(r);
    std::wstring sec_val;
    if (std::fabs(r - w) < 1e-6) {
      sec_val = std::to_wstring(static_cast<long long>(w));
    } else {
      wchar_t buf[32]{};
      std::swprintf(buf, 32, L"%.1f", r);
      sec_val = buf;
    }
    return replaceToken(std::wstring(ctrl->tr(L"{seconds}秒", L"{seconds}s")), L"{seconds}", sec_val);
  }
  const int64_t whole = static_cast<int64_t>(std::llround(sec));
  std::wstring out(ctrl->tr(L"{minutes}分{seconds}秒", L"{minutes}m{seconds}s"));
  out = replaceToken(std::move(out), L"{minutes}", std::to_wstring(whole / 60));
  out = replaceToken(std::move(out), L"{seconds}", std::to_wstring(whole % 60));
  return out;
}

// 解码速度格式化
std::wstring formatTpsValue(double tps) {
  wchar_t buf[32]{};
  if (tps >= 100.0) {
    std::swprintf(buf, 32, L"%lld", static_cast<long long>(std::llround(tps)));
  } else {
    const double r = std::round(tps * 10.0) / 10.0;
    const double w = std::floor(r);
    if (std::fabs(r - w) < 1e-6) {
      std::swprintf(buf, 32, L"%lld", static_cast<long long>(w));
    } else {
      std::swprintf(buf, 32, L"%.1f", r);
    }
  }
  return buf;
}

// 缓存命中率格式化：部分命中时避免误四舍五入为 100%
std::wstring formatCacheHitText(int64_t cache_read, int64_t billed_input) {
  if (billed_input <= 0) return {};
  if (cache_read >= billed_input) return L"100";
  const int64_t pct_int = (cache_read * 100 + billed_input / 2) / billed_input;
  if (pct_int < 100) return std::to_wstring(std::max<int64_t>(0, pct_int));
  const double exact = (static_cast<double>(cache_read) * 100.0) / static_cast<double>(billed_input);
  wchar_t buf[32]{};
  if (exact < 99.95) {
    std::swprintf(buf, 32, L"%.1f", std::floor(exact * 10.0) / 10.0);
  } else {
    std::swprintf(buf, 32, L"%.2f", std::floor(exact * 100.0) / 100.0);
  }
  return buf;
}

// 带悬停反馈的透明圆角胶囊容器（不可点击静态展示胶囊不注册焦点与悬停动画）
void renderHoverPill(bool active, bool clickable, const DshPalette& pal,
                     float pad_x, float pad_y, float gap, float radius, float height,
                     el::Slot content, std::function<void()> onClick = {}) {
  el::Modifier mod = el::Mod().padding(pad_x, pad_y).gapSize(gap).alignItems(el::Align::Center);
  if (height > 0.f) mod.fixedHeight(height);
  if (!clickable) {
    if (active) mod.background(pal.bg_hover).radius(radius);
    el::ui::Row(std::move(mod), std::move(content));
    return;
  }
  mod.cursorShape(el::CursorShape::Hand);
  renderHoverSurface(
      el::LayoutKind::Row, std::move(mod),
      active ? pal.bg_hover : el::Color(0u), pal.bg_hover,
      radius, el::Color(0u), 0.f,
      onClick ? el::ui::makeActivatableHandler(std::move(onClick)) : el::EventFn{},
      std::move(content), pal.bg_active, true);
}

void emitStatusText(std::wstring_view text, float size, el::TokenId col,
                    int weight = 400, bool one_line = false, el::Modifier mod = {},
                    bool mono = false, bool tabular = false, float line_h = 0.f) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.weight = weight;
  f.lineHeight = (line_h > 0.f) ? line_h : ((size <= 12.f) ? 18.f : 20.f);
  f.tabularNums = tabular || mono;
  el::ui::TextProps tp{text, ftok, col};
  tp.fontSpec = &f;
  if (one_line) { tp.wrap = false; tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void renderStatDetailRow(std::wstring_view label, std::wstring_view value,
                         el::TokenId label_tok, el::TokenId value_tok,
                         el::Color swatch_col = el::Color(0u)) {
  el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
    el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
      if (swatch_col.a() > 0) el::ui::Box(el::Mod().fixedWidth(8.f).fixedHeight(8.f).background(swatch_col).radius(2.f));
      emitStatusText(label, 12.f, label_tok);
    });
    el::ui::Box(el::Mod().growWeight(1.f));
    emitStatusText(value, 12.f, value_tok, 400, false, {}, true);
  });
}

void renderStatDialogHeader(DshIcon icon, std::wstring_view title,
                            std::wstring_view headline_value, const DshPalette& pal) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(16.f).alignItems(el::Align::Center), [&]() {
      el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
        renderDshIcon(icon, 14.f, pal.text_primary);
        emitStatusText(title, 12.f, el::Tk::kColorTextPrimary, 500);
      });
      el::ui::Box(el::Mod().growWeight(1.f));
      if (!headline_value.empty()) emitStatusText(headline_value, 12.f, el::Tk::kColorTextPrimary, 500, false, {}, true);
    });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
  });
}

void renderContextBreakdownBar(int percent,
                               const ContextBreakdownView& bd,
                               const DshPalette& pal,
                               el::Color col_sys,
                               el::Color col_tools,
                               el::Color col_msg) {
  const float total_frac = std::clamp(static_cast<float>(percent) / 100.f, 0.f, 1.f);
  const int64_t bd_sum = bd.system_tokens + bd.tools_tokens + bd.message_tokens;
  el::ui::PaintBoxProps pb;
  pb.paint = [total_frac, bd, bd_sum, pal, col_sys, col_tools, col_msg](el::Canvas& cv, const el::Rect& r) {
    cv.fillRoundRect(r, r.h * 0.5f, pal.bg_hover);
    if (total_frac <= 0.001f || r.w <= 1.f) return;
    const float fill_w = r.w * total_frac;
    if (bd_sum <= 0) {
      cv.fillRoundRect({r.x, r.y, std::max(2.f, fill_w), r.h}, r.h * 0.5f, pal.text_muted);
      return;
    }
    struct Seg {
      int64_t tok;
      el::Color col;
    };
    const Seg raw_segs[3] = {
        {bd.system_tokens, col_sys},
        {bd.tools_tokens, col_tools},
        {bd.message_tokens, col_msg},
    };
    float x = r.x;
    for (const auto& s : raw_segs) {
      if (s.tok <= 0) continue;
      const float w = std::max(2.f, fill_w * static_cast<float>(s.tok) / static_cast<float>(bd_sum));
      const float avail = (r.x + r.w) - x;
      if (avail <= 0.5f) break;
      const float draw_w = std::min(w, avail);
      cv.fillRoundRect({x, r.y, draw_w, r.h}, 1.5f, s.col);
      x += draw_w + 1.f;
    }
  };
  el::ui::PaintBox(pb, el::Mod().fillMaxWidth().fixedHeight(4.f));
}

}  // namespace

void renderComposerStatusDockImpl(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  bool is_hero) {
  const bool en = ctrl->isEnglish();
  const bool dark = ctrl->isDarkTheme();
  const bool detailed = ctrl->config().show_usage_stats;
  const auto& st = ctrl->sessionStats();
  const auto& cm = ctrl->contextMeter();

  const el::Color col_tertiary = dark ? el::Color(0xFFADB2B8u) : el::Color(0xFF81858Cu);
  const el::Color col_secondary = pal.text_secondary;

  // 完全依赖全会话 sessionStats 投影，不从当前页活跃消息计数回退估算
  const int turns = st.turns;
  const int steps = st.steps;
  const bool has_tps = (st.decode_ms > 0 && st.decode_tokens > 0);
  const double tps = has_tps ? (static_cast<double>(st.decode_tokens) / (static_cast<double>(st.decode_ms) / 1000.0)) : 0.0;
  const std::wstring tps_text =
      has_tps ? replaceToken(std::wstring(ctrl->tr(L"{tps} tok/s", L"{tps} tok/s")), L"{tps}",
                                formatTpsValue(tps))
              : std::wstring{};

  const int64_t billed_input = st.uncached_input_tokens + st.cache_read_tokens + st.cache_write_tokens;
  const int64_t total_tok = billed_input + st.output_tokens;
  const bool has_usage = (total_tok > 0);
  const std::wstring cache_pct_str = formatCacheHitText(st.cache_read_tokens, billed_input);
  // 仅在已产生上下文占用且窗口容量已知时显示，空白新会话不展示 0%
  const bool has_context = (cm.context_window > 0 && cm.estimated_tokens > 0);
  // 紧凑模式与详细模式统一以首个 step/end（steps > 0）作为活动统计显示门槛
  const bool show_activity = (steps > 0) && (detailed || has_tps);
  const bool show_usage = detailed ? has_usage : (has_usage && !cache_pct_str.empty());

  // React 座位：conversation.input.activity（输入区活动统计条目）
  ctrl->uiPluginHost().renderSeat(pal, "conversation.input.activity", 24.f);

  // 欢迎页无任何统计胶囊时不占位
  if (is_hero && !show_activity && !show_usage && !has_context) return;

  // 按底部栏实际可用宽度（扣除右侧停靠会话面板与左右内边距）分两档适配，避免开右侧面板时被裁断
  const float dock_w = std::max(0.f, resolveCenterPaneWidth(ctrl) - (is_hero ? 0.f : sessionPanelEndInset(ctrl)) - 32.f);
  const bool tight_bar = (dock_w < 480.f);
  const bool hide_secondary = (dock_w < (en ? 430.f : 400.f));
  const float pill_px = tight_bar ? 4.f : 8.f;
  const float bar_gap = tight_bar ? 4.f : 12.f;

  const float dock_min_h = 22.f + std::max(0.f, resolveSecondaryFontSize(static_cast<float>(ctrl->textFontSizePx())) - 12.f);
  el::ui::Row(
      el::Mod().fillMaxWidth().minSize(0.f, dock_min_h).padding(0.f, 2.f, 0.f, 0.f).gapSize(bar_gap).alignItems(el::Align::Center).justifyContent(el::Justify::Center).clipContent(),
      [&]() {
        if (show_activity) {
          el::ui::Key(0xD531u, [&]() {
            const int disp_turns = std::max(1, turns);
            const std::wstring counts_str =
                replaceToken(replaceToken(
                                 std::wstring(ctrl->tr(L"{turns} 轮 {steps} 步", L"{turns} turns {steps} steps")),
                                 L"{turns}", std::to_wstring(disp_turns)),
                             L"{steps}", std::to_wstring(steps));
            const bool has_activity_dialog =
                detailed && (st.llm_ms > 0 || st.tool_ms > 0 || st.ttft_steps > 0 || has_tps);
            auto act_open = el::ui::UseState(false);
            auto renderActTrigger = [&](bool active, bool clickable) {
              renderHoverPill(active, clickable, pal, pill_px, 2.f, 5.f, 8.f, 22.f, [&]() {
                const el::TokenId txt_tok = active ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
                renderDshIcon(DshIcon::Gauge, 14.f, active ? col_secondary : col_tertiary);
                if (detailed) {
                  emitStatusText(counts_str, 12.f, txt_tok, 400, true, {}, false, true);
                  if (has_tps && !hide_secondary) {
                    emitStatusText(L"·", 12.f, el::Tk::kColorTextDisabled, 400, true);
                    emitStatusText(tps_text, 12.f, txt_tok, 400, true, {}, false, true);
                  }
                } else {
                  emitStatusText(tps_text, 12.f, txt_tok, 400, true, {}, false, true);
                }
              });
            };

            // 恒定挂载 Popover 并由 disabled 切换可点击态，避免运行期间切换节点结构导致 Hook 漂移
            el::ui::PopoverProps pp;
            pp.placement = el::Placement::AboveCenter;
            pp.trigger = el::ui::PopoverTrigger::Click;
            pp.showArrow = false;
            pp.menuSurface = true;
            pp.paddingX = 16.f;
            pp.paddingY = 16.f;
            pp.anchorMargin = 8.f;
            pp.autoClose = true;
            pp.width = 300.f;
            pp.disabled = !has_activity_dialog;
            pp.onOpenChange = [act_open](bool o) mutable { act_open.set(o); };
            el::ui::Popover(
                pp,
                [&]() { renderActTrigger(has_activity_dialog && act_open.get(), has_activity_dialog); },
                [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                    renderStatDialogHeader(DshIcon::Gauge, ctrl->tr(L"会话统计", L"Session statistics"), counts_str, pal);
                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                      if (st.llm_ms > 0) renderStatDetailRow(ctrl->tr(L"模型用时", L"LLM time"), formatCompactDuration(st.llm_ms, ctrl), el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                      if (st.tool_ms > 0) renderStatDetailRow(ctrl->tr(L"工具调用用时", L"Tool time"), formatCompactDuration(st.tool_ms, ctrl), el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                      if (st.ttft_steps > 0) renderStatDetailRow(ctrl->tr(L"首 token 平均（TTFT）", L"Avg time to first token (TTFT)"), formatCompactDuration(st.ttft_ms / st.ttft_steps, ctrl), el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                      if (has_tps) renderStatDetailRow(ctrl->tr(L"输出速度（TPS）", L"Tokens per second (TPS)"), tps_text, el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                    });
                  });
                });
          });
        }

        if (show_usage) {
          el::ui::Key(0xD532u, [&]() {
            const std::wstring total_compact = formatCompactTokens(total_tok) + L" tok";
            const std::wstring cache_label =
                !cache_pct_str.empty()
                    ? replaceToken(std::wstring(ctrl->tr(L"缓存命中 {percent}%", L"Cache hit {percent}%")),
                                   L"{percent}", cache_pct_str)
                    : std::wstring{};
            auto usage_open = el::ui::UseState(false);
            auto renderUsageTrigger = [&](bool active, bool clickable) {
              renderHoverPill(active, clickable, pal, pill_px, 2.f, 5.f, 8.f, 22.f, [&]() {
                const el::TokenId txt_tok = active ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
                renderDshIcon(DshIcon::DatabaseModels, 14.f, active ? col_secondary : col_tertiary);
                if (detailed) {
                  emitStatusText(total_compact, 12.f, txt_tok, 400, true, {}, false, true);
                  if (!cache_label.empty() && !hide_secondary) {
                    emitStatusText(L"·", 12.f, el::Tk::kColorTextDisabled, 400, true);
                    emitStatusText(cache_label, 12.f, txt_tok, 400, true, {}, false, true);
                  }
                } else {
                  emitStatusText(cache_label, 12.f, txt_tok, 400, true, {}, false, true);
                }
              });
            };

            el::ui::PopoverProps pp;
            pp.placement = el::Placement::AboveCenter;
            pp.trigger = el::ui::PopoverTrigger::Click;
            pp.showArrow = false;
            pp.menuSurface = true;
            pp.paddingX = 16.f;
            pp.paddingY = 16.f;
            pp.anchorMargin = 8.f;
            pp.autoClose = true;
            pp.width = 300.f;
            pp.disabled = !detailed;
            pp.onOpenChange = [usage_open](bool o) mutable { usage_open.set(o); };
            el::ui::Popover(
                pp,
                [&]() { renderUsageTrigger(detailed && usage_open.get(), detailed); },
                [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                    renderStatDialogHeader(DshIcon::DatabaseModels, ctrl->tr(L"Token 用量", L"Token usage"), formatExactTokens(total_tok) + L" tok", pal);
                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                      if (!cache_pct_str.empty()) renderStatDetailRow(ctrl->tr(L"缓存命中", L"Cache hit"), cache_pct_str + L"%", el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                      renderStatDetailRow(ctrl->tr(L"未缓存输入", L"Uncached input"), formatExactTokens(st.uncached_input_tokens) + L" tok", el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                      renderStatDetailRow(ctrl->tr(L"缓存读取", L"Cached input"), formatExactTokens(st.cache_read_tokens) + L" tok", el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                      if (st.cache_write_tokens > 0) renderStatDetailRow(ctrl->tr(L"缓存写入", L"Cache write"), formatExactTokens(st.cache_write_tokens) + L" tok", el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                      renderStatDetailRow(ctrl->tr(L"输出", L"Output"), formatExactTokens(st.output_tokens) + L" tok", el::Tk::kColorTextPlaceholder, el::Tk::kColorTextSecondary);
                    });
                  });
                });
          });
        }

        if (has_context) {
          el::ui::Key(0xD533u, [&]() {
            const std::wstring pct_reading = std::to_wstring(cm.percent) + L"%";
            const std::wstring aria_tip = replaceToken(
                std::wstring(ctrl->tr(L"上下文已用 {percent}", L"{percent} of context used")),
                L"{percent}", pct_reading);
            const el::Color ring_track = dark ? el::Color(0x29FFFFFFu) : el::Color(0x1F000000u);
            const el::Color col_sys(0xFFADB2B8u), col_tools(0xFFA78BFAu), col_msg(0xFF4D93F8u);

            auto ctx_open = el::ui::UseState(false);
            el::ui::PopoverProps pp;
            pp.placement = el::Placement::AboveCenter;
            pp.trigger = el::ui::PopoverTrigger::Click;
            pp.showArrow = false;
            pp.menuSurface = true;
            pp.paddingX = 12.f;
            pp.paddingY = 12.f;
            pp.anchorMargin = 8.f;
            pp.autoClose = true;
            pp.width = 264.f;
            pp.onOpenChange = [ctx_open](bool o) mutable { ctx_open.set(o); };

            el::ui::Popover(
                pp,
                [&]() {
                  renderDshTooltip(
                      aria_tip, el::Placement::AboveCenter,
                      [&]() {
                        renderHoverPill(ctx_open.get(), true, pal, pill_px, 2.f, 5.f, 8.f, 22.f, [&]() {
                          renderContextRing(cm.percent, 14.f, ring_track, ctx_open.get() ? col_secondary : col_tertiary);
                          emitStatusText(pct_reading, 12.f, ctx_open.get() ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder, 400, true, {}, false, true);
                        });
                      },
                      {}, 300, ctx_open.get());
                },
                [&]() {
                  const bool has_breakdown =
                      (cm.breakdown.system_tokens + cm.breakdown.tools_tokens + cm.breakdown.message_tokens) > 0;
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
                    el::ui::Row(el::Mod().fillMaxWidth().gapSize(5.f).alignItems(el::Align::Center), [&]() {
                      emitStatusText(aria_tip, 12.f, el::Tk::kColorTextPrimary, 500, false, {}, true);
                      el::ui::Box(el::Mod().growWeight(1.f));
                      emitStatusText(L"~" + formatCompactTokens(cm.estimated_tokens) + L" / " + formatCompactTokens(cm.context_window),
                                     12.f, el::Tk::kColorTextPrimary, 500, false, {}, true);
                    });
                    renderContextBreakdownBar(cm.percent, cm.breakdown, pal, col_sys, col_tools, col_msg);
                    if (has_breakdown) {
                      el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
                        renderStatDetailRow(ctrl->tr(L"系统提示词", L"System prompt"), L"~" + formatCompactTokens(cm.breakdown.system_tokens), el::Tk::kColorTextSecondary, el::Tk::kColorTextPrimary, col_sys);
                        renderStatDetailRow(ctrl->tr(L"工具定义", L"Tool definitions"), L"~" + formatCompactTokens(cm.breakdown.tools_tokens), el::Tk::kColorTextSecondary, el::Tk::kColorTextPrimary, col_tools);
                        renderStatDetailRow(ctrl->tr(L"对话消息", L"Messages"), L"~" + formatCompactTokens(cm.breakdown.message_tokens), el::Tk::kColorTextSecondary, el::Tk::kColorTextPrimary, col_msg);
                      });
                    }
                  });
                });
          });
        }
      });
}

void renderComposerStatusDock(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  renderComposerStatusDockImpl(ctrl, pal, false);
}

void renderWelcomeHero(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const float card_max_w = resolveChatContentWidth(ctrl) + 32.f;
  auto whale_ctrl = el::ui::UseMemo<std::shared_ptr<HeroWhaleController>>(
      1u, []() { return std::make_shared<HeroWhaleController>(); });

  el::ui::Stack(
      el::Mod().fillMaxWidth().growWeight(1.f).clipContent(),
      [whale_ctrl](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          whale_ctrl->triggerPlay();
          return true;
        }
        return false;
      },
      [&]() {
        renderHeroBreachWhale(whale_ctrl, pal, ctrl->isDarkTheme());

        el::ui::Column(
            el::Mod().fillMaxSize().justifyContent(el::Justify::Center).padding(16.f, 0.f, 16.f, 32.f),
            [&]() {
              renderCenteredColumn(ctrl, card_max_w, 32.f, 8.f, [&]() {
                // React 座位：conversation.hero.frame（欢迎页 Hero 内容框）
                ctrl->uiPluginHost().renderSeat(pal, "conversation.hero.frame", 36.f);
                renderHeroHeadline(ctrl, pal);

                // 凭据重置提示：确认前跨重启保留在欢迎页，确认后清除并持久化。
                if (ctrl->welcomeNoticePending()) {
                  el::ui::Row(
                      el::Mod()
                          .fillMaxWidth()
                          .margin(el::Edges(0.f, 0.f, 0.f, 8.f))
                          .background(pal.bg_elevated)
                          .border(pal.border_hairline, 1.f)
                          .radius(16.f)
                          .padding(14.f, 10.f)
                          .gapSize(10.f)
                          .alignItems(el::Align::Center),
                      [](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        renderDshIcon(DshIcon::InfoCircle, 15.f, pal.accent);
                        el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                        nf.size = 12.5f;
                        el::ui::TextProps notice{
                            ctrl->welcomeNoticeMessage(),
                            el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        notice.fontSpec = &nf;
                        notice.maxLines = 2;
                        notice.ellipsis = true;
                        el::ui::Text(notice, el::Mod().growWeight(1.f));

                        el::ui::ButtonProps ok_btn;
                        ok_btn.label = ctrl->tr(L"知道了", L"Got it");
                        ok_btn.type = el::ui::ButtonType::Primary;
                        ok_btn.size = el::ControlSize::Sm;
                        ok_btn.onClick = [ctrl]() { ctrl->acknowledgeWelcomeNotice(); };
                        el::ui::Button(ok_btn);
                      });
                }

                // 外层列已承担 16px 侧边距，此处相对卡片仅左缩进 4px（文件夹图标落于卡片内 12px）
                const float hero_card_w =
                    std::min(card_max_w, std::max(280.f, resolveCenterPaneWidth(ctrl) - 32.f));
                const float hero_row_w = std::max(220.f, hero_card_w - 4.f);
                const float preset_label_cap = std::clamp(hero_row_w * 0.42f - 52.f, 40.f, 188.f);
                const float ws_label_cap = std::clamp(hero_row_w - (preset_label_cap + 52.f) - 54.f, 64.f, 360.f);
                el::ui::Row(
                    el::Mod().fillMaxWidth().padding(4.f, 4.f, 0.f, 0.f).gapSize(2.f).alignItems(el::Align::Center),
                    [](el::Event& ev) {
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) { ev.stop(); return true; }
                      return false;
                    },
                    [&]() {
                      renderWorkspacePicker(ctrl, pal, ws_label_cap);
                      renderHeroPresetSeat(ctrl, pal, preset_label_cap);
                      el::ui::Box(el::Mod().growWeight(1.f));
                      ctrl->uiPluginHost().renderHeroWorktreeSlot(ctrl, pal);
                    });

                renderSendErrorBanner(ctrl, pal);
                // React 座位 conversation.input.overlay（无条目时不占位）
                                // React 座位 conversation.input.overlay（高度按条目数自适应）
                ctrl->uiPluginHost().renderSeat(pal, "conversation.input.overlay", 36.f);                renderComposerCard(ctrl, pal, card_max_w, true);
                renderComposerStatusDockImpl(ctrl, pal, true);
                // React 座位 conversation.hero.options：新会话 hero 的选项区插件组件（无条目时不占位）
                                // React 座位 conversation.hero.options：新会话 hero 的选项区插件组件（高度按条目数自适应）
                ctrl->uiPluginHost().renderSeat(pal, "conversation.hero.options", 40.f);                if (ctrl->needsOnboardingSetup()) {
                  el::ui::Row(
                      el::Mod()
                          .fillMaxWidth()
                          .margin(el::Edges(0.f, 8.f, 0.f, 0.f))
                          .background(pal.bg_elevated)
                          .border(pal.border_hairline, 1.f)
                          .radius(16.f)
                          .padding(14.f, 10.f)
                          .gapSize(10.f)
                          .alignItems(el::Align::Center),
                      [](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        renderDshIcon(DshIcon::UserOutline, 15.f, pal.accent);
                        el::FontSpec of = el::Tok::font(el::Tk::kFontBase);
                        of.size = 12.5f;
                        el::ui::TextProps op{
                            ctrl->tr(L"尚未登录 DeepSeek 账号或配置模型 API Key",
                                     L"Sign in with DeepSeek or add a model API key to start"),
                            el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        op.fontSpec = &of;
                        op.maxLines = 1;
                        op.ellipsis = true;
                        el::ui::Text(op, el::Mod().growWeight(1.f));

                        el::ui::ButtonProps sign_btn;
                        sign_btn.label = ctrl->tr(L"登录 DeepSeek", L"Sign in");
                        sign_btn.type = el::ui::ButtonType::Primary;
                        sign_btn.size = el::ControlSize::Sm;
                        sign_btn.onClick = [ctrl]() { ctrl->openAccountSignInModal(true); };
                        el::ui::Button(sign_btn);

                        el::ui::ButtonProps key_btn;
                        key_btn.label = ctrl->tr(L"配置模型", L"Models");
                        key_btn.size = el::ControlSize::Sm;
                        key_btn.onClick = [ctrl]() { ctrl->openSettings(SettingsSection::Models); };
                        el::ui::Button(key_btn);
                      });
                }
              });
            });
      });
}

}  // namespace dsh::ui
