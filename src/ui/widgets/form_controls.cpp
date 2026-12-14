#include "ui/widgets/form_controls.h"

#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>

namespace dsh::ui {

void renderModelsFieldLabel(std::wstring_view text,
                            const DshPalette& pal,
                            std::wstring_view help_tooltip,
                            bool tertiary_regular) {
  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
    el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
    lf.size = 12.f;
    lf.weight = tertiary_regular ? 400 : 500;
    el::ui::TextProps lp{text, el::Tk::kFontBase,
                         tertiary_regular ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextSecondary};
    lp.fontSpec = &lf;
    lp.wrap = false;
    el::ui::Text(lp);

    if (!help_tooltip.empty()) {
      el::ui::TooltipProps tp;
      tp.text = help_tooltip;
      tp.placement = el::Placement::RightCenter;
      tp.showAfter = 120;
      tp.maxWidth = 300.f;
      el::ui::Tooltip(tp, [&]() {
        el::ui::Box(
            el::Mod()
                .fixedWidth(16.f)
                .fixedHeight(16.f)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center)
                .cursorShape(el::CursorShape::Hand),
            [&]() {
              renderDshIcon(DshIcon::InfoCircle, 14.f, pal.text_muted);
            });
      });
    }
  });
}

// 原版黑白高对比开关（36×20px，浅色黑底白点 / 深色白底黑点，120ms 平滑过渡，支持键盘聚焦与松手触发）
void renderMonochromeSwitch(const DshPalette& pal,
                            bool checked,
                            bool disabled,
                            std::function<void(bool)> on_change) {
  el::TweenOptions tw;
  tw.durationMs = 120;
  tw.affectsLayout = false;
  const float anim = el::ui::UseTweenFloat(checked ? 1.f : 0.f, tw);

  el::ui::PaintBoxProps pb;
  pb.paint = [pal, anim, disabled](el::Canvas& cv, const el::Rect& r) {
    const float alpha = disabled ? 0.5f : 1.f;
    const el::Color track_off = pal.border_card;
    const el::Color track_on = pal.btn_primary_fill;
    const el::Color mixed = track_off.mix(track_on, anim);
    const el::Color track = mixed.withAlpha((static_cast<float>(mixed.a()) / 255.f) * alpha);
    cv.fillRoundRect(r, r.h * 0.5f, track);

    const float thumb_d = 16.f;
    const float tx = r.x + 2.f + anim * (r.w - 4.f - thumb_d);
    const float ty = r.y + (r.h - thumb_d) * 0.5f;
    const el::Color thumb = pal.switch_thumb_off.mix(pal.btn_primary_fg, anim);
    cv.fillEllipse({tx, ty, thumb_d, thumb_d}, thumb);
  };

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Switch;
  spec.layout = el::LayoutKind::Stack;
  spec.hitTestable = true;
  spec.focusable = !disabled;
  spec.onEvent = disabled
                     ? el::EventFn{}
                     : el::ui::makeActivatableHandler([checked, on_change = std::move(on_change)]() {
                         if (on_change) on_change(!checked);
                       });
  el::Emit(
      spec,
      el::Mod()
          .fixedWidth(36.f)
          .fixedHeight(20.f)
          .radius(10.f)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      [&]() { el::ui::PaintBox(pb, el::Mod().fixedWidth(36.f).fixedHeight(20.f)); });
}

// 原版方角黑白复选框（16×16px，圆角 4px，浅色黑底白勾 / 深色白底黑勾，支持半选与键盘聚焦）
void renderMonochromeCheckbox(const DshPalette& pal,
                              std::wstring_view label,
                              bool checked,
                              bool disabled,
                              std::function<void(bool)> on_change,
                              bool indeterminate) {
  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Checkbox;
  spec.layout = el::LayoutKind::Row;
  spec.hitTestable = true;
  spec.focusable = !disabled;
  spec.onEvent = disabled
                     ? el::EventFn{}
                     : el::ui::makeActivatableHandler([checked, on_change = std::move(on_change)]() {
                         if (on_change) on_change(!checked);
                       });
  el::Emit(
      spec,
      el::Mod()
          .gapSize(8.f)
          .radius(4.f)
          .alignItems(el::Align::Center)
          .opacity(disabled ? 0.5f : 1.f)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      [&]() {
        el::ui::PaintBoxProps pb;
        pb.paint = [pal, checked, indeterminate](el::Canvas& cv, const el::Rect& r) {
          if (checked || indeterminate) {
            cv.fillRoundRect(r, 4.f, pal.btn_primary_fill);
            const el::Color fg = pal.btn_primary_fg;
            if (indeterminate) {
              // 半选 8×2px 居中横杠
              cv.fillRoundRect(el::Rect{r.x + 4.f, r.y + (r.h - 2.f) * 0.5f, r.w - 8.f, 2.f}, 1.f, fg);
            } else {
              const el::Point p1{r.x + 3.8f, r.y + 8.3f};
              const el::Point p2{r.x + 6.7f, r.y + 11.2f};
              const el::Point p3{r.x + 12.2f, r.y + 5.2f};
              cv.drawLine(p1, p2, fg, 1.7f);
              cv.drawLine(p2, p3, fg, 1.7f);
            }
          } else {
            cv.fillRoundRect(r, 4.f, pal.bg_surface);
            cv.strokeRoundRect(r, 4.f, pal.border_l4, 0.5f);
          }
        };
        el::ui::PaintBox(pb, el::Mod().fixedWidth(16.f).fixedHeight(16.f));

        if (!label.empty()) {
          el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
          lf.size = 14.f;
          lf.lineHeight = 20.f;
          el::ui::TextProps lp{label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          lp.fontSpec = &lf;
          el::ui::Text(lp);
        }
      });
}

namespace {

// 通用文字按钮渲染器：统一 Primary / SecondaryOutline / DangerText / DangerOutline / LinkText 五种按钮形态
void renderStyledTextBtn(std::wstring_view label,
                         float height,
                         float pad_x,
                         float radius,
                         float font_size,
                         int font_weight,
                         el::TokenId text_color,
                         el::Color rest_bg,
                         el::Color hover_bg,
                         el::Color active_bg,
                         el::Color border_col,
                         float border_w,
                         bool disabled,
                         std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(height)
          .padding(pad_x, 0.f)
          .opacity(disabled ? 0.4f : 1.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      rest_bg, hover_bg, radius, border_col, border_w,
      disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click)),
      [&]() {
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = font_size;
        bf.weight = font_weight;
        el::ui::TextProps bp{label, el::Tk::kFontBase, text_color};
        bp.fontSpec = &bf;
        el::ui::Text(bp);
      },
      active_bg,
      !disabled,
      disabled);
}

}  // namespace

void renderPrimaryActionBtn(const DshPalette& pal,
                            std::wstring_view label,
                            bool disabled,
                            std::function<void()> on_click) {
  // kColorBgPage 浅色 #FFFFFF / 深色 #151517，恰好与高对比黑白主按钮形成精确反色字色
  renderStyledTextBtn(label, 36.f, 14.f, 12.f, 14.f, 500, el::Tk::kColorBgPage,
                      pal.btn_primary_fill, pal.btn_primary_hover,
                      pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f),
                      el::Color(0u), 0.f, disabled, std::move(on_click));
}

void renderSecondaryOutlineBtn(const DshPalette& pal,
                               std::wstring_view label,
                               bool compact,
                               bool disabled,
                               std::function<void()> on_click) {
  renderStyledTextBtn(label, compact ? 28.f : 36.f, compact ? 10.f : 14.f, compact ? 8.f : 12.f,
                      compact ? 12.f : 14.f, 400, el::Tk::kColorTextPrimary,
                      el::Color(0u), pal.bg_hover, pal.bg_active,
                      pal.border_card, 0.5f, disabled, std::move(on_click));
}

void renderDangerTextBtn(const DshPalette& pal,
                         std::wstring_view label,
                         bool compact,
                         bool disabled,
                         std::function<void()> on_click) {
  renderStyledTextBtn(label, compact ? 28.f : 36.f, compact ? 10.f : 14.f, compact ? 8.f : 12.f,
                      compact ? 12.f : 14.f, 400, el::Tk::kColorDanger,
                      el::Color(0u), pal.hover_danger, pal.danger.withAlpha(0.18f),
                      el::Color(0u), 0.f, disabled, std::move(on_click));
}

void renderDangerOutlineBtn(const DshPalette& pal,
                            std::wstring_view label,
                            bool disabled,
                            std::function<void()> on_click) {
  renderStyledTextBtn(label, 36.f, 14.f, 12.f, 14.f, 400, el::Tk::kColorDanger,
                      el::Color(0u), pal.hover_danger, pal.danger.withAlpha(0.18f),
                      pal.danger, 0.5f, disabled, std::move(on_click));
}

void renderLinkTextBtn(const DshPalette& pal,
                       std::wstring_view label,
                       bool disabled,
                       std::wstring_view tooltip,
                       std::function<void()> on_click) {
  // 恒定挂载 Tooltip（空文案时置 disabled=true），确保槽位数量恒定不偏移下游 Dialog Hook
  el::ui::TooltipProps tp;
  tp.text = tooltip;
  tp.placement = el::Placement::AboveCenter;
  tp.showAfter = 150;
  tp.disabled = tooltip.empty();
  el::ui::Tooltip(tp, [&]() {
    renderStyledTextBtn(label, 28.f, 10.f, 8.f, 12.f, 400, el::Tk::kColorTextPlaceholder,
                        el::Color(0u), pal.bg_hover, pal.bg_active,
                        el::Color(0u), 0.f, disabled, std::move(on_click));
  });
}

namespace {

struct DashedSlotVisual : el::VisualBase {
  el::Color rest_bg{0u};
  el::Color hover_bg{0u};
  el::Color border_col{0u};
  el::Color hover_border_col{0u};
  float radius = 16.f;
};

void drawDashedSlotSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DashedSlotVisual*>(vp);
  const float t = std::clamp(v.hoverT, 0.f, 1.f);
  const el::Color fill = v.rest_bg.mix(v.hover_bg, t);
  if (fill.a() > 0) {
    cv.fillRoundRect(v.bounds, v.radius, fill);
  }
  const el::Color bcol = v.border_col.mix(v.hover_border_col, t);
  if (bcol.a() > 0 && v.bounds.w > 2.f && v.bounds.h > 2.f) {
    cv.strokeRoundRectDashed(v.bounds, el::Corners(v.radius), bcol, 1.f, 5.f, 4.f);
  }
}

}  // namespace

void renderDashedSlotBox(const DshPalette& pal,
                         float radius,
                         float fixed_height,
                         std::function<void()> on_click,
                         el::Slot content,
                         bool stop_propagation) {
  auto vis = std::make_shared<DashedSlotVisual>();
  vis->rest_bg = el::Color(0u);
  vis->hover_bg = on_click ? pal.bg_hover : el::Color(0u);
  vis->border_col = pal.border_card;
  vis->hover_border_col = on_click ? pal.accent : pal.border_card;
  vis->radius = radius;

  el::Modifier mod = el::Mod()
                         .fillMaxWidth()
                         .alignItems(el::Align::Center)
                         .justifyContent(el::Justify::Center);
  if (fixed_height > 0.f) mod.fixedHeight(fixed_height);
  if (on_click) mod.cursorShape(el::CursorShape::Hand);

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Row;
  spec.visual = std::move(vis);
  spec.draw = &drawDashedSlotSurface;
  spec.interactionPaint = on_click ? el::InteractionPaintPolicy::Animated : el::InteractionPaintPolicy::None;
  spec.hitTestable = static_cast<bool>(on_click);
  spec.focusable = static_cast<bool>(on_click);
  if (on_click) {
    mod.radius(radius);
    spec.onEvent = [cb = std::move(on_click), stop_propagation](el::Event& ev) {
      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
        if (stop_propagation) ev.stop();
        return stop_propagation;
      }
      if (ev.type == el::EventType::PointerUp && ev.button == 0) {
        if (ev.insideBounds()) cb();
        if (stop_propagation) ev.stop();
        return stop_propagation;
      }
      if (ev.type == el::EventType::KeyDown && !ev.repeat &&
          (ev.vk == el::Key::kEnter || ev.vk == el::Key::kSpace)) {
        cb();
        if (stop_propagation) ev.stop();
        return stop_propagation;
      }
      return false;
    };
  }
  el::Emit(spec, mod, std::move(content));
}

}  // namespace dsh::ui
