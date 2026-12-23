#include "ui/views/chat/chat_center_view_width_handles.h"

namespace dsh::ui {

void renderChatCenterWidthHandles(const std::shared_ptr<AppController>& ctrl,
                                   const DshPalette& pal,
                                   const std::shared_ptr<chat_center_detail::ChatVlHandle>& chat_vl,
                                   float pane_w,
                                   float content_w,
                                   float panel_end_inset) {
  const float side_x = std::max(0.f, (pane_w - panel_end_inset - content_w) * 0.5f);
  struct WidthDragState {
    bool dragging = false;
    bool moved = false;
    bool right_side = false;
    float start_x = 0.f;
    float start_w = 0.f;
    float start_saved_w = 0.f;
    float start_scale = 2.f;
    float live_w = 0.f;
    float pointer_y = -1.f;
    int64_t last_click_ms = 0;
  };
  auto wdrag = el::ui::UseMemo<std::shared_ptr<WidthDragState>>(
      1u, []() { return std::make_shared<WidthDragState>(); });
  auto handleDragMoveOrUp = [ctrl, wdrag, pane_w](el::Event& ev) -> bool {
    if (ev.type == el::EventType::PointerMove && wdrag->dragging) {
      const float dx = ev.windowPos.x - wdrag->start_x;
      if (std::abs(dx) > 1.f) wdrag->moved = true;
      // 按起手时是否处于停靠让位态锁定缩放比例（1x / 2x），防止跨阈值拖拽宽度跳变
      const float delta = wdrag->right_side ? (dx * wdrag->start_scale) : (-dx * wdrag->start_scale);
      const float max_w = std::max(640.f, pane_w - 176.f);
      wdrag->live_w = std::clamp(wdrag->start_w + delta, 640.f, max_w);
      wdrag->pointer_y = ev.pos.y;
      ctrl->setChatContentWidth(wdrag->live_w, false);
      ev.stop();
      return true;
    }
    if (ev.type == el::EventType::PointerUp && wdrag->dragging) {
      wdrag->dragging = false;
      // 窗口失焦或异常取消拖拽时引擎会合成哨兵坐标（< -1e5），恢复拖拽前宽度且不落盘
      if (ev.windowPos.x < -1e5f) {
        ctrl->setChatContentWidth(wdrag->start_saved_w, false);
      } else if (wdrag->moved && wdrag->live_w > 0.f) {
        ctrl->setChatContentWidth(wdrag->live_w, true);
      }
      wdrag->moved = false;
      ev.stop();
      return true;
    }
    return false;
  };
  // 左右调宽手柄各自按本侧留白独立计算宽度与显隐
  // 停靠面板让位期间即使左侧留白 <= 48px 隐藏左手柄，右手柄仍以 10px 保留在正文与面板之间
  const float left_handle_w = std::clamp((pane_w - panel_end_inset - content_w) * 0.5f - 48.f, 0.f, 10.f);
  const float right_handle_w = std::clamp((pane_w + panel_end_inset - content_w) * 0.5f - 48.f, 0.f, 10.f);
  auto renderResizeStrip = [&](bool is_right, float strip_w) {
    auto grip_live = el::ui::UseMemo<std::shared_ptr<WidthGripLiveState>>(
        is_right ? 0x574752u : 0x57474Cu,
        []() { return std::make_shared<WidthGripLiveState>(); });
    const float eff_w = std::max(1.f, strip_w);
    const float left_pad = is_right ? std::min(pane_w - eff_w, side_x + content_w + 24.f)
                                    : std::max(0.f, side_x - 24.f - eff_w);
    el::EmitSpec strip_wrap;
    strip_wrap.kind = el::ComponentKind::Box;
    strip_wrap.layout = el::LayoutKind::Stack;
    strip_wrap.hitTestable = false;
    strip_wrap.inert = false;
    el::Emit(
        strip_wrap,
        el::Mod()
            .fillMaxSize()
            .padding(left_pad, 0.f, 0.f, 0.f)
            .alignItems(el::Align::Start)
            .justifyContent(el::Justify::Start),
        [&]() {
          auto gvis = std::make_shared<WidthGripVisual>();
          gvis->grip_color = pal.text_muted;
          gvis->live = grip_live;
          gvis->dragging_this = (wdrag->dragging && wdrag->right_side == is_right);
          gvis->drag_y = wdrag->pointer_y;

          el::EmitSpec grip_spec;
          grip_spec.kind = el::ComponentKind::PaintBox;
          grip_spec.layout = el::LayoutKind::Stack;
          grip_spec.visual = gvis;
          grip_spec.draw = drawWidthGrip;
          grip_spec.hitTestable = true;
          grip_spec.onEvent = [ctrl, chat_vl, wdrag, grip_live, is_right, content_w,
                               panel_end_inset, handleDragMoveOrUp](el::Event& ev) mutable {
            if (ev.type == el::EventType::Wheel && !ev.ctrl && ev.wheel != 0.f &&
                chat_vl->has_api && chat_vl->api.scrollBy) {
              chat_vl->api.scrollBy(-ev.wheel * 48.f);
              ev.stop();
              return true;
            }
            if (ev.type == el::EventType::PointerEnter) {
              grip_live->hovered = true;
              grip_live->hover_y = ev.pos.y;
              el::requestPaintRect(ev.bounds);
              return false;
            }
            if (ev.type == el::EventType::PointerLeave) {
              if (grip_live->hovered) {
                grip_live->hovered = false;
                el::requestPaintRect(ev.bounds);
              }
              return false;
            }
            if (ev.type == el::EventType::PointerMove && !wdrag->dragging && grip_live->hovered) {
              if (std::abs(ev.pos.y - grip_live->hover_y) >= 1.f) {
                grip_live->hover_y = ev.pos.y;
                el::requestPaintRect(ev.bounds);
              }
              return false;
            }
            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
              const int64_t now = nowEpochMs();
              if (now - wdrag->last_click_ms < 320) {
                ctrl->setChatContentWidth(0.f, true);
                wdrag->dragging = false;
                wdrag->moved = false;
                wdrag->live_w = 0.f;
                wdrag->last_click_ms = 0;
                ev.stop();
                return true;
              }
              wdrag->last_click_ms = now;
              wdrag->dragging = true;
              wdrag->moved = false;
              wdrag->right_side = is_right;
              wdrag->start_x = ev.windowPos.x;
              wdrag->start_w = content_w;
              wdrag->start_saved_w = ctrl->chatContentWidth();
              wdrag->start_scale = (panel_end_inset > 0.5f) ? 1.f : 2.f;
              wdrag->live_w = content_w;
              wdrag->pointer_y = ev.pos.y;
              el::requestCompose();
              ev.stop();
              return true;
            }
            return handleDragMoveOrUp(ev);
          };
          el::Emit(
              grip_spec,
              el::Mod().fixedWidth(eff_w).fillMaxHeight().cursorShape(el::CursorShape::SizeWE),
              [&]() {});
        });
  };
  el::ui::Key(0xD591u, [&]() {
    if (left_handle_w >= 1.f || (wdrag->dragging && !wdrag->right_side)) {
      renderResizeStrip(false, left_handle_w >= 1.f ? left_handle_w : 10.f);
    }
  });
  el::ui::Key(0xD592u, [&]() {
    if (right_handle_w >= 1.f || (wdrag->dragging && wdrag->right_side)) {
      renderResizeStrip(true, right_handle_w >= 1.f ? right_handle_w : 10.f);
    }
  });
  if (wdrag->dragging) {
    el::ui::Key(0xD593u, [&]() {
      el::ui::Stack(
          el::Mod().fillMaxSize().cursorShape(el::CursorShape::SizeWE),
          handleDragMoveOrUp,
          [&]() {});
    });
  }
}

}  // namespace dsh::ui
