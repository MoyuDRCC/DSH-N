#include "ui/views/chat/chat_views.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>

namespace dsh::ui {
namespace {

struct PreviewPanelVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  el::Color shadow;
  float radius = 14.f;
};

// 绘制悬浮预览卡片：Layer-1 表面色 + 0.5px 轻描边 + 柔和投影
void drawPreviewPanel(const void* raw, el::Canvas& cv) {
  const auto& v = *static_cast<const PreviewPanelVisual*>(raw);
  cv.drawShadow(v.bounds, v.radius, 20.f, 0.f, 6.f, v.shadow, v.bg.a() == 255);
  cv.fillRoundRect(v.bounds, v.radius, v.bg);
  if (v.border.a() > 0) {
    cv.strokeRoundRect(v.bounds, v.radius, v.border, 0.5f);
  }
}

// 单个轮次刻度的宽度与颜色过渡状态（140ms ease）
struct MarkTween {
  float width = 12.f;
  float from_width = 12.f;
  float target_width = 12.f;
  el::Color color{};
  el::Color from_color{};
  el::Color target_color{};
  float alpha = 1.f;
  float from_alpha = 1.f;
  float target_alpha = 1.f;
  double start_ms = 0.0;
  bool inited = false;
  bool active = false;
};

struct RailRuntimeState {
  float scroll_y = 0.f;
  float scroll_target_y = 0.f;
  double last_scroll_ms = 0.0;
  int hovered_idx = -1;
  int pressed_idx = -1;
  int last_preview_idx = -1;
  bool was_preview_open = false;
  float last_target_top = 0.f;
  bool pointer_inside = false;
  int followed_turn = -1;
  bool seen_dark = false;
  bool dark_inited = false;
  std::string seen_sid;
  std::unordered_map<int, MarkTween> mark_tweens;
};

}  // namespace

void renderTurnNavigator(const std::shared_ptr<AppController>& ctrl,
                         const DshPalette& pal,
                         int active_turn,
                         float panel_end_inset,
                         std::function<void(const TurnNavItem&)> on_navigate) {
  const auto& items = ctrl->activeTurnNav();
  if (items.size() < 2) return;

  const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 900.f;
  // 跟随侧栏/右侧栏及当前帧平滑让位量实时扣除可用宽，与正文移动保持同频无闪现
  const float chat_pane_w = std::max(0.f, resolveCenterPaneWidth(ctrl) - panel_end_inset);
  const float content_w = resolveChatContentWidth(ctrl);
  // 左侧留白需容纳 12px 边距 + 28px 刻度轨 + 34px 宽手柄与间距（共 74px），避免与正文或调宽手柄重叠
  const float left_gutter = (chat_pane_w - content_w) * 0.5f;
  if (left_gutter < 74.f) return;

  constexpr float kTurnSpacingPx = 10.f;
  constexpr float kRailPadPx = 1.f;  // RAIL_INSET_PX(6) - TURN_SPACING_PX(10)/2
  constexpr float kRailWidthPx = 28.f;
  constexpr float kFadePx = 24.f;
  constexpr float kPreviewMaxH = 100.f;
  constexpr double kMarkTransitionMs = 140.0;

  const float band_h = std::max(120.f, win_h - 228.f);
  const float max_rail_h = std::min(std::max(60.f, band_h - 64.f), 420.f);
  const float total_h = static_cast<float>(items.size()) * kTurnSpacingPx + kRailPadPx * 2.f;
  const float rail_h = std::min(total_h, max_rail_h);
  const float max_scroll = std::max(0.f, total_h - rail_h);

  auto rail_state_holder = el::ui::UseState(std::make_shared<RailRuntimeState>());
  auto rail_repaint_tick = el::ui::UseState(0);
  (void)rail_repaint_tick.get();
  auto st = rail_state_holder.peek();

  auto findTurnIndex = [&](int target_turn) -> int {
    if (target_turn <= 0) return -1;
    auto it = std::lower_bound(items.begin(), items.end(), target_turn,
                               [](const TurnNavItem& a, int t) { return a.turn < t; });
    if (it != items.end() && it->turn == target_turn) {
      return static_cast<int>(std::distance(items.begin(), it));
    }
    return -1;
  };

  int active_idx = findTurnIndex(active_turn);
  if (active_idx < 0) active_idx = static_cast<int>(items.size()) - 1;

  const int override_idx = findTurnIndex(ctrl->previewTurnOverride());
  const bool is_dark = ctrl->isDarkTheme();

  if (!st->dark_inited || st->seen_dark != is_dark) {
    st->dark_inited = true;
    st->seen_dark = is_dark;
    st->mark_tweens.clear();
  }

  st->scroll_y = std::clamp(st->scroll_y, 0.f, max_scroll);
  st->scroll_target_y = std::clamp(st->scroll_target_y, 0.f, max_scroll);

  if (st->seen_sid != ctrl->activeSessionId()) {
    st->seen_sid = ctrl->activeSessionId();
    st->hovered_idx = -1;
    st->last_preview_idx = -1;
    st->was_preview_open = false;
    st->pointer_inside = false;
    st->followed_turn = active_turn;
    st->last_scroll_ms = 0.0;
    st->mark_tweens.clear();
    const int focus_i = (override_idx >= 0) ? override_idx : active_idx;
    const float center = kRailPadPx + (static_cast<float>(focus_i) + 0.5f) * kTurnSpacingPx;
    const float init_scroll = std::clamp(center - rail_h * 0.5f, 0.f, max_scroll);
    st->scroll_y = init_scroll;
    st->scroll_target_y = init_scroll;
  } else if (!st->pointer_inside && st->followed_turn != active_turn) {
    // 指针不在刻度轨内且活跃轮次超出渐隐安全区时，平滑滚动居中跟随
    st->followed_turn = active_turn;
    const float center = kRailPadPx + (static_cast<float>(active_idx) + 0.5f) * kTurnSpacingPx;
    if (center < st->scroll_target_y + kFadePx || center > st->scroll_target_y + rail_h - kFadePx) {
      st->scroll_target_y = std::clamp(center - rail_h * 0.5f, 0.f, max_scroll);
    }
  }

  const int preview_idx = (st->hovered_idx >= 0 && static_cast<size_t>(st->hovered_idx) < items.size())
                              ? st->hovered_idx
                              : override_idx;
  const bool has_preview = (preview_idx >= 0 && static_cast<size_t>(preview_idx) < items.size());
  if (has_preview) st->last_preview_idx = preview_idx;
  const bool just_opened = has_preview && !st->was_preview_open;
  st->was_preview_open = has_preview;

  // 预览浮层显隐过渡：120ms ease-out 淡入右滑与退场平滑淡出
  el::PresenceSpec presence_spec;
  presence_spec.enterMs = 120;
  presence_spec.exitMs = 90;
  presence_spec.enterCurve = el::Easing::EaseOut;
  presence_spec.exitCurve = el::Easing::EaseIn;
  presence_spec.animateOnMount = false;
  const el::PresenceState presence = el::ui::UsePresence(has_preview, presence_spec);

  const int display_idx = has_preview ? preview_idx : st->last_preview_idx;
  float target_top = st->last_target_top;
  if (display_idx >= 0 && static_cast<size_t>(display_idx) < items.size()) {
    const float mark_cy = std::clamp(
        kRailPadPx + (static_cast<float>(display_idx) + 0.5f) * kTurnSpacingPx - st->scroll_target_y,
        0.f, rail_h);
    const float est_card_h = items[static_cast<size_t>(display_idx)].response.empty() ? 42.f : kPreviewMaxH;
    target_top = std::clamp(mark_cy - est_card_h * 0.5f, 0.f, std::max(0.f, rail_h - est_card_h));
    st->last_target_top = target_top;
  }

  // 预览卡片纵向位置平滑过渡：top 140ms cubic-bezier(0.2, 0.8, 0.2, 1)
  el::TweenOptions top_opt;
  top_opt.durationMs = 140;
  top_opt.curve = el::CubicBezier{0.2f, 0.8f, 0.2f, 1.f};
  top_opt.affectsLayout = false;
  top_opt.snap = just_opened || !presence.mounted;
  const float anim_top = el::ui::UseTweenFloat(target_top, top_opt);

  const el::Color resting_col = is_dark ? el::Color(0xFF3E3E44u) : el::Color(0xFFD0D5DDu);

  // 1) 左侧垂直居中的 28px 轮次刻度轨：外层定位壳 hitTestable=false，空白区完全穿透给底层 VirtualList
  el::NodeRef rail_ref{};
  el::EmitSpec rail_wrap;
  rail_wrap.kind = el::ComponentKind::Box;
  rail_wrap.layout = el::LayoutKind::Stack;
  rail_wrap.hitTestable = false;
  rail_wrap.inert = false;
  el::Emit(
      rail_wrap,
      el::Mod()
          .fillMaxSize()
          .padding(12.f, 0.f, 0.f, 0.f)
          .justifyContent(el::Justify::Center)
          .alignItems(el::Align::Start),
      [&]() {
        rail_ref = el::ui::Box(
            el::Mod()
                .fixedWidth(kRailWidthPx)
                .fixedHeight(rail_h)
                .cursorShape(el::CursorShape::Hand)
                .accessibleName(ctrl->tr(L"对话轮次导航", L"Turn navigation")),
            [ctrl, st, rail_repaint_tick, max_scroll,
             nav_cb = std::move(on_navigate)](el::Event& ev) mutable -> bool {
              const auto& navs = ctrl->activeTurnNav();
              const size_t count = navs.size();
              if (count == 0) return false;
              auto indexAtY = [&](float local_y) -> int {
                const int raw = static_cast<int>(std::floor((local_y + st->scroll_target_y - kRailPadPx) / kTurnSpacingPx));
                return std::clamp(raw, 0, static_cast<int>(count) - 1);
              };

              if (ev.type == el::EventType::PointerEnter || ev.type == el::EventType::PointerMove) {
                st->pointer_inside = true;
                const int idx = indexAtY(ev.pos.y);
                if (idx != st->hovered_idx) {
                  st->hovered_idx = idx;
                  rail_repaint_tick.set(rail_repaint_tick.peek() + 1);
                }
                return true;
              }
              if (ev.type == el::EventType::PointerLeave) {
                st->pointer_inside = false;
                st->pressed_idx = -1;
                if (st->hovered_idx != -1) {
                  st->hovered_idx = -1;
                  rail_repaint_tick.set(rail_repaint_tick.peek() + 1);
                }
                return true;
              }
              if (ev.type == el::EventType::Wheel) {
                // 仅当刻度轨自身可滚动时消费滚轮；短对话放行给底层聊天 VirtualList
                if (max_scroll <= 0.5f) return false;
                const float next_y = std::clamp(st->scroll_target_y - ev.wheel * 30.f, 0.f, max_scroll);
                if (std::abs(next_y - st->scroll_target_y) > 0.1f) {
                  st->scroll_target_y = next_y;
                  // 静止指针下滚轮滚动刻度轨不主动切换悬停预览，等待鼠标移动后再更新
                  rail_repaint_tick.set(rail_repaint_tick.peek() + 1);
                }
                ev.stop();
                return true;
              }
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                st->pressed_idx = indexAtY(ev.pos.y);
                ev.stop();
                return true;
              }
              if (ev.type == el::EventType::PointerUp && ev.button == 0) {
                const int down_idx = st->pressed_idx;
                st->pressed_idx = -1;
                if (down_idx >= 0) {
                  const int idx = indexAtY(ev.pos.y);
                  if (nav_cb && static_cast<size_t>(idx) < navs.size()) {
                    nav_cb(navs[static_cast<size_t>(idx)]);
                  }
                  ev.stop();
                  return true;
                }
              }
              return false;
            },
            [&]() {
              el::ui::Key(0x544E5054ULL, [&]() {
                auto pulse_tick = usePaintTick();
                el::ui::PaintBoxProps pb;
                pb.paint = [ctrl, pal, resting_col, active_idx, preview_idx, st, max_scroll, pulse_tick](
                               el::Canvas& cv, const el::Rect& r) {
                  const auto& navs = ctrl->activeTurnNav();
                  if (navs.empty()) return;

                  const double now_ms = el::animationNowMs();
                  bool interactive_animating = false;
                  bool busy_pulsing = false;

                  // 轨内滚动平滑追赶目标偏移（帧率无关指数阻尼）
                  const float scroll_diff = st->scroll_target_y - st->scroll_y;
                  if (std::abs(scroll_diff) > 0.25f) {
                    const float dt_ms = st->last_scroll_ms > 0.0
                                            ? static_cast<float>(std::clamp(now_ms - st->last_scroll_ms, 1.0, 48.0))
                                            : 16.f;
                    st->scroll_y += scroll_diff * (1.f - std::exp(-dt_ms / 45.f));
                    st->last_scroll_ms = now_ms;
                    interactive_animating = true;
                  } else {
                    st->scroll_y = st->scroll_target_y;
                    st->last_scroll_ms = 0.0;
                  }

                  const bool fade_top = st->scroll_y > 1.f;
                  const bool fade_bot = st->scroll_y < max_scroll - 1.f;

                  const int first_i = std::max(0, static_cast<int>(std::floor((st->scroll_y - kRailPadPx) / kTurnSpacingPx)) - 1);
                  const int last_i = std::min(static_cast<int>(navs.size()) - 1,
                                              static_cast<int>(std::ceil((st->scroll_y + r.h - kRailPadPx) / kTurnSpacingPx)) + 1);

                  for (int i = first_i; i <= last_i; ++i) {
                    const float cy = kRailPadPx + (static_cast<float>(i) + 0.5f) * kTurnSpacingPx - st->scroll_y;
                    if (cy < -2.f || cy > r.h + 2.f) continue;

                    float fade = 1.f;
                    if (fade_top && cy < kFadePx) {
                      fade *= std::clamp(cy / kFadePx, 0.f, 1.f);
                    }
                    if (fade_bot && cy > r.h - kFadePx) {
                      fade *= std::clamp((r.h - cy) / kFadePx, 0.f, 1.f);
                    }
                    if (fade <= 0.02f) continue;

                    const auto& item = navs[static_cast<size_t>(i)];
                    float goal_w = item.loaded ? 12.f : 8.f;
                    el::Color goal_col = resting_col;
                    float goal_alpha = item.loaded ? 1.f : 0.6f;

                    // 活跃轮次保持中性主墨色，不切主蓝，也不把每帧脉冲塞进 MarkTween 目标值防止持续重启补间
                    if (i == active_idx) {
                      goal_w = 20.f;
                      goal_col = pal.text_primary;
                      goal_alpha = 1.f;
                    } else if (i == preview_idx) {
                      goal_w = 18.f;
                      goal_col = pal.text_tertiary;
                      goal_alpha = 1.f;
                    }

                    // 每条刻度独立执行 140ms ease 宽/色补间，扫过刻度轨时呈现顺滑波纹感
                    auto& tw = st->mark_tweens[item.turn];
                    if (!tw.inited) {
                      tw.inited = true;
                      tw.width = tw.from_width = tw.target_width = goal_w;
                      tw.color = tw.from_color = tw.target_color = goal_col;
                      tw.alpha = tw.from_alpha = tw.target_alpha = goal_alpha;
                      tw.active = false;
                    } else if (std::abs(goal_w - tw.target_width) > 0.01f ||
                               goal_col.argb != tw.target_color.argb ||
                               std::abs(goal_alpha - tw.target_alpha) > 0.001f) {
                      tw.from_width = tw.width;
                      tw.from_color = tw.color;
                      tw.from_alpha = tw.alpha;
                      tw.target_width = goal_w;
                      tw.target_color = goal_col;
                      tw.target_alpha = goal_alpha;
                      tw.start_ms = now_ms;
                      tw.active = true;
                    }

                    if (tw.active) {
                      const double t = (now_ms - tw.start_ms) / kMarkTransitionMs;
                      if (t >= 1.0) {
                        tw.width = tw.target_width;
                        tw.color = tw.target_color;
                        tw.alpha = tw.target_alpha;
                        tw.active = false;
                      } else {
                        const float p = el::ease(el::Easing::Smooth, static_cast<float>(std::clamp(t, 0.0, 1.0)));
                        tw.width = el::anim::lerp(tw.from_width, tw.target_width, p);
                        tw.color = el::anim::lerp(tw.from_color, tw.target_color, p);
                        tw.alpha = el::anim::lerp(tw.from_alpha, tw.target_alpha, p);
                        interactive_animating = true;
                      }
                    }

                    // 运行中的最新轮次刻度执行柔和透明度脉动（仅流式运行期 30fps 局部推进，静止会话零重绘）
                    float busy_pulse = 1.f;
                    if (ctrl->isAgentRunning() && i + 1 == static_cast<int>(navs.size()) && !el::isReducedMotion()) {
                      const float phase = static_cast<float>(std::fmod(now_ms, 1400.0) / 1400.0);
                      busy_pulse = 0.45f + 0.55f * (0.5f + 0.5f * std::sin(phase * 6.2831853f));
                      busy_pulsing = true;
                    }

                    // 未加载占位轮次保持静态 0.6 透明度，不常驻高频重绘
                    const float final_alpha = (static_cast<float>(tw.color.a()) / 255.f) * tw.alpha * fade * busy_pulse;
                    cv.fillRoundRect({r.x, r.y + cy - 1.f, tw.width, 2.f}, 1.f, tw.color.withAlpha(final_alpha));
                  }

                  if (interactive_animating) {
                    el::requestPaintFrame();
                  } else if (busy_pulsing) {
                    schedulePaintTick(pulse_tick, r, 2.f, 1.0 / 30.0);
                  }
                };
                el::ui::PaintBox(pb, el::Mod().fillMaxSize());
              });
            });
      });

  // 2) 悬停预览卡片以独立惰性覆盖层锚定到刻度轨右侧，不参与主树排版且完全穿透鼠标事件（等价 pointer-events: none）
  if (presence.mounted && display_idx >= 0 && static_cast<size_t>(display_idx) < items.size() && rail_ref.valid()) {
    const auto& pv = items[static_cast<size_t>(display_idx)];
    const float card_w = std::min(300.f, std::max(180.f, chat_pane_w - 120.f));
    const float slide_dx = -4.f * (1.f - presence.progress);

    el::OverlaySpec os;
    os.z = 50;
    os.placement = el::Placement::RightStart;
    os.anchor = rail_ref.p;
    os.margin = 10.f;
    os.modal = false;
    os.dismissOnOutsideClick = false;
    os.hideWhenAnchorOffscreen = true;

    auto panel_vis = std::make_shared<PreviewPanelVisual>();
    panel_vis->bg = pal.bg_surface;
    panel_vis->border = el::Color(0u);
    panel_vis->shadow = is_dark ? el::Color(0x5A000000u) : el::Color(0x220F1115u);
    panel_vis->radius = 16.f;

    el::EmitSpec panel_spec;
    panel_spec.kind = el::ComponentKind::Box;
    panel_spec.visual = panel_vis;
    panel_spec.layout = el::LayoutKind::Column;
    panel_spec.draw = drawPreviewPanel;
    panel_spec.hitTestable = false;
    panel_spec.inert = true;

    el::Modifier panel_mod = el::Mod()
                                 .fixedWidth(card_w)
                                 .maxSize(card_w, kPreviewMaxH + 4.f)
                                 .padding(12.f, 10.f)
                                 .gapSize(4.f)
                                 .opacity(presence.opacity)
                                 .translate(slide_dx, anim_top);

    el::ui::Key(0xD522u, [&]() { el::EmitOverlay(os, panel_spec, std::move(panel_mod), [&]() {
      std::wstring fallback_turn(ctrl->tr(L"第 {turn} 轮", L"Turn {turn}"));
      if (const size_t pos = fallback_turn.find(L"{turn}"); pos != std::wstring::npos) {
        fallback_turn.replace(pos, 6, std::to_wstring(pv.turn));
      }
      const std::wstring& prompt_str = pv.prompt.empty() ? fallback_turn : pv.prompt;

      el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
      pf.size = 13.f;
      pf.weight = 600;
      el::ui::TextProps pp{prompt_str, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      pp.fontSpec = &pf;
      pp.maxLines = 1;
      pp.ellipsis = true;
      el::ui::Text(pp, el::Mod().fillMaxWidth());

      if (!pv.response.empty()) {
        el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
        rf.size = 12.f;
        rf.weight = 400;
        el::ui::TextProps rp{pv.response, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        rp.fontSpec = &rf;
        rp.maxLines = 3;
        rp.ellipsis = true;
        el::ui::Text(rp, el::Mod().fillMaxWidth());
      }
    }); });
  }
}

}  // namespace dsh::ui
