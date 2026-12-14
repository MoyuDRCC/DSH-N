#include "ui/views/chat/composer_session_drop.h"

#include "ui/widgets/view_common.h"

#include <memory>
#include <string>

namespace dsh::ui {

namespace {

// 输入框会话投递区绘制：quiet 态柔和虚线框，hover 态抬升实线品牌框（对齐 DropZone.module.css）
struct ComposerSessionDropVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  el::Color shadow;
  float radius = 28.f;
  bool raised = false;
};

void drawComposerSessionDrop(const void* vp, el::Canvas& c) {
  const auto& v = *static_cast<const ComposerSessionDropVisual*>(vp);
  if (v.raised) {
    c.drawShadow(v.bounds, v.radius, 20.f, 0.f, 4.f, v.shadow, false);
  }
  c.fillRoundRect(v.bounds, v.radius, v.bg);
  if (v.raised) {
    c.strokeRoundRect(v.bounds, v.radius, v.border, 1.5f);
  } else {
    c.strokeRoundRectDashed(v.bounds, el::Corners(v.radius), v.border, 1.5f, 6.f, 4.f);
  }
}

}  // namespace

void renderComposerSessionDropOverlay(const std::shared_ptr<AppController>& ctrl,
                                      const DshPalette& pal,
                                      bool can_accept_drop) {
  if (!ctrl) return;
  const el::DragPayload* active_drag = el::activeDragPayload();
  const bool valid_session_drag =
      can_accept_drop && active_drag && active_drag->mimeType == "application/x-dsh-session" &&
      active_drag->data != nullptr;

  if (!valid_session_drag) {
    if (ctrl->isComposerDropHovered()) ctrl->setComposerDropHovered(false);
    return;
  }

  const std::string drag_sid = *static_cast<const std::string*>(active_drag->data.get());
  if (drag_sid.empty() || drag_sid == ctrl->activeSessionId()) {
    if (ctrl->isComposerDropHovered()) ctrl->setComposerDropHovered(false);
    return;
  }

  el::ui::Key(0xD52F01u, [&]() {
    auto hovered = el::ui::UseState(false);
    const bool raised = hovered.get();
    if (ctrl->isComposerDropHovered() != raised) {
      ctrl->setComposerDropHovered(raised);
    }

    auto vis = std::make_shared<ComposerSessionDropVisual>();
    vis->bg = raised ? pal.bg_elevated.mix(pal.accent, 0.14f).withAlpha(0.95f)
                     : pal.bg_elevated.mix(pal.accent, 0.06f).withAlpha(0.90f);
    vis->border = raised ? pal.accent : pal.accent.withAlpha(0.55f);
    vis->shadow = pal.accent.withAlpha(0.22f);
    vis->radius = 28.f;
    vis->raised = raised;

    el::EmitSpec spec;
    spec.kind = el::ComponentKind::Box;
    spec.layout = el::LayoutKind::Row;
    spec.visual = vis;
    spec.draw = drawComposerSessionDrop;
    spec.hitTestable = true;
    spec.onEvent = [ctrl, drag_sid, hovered](el::Event& ev) mutable -> bool {
      // 对齐 elcpp 拖放管线：isDragging() 期间仅派发 DragEnter / DragOver / DragLeave / Drop
      if (ev.type == el::EventType::DragEnter || ev.type == el::EventType::DragOver) {
        if (!hovered.peek()) hovered.set(true);
        if (!ctrl->isComposerDropHovered()) ctrl->setComposerDropHovered(true);
        ev.dropEffect = el::DropEffect::Copy;
        ev.stop();
        return true;
      }
      if (ev.type == el::EventType::DragLeave) {
        hovered.set(false);
        ctrl->setComposerDropHovered(false);
        return true;
      }
      if (ev.type == el::EventType::Drop) {
        hovered.set(false);
        ctrl->setComposerDropHovered(false);
        ctrl->insertSessionReferenceAtCaret(drag_sid);
        ev.dropEffect = el::DropEffect::Copy;
        ev.stop();
        return true;
      }
      return false;
    };

    el::Emit(
        spec,
        el::Mod()
            .fillMaxSize()
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center)
            .gapSize(8.f)
            .cursorShape(el::CursorShape::Hand),
        [&]() {
          renderDshIcon(DshIcon::QueueChat, 18.f, pal.accent);
          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 13.5f;
          tf.weight = raised ? 600 : 500;
          el::ui::TextProps tp{
              ctrl->tr(L"引用此对话", L"Reference this session"),
              el::Tk::kFontBase, el::Tk::kColorPrimary};
          tp.fontSpec = &tf;
          el::ui::Text(tp);
        });
  });
}

}  // namespace dsh::ui
