#include "ui/widgets/dsh_tooltip.h"

#include <memory>
#include <utility>

namespace dsh::ui {

namespace {

struct ClickTooltipState {
  bool pointer_inside = false;
  bool focus_inside = false;
  uint64_t hover_token = 0;
  bool counted_open = false;
  std::shared_ptr<int> counter;

  void syncOpenCount(bool open, const std::shared_ptr<int>& next_counter) noexcept {
    if (counter != next_counter) {
      if (counted_open && counter && *counter > 0) --(*counter);
      counter = next_counter;
      counted_open = false;
    }
    if (open && !counted_open) {
      if (counter) ++(*counter);
      counted_open = true;
    } else if (!open && counted_open) {
      if (counter && *counter > 0) --(*counter);
      counted_open = false;
    }
  }

  ~ClickTooltipState() {
    if (counted_open && counter && *counter > 0) --(*counter);
  }
};

bool isAnchorWithinWindow(const el::Rect& r) noexcept {
  if (r.w <= 0.f || r.h <= 0.f) return false;
  el::Window* win = el::currentWindow();
  if (!win) return true;
  const el::Size sz = win->size();
  return r.right() > 0.f && r.bottom() > 0.f && r.x < sz.w && r.y < sz.h;
}

}  // namespace

void renderDshRichTooltip(std::wstring_view tip_text,
                          const DshRichTooltipOpts& opts,
                          el::Slot content,
                          el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x5254495000000000ULL, [&]() {
    bool suppress = opts.disabled || tip_text.empty();
    if (!suppress && opts.only_when_clipped && opts.clip_container_w > 0.f) {
      const std::wstring probe_text = opts.clipped_text.empty() ? std::wstring(tip_text) : opts.clipped_text;
      const el::FontSpec font =
          (opts.clipped_font.size > 0.f) ? opts.clipped_font : el::Tok::font(el::Tk::kFontBase);
      if (el::measureText(probe_text, font, 100000.f, false).w <= opts.clip_container_w + 1.f) {
        suppress = true;
      }
    }

    if (suppress) {
      if (content) content();
      return;
    }

    const float max_w = (opts.max_width > 0.f) ? opts.max_width : 300.f;
    if (!opts.open_on_click) {
      el::ui::TooltipProps tp;
      tp.text = tip_text;
      tp.placement = opts.placement;
      tp.showAfter = opts.delay_ms;
      tp.showArrow = false;
      tp.triggerFocus = true;
      tp.effect = el::ui::TooltipEffect::Dark;
      tp.maxWidth = max_w;
      el::ui::Tooltip(tp, std::move(content));
      return;
    }

    // open_on_click 模式：使用暗色无箭头受控 Popover 结合悬停延迟与点击 pinned 状态
    auto hover_open = el::ui::UseState<bool>(false);
    auto pinned = el::ui::UseState<bool>(false);
    auto last_dismiss_epoch = el::ui::UseState<uint64_t>(opts.dismiss_epoch);
    auto tracker = el::ui::UseMemo<std::shared_ptr<ClickTooltipState>>(
        1u, []() { return std::make_shared<ClickTooltipState>(); });

    // 外部滚动/容器变动递增 dismiss_epoch 时即时收起已打开或待延迟弹出的 Tooltip，避免浮出裁切区
    if (last_dismiss_epoch.peek() != opts.dismiss_epoch) {
      last_dismiss_epoch.mutate() = opts.dismiss_epoch;
      ++tracker->hover_token;
      if (pinned.peek()) pinned.mutate() = false;
      if (hover_open.peek()) hover_open.mutate() = false;
    }

    el::EmitSpec wrap;
    wrap.kind = el::ComponentKind::None;
    wrap.layout = el::LayoutKind::Stack;
    wrap.capture = true;
    wrap.hitTestable = true;
    wrap.focusable = true;
    const int delay_ms = opts.delay_ms;
    wrap.onEvent = [tracker, hover_open, pinned, delay_ms](el::Event& ev) mutable -> bool {
      switch (ev.type) {
        case el::EventType::PointerEnter: {
          tracker->pointer_inside = true;
          const uint64_t tok = ++tracker->hover_token;
          if (!pinned.peek() && !hover_open.peek()) {
            if (delay_ms <= 0) {
              hover_open.set(true);
            } else {
              std::weak_ptr<ClickTooltipState> weak = tracker;
              el::postDelayed(static_cast<double>(delay_ms) / 1000.0, [weak, tok, hover_open, pinned]() mutable {
                auto tr = weak.lock();
                if (!tr || !tr->pointer_inside || tr->hover_token != tok) return;
                if (pinned.valid() && pinned.peek()) return;
                if (hover_open.valid() && !hover_open.peek()) hover_open.set(true);
              });
            }
          }
          return false;
        }
        case el::EventType::PointerLeave: {
          tracker->pointer_inside = false;
          ++tracker->hover_token;
          if (hover_open.peek() && !tracker->focus_inside) hover_open.set(false);
          return false;
        }
        case el::EventType::PointerDown: {
          if (ev.button != 0) return false;
          // 仅在未固定态进入此分支（固定态点击外部或再次点击锚点均由 Popover autoClose 原生收起并拦截重开）
          ++tracker->hover_token;
          if (!pinned.peek()) {
            pinned.set(true);
            if (hover_open.peek()) hover_open.set(false);
          }
          return false;
        }
        case el::EventType::FocusIn: {
          tracker->focus_inside = true;
          ++tracker->hover_token;
          if (!pinned.peek() && !hover_open.peek()) hover_open.set(true);
          return false;
        }
        case el::EventType::FocusOut: {
          tracker->focus_inside = false;
          ++tracker->hover_token;
          if (hover_open.peek() && !tracker->pointer_inside) hover_open.set(false);
          if (pinned.peek()) pinned.set(false);
          return false;
        }
        case el::EventType::KeyDown: {
          // 键盘激活切换固定展示态，Esc 在非固定聚焦展开态下也可即时收起
          if ((ev.vk == el::Key::kEnter || ev.vk == el::Key::kSpace) && !ev.repeat) {
            ++tracker->hover_token;
            const bool next_pinned = !pinned.peek();
            pinned.set(next_pinned);
            if (hover_open.peek()) hover_open.set(false);
            ev.stop();
            return true;
          }
          if (ev.vk == el::Key::kEscape && (hover_open.peek() || pinned.peek())) {
            ++tracker->hover_token;
            if (pinned.peek()) pinned.set(false);
            if (hover_open.peek()) hover_open.set(false);
            ev.stop();
            return true;
          }
          return false;
        }
        default:
          return false;
      }
    };

    const el::NodeRef anchor_ref = el::Emit(wrap, el::Mod(), std::move(content));

    el::Rect anchor_rect{};
    const bool has_anchor =
        anchor_ref.valid() && el::nodeWindowRect(anchor_ref, &anchor_rect) && isAnchorWithinWindow(anchor_rect);
    const bool is_pinned = pinned.get();
    const bool is_hover = hover_open.get();
    if (!has_anchor && (is_pinned || is_hover)) {
      ++tracker->hover_token;
      if (is_pinned) pinned.mutate() = false;
      if (is_hover) hover_open.mutate() = false;
    }

    const bool open = has_anchor && (is_pinned || is_hover);
    tracker->syncOpenCount(open, opts.open_counter);
    auto last_reported_open = el::ui::UseState<bool>(false);
    if (opts.on_open_change && last_reported_open.peek() != open) {
      last_reported_open.mutate() = open;
      // 延后到微任务通知宿主状态变化，避免在当前 compose 内同步触发二次整树重绘
      auto cb = opts.on_open_change;
      el::postDelayed(0.0, [cb = std::move(cb), open]() { cb(open); });
    }
    el::ui::PopoverProps pop;
    pop.open = &open;
    pop.placement = opts.placement;
    pop.effect = el::ui::TooltipEffect::Dark;
    pop.showArrow = false;
    pop.showBorder = false;
    pop.autoClose = is_pinned;
    pop.radius = 8.f;
    pop.paddingX = 7.f;
    pop.paddingY = 3.f;
    pop.maxWidth = max_w;
    pop.anchorMargin = 6.f;
    pop.animate = !el::isReducedMotion();
    pop.onOpenChange = [tracker, hover_open, pinned](bool next_open) mutable {
      if (!next_open) {
        ++tracker->hover_token;
        if (pinned.valid() && pinned.peek()) pinned.set(false);
        if (hover_open.valid() && hover_open.peek()) hover_open.set(false);
      }
    };

    const std::wstring tip_copy(tip_text);
    el::ui::Popover(pop, anchor_rect, [tip_copy]() {
      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
      tf.size = 13.f;
      tf.weight = 400;
      tf.lineHeight = 20.f;
      el::ui::TextProps tp{tip_copy, el::Tk::kFontBase, el::Tk::kTooltipText};
      tp.fontSpec = &tf;
      tp.wrap = true;
      el::ui::Text(tp);
    });
  });
}

}  // namespace dsh::ui
