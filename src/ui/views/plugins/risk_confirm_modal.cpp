#include "ui/views/plugins/risk_confirm_modal.h"

#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace dsh::ui {

namespace {

// 渲染 14×14px 风险确认勾选行（对齐 RiskConfirmation.module.css .acknowledgement）
el::NodeRef renderAcknowledgeRow(const DshPalette& pal,
                                 std::wstring_view label,
                                 bool checked,
                                 bool disabled,
                                 std::function<void(bool)> on_change) {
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

  return el::Emit(
      spec,
      el::Mod()
          .fillMaxWidth()
          .gapSize(6.f)
          .radius(4.f)
          .alignItems(el::Align::Start)
          .opacity(disabled ? 0.5f : 1.f)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      [&]() {
        el::ui::PaintBoxProps pb;
        pb.paint = [pal, checked](el::Canvas& cv, const el::Rect& r) {
          if (checked) {
            cv.fillRoundRect(r, 4.f, pal.btn_primary_fill);
            const el::Color fg = pal.btn_primary_fg;
            const el::Point p1{r.x + 3.1f, r.y + 7.2f};
            const el::Point p2{r.x + 5.7f, r.y + 9.8f};
            const el::Point p3{r.x + 10.9f, r.y + 4.3f};
            cv.drawLine(p1, p2, fg, 1.6f);
            cv.drawLine(p2, p3, fg, 1.6f);
          } else {
            cv.fillRoundRect(r, 4.f, pal.bg_surface);
            cv.strokeRoundRect(r, 4.f, pal.border_l4, 0.5f);
          }
        };
        el::ui::PaintBox(
            pb, el::Mod().fixedWidth(14.f).fixedHeight(14.f).margin(el::Edges{0.f, 3.f, 0.f, 0.f}));

        el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
        lf.size = 14.f;
        lf.lineHeight = 20.f;
        lf.weight = 400;
        el::ui::TextProps lp{label, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        lp.fontSpec = &lf;
        lp.wrap = true;
        el::ui::Text(lp, el::Mod().growWeight(1.f));
      });
}

void renderModalActionBtn(std::wstring_view label,
                          float min_w,
                          int font_weight,
                          el::Color fg_col,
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
          .minSize(min_w, 36.f)
          .fixedHeight(36.f)
          .padding(14.f, 0.f)
          .opacity(disabled ? 0.4f : 1.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      rest_bg, hover_bg, 12.f, border_col, border_w,
      disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click)),
      [&]() {
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = 14.f;
        bf.lineHeight = 20.f;
        bf.weight = font_weight;
        const std::wstring lbl(label);
        el::ui::PaintBoxProps pb;
        pb.measure = [lbl, bf](const el::Constraints&) -> el::Size {
          return {std::ceil(el::measureText(lbl, bf, el::kInfinity, false).w), bf.lineHeight};
        };
        pb.paint = [lbl, bf, fg_col](el::Canvas& cv, const el::Rect& r) {
          el::paintText(cv, lbl, bf, r, fg_col, el::Align::Center, false, true);
        };
        el::ui::PaintBox(pb);
      },
      active_bg,
      !disabled,
      disabled);
}

// 风险确认弹窗关闭淡出期间的内容快照，防止退场动效中标题、正文与按钮文本闪空塌缩
struct RiskConfirmSnapshot {
  bool valid = false;
  std::wstring title;
  std::wstring body;
  std::wstring acknowledge_label;
  std::wstring cancel_label;
  std::wstring confirm_label;
};

}  // namespace

void renderRiskConfirmModal(const RiskConfirmModalProps& props,
                            const DshPalette& pal,
                            el::ui::MemoCallSite site) {
  el::ui::Key(site.id ^ 0x5249534B00000000ULL, [&]() {
    auto acknowledged = el::ui::UseState<bool>(false);
    auto was_open = el::ui::UseState<bool>(false);
    auto ack_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto cached = el::ui::UseState<RiskConfirmSnapshot>(RiskConfirmSnapshot{});

    // 仅在弹窗由关转开时重置确认勾选态；关闭下降沿保留快照与勾选态以完整参与退场淡出
    const bool just_opened = props.open && !was_open.peek();
    if (just_opened) {
      was_open.mutate() = true;
      acknowledged.mutate() = false;
    } else if (!props.open && was_open.peek()) {
      was_open.mutate() = false;
    }

    if (props.open) {
      cached.mutate() = RiskConfirmSnapshot{
          true, props.title, props.body, props.acknowledge_label, props.cancel_label, props.confirm_label};
    }

    const RiskConfirmSnapshot& snap = cached.peek();
    const bool has_snap = props.open || snap.valid;
    const bool open = props.open;
    const bool is_ack = acknowledged.get();
    const bool busy = props.busy;
    const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 900.f;
    const float max_dialog_h = std::min(win_h * 0.8f, 720.f);

    el::ui::DialogProps dp;
    dp.title = has_snap ? std::wstring_view(snap.title) : std::wstring_view{};
    dp.width = 440.f;
    dp.maxBodyHeight = std::max(140.f, max_dialog_h - 128.f);
    dp.titleWeight = 500;
    dp.closeOnEsc = true;
    dp.closeOnClickModal = !busy;
    dp.showClose = !busy;
    dp.autoFocus = true;
    dp.beforeClose = [busy]() { return !busy; };
    dp.onClose = props.on_cancel;
    dp.titleContent = [&]() {
      if (!has_snap) return;
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Start), [&]() {
        el::ui::Box(el::Mod().margin(el::Edges{0.f, 3.f, 0.f, 0.f}), [&]() {
          renderDshIcon(DshIcon::WarningTriangle, 18.f, pal.warning);
        });
        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
        tf.size = 16.f;
        tf.lineHeight = 24.f;
        tf.weight = 500;
        el::ui::TextProps tp{snap.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &tf;
        tp.wrap = true;
        el::ui::Text(tp, el::Mod().growWeight(1.f));
      });
    };

    el::ui::Dialog(
        dp,
        [&]() {
          if (!has_snap) return;
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(16.f), [&]() {
            if (!snap.body.empty()) {
              el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
              bf.size = 14.f;
              bf.lineHeight = 22.f;
              bf.weight = 400;
              el::ui::TextProps bp{snap.body, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              bp.fontSpec = &bf;
              bp.wrap = true;
              el::ui::Text(bp, el::Mod().fillMaxWidth());
            }

            ack_ref.mutate() = renderAcknowledgeRow(
                pal, snap.acknowledge_label, is_ack, busy,
                [acknowledged, open](bool next) mutable {
                  if (!open) return;
                  acknowledged.set(next);
                });
          });
        },
        open,
        [&]() {
          if (!has_snap) return;
          renderModalActionBtn(
              snap.cancel_label, 72.f, 400, pal.text_primary,
              el::Color(0u), pal.bg_hover, pal.bg_active, pal.border_card, 0.5f,
              busy, [open, cb = props.on_cancel]() {
                if (!open) return;
                if (cb) cb();
              });

          renderModalActionBtn(
              snap.confirm_label, 136.f, 500, pal.btn_primary_fg,
              pal.btn_primary_fill, pal.btn_primary_hover,
              pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f),
              el::Color(0u), 0.f,
              busy || !is_ack, [open, cb = props.on_confirm]() {
                if (!open) return;
                if (cb) cb();
              });
        });

    // 弹窗打开后自动将初始焦点落至风险确认勾选框（对齐原版 modalAutofocus）
    if (just_opened) {
      el::postDelayed(0.0, [ack_ref]() {
        if (ack_ref.valid() && ack_ref.peek().valid()) {
          el::requestFocus(ack_ref.peek(), false);
        }
      });
    }
  });
}

}  // namespace dsh::ui
