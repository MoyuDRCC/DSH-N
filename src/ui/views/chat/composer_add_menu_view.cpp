#include "ui/views/chat/hero_controls_view.h"

#include "ui/theme/dsh_icons.h"
#include "ui/views/chat/composer_prompts_view.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

// "+" 指令菜单浮层面板绘制参数（双层阴影 + 背景高斯模糊 + 0.5px 细描边）
struct AddMenuSurfaceVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  el::Color shadow_near;
  el::Color shadow_far;
  float radius = 16.f;
  float blur_sigma = 16.f;
};

void drawAddMenuSurface(const void* raw, el::Canvas& c) {
  const auto& v = *static_cast<const AddMenuSurfaceVisual*>(raw);
  c.drawShadow(v.bounds, v.radius, 24.f, 0.f, 6.f, v.shadow_far);
  c.drawShadow(v.bounds, v.radius, 12.f, 0.f, 2.f, v.shadow_near);
  if (v.blur_sigma > 0.5f) {
    c.fillBackdropBlur(v.bounds, v.radius, v.blur_sigma, 1.5f, v.bg);
  } else {
    c.fillRoundRect(v.bounds, v.radius, v.bg);
  }
  c.strokeRoundRect(v.bounds, v.radius, v.border, 0.5f);
}

// 渲染指令菜单分组标题（11px Medium、占位字色、16px 行高）
void emitSectionLabel(std::wstring_view text) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = 11.f;
  f.weight = 500;
  f.lineHeight = 16.f;
  el::ui::TextProps tp{text, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
  tp.fontSpec = &f;
  el::ui::Text(tp);
}

}  // namespace

void renderComposerAddMenu(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           bool is_open,
                           std::function<void()> on_toggle) {
  const bool dark = ctrl->isDarkTheme();
  el::ui::Key(0xD513u, [&]() {
    renderDshTooltip(
        ctrl->tr(L"调用指令", L"Commands"),
        el::Placement::AboveCenter,
        [&]() {
          const el::Color rest_bg =
              is_open ? (dark ? el::Color(0xFF424347u) : el::Color(0xFFEBEFF4u))
                      : (dark ? el::Color(0xFF353638u) : el::Color(0xFFF5F6F7u));
          const el::Color hover_bg = dark ? el::Color(0xFF424347u) : el::Color(0xFFEBEFF4u);
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedWidth(32.f).fixedHeight(32.f)
                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                  .cursorShape(el::CursorShape::Hand),
              rest_bg, hover_bg, 999.f, el::Color(0u), 0.f,
              [on_toggle = std::move(on_toggle)](el::Event& ev) {
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  if (on_toggle) on_toggle();
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() { renderVecIcon(L"plus", 14.f, pal.text_primary); });
        },
        {}, 500, is_open);
  });
}

void renderComposerAddMenuOverlay(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  el::NodeRef card_anchor,
                                  el::State<bool> open_st,
                                  el::State<int> active_st,
                                  el::State<float> scroll_st,
                                  const std::vector<el::ui::MentionItem>& items,
                                  std::function<void(const el::ui::MentionItem&)> on_pick) {
  el::ui::Key(0xD514u, [&]() {
    el::PresenceSpec pspec;
    pspec.enterMs = 135;
    pspec.exitMs = 90;
    pspec.enterCurve = el::Easing::Snappy;
    pspec.exitCurve = el::Easing::EmphasizedAccel;
    const el::PresenceState ps = el::ui::UsePresence(open_st.get() && !items.empty(), pspec);
    if (!ps.mounted || items.empty()) return;

    // 精确对齐原版 MenuView.module.css：整宽锚定输入框卡片正上方 4px、最高 400px 且止步于顶栏下方 84px
    constexpr float kRowH = 34.f;
    constexpr float kSectionH = 23.f;
    constexpr float kSectionGap = 3.f;
    el::Rect anchor_rect{};
    const bool has_anchor = card_anchor.valid() && el::nodeRect(card_anchor, &anchor_rect);
    const float card_w = has_anchor ? std::max(280.f, anchor_rect.w) : 640.f;
    float max_panel_h = 400.f;
    if (has_anchor) {
      const float avail = anchor_rect.y - 84.f - 4.f;
      if (avail > 120.f) max_panel_h = std::min(max_panel_h, avail);
    }

    float list_total_h = 0.f;
    for (size_t i = 0; i < items.size(); ++i) {
      const bool new_sec = !items[i].section.empty() && (i == 0 || items[i].section != items[i - 1].section);
      if (new_sec) list_total_h += kSectionH + (i > 0 ? kSectionGap : 0.f);
      list_total_h += kRowH;
    }
    const float inner_w = std::max(120.f, card_w - 8.f);
    const float max_view_h = std::max(kRowH, max_panel_h - 8.f);
    const bool need_scroll = list_total_h > max_view_h + 0.5f;
    const float view_h = std::min(max_view_h, list_total_h);
    const int cur_active = std::clamp(active_st.get(), 0, static_cast<int>(items.size()) - 1);
    const float cur_scroll = std::clamp(scroll_st.get(), 0.f, std::max(0.f, list_total_h - view_h));

    const bool dark = ctrl->isDarkTheme();
    const el::TokenId surface_tok = el::Theme::current().find("menu.surface.fill");
    const el::TokenId blur_tok = el::Theme::current().find("menu.backdrop.blur");
    auto surf = std::make_shared<AddMenuSurfaceVisual>();
    surf->bg = (surface_tok != el::kInvalidToken) ? el::Tok::color(surface_tok) : pal.bg_elevated;
    surf->border = pal.border_l1;
    surf->shadow_near = dark ? el::Color(0x28000000u) : el::Color(0x10000000u);
    surf->shadow_far = dark ? el::Color(0x38000000u) : el::Color(0x14000000u);
    surf->radius = 16.f;
    surf->blur_sigma = (blur_tok != el::kInvalidToken) ? el::Tok::number(blur_tok) : 16.f;

    el::EmitSpec panel_spec;
    panel_spec.kind = el::ComponentKind::Popover;
    panel_spec.layout = el::LayoutKind::Column;
    panel_spec.visual = surf;
    panel_spec.draw = drawAddMenuSurface;
    panel_spec.inert = ps.exiting;
    panel_spec.hitTestable = !ps.exiting;

    el::OverlaySpec os;
    os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZDropdown));
    os.anchor = has_anchor ? card_anchor.p : nullptr;
    os.placement = el::Placement::AboveStart;
    os.margin = 4.f;
    os.dismissOnOutsideClick = !ps.exiting;
    // 锚点为整张输入框卡片，点击 "+" 按钮交由按钮自身切换开合，点击输入框不误关闭（对齐 MenuView.tsx）
    os.dismissIgnoreAnchor = true;
    os.hideWhenAnchorOffscreen = true;
    if (!ps.exiting) {
      os.onDismiss = [open_st]() mutable { open_st.set(false); };
    }

    el::Modifier panel_mod = el::Mod().fixedWidth(card_w).padding(4.f);
    el::ui::applyPresenceMotion(panel_mod, ps, el::Placement::AboveStart, 6.f, 0.965f);

    auto emitRows = [&]() {
      el::ui::Column(el::Mod().fixedWidth(inner_w).gapSize(0.f), [&]() {
        for (size_t i = 0; i < items.size(); ++i) {
          const auto& it = items[i];
          const bool new_sec = !it.section.empty() && (i == 0 || it.section != items[i - 1].section);
          if (new_sec) {
            el::ui::Box(
                el::Mod().fixedWidth(inner_w).fixedHeight(kSectionH + (i > 0 ? kSectionGap : 0.f))
                    .padding(8.f, (i > 0 ? kSectionGap : 0.f) + 5.f, 8.f, 2.f),
                [&]() { emitSectionLabel(it.section); });
          }
          const bool is_active = (static_cast<int>(i) == cur_active);
          const uint64_t rkey = std::hash<std::wstring>{}(it.key) ^ 0xD51400ull;
          el::ui::Key(rkey, [&]() {
            el::ui::Row(
                el::Mod().fixedWidth(inner_w).fixedHeight(kRowH).padding(8.f, 0.f).gapSize(6.f)
                    .radius(12.f).background(is_active ? pal.bg_hover : el::Color(0u))
                    .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                [active_st, open_st, on_pick, item = it, idx = static_cast<int>(i)](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerMove) {
                    if (active_st.peek() != idx) active_st.set(idx);
                    return false;
                  }
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    open_st.set(false);
                    if (on_pick) on_pick(item);
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() { renderComposerTriggerRow(it, is_active, pal); });
          });
        }
      });
    };

    el::EmitOverlay(os, panel_spec, std::move(panel_mod), [&]() {
      if (need_scroll) {
        el::ui::ScrollProps sp;
        sp.axis = el::Orientation::Vertical;
        sp.offset = cur_scroll;
        sp.contentExtent = list_total_h;
        sp.onScroll = [scroll_st](float v) mutable { scroll_st.set(v); };
        el::ui::Scroll(sp, el::Mod().fixedWidth(inner_w).fixedHeight(view_h), emitRows);
      } else {
        emitRows();
      }
    });
  });
}

}  // namespace dsh::ui
