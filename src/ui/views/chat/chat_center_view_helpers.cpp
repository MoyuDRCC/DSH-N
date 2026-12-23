#include "ui/views/chat/chat_center_view_internal.h"

namespace dsh::ui {

void renderSendErrorBanner(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto* notice = ctrl->activeSendErrorNotice();
  if (!notice) return;
  const el::Color tone = notice->danger ? pal.danger : pal.warning;
  const bool can_retry =
      !ctrl->isAgentRunning() && (!ctrl->composerDraft().empty() || !ctrl->pendingAttachments().empty());
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .background(tone.withAlpha(notice->danger ? 0.08f : 0.10f))
          .border(tone.withAlpha(notice->danger ? 0.28f : 0.34f), 1.f)
          .radius(12.f)
          .padding(12.f, 8.f)
          .margin(el::Edges(0.f, 0.f, 0.f, 4.f))
          .gapSize(10.f)
          .alignItems(el::Align::Center),
      [](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          ev.stop();
          return true;
        }
        return false;
      },
      [&]() {
        renderDshIcon(DshIcon::InfoCircle, 16.f, tone);
        el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 13.f;
          tf.weight = 500;
          el::ui::TextProps tp{notice->title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          tp.fontSpec = &tf;
          tp.maxLines = 2;
          tp.ellipsis = true;
          el::ui::Text(tp);

          if (!notice->detail.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 11.5f;
            el::ui::TextProps dp{notice->detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            dp.maxLines = 2;
            dp.ellipsis = true;
            el::ui::Text(dp);
          }
        });
        if (can_retry) {
          el::ui::ButtonProps rb;
          rb.label = ctrl->tr(L"重试", L"Retry");
          rb.size = el::ControlSize::Sm;
          rb.onClick = [ctrl]() { ctrl->sendPrompt(); };
          el::ui::Button(rb);
        }
        renderSmallIconBtn(
            24.f,
            [&]() { renderDshIcon(DshIcon::WinClose, 12.f, pal.text_tertiary); },
            [ctrl]() { ctrl->dismissActiveSendErrorNotice(); });
      });
}

namespace chat_center_detail {

void renderChatCenterToBottom(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const std::shared_ptr<ChatVlHandle>& chat_vl,
                              bool at_bottom,
                              float pane_w,
                              float content_w,
                              float panel_end_inset) {
            // 悬浮「回到底部」圆形按钮（仅当实际可滚动且距底超过 25px 时显现，避免短列表误显）
            const bool show_to_bottom = ctrl->hasLaterTurns() || (
                !at_bottom &&
                (!chat_vl->has_api || !chat_vl->api.maxScroll || !chat_vl->api.currentOffset ||
                 (chat_vl->api.maxScroll() - chat_vl->api.currentOffset()) > 25.f));
            const float right_pad = std::max(32.f + panel_end_inset, (pane_w - content_w + panel_end_inset) * 0.5f);
            el::EmitSpec to_bot_wrap;
            to_bot_wrap.kind = el::ComponentKind::Box;
            to_bot_wrap.layout = el::LayoutKind::Stack;
            to_bot_wrap.hitTestable = false;
            to_bot_wrap.inert = false;
            el::Emit(
                to_bot_wrap,
                el::Mod()
                    .fillMaxSize()
                    .padding(0.f, 0.f, right_pad, 16.f)
                    .justifyContent(el::Justify::End)
                    .alignItems(el::Align::End),
                [&]() {
                  renderPresenceFadeSlide(
                      show_to_bottom, 8.f, el::Mod(),
                      [&]() {
                        auto vis = std::make_shared<ToBottomBtnVisual>();
                        vis->bg_rest = pal.bg_elevated;
                        vis->bg_hover = pal.bg_elevated_btn_hover;
                        vis->stroke = pal.border_card;
                        vis->shadow = ctrl->isDarkTheme() ? el::Color(0x40000000u) : el::Color(0x160F1115u);

                        el::EmitSpec spec;
                        spec.kind = el::ComponentKind::Box;
                        spec.layout = el::LayoutKind::Row;
                        spec.visual = vis;
                        spec.draw = drawToBottomBtn;
                        spec.interactionPaint = el::InteractionPaintPolicy::Animated;
                        spec.hitTestable = true;
                        spec.onEvent = el::ui::makeClickHandler([ctrl, chat_vl]() {
                          if (ctrl->hasLaterTurns()) {
                            // 回到最新尾窗为异步重载，待尾窗落盘投影应用完成后再自动贴底滚动
                            ctrl->returnToLatestTurns();
                            return;
                          }
                          if (chat_vl->has_api) {
                            if (chat_vl->api.scrollToEndSmooth) chat_vl->api.scrollToEndSmooth(220);
                            else if (chat_vl->api.scrollToEnd) chat_vl->api.scrollToEnd();
                          }
                        });
                        el::Emit(
                            spec,
                            el::Mod()
                                .fixedWidth(34.f)
                                .fixedHeight(34.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            [&]() { renderVecIcon(L"chevron-down", 16.f, pal.text_primary); });
                      });
                });
}

void renderChatCenterComposer(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const std::shared_ptr<ChatVlHandle>& chat_vl,
                              float composer_w,
                              float panel_end_inset) {
        const bool has_inner_scroll_seat =
            ctrl->pendingApproval().has_value() || ctrl->pendingUserQuestion().has_value();
        el::ui::Column(
            el::Mod().fillMaxWidth().padding(16.f, 0.f, 16.f + panel_end_inset, 4.f).gapSize(4.f),
            [chat_vl, has_inner_scroll_seat](el::Event& ev) {
              if (!has_inner_scroll_seat && ev.type == el::EventType::Wheel && !ev.shift && !ev.ctrl &&
                  ev.wheel != 0.f && chat_vl->has_api && chat_vl->api.scrollBy) {
                chat_vl->api.scrollBy(-ev.wheel * 48.f);
                ev.stop();
                return true;
              }
              return false;
            },
            [&]() {
              el::ui::Scope([&]() {
                const float effective_composer_w =
                    std::min(composer_w, std::max(280.f, resolveCenterPaneWidth(ctrl) - 32.f - panel_end_inset));
                renderCenteredColumn(ctrl, composer_w, 32.f, 4.f, [&]() {
                  renderSendErrorBanner(ctrl, pal);
                  // React 座位 conversation.input.overlay（无条目时不占位）
                  if (ctrl->uiPluginHost().seatHasEntries("conversation.input.overlay")) {
                    if (auto seat = ctrl->uiPluginHost().seatSurface("conversation.input.overlay")) {
                      seat->bindToCurrentWindow();
                      el::ui::Key(0x53494F56u, [seat]() {
                        el::ui::NativeWebViewProps wp;
                        wp.controller = seat->controller();
                        wp.visible = true;
                        wp.showToolbar = false;
                        wp.devTools = true;
                        wp.airspaceAutoHide = true;
                        el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(36.f));
                      });
                    }
                  }
                  renderComposerCard(ctrl, pal, effective_composer_w, false);
                  renderComposerStatusDock(ctrl, pal);
                });
              });
            });
}

}  // namespace chat_center_detail

}  // namespace dsh::ui
