#include "ui/widgets/dsh_segmented_slider.h"

#include "el/core/focus_group.h"
#include "el/widgets/interaction.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace dsh::ui {

namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

struct SliderPresetMetrics {
  float track_h = 34.f;
  float inset = 2.f;
  float gap = 0.f;
  float item_h = 30.f;
  float pad_x = 12.f;
  float track_radius = 14.f;
  float pill_radius = 12.f;
  float font_size = 14.f;
  float line_height = 20.f;
  int active_weight = 500;
  int inactive_weight = 400;
  int slide_ms = 180;
  int text_ms = 180;
  el::Color track_bg;
  el::Color pill_bg;
  el::Color pill_border{0u};
  float pill_border_w = 0.f;
};

SliderPresetMetrics metricsForPreset(SegmentedSliderPreset preset, const DshPalette& pal) noexcept {
  SliderPresetMetrics m;
  if (preset == SegmentedSliderPreset::TabsSm) {
    m.track_h = 34.f;
    m.inset = 2.f;
    m.gap = 0.f;
    m.item_h = 30.f;
    m.pad_x = 12.f;
    m.track_radius = 14.f;
    m.pill_radius = 12.f;
    m.font_size = 14.f;
    m.line_height = 20.f;
    m.active_weight = 500;
    m.inactive_weight = 400;
    m.slide_ms = 180;
    m.text_ms = 180;
    m.track_bg = pal.bg_module_platform;
    m.pill_bg = pal.bg_elevated;
    m.pill_border = pal.border_card;
    m.pill_border_w = 0.5f;
  } else {
    m.track_h = 36.f;
    m.inset = 4.f;
    m.gap = 2.f;
    m.item_h = 28.f;
    m.pad_x = 16.f;
    m.track_radius = 12.f;
    m.pill_radius = 8.f;
    m.font_size = 13.f;
    m.line_height = 20.f;
    m.active_weight = 500;
    m.inactive_weight = 500;
    m.slide_ms = 160;
    m.text_ms = 120;
    m.track_bg = pal.bg_hover;
    m.pill_bg = pal.bg_elevated;
    m.pill_border = el::Color(0u);
    m.pill_border_w = 0.f;
  }
  return m;
}

struct SliderTrackVisual : el::VisualBase {
  el::Color track_bg;
  el::Color pill_bg;
  el::Color pill_border{0u};
  float pill_border_w = 0.f;
  float track_radius = 14.f;
  float pill_radius = 12.f;
  float inset = 2.f;
  float gap = 0.f;
  size_t count = 0;
  float anim_index = 0.f;
  bool has_active = false;
  bool dark = false;
};

// 绘制轨道背景与纯绘制期平移的高亮滑块（依据等宽分槽算术定位，零布局重排）
void drawSliderTrack(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const SliderTrackVisual*>(vp);
  cv.fillRoundRect(v.bounds, v.track_radius, v.track_bg);
  if (!v.has_active || v.count == 0) return;

  const float inner_w = std::max(0.f, v.bounds.w - v.inset * 2.f);
  const float total_gap = v.gap * static_cast<float>(v.count - 1);
  const float slot_w = std::max(0.f, (inner_w - total_gap) / static_cast<float>(v.count));
  const float pill_h = std::max(0.f, v.bounds.h - v.inset * 2.f);
  if (slot_w <= 1.f || pill_h <= 1.f) return;

  const float pill_x = v.bounds.x + v.inset + v.anim_index * (slot_w + v.gap);
  const el::Rect pill_r{pill_x, v.bounds.y + v.inset, slot_w, pill_h};

  const el::Color black(0xFF000000u);
  cv.drawShadow(pill_r, v.pill_radius, 6.f, 0.f, 1.5f, black.withAlpha(v.dark ? 0.28f : 0.08f));
  cv.drawShadow(pill_r, v.pill_radius, 2.f, 0.f, 0.5f, black.withAlpha(v.dark ? 0.16f : 0.05f));
  cv.fillRoundRect(pill_r, v.pill_radius, v.pill_bg);
  if (v.pill_border_w > 0.f && v.pill_border.a() > 0) {
    cv.strokeRoundRect(pill_r, v.pill_radius, v.pill_border, v.pill_border_w);
  }
}

struct SliderItemVisual : el::VisualBase {
  std::wstring label;
  el::FontSpec font;
  el::Color fg_base;
  el::Color fg_hover;
  float pref_w = 0.f;
  float height = 30.f;
  bool active = false;
  bool disabled = false;
};

el::Size measureSliderItem(const void* vp, const el::Constraints& c) {
  const auto& v = *static_cast<const SliderItemVisual*>(vp);
  const float w = std::isfinite(c.maxW) ? std::min(v.pref_w, c.maxW) : v.pref_w;
  return {w, v.height};
}

void drawSliderItem(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const SliderItemVisual*>(vp);
  el::Color fg = v.fg_base;
  if (!v.disabled && !v.active && v.hoverT > 0.005f) {
    fg = fg.mix(v.fg_hover, std::clamp(v.hoverT, 0.f, 1.f));
  }
  if (v.disabled) {
    fg = fg.withAlpha((static_cast<float>(fg.a()) / 255.f) * 0.4f);
  }
  const float inset_x = std::min(4.f, v.bounds.w * 0.1f);
  const el::Rect text_r{v.bounds.x + inset_x, v.bounds.y,
                        std::max(0.f, v.bounds.w - inset_x * 2.f), v.bounds.h};
  el::paintText(cv, v.label, v.font, text_r, fg, el::Align::Center, false, true);
}

struct SliderNavMeta {
  std::string key;
  bool disabled = false;
};

int findNextEnabled(const std::vector<SliderNavMeta>& meta, int from, int step) noexcept {
  const int count = static_cast<int>(meta.size());
  if (count <= 0 || step == 0) return -1;
  for (int offset = 1; offset <= count; ++offset) {
    const int idx = ((from + step * offset) % count + count) % count;
    if (!meta[static_cast<size_t>(idx)].disabled) return idx;
  }
  return -1;
}

int findEdgeEnabled(const std::vector<SliderNavMeta>& meta, bool from_end) noexcept {
  const int count = static_cast<int>(meta.size());
  if (count <= 0) return -1;
  if (!from_end) {
    for (int i = 0; i < count; ++i) {
      if (!meta[static_cast<size_t>(i)].disabled) return i;
    }
  } else {
    for (int i = count - 1; i >= 0; --i) {
      if (!meta[static_cast<size_t>(i)].disabled) return i;
    }
  }
  return -1;
}

}  // namespace

void renderDshSegmentedSlider(
    SegmentedSliderPreset preset,
    const std::vector<SegmentedSliderItem>& items,
    std::string_view active_key,
    const DshPalette& pal,
    std::function<void(const std::string&)> on_select,
    float min_width,
    bool disabled,
    el::ui::MemoCallSite site) {
  if (items.empty()) return;

  el::ui::Key(site.id ^ 0x5345475300000000ULL, [&]() {
    const SliderPresetMetrics cfg = metricsForPreset(preset, pal);
    const bool dark = el::Theme::current().dark();

    auto prev_count = el::ui::UseState<size_t>(items.size());
    auto pending_focus_key = el::ui::UseState<std::string>(std::string{});
    if (disabled && !pending_focus_key.peek().empty()) {
      pending_focus_key.mutate().clear();
    }
    const bool count_changed = (prev_count.peek() != items.size());
    if (count_changed) prev_count.mutate() = items.size();

    int active_idx = -1;
    for (size_t i = 0; i < items.size(); ++i) {
      if (items[i].key == active_key) {
        active_idx = static_cast<int>(i);
        break;
      }
    }

    // 统一按最宽标签的 500 字重宽度撑出等宽分槽，保证滑块几何与每项边界像素级对齐
    el::FontSpec measure_font = el::Tok::font(el::Tk::kFontBase);
    measure_font.size = cfg.font_size;
    measure_font.lineHeight = cfg.line_height;
    measure_font.weight = cfg.active_weight;

    float max_label_w = 0.f;
    for (const auto& it : items) {
      max_label_w = std::max(max_label_w, el::measureText(it.label, measure_font, el::kInfinity, false).w);
    }
    const float total_gap = cfg.gap * static_cast<float>(items.size() - 1);
    const float nat_seg_w = std::ceil(max_label_w) + cfg.pad_x * 2.f;
    const float min_seg_w =
        (min_width > 0.f)
            ? std::max(0.f, (min_width - cfg.inset * 2.f - total_gap) / static_cast<float>(items.size()))
            : 0.f;
    const float seg_w = std::max(nat_seg_w, min_seg_w);

    el::TweenOptions tw;
    tw.durationMs = cfg.slide_ms;
    tw.curve = el::Easing::Smooth;
    tw.affectsLayout = false;
    tw.snap = (active_idx < 0) || count_changed;
    const float anim_index =
        el::ui::UseTweenFloat(active_idx >= 0 ? static_cast<float>(active_idx) : 0.f, tw);

    auto tv = std::make_shared<SliderTrackVisual>();
    tv->track_bg = cfg.track_bg;
    tv->pill_bg = cfg.pill_bg;
    tv->pill_border = cfg.pill_border;
    tv->pill_border_w = cfg.pill_border_w;
    tv->track_radius = cfg.track_radius;
    tv->pill_radius = cfg.pill_radius;
    tv->inset = cfg.inset;
    tv->gap = cfg.gap;
    tv->count = items.size();
    tv->anim_index = anim_index;
    tv->has_active = (active_idx >= 0);
    tv->dark = dark;

    auto nav_meta = std::make_shared<std::vector<SliderNavMeta>>();
    nav_meta->reserve(items.size());
    int enabled_active_idx = -1;
    for (size_t i = 0; i < items.size(); ++i) {
      const bool item_dis = disabled || items[i].disabled;
      nav_meta->push_back(SliderNavMeta{items[i].key, item_dis});
      if (static_cast<int>(i) == active_idx && !item_dis) {
        enabled_active_idx = static_cast<int>(i);
      }
    }
    const int focus_stop = (enabled_active_idx >= 0) ? enabled_active_idx : findEdgeEnabled(*nav_meta, false);
    auto item_refs = std::make_shared<std::vector<el::NodeRef>>(items.size());

    el::Semantics root_sem;
    root_sem.role = el::Role::TabList;
    root_sem.disabled = disabled;

    el::EmitSpec root;
    root.kind = el::ComponentKind::Segmented;
    root.layout = el::LayoutKind::Row;
    root.visual = std::move(tv);
    root.draw = &drawSliderTrack;
    root.hitTestable = true;
    root.semantics = &root_sem;

    el::Emit(
        root,
        el::Mod()
            .fixedHeight(cfg.track_h)
            .padding(cfg.inset)
            .gapSize(cfg.gap)
            .alignItems(el::Align::Center),
        [&]() {
          const std::string cur_key(active_key);
          const std::string want_focus_key = pending_focus_key.peek();
          bool consumed_focus = false;
          for (size_t i = 0; i < items.size(); ++i) {
            const auto& item = items[i];
            const bool item_dis = disabled || item.disabled;
            const bool is_active = (static_cast<int>(i) == active_idx);
            const int idx = static_cast<int>(i);

            el::ui::Key(fnv1a64(item.key) + 1u, [&]() {
              const el::Color fg_base = el::ui::UseAnimatedColor(
                  is_active ? pal.text_primary : pal.text_secondary, cfg.text_ms, el::Easing::Smooth);

              auto iv = std::make_shared<SliderItemVisual>();
              iv->label = item.label;
              iv->font = el::Tok::font(el::Tk::kFontBase);
              iv->font.size = cfg.font_size;
              iv->font.lineHeight = cfg.line_height;
              iv->font.weight = is_active ? cfg.active_weight : cfg.inactive_weight;
              iv->fg_base = fg_base;
              iv->fg_hover = pal.text_primary;
              iv->pref_w = seg_w;
              iv->height = cfg.item_h;
              iv->active = is_active;
              iv->disabled = item_dis;

              el::Semantics item_sem;
              item_sem.role = el::Role::Tab;
              item_sem.label = item.label;
              item_sem.selectable = true;
              item_sem.selected = is_active;
              item_sem.disabled = item_dis;
              item_sem.focusable = !item_dis && (idx == focus_stop);
              item_sem.setSize = static_cast<int32_t>(items.size());
              item_sem.posInSet = idx + 1;
              const std::string key_copy = item.key;
              if (!item_dis && on_select) {
                item_sem.select = [on_select, key_copy, cur_key]() {
                  if (key_copy != cur_key) on_select(key_copy);
                };
                item_sem.invoke = item_sem.select;
              }

              el::EmitSpec ispec;
              ispec.kind = el::ComponentKind::Segmented;
              ispec.layout = el::LayoutKind::Leaf;
              ispec.visual = std::move(iv);
              ispec.measure = &measureSliderItem;
              ispec.draw = &drawSliderItem;
              ispec.interactionPaint =
                  item_dis ? el::InteractionPaintPolicy::None : el::InteractionPaintPolicy::Animated;
              ispec.focusable = !item_dis && (idx == focus_stop);
              ispec.hitTestable = true;
              ispec.semantics = &item_sem;

              el::EventFn click_fn = el::ui::makeClickHandler(
                  [on_select, key_copy, cur_key, pending_focus_key]() mutable {
                    if (pending_focus_key.valid() && !pending_focus_key.peek().empty()) {
                      pending_focus_key.mutate().clear();
                    }
                    if (on_select && key_copy != cur_key) on_select(key_copy);
                  });
              ispec.onEvent = el::ui::disabledGuard(
                  item_dis,
                  [click_fn = std::move(click_fn), on_select, key_copy, cur_key, idx, nav_meta,
                   item_refs, pending_focus_key](el::Event& ev) mutable -> bool {
                    if (ev.type == el::EventType::KeyDown) {
                      if (ev.vk == el::Key::kEnter || ev.vk == el::Key::kSpace) {
                        if (pending_focus_key.valid() && !pending_focus_key.peek().empty()) {
                          pending_focus_key.mutate().clear();
                        }
                        if (!ev.repeat && on_select && key_copy != cur_key) on_select(key_copy);
                        ev.stop();
                        return true;
                      }
                      int target = -1;
                      // 同时支持左右与上下方向键在分段项间循环切换（对齐原版 SegmentedControl）
                      const int step = el::ui::focusGroupStep(ev.vk, el::ui::FocusAxis::Both);
                      if (step != 0) {
                        target = findNextEnabled(*nav_meta, idx, step);
                      } else if (ev.vk == el::Key::kHome) {
                        target = findEdgeEnabled(*nav_meta, false);
                      } else if (ev.vk == el::Key::kEnd) {
                        target = findEdgeEnabled(*nav_meta, true);
                      }
                      if (target >= 0) {
                        ev.stop();
                        const std::string& next_key = (*nav_meta)[static_cast<size_t>(target)].key;
                        if (next_key != cur_key) {
                          // roving tabindex 切换前目标项尚不可聚焦：先记录待聚焦 key，待重组启用 focusable 后落焦
                          if (pending_focus_key.valid()) pending_focus_key.mutate() = next_key;
                          if (on_select) on_select(next_key);
                        } else if (target < static_cast<int>(item_refs->size()) &&
                                   (*item_refs)[static_cast<size_t>(target)].valid()) {
                          el::requestFocus((*item_refs)[static_cast<size_t>(target)], true);
                        }
                        return true;
                      }
                      return false;
                    }
                    return click_fn(ev);
                  });

              el::Modifier im = el::Mod().fixedHeight(cfg.item_h).radius(cfg.pill_radius);
              el::ui::applyCursor(im, item_dis);
              const el::NodeRef ref = el::Emit(ispec, std::move(im));
              (*item_refs)[i] = ref;
              if (ispec.focusable && ref.valid() && !want_focus_key.empty() && want_focus_key == item.key) {
                consumed_focus = true;
                pending_focus_key.mutate().clear();
                el::postDelayed(0.0, [ref]() {
                  if (ref.valid()) el::requestFocus(ref, true);
                });
              }
            });
          }
          // 若本帧未消费（受控端忽略切换或目标项已不可聚焦），立即清除避免后续鼠标切换误抢键盘焦点
          if (!consumed_focus && !want_focus_key.empty() && pending_focus_key.peek() == want_focus_key) {
            pending_focus_key.mutate().clear();
          }
        });
  });
}

}  // namespace dsh::ui
