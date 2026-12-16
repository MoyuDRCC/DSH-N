#include "ui/theme/motion_primitives.h"

#include "el/core/focus_group.h"
#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace dsh::ui {

namespace {

constexpr float kPi = 3.14159265f;

void appendArcPath(el::Path& path, float cx, float cy, float r, float start_deg, float sweep_deg) {
  const int steps = std::max(12, static_cast<int>(std::ceil(std::fabs(sweep_deg) / 4.f)));
  for (int i = 0; i <= steps; ++i) {
    const float deg = start_deg + sweep_deg * (static_cast<float>(i) / static_cast<float>(steps));
    const float rad = deg * kPi / 180.f;
    const float px = cx + std::cos(rad) * r;
    const float py = cy + std::sin(rad) * r;
    if (i == 0) path.moveTo(px, py);
    else path.lineTo(px, py);
  }
}

struct ChevronVisual : el::VisualBase {
  float size = 12.f;
  el::Color color{};
  bool right_when_closed = true;
};

void drawSpringChevronVisual(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ChevronVisual*>(vp);
  const el::Point c{v.bounds.x + v.bounds.w * 0.5f, v.bounds.y + v.bounds.h * 0.5f};
  const float half = v.size * 0.24f;
  el::Path p;
  if (v.right_when_closed) {
    p.moveTo(c.x - half * 0.55f, c.y - half);
    p.lineTo(c.x + half * 0.65f, c.y);
    p.lineTo(c.x - half * 0.55f, c.y + half);
  } else {
    p.moveTo(c.x - half, c.y - half * 0.55f);
    p.lineTo(c.x, c.y + half * 0.65f);
    p.lineTo(c.x + half, c.y - half * 0.55f);
  }
  cv.strokePath(p, v.color, 1.25f);
}

struct TriangleVisual : el::VisualBase {
  float size = 12.f;
  el::Color color{};
};

void drawTriangleChevronVisual(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const TriangleVisual*>(vp);
  const el::Point c{v.bounds.x + v.bounds.w * 0.5f, v.bounds.y + v.bounds.h * 0.5f};
  const float half = v.size * 0.34f;
  el::Path tri;
  tri.moveTo(c.x - half * 0.7f, c.y - half)
      .lineTo(c.x + half * 1.05f, c.y)
      .lineTo(c.x - half * 0.7f, c.y + half)
      .close();
  cv.fillPath(tri, v.color);
}

}  // namespace

void renderAnimatedDisclosure(bool open,
                              el::Slot content,
                              int open_ms,
                              int close_ms,
                              el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x4449534300000000ULL, [&]() {
    auto body_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto body_h = el::ui::UseState<float>(0.f);
    auto has_measured = el::ui::UseState<bool>(false);

    el::TweenOptions opt;
    opt.durationMs = open ? open_ms : close_ms;
    opt.curve = open ? el::Curve(el::Easing::EmphasizedDecel) : el::Curve(el::Easing::Snappy);
    opt.affectsLayout = true;
    const float t = el::ui::UseTweenFloat(open ? 1.f : 0.f, opt);

    float natural_h = body_h.peek();
    if (body_ref.peek().valid()) {
      el::Rect prev{};
      if (el::nodeRect(body_ref.peek(), &prev) && prev.h > 0.f &&
          std::fabs(prev.h - natural_h) > 0.5f) {
        natural_h = prev.h;
        body_h.mutate() = natural_h;
        // 仅在过渡动画期间需要补测重排；完全展开稳态时容器已自然伸展，无需触发冗余重组
        if (!open || t < 0.999f) {
          el::requestCompose();
        }
      }
    }

    if (!open && t <= 0.002f) return;

    el::EmitSpec wrap;
    wrap.kind = el::ComponentKind::Box;
    wrap.layout = el::LayoutKind::Scroll;
    wrap.scroll.axis = el::Orientation::Vertical;
    wrap.scroll.showBar = false;
    wrap.hitTestable = true;  // 保持可命中，避免 elcpp scrollBarHit 提前剪枝导致子滚动条无法拖拽

    el::Modifier mod = el::Mod().fillMaxWidth().clipContent();
    if (!open || t < 0.999f) {
      if (natural_h > 0.f) {
        mod.fixedHeight(std::max(0.f, natural_h * t));
        mod.opacity(std::clamp(t * 1.25f, 0.f, 1.f));
      } else {
        mod.fixedHeight(0.f).opacity(0.f);
      }
    }

    el::NodeRef inner{};
    el::Emit(wrap, std::move(mod), [&]() {
      inner = el::ui::Column(el::Mod().fillMaxWidth(), content);
    });

    if (inner.valid()) {
      body_ref.mutate() = inner;
      if (!has_measured.peek()) {
        has_measured.mutate() = true;
        el::requestCompose();
      }
    }
  });
}

void renderSpringChevron(bool expanded,
                         float size,
                         el::Color color,
                         bool right_when_closed,
                         el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x4348455600000000ULL, [&]() {
    const float max_deg = right_when_closed ? 90.f : 180.f;
    const float box = size + 2.f;
    // 单节点零重组弹簧旋转：固定显式尺寸避免 Stack+Leaf 测零，动效帧 compose=0、layout=0
    auto vis = std::make_shared<ChevronVisual>();
    vis->size = size;
    vis->color = color;
    vis->right_when_closed = right_when_closed;

    el::EmitSpec spec;
    spec.kind = el::ComponentKind::PaintBox;
    spec.layout = el::LayoutKind::Leaf;
    spec.visual = std::move(vis);
    spec.draw = drawSpringChevronVisual;
    spec.hitTestable = false;
    spec.transition.mask = el::kTransTransform;
    spec.transition.spring = el::SpringSpec::snappy();
    el::Emit(spec,
             el::Mod().fixedWidth(box).fixedHeight(box).rotate(expanded ? max_deg : 0.f).transformOrigin(0.5f, 0.5f));
  });
}

void renderCrossFadeSlotChevron(bool show_chevron,
                                bool expanded,
                                float icon_size,
                                el::Slot resting_icon_slot,
                                el::Color chevron_color,
                                bool right_when_closed,
                                el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x4346494300000000ULL, [&]() {
    el::TransitionSpec ts;
    ts.mask = el::kTransOpacity;
    ts.durationMs = 100;
    ts.curve = el::Easing::EaseOut;
    const float box = icon_size + 2.f;

    el::ui::Stack(
        el::Mod().fixedWidth(box).fixedHeight(box).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
        [&]() {
          if (resting_icon_slot) {
            el::ui::Key(1u, [&]() {
              el::ui::AnimatedBox(ts, el::Mod().opacity(show_chevron ? 0.f : 1.f),
                                  [&]() { resting_icon_slot(); });
            });
          }
          el::ui::Key(2u, [&]() {
            el::ui::AnimatedBox(ts, el::Mod().opacity(show_chevron ? 1.f : 0.f),
                                [&]() { renderSpringChevron(expanded, icon_size, chevron_color, right_when_closed); });
          });
        });
  });
}

void renderCrossFadeIconChevron(bool show_chevron,
                                bool expanded,
                                DshIcon resting_icon,
                                float icon_size,
                                el::Color resting_color,
                                el::Color chevron_color,
                                bool right_when_closed,
                                el::ui::MemoCallSite site) {
  renderCrossFadeSlotChevron(
      show_chevron, expanded, icon_size,
      [resting_icon, icon_size, resting_color]() { renderDshIcon(resting_icon, icon_size, resting_color); },
      chevron_color, right_when_closed, site);
}

void renderTriangleChevron(bool expanded,
                           float size,
                           el::Color color,
                           el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x5452494100000000ULL, [&]() {
    auto vis = std::make_shared<TriangleVisual>();
    vis->size = size;
    vis->color = color;

    el::EmitSpec spec;
    spec.kind = el::ComponentKind::PaintBox;
    spec.layout = el::LayoutKind::Leaf;
    spec.visual = std::move(vis);
    spec.draw = drawTriangleChevronVisual;
    spec.hitTestable = false;
    spec.transition.mask = el::kTransTransform;
    spec.transition.durationMs = 150;
    spec.transition.curve = el::Easing::EaseInOut;
    el::Emit(spec,
             el::Mod().fixedWidth(size).fixedHeight(size).rotate(expanded ? 90.f : 0.f).transformOrigin(0.5f, 0.5f));
  });
}

void renderPresenceFadeSlide(bool visible,
                             float slide_y_px,
                             el::Modifier mod,
                             el::Slot content,
                             int enter_ms,
                             int exit_ms,
                             el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x5052455300000000ULL, [&]() {
    el::PresenceSpec spec;
    spec.enterMs = enter_ms;
    spec.exitMs = exit_ms;
    spec.enterCurve = el::Easing::EaseOutCubic;
    spec.exitCurve = el::Easing::EaseInCubic;
    spec.animateOnMount = true;
    const el::PresenceState st = el::ui::UsePresence(visible, spec);
    if (!st.mounted) return;

    const float offset_y = slide_y_px * (1.f - std::clamp(st.progress, 0.f, 1.f));
    el::Modifier m = std::move(mod);
    m.opacity(st.opacity).translate(0.f, offset_y);
    el::EmitSpec wrap;
    wrap.kind = el::ComponentKind::Box;
    wrap.layout = el::LayoutKind::Stack;
    wrap.hitTestable = false;
    wrap.inert = st.exiting;
    el::Emit(wrap, std::move(m), std::move(content));
  });
}

void renderSlidingUnderlineTabs(const std::vector<SlidingTabItem>& tabs,
                                int active_key,
                                el::Color accent_color,
                                float height_px,
                                float gap_px,
                                float font_size,
                                std::function<void(int)> on_select,
                                el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x5441425300000000ULL, [&]() {
    struct BarGeo {
      el::NodeRef bar_ref{};
      std::vector<el::NodeRef> tab_refs;
      float target_x = 0.f;
      float target_w = 28.f;
      bool ready = false;
    };
    auto geo_state = el::ui::UseState(std::make_shared<BarGeo>());
    auto geo = geo_state.peek();
    geo->tab_refs.resize(tabs.size());

    int active_idx = 0;
    for (size_t i = 0; i < tabs.size(); ++i) {
      if (tabs[i].key == active_key) {
        active_idx = static_cast<int>(i);
        break;
      }
    }

    el::Rect bar_r{};
    el::Rect tab_r{};
    if (geo->bar_ref.valid() && static_cast<size_t>(active_idx) < geo->tab_refs.size() &&
        geo->tab_refs[static_cast<size_t>(active_idx)].valid() &&
        el::nodeRect(geo->bar_ref, &bar_r) &&
        el::nodeRect(geo->tab_refs[static_cast<size_t>(active_idx)], &tab_r) &&
        tab_r.w > 1.f) {
      const float nx = tab_r.x - bar_r.x;
      const float nw = tab_r.w;
      if (!geo->ready || std::fabs(nx - geo->target_x) > 0.5f || std::fabs(nw - geo->target_w) > 0.5f) {
        geo->target_x = nx;
        geo->target_w = nw;
        const bool first_time = !geo->ready;
        geo->ready = true;
        if (first_time) el::requestCompose();
      }
    }

    el::SpringOptions sp_opt;
    sp_opt.snap = !geo->ready;
    sp_opt.affectsLayout = false;
    const float anim_x = el::ui::UseSpringFloat(geo->target_x, el::SpringSpec::snappy(), sp_opt);
    const float anim_w = el::ui::UseSpringFloat(geo->target_w, el::SpringSpec::snappy(), sp_opt);

    // 直接在标签 Row 自身 drawOver 绘制滑动底线，避免 Stack 内无限宽度约束把标签栏撑偏或把下划线量成 0
    struct UnderlineVisual : el::VisualBase {
      float x = 0.f;
      float w = 0.f;
      el::Color col;
    };
    auto uvis = std::make_shared<UnderlineVisual>();
    uvis->x = anim_x;
    uvis->w = anim_w;
    uvis->col = accent_color;

    el::EmitSpec bar_spec;
    bar_spec.kind = el::ComponentKind::Box;
    bar_spec.layout = el::LayoutKind::Row;
    bar_spec.visual = uvis;
    bar_spec.hitTestable = true;
    bar_spec.drawOver = [](const void* vp, el::Canvas& cv) {
      const auto& v = *static_cast<const UnderlineVisual*>(vp);
      if (v.w <= 1.f) return;
      const el::Rect bar{v.bounds.x + v.x, v.bounds.bottom() - 2.f, std::max(8.f, v.w), 2.f};
      cv.fillRoundRect(bar, 1.f, v.col);
    };
    geo->bar_ref = el::Emit(
        bar_spec,
        el::Mod().fixedHeight(height_px).gapSize(gap_px).alignItems(el::Align::Center),
        [&]() {
          std::vector<int> tab_keys;
          tab_keys.reserve(tabs.size());
          for (const auto& t : tabs) tab_keys.push_back(t.key);
          for (size_t i = 0; i < tabs.size(); ++i) {
            const bool is_active = (static_cast<int>(i) == active_idx);
            const int k = tabs[i].key;
            const std::wstring_view lbl = tabs[i].label;
            const std::wstring_view badge = tabs[i].badge;
            const bool show_badge = tabs[i].show_badge;
            el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
              el::EmitSpec tab_spec;
              tab_spec.kind = el::ComponentKind::Box;
              tab_spec.layout = el::LayoutKind::Row;
              tab_spec.hitTestable = true;
              tab_spec.focusable = true;
              auto activate_fn = el::ui::makeActivatableHandler([on_select, k]() {
                if (on_select) on_select(k);
              });
              tab_spec.onEvent = [activate_fn = std::move(activate_fn), geo, active_idx, tab_keys, on_select](el::Event& ev) mutable {
                if (ev.type == el::EventType::KeyDown) {
                  int cur = active_idx;
                  const int count = static_cast<int>(tab_keys.size());
                  if (el::ui::focusGroupHandleKey(
                          ev, cur, count, el::ui::FocusAxis::Horizontal,
                          [geo](int idx) {
                            return (idx >= 0 && idx < static_cast<int>(geo->tab_refs.size()))
                                       ? geo->tab_refs[static_cast<size_t>(idx)]
                                       : el::NodeRef{};
                          })) {
                    if (cur >= 0 && cur < count && on_select) {
                      on_select(tab_keys[static_cast<size_t>(cur)]);
                    }
                    return true;
                  }
                }
                return activate_fn(ev);
              };
              geo->tab_refs[i] = el::Emit(
                  tab_spec,
                  el::Mod()
                      .fillMaxHeight()
                      .gapSize(6.f)
                      .alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center)
                      .cursorShape(el::CursorShape::Hand),
                  [&]() {
                    el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
                    f.size = font_size;
                    f.weight = 500;
                    el::ui::TextProps tp{lbl, el::Tk::kFontBase,
                                         is_active ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary};
                    tp.fontSpec = &f;
                    el::ui::Text(tp);
                    if (show_badge) {
                      el::ui::Box(
                          el::Mod()
                              .minSize(18.f, 16.f)
                              .padding(5.f, 3.f)
                              .radius(5.f)
                              .background(el::Tok::color(el::Tk::kColorBgHover))
                              .alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center),
                          [&]() {
                            el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                            bf.size = font_size * 0.75f;
                            bf.weight = 500;
                            bf.lineHeight = bf.size;
                            bf.tabularNums = true;
                            el::ui::TextProps bp{badge, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                            bp.fontSpec = &bf;
                            el::ui::Text(bp);
                          });
                    }
                  });
            });
          }
        });
  });
}

void renderTimelineEnterFade(uint64_t key,
                             int duration_ms,
                             el::Slot content,
                             el::Modifier mod) {
  el::ui::Key(key ^ 0x544C464144450000ULL, [&]() {
    el::PresenceSpec spec;
    spec.enterMs = std::max(1, duration_ms);
    spec.exitMs = 0;
    spec.enterCurve = el::Easing::EaseOut;
    spec.animateOnMount = true;
    const el::PresenceState st = el::ui::UsePresence(true, spec);
    const float op = el::isReducedMotion() ? 1.f : (0.65f + 0.35f * std::clamp(st.progress, 0.f, 1.f));
    el::ui::Column(std::move(mod).opacity(op), std::move(content));
  });
}

std::shared_ptr<PaintTick> usePaintTick(el::ui::MemoCallSite site) {
  return el::ui::UseMemo<std::shared_ptr<PaintTick>>(
      site.id ^ 0x50544B0000000000ULL, []() { return std::make_shared<PaintTick>(); });
}

void schedulePaintTick(const std::shared_ptr<PaintTick>& tick,
                       const el::Rect& local_rect,
                       float pad_px,
                       double interval_sec) {
  if (!tick) return;
  const el::Rect expanded{local_rect.x - pad_px, local_rect.y - pad_px,
                          local_rect.w + pad_px * 2.f, local_rect.h + pad_px * 2.f};
  const el::Rect mapped = el::mapPaintRectToWindow(expanded);
  const el::Rect clip = el::currentPaintClipRect();
  tick->dirty = clip.empty() ? mapped : mapped.intersect(clip);
  if (tick->dirty.empty() || tick->armed) return;
  tick->armed = true;
  std::weak_ptr<PaintTick> weak_tick = tick;
  el::postDelayed(interval_sec, [weak_tick]() {
    if (auto t = weak_tick.lock()) {
      t->armed = false;
      if (!t->dirty.empty()) el::requestPaintRect(t->dirty);
    }
  });
}

void renderStatusPulseDot(float diameter,
                          el::Color color,
                          bool active) {
  el::ui::Key(0x50444F5400000000ULL, [&]() {
    const float box_sz = diameter + 8.f;
    auto tick = usePaintTick();
    el::ui::PaintBoxProps pb;
    // 纯绘制期 30fps 局部脏区推进呼吸光晕（零 compose/layout，滚出视口自动停帧）
    pb.paint = [diameter, color, active, tick](el::Canvas& cv, const el::Rect& r) {
      const float cx = r.x + r.w * 0.5f;
      const float cy = r.y + r.h * 0.5f;
      if (active && !el::isReducedMotion()) {
        const double cycle = std::fmod(el::animationNowMs(), 2800.0) / 1400.0;
        const float raw = static_cast<float>(cycle <= 1.0 ? cycle : (2.0 - cycle));
        const float pulse = el::ease(el::Easing::EaseInOut, raw);
        const float halo_r = (diameter * 0.5f) + 1.5f + pulse * 3.f;
        cv.fillRoundRect(el::Rect{cx - halo_r, cy - halo_r, halo_r * 2.f, halo_r * 2.f},
                         halo_r, color.withAlpha(0.32f * (1.f - pulse * 0.6f)));
        schedulePaintTick(tick, r, 2.f, 1.0 / 30.0);
      } else if (active) {
        const float halo_r = (diameter * 0.5f) + 2.5f;
        cv.fillRoundRect(el::Rect{cx - halo_r, cy - halo_r, halo_r * 2.f, halo_r * 2.f},
                         halo_r, color.withAlpha(0.22f));
      }
      const float rad = diameter * 0.5f;
      cv.fillRoundRect(el::Rect{cx - rad, cy - rad, diameter, diameter}, rad, color);
    };
    el::ui::PaintBox(pb, el::Mod().fixedWidth(box_sz).fixedHeight(box_sz));
  });
}

void renderStateDot(SessionDotState state,
                    el::Color color,
                    float box_size,
                    el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x53444F5400000000ULL, [&]() {
    const float resolved_box =
        (box_size > 0.f) ? box_size : ((state == SessionDotState::Ongoing) ? 14.f : 10.f);
    auto tick = usePaintTick(site);
    el::ui::PaintBoxProps pb;
    // 1.5s 全局同相旋转 + 64 档连续平滑呼吸弧长（预计算单位圆路径表 + 变换旋转消除几何缓存穿透，30fps 局部脏区节流）
    pb.paint = [state, color, tick](el::Canvas& cv, const el::Rect& r) {
      const float cx = r.x + r.w * 0.5f;
      const float cy = r.y + r.h * 0.5f;
      const float edge = std::min(r.w, r.h);
      if (state == SessionDotState::Ongoing) {
        const float stroke_px = edge / 12.f;
        const float inset = edge / 16.f;
        // 外环中心半径 = edge/2 - inset - stroke/2 = 19/48 * edge ≈ 0.3958f * edge
        const float rad = edge * 0.5f - inset - stroke_px * 0.5f;
        if (rad <= 0.5f) return;
        static const el::Path kUnitTrack = []() {
          el::Path p;
          appendArcPath(p, 0.f, 0.f, 1.f, 0.f, 360.f);
          return p;
        }();
        static const el::Path kUnitStaticArc81 = []() {
          el::Path p;
          appendArcPath(p, 0.f, 0.f, 1.f, 0.f, 81.f);
          return p;
        }();
        static const std::array<el::Path, 64> kUnitBreathArcs = []() {
          std::array<el::Path, 64> arr;
          for (size_t i = 0; i < arr.size(); ++i) {
            const float sweep = 72.f + 72.f * (static_cast<float>(i) / 63.f);
            appendArcPath(arr[i], 0.f, 0.f, 1.f, 0.f, sweep);
          }
          return arr;
        }();
        const float stroke_unit = stroke_px / rad;
        cv.pushTransform(el::Mat3x2{rad, 0.f, 0.f, rad, cx, cy});
        cv.strokePath(kUnitTrack, color.withAlpha(0.25f), stroke_unit);
        cv.popTransform();

        if (el::isReducedMotion()) {
          // 减弱动态效果：静止绘制 81° 静态弧段
          cv.pushTransform(el::Mat3x2{0.f, -rad, rad, 0.f, cx, cy});
          cv.strokePath(kUnitStaticArc81, color, stroke_unit);
          cv.popTransform();
        } else {
          const float phase = static_cast<float>(std::fmod(el::animationNowMs(), 1500.0) / 1500.0);
          // 0 -> 1 -> 0 平滑余弦呼吸弧长（72° ↔ 144°，64 档连续平滑复用路径）
          const float breath = 0.5f - 0.5f * std::cos(phase * 2.f * kPi);
          const size_t bucket = static_cast<size_t>(std::clamp(std::lround(breath * 63.f), 0l, 63l));
          const float sweep_deg = 72.f + 72.f * (static_cast<float>(bucket) / 63.f);
          const float start_rad = (phase * 360.f - 90.f - sweep_deg * 0.5f) * (kPi / 180.f);
          const float cs = std::cos(start_rad);
          const float sn = std::sin(start_rad);
          cv.pushTransform(el::Mat3x2{cs * rad, sn * rad, -sn * rad, cs * rad, cx, cy});
          cv.strokePath(kUnitBreathArcs[bucket], color, stroke_unit);
          cv.popTransform();

          schedulePaintTick(tick, r, 1.5f, 1.0 / 30.0);
        }
      } else {
        // 对齐原版 10px 占位槽内居中 6px 实心圆核（按槽尺寸 60% 等比）
        const float core_d = edge * 0.6f;
        const float rad = core_d * 0.5f;
        cv.fillEllipse(el::Rect{cx - rad, cy - rad, core_d, core_d}, color);
      }
    };
    el::ui::PaintBox(pb, el::Mod().fixedWidth(resolved_box).fixedHeight(resolved_box));
  });
}

void renderHoverMarqueeText(std::wstring_view text,
                            const el::FontSpec& font,
                            el::TokenId color_tok,
                            bool hovered,
                            el::Modifier mod,
                            el::Color fade_bg,
                            el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x4D41525100000000ULL, [&]() {
    struct MarqueeRuntime {
      std::wstring last_text;
      double travel_start_ms = -1.0;
    };
    auto rt = el::ui::UseMemo<std::shared_ptr<MarqueeRuntime>>(
        1u, []() { return std::make_shared<MarqueeRuntime>(); });
    auto tick = usePaintTick();

    // 纯绘制期跑马灯节点：悬停溢出时在单行文本矩形内 60fps 局部重绘，零 compose / 零 layout / 零首帧宽度滞后
    struct MarqueeVisual : el::VisualBase {
      std::wstring text;
      el::FontSpec font;
      el::Color color;
      el::Color fade_bg;
      bool hovered = false;
      std::shared_ptr<MarqueeRuntime> rt;
      std::shared_ptr<PaintTick> tick;
    };
    auto vis = std::make_shared<MarqueeVisual>();
    vis->text.assign(text.data(), text.size());
    vis->font = font;
    vis->color = el::Tok::color(color_tok);
    vis->fade_bg = fade_bg;
    vis->hovered = hovered;
    vis->rt = rt;
    vis->tick = tick;

    el::EmitSpec spec;
    // 必须使用 PaintBox 而非 Text：elcpp 全局文本选择层会将 ComponentKind::Text 的 visual 强转为 TextVisual，
    // 误用 Text 会引发类型混淆并吞掉标题区域左键点击，导致会话行中间无法点击切换
    spec.kind = el::ComponentKind::PaintBox;
    spec.interactionPaint = el::InteractionPaintPolicy::None;
    spec.hitTestable = false;
    spec.visual = vis;
    spec.measure = [](const void* vp, const el::Constraints& c) -> el::Size {
      const auto& v = *static_cast<const MarqueeVisual*>(vp);
      // elcpp 的 font.lineHeight 以像素为单位（如 20.f），仅在 <= 4.f 时按字号倍率换算
      const float fallback_h = (v.font.lineHeight > 4.f)
                                   ? std::ceil(v.font.lineHeight)
                                   : std::ceil(v.font.size * (v.font.lineHeight > 0.f ? v.font.lineHeight : 1.35f));
      const bool has_max_w = std::isfinite(c.maxW) && c.maxW > 0.f && c.maxW < 1e6f;
      if (auto* sh = el::shaperOrNull()) {
        const float w_lim = has_max_w ? c.maxW : 100000.f;
        if (const auto* lay = sh->layout(v.text, v.font, w_lim, false, true)) {
          const float h = std::max(fallback_h, std::ceil(lay->height()));
          const float w = has_max_w ? std::min(c.maxW, std::ceil(lay->width())) : std::ceil(lay->width());
          return {w, h};
        }
      }
      return {has_max_w ? c.maxW : 0.f, fallback_h};
    };
    spec.draw = [](const void* vp, el::Canvas& cv) {
      const auto& v = *static_cast<const MarqueeVisual*>(vp);
      const el::Rect& r = v.bounds;
      if (r.w <= 1.f || r.h <= 1.f || v.text.empty()) return;
      auto* sh = el::shaperOrNull();
      if (!sh) return;

      if (v.rt->last_text != v.text) {
        v.rt->last_text = v.text;
        v.rt->travel_start_ms = -1.0;
      }

      if (!v.hovered) {
        v.rt->travel_start_ms = -1.0;
        if (const auto* lay = sh->layout(v.text, v.font, r.w, false, true)) {
          const float dy = std::max(0.f, (r.h - lay->height()) * 0.5f);
          cv.drawText(*lay, {r.x, r.y + dy}, v.color);
        }
        return;
      }

      const auto* full_lay = sh->layout(v.text, v.font, 100000.f, false, false);
      if (!full_lay) return;
      const float overflow = full_lay->width() - r.w;
      if (overflow <= 8.f) {
        v.rt->travel_start_ms = -1.0;
        if (const auto* ell = sh->layout(v.text, v.font, r.w, false, true)) {
          const float dy = std::max(0.f, (r.h - ell->height()) * 0.5f);
          cv.drawText(*ell, {r.x, r.y + dy}, v.color);
        }
        return;
      }

      // 30px/s 匀速单向滚至末尾停留（对齐原版 Marquee.tsx PX_PER_MS = 0.03；减弱动效时直接定位至末尾）
      float progress = 1.f;
      if (!el::isReducedMotion()) {
        const double duration_ms = std::max(300.0, static_cast<double>(overflow) / 0.03);
        const double now = el::animationNowMs();
        if (v.rt->travel_start_ms < 0.0) {
          v.rt->travel_start_ms = now;
        }
        progress = static_cast<float>(std::clamp((now - v.rt->travel_start_ms) / duration_ms, 0.0, 1.0));
        if (progress < 1.f) {
          schedulePaintTick(v.tick, r, 1.f, 1.0 / 60.0);
        }
      }

      const float dy = std::max(0.f, (r.h - full_lay->height()) * 0.5f);
      cv.pushClip(r);
      cv.drawText(*full_lay, {r.x - overflow * progress, r.y + dy}, v.color);
      if (v.fade_bg.a() > 0 && r.w > 12.f) {
        constexpr float kFadeW = 12.f;
        if (progress > 0.01f) {
          const el::Rect lr{r.x, r.y, kFadeW, r.h};
          cv.fillRectGradient(lr, el::LinearGradient::horizontal(lr, v.fade_bg, v.fade_bg.withAlpha(0.f)));
        }
        if (progress < 0.99f) {
          const el::Rect rr{r.right() - kFadeW, r.y, kFadeW, r.h};
          cv.fillRectGradient(rr, el::LinearGradient::horizontal(rr, v.fade_bg.withAlpha(0.f), v.fade_bg));
        }
      }
      cv.popClip();
    };
    el::Emit(spec, std::move(mod));
  });
}

void renderSearchSkeletonRow(el::Color skeleton_color) {
  el::ui::Key(0x534B454C00000000ULL, [&]() {
    auto tick = usePaintTick();
    el::ui::PaintBoxProps pb;
    // 纯绘制期 30fps 推进 2s 骨架屏呼吸（零 compose/layout，局部脏区重绘）
    pb.paint = [skeleton_color, tick](el::Canvas& cv, const el::Rect& r) {
      float alpha_mul = 1.f;
      if (!el::isReducedMotion()) {
        const float raw = static_cast<float>(std::fmod(el::animationNowMs(), 2000.0) / 2000.0);
        // 0%->1.0, 40%->0.6, 80%~100%->1.0，每段局部缓动避免 40% 处斜率尖折
        if (raw < 0.4f) {
          alpha_mul = 1.f - 0.4f * el::ease(el::Easing::EaseInOut, raw / 0.4f);
        } else if (raw < 0.8f) {
          alpha_mul = 0.6f + 0.4f * el::ease(el::Easing::EaseInOut, (raw - 0.4f) / 0.4f);
        }
        schedulePaintTick(tick, r, 1.f, 1.0 / 30.0);
      }
      const el::Color col =
          skeleton_color.withAlpha((static_cast<float>(skeleton_color.a()) / 255.f) * alpha_mul);
      const float x0 = r.x + 12.f;
      const float y0 = r.y + 6.f;
      cv.fillEllipse(el::Rect{x0, y0, 16.f, 16.f}, col);
      const float bar_x = x0 + 22.f;
      const float avail = std::max(20.f, r.right() - 12.f - bar_x);
      cv.fillRoundRect(el::Rect{bar_x, y0, avail * 0.65f, 15.f}, 4.f, col);
      cv.fillRoundRect(el::Rect{bar_x, y0 + 21.f, avail * 0.90f, 12.f}, 4.f, col);
    };
    el::ui::PaintBox(pb, el::Mod().fillMaxWidth().fixedHeight(48.f));
  });
}

float stepLocalSmoothTransition(const std::shared_ptr<LocalSmoothTransition>& st,
                                float target,
                                double duration_ms,
                                el::State<uint64_t> tick) {
  if (!st) return target;
  if (!st->initialized || el::isReducedMotion() || duration_ms <= 0.0) {
    st->initialized = true;
    st->from = target;
    st->target = target;
    st->value = target;
    st->start_ms = -1.0;
    return target;
  }
  const double now = el::animationNowMs();
  if (std::fabs(target - st->target) > 0.001f) {
    st->from = st->value;
    st->target = target;
    st->start_ms = now;
  }
  if (st->start_ms < 0.0) {
    return st->value;
  }
  const double raw = std::clamp((now - st->start_ms) / duration_ms, 0.0, 1.0);
  const float eased = el::ease(el::Easing::EaseOut, static_cast<float>(raw));
  st->value = st->from + (st->target - st->from) * eased;
  if (raw >= 1.0) {
    st->value = st->target;
    st->start_ms = -1.0;
  } else if (!st->armed && tick.valid()) {
    st->armed = true;
    std::weak_ptr<LocalSmoothTransition> weak = st;
    el::postDelayed(1.0 / 60.0, [weak, tick]() mutable {
      if (auto locked = weak.lock()) {
        locked->armed = false;
        if (locked->start_ms >= 0.0 && tick.valid()) {
          tick.set(tick.peek() + 1u);
        }
      }
    });
  }
  return st->value;
}

void paintDropInsertionLine(el::Canvas& cv, float x, float w, float cy, el::Color accent_color) {
  if (w <= 8.f) return;
  // 左侧小尖角 + 2px 水平主题色线（居中落在目标行缝 cy 处）
  el::Path chev;
  chev.moveTo(x + 1.f, cy - 3.5f).lineTo(x + 4.5f, cy).lineTo(x + 1.f, cy + 3.5f);
  cv.strokePath(chev, accent_color, 1.8f);
  cv.fillRect(el::Rect{x + 4.f, cy - 1.f, std::max(0.f, w - 8.f), 2.f}, accent_color);
}

}  // namespace dsh::ui
