#include "ui/views/chat/session_panel_view.h"

#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <unordered_map>

namespace dsh::ui {

namespace {

// 会话面板浮层/停靠表面绘制（对齐原版 SessionPanel.module.css：r16 + 无硬边框 + 柔和阴影 + 极细 0.5px l1 轮廓）
struct SessionPanelSurfaceVisual : el::VisualBase {
  el::Color bg;
  float radius = 16.f;
  bool prominent = false;
  bool dark = false;
};

void drawSessionPanelSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const SessionPanelSurfaceVisual*>(vp);
  const el::Color black(0xFF000000u);
  const bool opaque = (v.bg.a() == 255);
  if (v.prominent) {
    cv.drawShadow(v.bounds, v.radius, 24.f, 0.f, 8.f, black.withAlpha(v.dark ? 0.36f : 0.14f), opaque);
    cv.drawShadow(v.bounds, v.radius, 6.f, 0.f, 2.f, black.withAlpha(v.dark ? 0.14f : 0.05f), opaque);
  } else {
    cv.drawShadow(v.bounds, v.radius, 12.f, 0.f, 2.f, black.withAlpha(v.dark ? 0.24f : 0.06f), opaque);
    cv.drawShadow(v.bounds, v.radius, 3.f, 0.f, 1.f, black.withAlpha(v.dark ? 0.10f : 0.03f), opaque);
  }
  cv.fillRoundRect(v.bounds, v.radius, v.bg);
  const el::Color rim = v.dark ? el::Color(0xFFFFFFFFu).withAlpha(0.06f)
                               : el::Color(0xFF000000u).withAlpha(0.04f);
  cv.strokeRoundRect(v.bounds, v.radius, rim, 0.5f);
}

// 对齐原版 SessionPanel.module.css：40px 正文间距 + 8px 右边距 + 300px 面板最小宽 = 348px；
// 需同时保留 32px 两侧安全边距（composer-side-clearance 16 + 16），确保不压缩正文宽度
constexpr float kPanelClear = 40.f;
constexpr float kPanelEdge = 8.f;
constexpr float kPanelMinW = 300.f;
constexpr float kPanelMaxW = 360.f;
constexpr float kPanelReserve = kPanelClear + kPanelEdge + kPanelMinW;
constexpr float kSideClearance = 32.f;

// 会话岛切换器是浮层的键盘焦点返回点；保存的是可跨帧查询的 NodeRef，不在浮层里保留旧 NodeRef。
std::shared_ptr<el::NodeRef> islandToggleNodeSlot() {
  // NodeRef 的 elementId 只在所属 View 内有意义；焦点返回点必须按窗口隔离。
  static std::unordered_map<const el::Window*, std::shared_ptr<el::NodeRef>> slots;
  auto& slot = slots[el::currentWindow()];
  if (!slot) slot = std::make_shared<el::NodeRef>();
  return slot;
}

void restoreIslandToggleFocus(bool keyboard) {
  auto slot = islandToggleNodeSlot();
  el::postDelayed(0.0, [slot, keyboard]() {
    if (slot->valid()) el::requestFocus(*slot, keyboard);
  });
}

// 采样圆角矩形顺时针周长坐标（起点为左上圆角终点，对齐原版 glow.ts buildGlowTrack）
el::Point sampleRoundRectPerimeter(const el::Rect& r, float rad, float s) noexcept {
  const float top = std::max(0.f, r.w - 2.f * rad);
  const float side = std::max(0.f, r.h - 2.f * rad);
  constexpr float kHalfPi = 1.5707963268f;
  const float arc = kHalfPi * rad;
  const float perim = 2.f * top + 2.f * side + 4.f * arc;
  if (perim <= 1e-3f) return {r.x, r.y};
  s = std::fmod(s, perim);
  if (s < 0.f) s += perim;

  if (s < top) return {r.x + rad + s, r.y};
  s -= top;
  if (s < arc && arc > 1e-4f) {
    const float a = -kHalfPi + (s / arc) * kHalfPi;
    return {r.right() - rad + rad * std::cos(a), r.y + rad + rad * std::sin(a)};
  }
  s -= arc;
  if (s < side) return {r.right(), r.y + rad + s};
  s -= side;
  if (s < arc && arc > 1e-4f) {
    const float a = (s / arc) * kHalfPi;
    return {r.right() - rad + rad * std::cos(a), r.bottom() - rad + rad * std::sin(a)};
  }
  s -= arc;
  if (s < top) return {r.right() - rad - s, r.bottom()};
  s -= top;
  if (s < arc && arc > 1e-4f) {
    const float a = kHalfPi + (s / arc) * kHalfPi;
    return {r.x + rad + rad * std::cos(a), r.bottom() - rad + rad * std::sin(a)};
  }
  s -= arc;
  if (s < side) return {r.x, r.bottom() - rad - s};
  s -= side;
  const float a = 2.f * kHalfPi + (arc > 1e-4f ? (s / arc) * kHalfPi : 0.f);
  return {r.x + rad + rad * std::cos(a), r.y + rad + rad * std::sin(a)};
}

struct SessionIslandTriggerVisual : el::VisualBase {
  el::Color rest_bg;
  el::Color hover_bg;
  el::Color active_bg;
  el::Color hairline_col;
  el::Color glow_col;
  float radius = 8.f;
  float glow_opacity = 0.f;
  bool interactive = true;
  bool running = false;
  bool dark = false;
  std::shared_ptr<PaintTick> glow_tick;
};

void drawSessionIslandBg(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const SessionIslandTriggerVisual*>(vp);
  el::Color bg = v.rest_bg;
  if (v.interactive) {
    if ((v.state & el::kActive) != 0) bg = v.active_bg;
    else if ((v.state & el::kHover) != 0) bg = v.hover_bg;
  }
  if (bg.a() > 0) cv.fillRoundRect(v.bounds, v.radius, bg);
}

// 绘制顺时针沿圆角矩形 1px 描边环绕的流动光晕（对齐原版 0.3.0 glow: 48px/s, [3600ms, 6750ms]/圈, max(30px, 30% 周长)）
void drawSessionIslandGlowOver(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const SessionIslandTriggerVisual*>(vp);
  if (v.glow_opacity <= 0.01f || v.bounds.w < 4.f || v.bounds.h < 4.f) return;

  const el::Rect ring{v.bounds.x + 0.5f, v.bounds.y + 0.5f,
                      std::max(1.f, v.bounds.w - 1.f), std::max(1.f, v.bounds.h - 1.f)};
  const float r_eff = std::clamp(v.radius - 0.5f, 0.f, std::min(ring.w, ring.h) * 0.5f);
  cv.strokeRoundRect(ring, r_eff, v.hairline_col.scaleAlpha(v.glow_opacity), 0.75f);

  if (!v.running || el::isReducedMotion()) return;

  constexpr float kHalfPi = 1.5707963268f;
  const float top = std::max(0.f, ring.w - 2.f * r_eff);
  const float side = std::max(0.f, ring.h - 2.f * r_eff);
  const float perim = 2.f * top + 2.f * side + 4.f * kHalfPi * r_eff;
  if (perim <= 4.f) return;

  const double duration_ms = std::clamp((static_cast<double>(perim) / 48.0) * 1000.0, 3600.0, 6750.0);
  const float head_s = static_cast<float>((std::fmod(el::animationNowMs(), duration_ms) / duration_ms) * perim);
  const float glow_half_span = std::max(30.f, perim * 0.30f) * 0.5f;
  constexpr int kSegments = 28;
  const float step = (2.f * glow_half_span) / static_cast<float>(kSegments);

  auto falloff = [](float u) noexcept -> float {
    if (u >= 1.f) return 0.f;
    if (u <= 0.41f) return 1.f - (u / 0.41f) * 0.45f;
    if (u <= 0.77f) return 0.55f - ((u - 0.41f) / 0.36f) * 0.37f;
    return 0.18f * (1.f - (u - 0.77f) / 0.23f);
  };

  const float peak_alpha = (v.dark ? 0.92f : 0.85f) * v.glow_opacity;
  for (int i = 0; i < kSegments; ++i) {
    const float d0 = -glow_half_span + static_cast<float>(i) * step;
    const float d1 = d0 + step;
    const float u = std::abs(0.5f * (d0 + d1)) / glow_half_span;
    const float a = falloff(u) * peak_alpha;
    if (a <= 0.01f) continue;
    const el::Point p0 = sampleRoundRectPerimeter(ring, r_eff, head_s + d0);
    const el::Point p1 = sampleRoundRectPerimeter(ring, r_eff, head_s + d1);
    cv.drawLine(p0, p1, v.glow_col.withAlpha(a), 1.35f);
  }
  schedulePaintTick(v.glow_tick, v.bounds, 2.f, 1.0 / 30.0);
}

float resolveSessionPanelMaxHeight() {
  const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 900.f;
  return std::max(180.f, win_h - 40.f - 76.f - 170.f - 24.f);
}

void emitSessionPanelCard(const std::shared_ptr<AppController>& ctrl,
                          const DshPalette& pal,
                          const SessionPanelSnapshot& snap,
                          float card_w,
                          float max_h,
                          bool prominent,
                          bool block_pointer_down,
                          float anim_progress,
                          bool esc_closes) {
  auto vis = std::make_shared<SessionPanelSurfaceVisual>();
  vis->bg = pal.bg_surface;
  vis->radius = 16.f;
  vis->prominent = prominent;
  vis->dark = ctrl->isDarkTheme();
  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Column;
  spec.visual = vis;
  spec.draw = drawSessionPanelSurface;
  spec.hitTestable = true;
  if (block_pointer_down || esc_closes) {
    spec.onEvent = [ctrl, block_pointer_down, esc_closes](el::Event& ev) {
      if (esc_closes && ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEscape) {
        ctrl->setSessionPanelOverlayOpen(false);
        restoreIslandToggleFocus(true);
        ev.stop();
        return true;
      }
      if (block_pointer_down && ev.type == el::EventType::PointerDown) {
        ev.stop();
        return true;
      }
      return false;
    };
  }
  el::Modifier mod = el::Mod().fixedWidth(card_w).maxSize(card_w, max_h).clipContent();
  if (anim_progress < 0.999f) {
    mod.opacity(anim_progress).translate(8.f * (1.f - anim_progress), 0.f);
  }
  el::Emit(spec, std::move(mod),
           [&]() { detail::renderSessionPanelContent(ctrl, pal, snap, card_w, max_h); });
}

struct SessionPanelMotionGuard {
  bool inited = false;
  std::string sid;
  bool can_dock = false;
  bool open = false;
  bool animate = false;

  bool update(const std::string& cur_sid, bool cur_can_dock, bool cur_open, bool still_animating) {
    if (!inited) {
      inited = true;
      animate = false;
    } else if (sid != cur_sid || can_dock != cur_can_dock) {
      animate = false;
    } else if (open != cur_open) {
      animate = true;
    } else if (!still_animating) {
      animate = false;
    }
    sid = cur_sid;
    can_dock = cur_can_dock;
    open = cur_open;
    return animate;
  }
};

el::PresenceState stepSessionPanelPresence(const std::shared_ptr<AppController>& ctrl,
                                           uint64_t memo_key,
                                           bool can_dock,
                                           bool want_open) {
  auto guard = el::ui::UseMemo<std::shared_ptr<SessionPanelMotionGuard>>(
      memo_key, []() { return std::make_shared<SessionPanelMotionGuard>(); });
  const bool animate = guard->update(
      ctrl ? ctrl->activeSessionId() : std::string{}, can_dock, want_open, guard->animate);

  el::PresenceSpec pspec;
  pspec.animate = animate && !el::isReducedMotion();
  pspec.animateOnMount = false;
  pspec.enterMs = 160;
  pspec.exitMs = 160;
  pspec.enterCurve = el::Easing::EaseInOut;
  pspec.exitCurve = el::Easing::EaseInOut;
  const el::PresenceState ps = el::ui::UsePresence(want_open, pspec);
  if (!ps.entering && !ps.exiting) {
    guard->animate = false;
  }
  return ps;
}

}  // namespace

void restoreSessionPanelToggleFocus(bool keyboard) { restoreIslandToggleFocus(keyboard); }

bool canDockSessionPanel(const std::shared_ptr<AppController>& ctrl) {
  if (!ctrl || ctrl->activeConversationTab() != ConversationTab::Chat) {
    return false;
  }
  const float center_w = resolveCenterPaneWidth(ctrl);
  const float content_w = resolveChatContentWidth(ctrl);
  return (center_w - content_w - kSideClearance) >= kPanelReserve;
}

float sessionPanelEndInset(const std::shared_ptr<AppController>& ctrl) {
  if (!canDockSessionPanel(ctrl) || !ctrl->isSessionPanelPinned()) return 0.f;
  const float center_w = resolveCenterPaneWidth(ctrl);
  const float content_w = resolveChatContentWidth(ctrl);
  const float max_reserve = std::max(0.f, center_w - content_w - kSideClearance);
  const float natural_half = (center_w - content_w) * 0.5f;
  return std::min(max_reserve, 2.f * std::max(0.f, kPanelReserve - natural_half));
}

void renderSessionIslandToggle(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  if (!ctrl || ctrl->activeSessionId().empty()) return;
  const bool in_chat = (ctrl->activeConversationTab() == ConversationTab::Chat);
  const bool docked_visible = canDockSessionPanel(ctrl) && ctrl->isSessionPanelPinned();
  const bool overlay_visible = !canDockSessionPanel(ctrl) && ctrl->isSessionPanelOverlayOpen();
  const bool panel_visible = in_chat && (docked_visible || overlay_visible);

  const auto snap = ctrl->buildActiveSessionPanelSnapshot();
  // 会话岛顺序跟随用户保存的分栏顺序（原版 islandSource 按 section roster 排序）
  std::vector<SessionIslandPart> island_parts = snap.island_parts;
  const auto& saved_order = ctrl->sessionPanelSectionOrder();
  auto order_rank = [&](const std::string& id) -> size_t {
    for (size_t i = 0; i < saved_order.size(); ++i) if (saved_order[i] == id) return i;
    return saved_order.size();
  };
  std::stable_sort(island_parts.begin(), island_parts.end(), [&](const SessionIslandPart& a, const SessionIslandPart& b) {
    return order_rank(a.section_id) < order_rank(b.section_id);
  });
  const bool has_running = !island_parts.empty();
  const bool show_glow = has_running;
  const bool show_island = in_chat && has_running && !panel_visible;
  const float win_w = el::currentWindow() ? el::currentWindow()->size().w : 1440.f;
  const bool show_title = (island_parts.size() == 1 && win_w >= 768.f);

  el::TweenOptions glow_opt;
  glow_opt.durationMs = el::isReducedMotion() ? 0 : 400;
  glow_opt.curve = el::Easing::EaseOut;
  glow_opt.affectsLayout = false;
  const float glow_opacity = el::ui::UseTweenFloat(show_glow ? 1.f : 0.f, glow_opt);

  struct CountBumpState {
    int last_total = 0;
    double bump_start_ms = -10000.0;
  };
  auto bump_st = el::ui::UseState(std::make_shared<CountBumpState>());
  auto bump = bump_st.peek();
  if (snap.total_active != bump->last_total) {
    if (show_island && snap.total_active > 0 && bump->last_total > 0 && !el::isReducedMotion()) {
      bump->bump_start_ms = el::animationNowMs();
    }
    bump->last_total = snap.total_active;
  }
  auto glow_tick = usePaintTick();

  const std::wstring tip =
      !in_chat ? std::wstring(ctrl->tr(L"切换到「对话」视图以查看会话面板", L"Switch to Chat view for session panel"))
               : (panel_visible ? std::wstring(ctrl->tr(L"隐藏会话面板", L"Hide session panel"))
                                : std::wstring(ctrl->tr(L"显示会话面板", L"Show session panel")));

  renderDshTooltip(
      tip, el::Placement::BelowEnd,
      [&]() {
        auto vis = std::make_shared<SessionIslandTriggerVisual>();
        vis->rest_bg = panel_visible ? pal.bg_hover : el::Color(0u);
        vis->hover_bg = panel_visible ? pal.bg_active : pal.bg_hover;
        vis->active_bg = pal.bg_active;
        vis->hairline_col = pal.border_card;
        vis->glow_col = pal.text_secondary;
        vis->radius = 8.f;
        vis->glow_opacity = glow_opacity;
        vis->interactive = in_chat;
        vis->running = show_glow;
        vis->dark = ctrl->isDarkTheme();
        vis->glow_tick = glow_tick;

        el::EmitSpec spec;
        spec.kind = el::ComponentKind::Box;
        spec.layout = el::LayoutKind::Row;
        spec.interactionPaint = el::InteractionPaintPolicy::InstantOnly;
        spec.visual = vis;
        spec.draw = drawSessionIslandBg;
        spec.drawOver = drawSessionIslandGlowOver;
        spec.hitTestable = true;
        spec.focusable = in_chat;
        if (in_chat) {
          spec.onEvent = el::ui::makeActivatableHandler([ctrl]() {
            ctrl->toggleSessionPanel(canDockSessionPanel(ctrl));
          });
        }

        el::Modifier mod = el::Mod()
                               .fixedHeight(28.f)
                               .alignItems(el::Align::Center)
                               .justifyContent(el::Justify::Center)
                               .cursorShape(in_chat ? el::CursorShape::Hand : el::CursorShape::Arrow)
                               .opacity(in_chat ? 1.f : 0.4f);
        if (!show_island) {
          mod.fixedWidth(28.f);
        }

        *islandToggleNodeSlot() = el::Emit(spec, std::move(mod), [&]() {
          if (show_island) {
            for (size_t i = 0; i < island_parts.size(); ++i) {
              if (i > 0) {
                el::ui::Box(el::Mod().fixedWidth(0.5f).fixedHeight(11.f).background(pal.border_card));
              }
              const auto& part = island_parts[i];
              el::ui::Key(0x53495000ULL ^ std::hash<std::string>{}(part.section_id), [&]() {
                el::ui::Row(
                    el::Mod().fillMaxHeight().padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center),
                    [&]() {
                      renderDshIcon(detail::iconForSessionPanelSection(part.section_id), 16.f, pal.text_secondary);
                      if (show_title && !part.title.empty()) {
                        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                        tf.size = 13.f;
                        tf.weight = 400;
                        el::ui::TextProps ttp{part.title, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        ttp.fontSpec = &tf;
                        ttp.wrap = false;
                        el::ui::Text(ttp);
                      }
                      if (!part.uncounted && part.active_count > 0) {
                        el::ui::Key(0x53494354ULL, [&]() {
                          const std::wstring count_str = std::to_wstring(part.active_count);
                          el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                          cf.size = 12.f;
                          cf.weight = 500;
                          cf.tabularNums = true;
                          const el::Color ccol = el::Tok::color(el::Tk::kColorTextSecondary);
                          const el::Size csz = el::measureText(count_str, cf, 120.f, false);
                          auto part_tick = usePaintTick();
                          el::ui::PaintBoxProps cpb;
                          cpb.paint = [count_str, cf, ccol, bump, part_tick](el::Canvas& cv, const el::Rect& r) {
                            float scale = 1.f;
                            if (!el::isReducedMotion()) {
                              const double dt = el::animationNowMs() - bump->bump_start_ms;
                              if (dt >= 0.0 && dt < 520.0) {
                                const float t = static_cast<float>(dt / 520.0);
                                const float ease_t = el::CubicBezier{0.3f, 1.6f, 0.5f, 1.f}.eval(t);
                                scale = 1.25f - 0.25f * ease_t;
                                schedulePaintTick(part_tick, r, 4.f, 1.0 / 30.0);
                              }
                            }
                            const bool scaled = std::fabs(scale - 1.f) > 0.005f;
                            if (scaled) {
                              const float cx = r.x + r.w * 0.5f;
                              const float cy = r.y + r.h * 0.5f;
                              cv.pushTransform(el::Mat3x2{scale, 0.f, 0.f, scale, cx * (1.f - scale), cy * (1.f - scale)});
                            }
                            el::paintText(cv, count_str, cf, r, ccol, el::Align::Center, false, false);
                            if (scaled) cv.popTransform();
                          };
                          el::ui::PaintBox(cpb, el::Mod().fixedWidth(std::ceil(csz.w) + 2.f).fixedHeight(18.f));
                        });
                      }
                    });
              });
            }
          } else {
            renderDshIcon(DshIcon::FlatList, 16.f,
                          in_chat ? (panel_visible ? pal.text_primary : pal.text_secondary) : pal.text_muted);
          }
        });
      },
      {}, 500);
}

float resolveAnimatedSessionPanelEndInset(const std::shared_ptr<AppController>& ctrl) {
  auto anim = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
      0x535049u, []() { return std::make_shared<SmoothTransition>(); });
  auto guard = el::ui::UseMemo<std::shared_ptr<SessionPanelMotionGuard>>(
      0x53504Au, []() { return std::make_shared<SessionPanelMotionGuard>(); });
  const bool cur_can_dock = canDockSessionPanel(ctrl);
  const bool cur_open = cur_can_dock && ctrl && ctrl->isSessionPanelPinned();
  const float target = sessionPanelEndInset(ctrl);
  const bool target_unchanged = anim->active && (std::abs(target - anim->target) <= 0.5f);
  const bool should_animate = !el::isReducedMotion() &&
      guard->update(ctrl ? ctrl->activeSessionId() : std::string{}, cur_can_dock, cur_open, target_unchanged);
  const float inset = stepSmoothTransition(anim, target, 160.0, !should_animate);
  if (!anim->active) {
    guard->animate = false;
  }
  return inset;
}

void renderSessionPanelDocked(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const bool can_dock = canDockSessionPanel(ctrl);
  const bool want_open = can_dock && ctrl->isSessionPanelPinned();
  auto last_dock_w = el::ui::UseState<float>(kPanelMinW);

  const el::PresenceState ps = stepSessionPanelPresence(ctrl, 1u, can_dock, want_open);
  if (!ps.mounted) return;

  const auto snap = ctrl->buildActiveSessionPanelSnapshot();
  const float center_w = resolveCenterPaneWidth(ctrl);
  const float content_w = resolveChatContentWidth(ctrl);
  const float end_inset = sessionPanelEndInset(ctrl);
  const float aside_gutter = (center_w - content_w + end_inset) * 0.5f;
  float dock_w = std::clamp(aside_gutter - kPanelClear - kPanelEdge, kPanelMinW, kPanelMaxW);
  if (want_open) {
    last_dock_w.mutate() = dock_w;
  } else {
    dock_w = last_dock_w.peek();
  }
  const float max_h = resolveSessionPanelMaxHeight();

  el::EmitSpec wrap;
  wrap.kind = el::ComponentKind::Box;
  wrap.layout = el::LayoutKind::Stack;
  wrap.hitTestable = false;
  wrap.inert = !want_open;
  el::Emit(
      wrap,
      el::Mod()
          .fillMaxSize()
          .padding(0.f, 12.f, kPanelEdge, 12.f)
          .alignItems(el::Align::End)
          .justifyContent(el::Justify::Start),
      [&]() { emitSessionPanelCard(ctrl, pal, snap, dock_w, max_h, false, true, ps.progress, false); });
}

void renderSessionPanelOverlay(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const bool can_dock = canDockSessionPanel(ctrl);
  auto clear_queued = el::ui::UseState(false);
  if (ctrl && can_dock && ctrl->isSessionPanelOverlayOpen()) {
    if (!clear_queued.peek()) {
      clear_queued.mutate() = true;
      el::postDelayed(0.0, [ctrl, clear_queued]() mutable {
        if (clear_queued.valid()) clear_queued.mutate() = false;
        if (canDockSessionPanel(ctrl)) ctrl->setSessionPanelOverlayOpen(false);
      });
    }
  } else {
    clear_queued.mutate() = false;
  }

  const bool want_open = ctrl && !can_dock && ctrl->isSessionPanelOverlayOpen() &&
                         ctrl->activeConversationTab() == ConversationTab::Chat;
  const el::PresenceState ps = stepSessionPanelPresence(ctrl, 2u, can_dock, want_open);
  if (!ps.mounted) return;

  const auto snap = ctrl->buildActiveSessionPanelSnapshot();
  const float center_w = resolveCenterPaneWidth(ctrl);
  const float ov_w = std::min(280.f, std::max(200.f, center_w - 16.f));
  const float max_h = resolveSessionPanelMaxHeight();

  const el::NodeRef stream_ref = el::ui::UseContext<ChatStreamRefContext>().ref;
  el::Rect sr{};
  el::Point anchor_pt{std::max(8.f, center_w - ov_w - 8.f), 56.f};
  if (stream_ref.valid() && el::nodeRect(stream_ref, &sr) && sr.w > 1.f) {
    anchor_pt = {std::max(8.f, sr.right() - ov_w - 8.f), sr.y + 12.f};
  }

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZDropdown));
  os.placement = el::Placement::AtPoint;
  os.at = anchor_pt;
  os.modal = false;
  os.dismissOnOutsideClick = want_open;
  if (want_open) {
    os.onDismiss = [ctrl]() { ctrl->setSessionPanelOverlayOpen(false); };
  }

  el::EmitSpec ov_wrap;
  ov_wrap.kind = el::ComponentKind::Box;
  ov_wrap.layout = el::LayoutKind::Stack;
  ov_wrap.hitTestable = want_open;
  ov_wrap.inert = !want_open;
  el::EmitOverlay(os, ov_wrap, el::Mod(), [&]() {
    emitSessionPanelCard(ctrl, pal, snap, ov_w, max_h, true, true, ps.progress, true);
  });
}

}  // namespace dsh::ui
