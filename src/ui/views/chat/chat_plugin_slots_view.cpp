#include "ui/views/chat/chat_plugin_slots_view.h"

#include "base/utf.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1aSlot(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

}  // namespace

// 渲染外部插件贡献的会话顶栏标签条（支持横向滚轮滑动、右侧渐隐遮罩与尾部扩展按钮）
void renderChatPluginHeaderBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  auto store = ctrl->uiPluginHost().uiContributions();
  if (!store) return;
  const auto bars = store->listHeaderBars();
  if (bars.empty()) return;

  for (const auto& bar : bars) {
    if (bar.items.empty() && bar.trailing_actions.empty()) continue;
    el::ui::Key(fnv1aSlot("chat_hbar:" + bar.plugin_id), [&]() {
      auto scroll_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});

      el::ui::Column(el::Mod().fillMaxWidth().background(pal.bg_canvas), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(34.f)
                .padding(10.f, 0.f, 10.f, 0.f)
                .gapSize(6.f)
                .alignItems(el::Align::Center),
            [&]() {
              // 左侧横向可滚标签轨（将竖向滚轮映射为横向平移，避免宽列表挤压）
              el::ui::Stack(
                  el::Mod().growWeight(1.f).fillMaxHeight().clipContent(),
                  [scroll_ref](el::Event& ev) {
                    if (ev.type == el::EventType::Wheel && scroll_ref.peek().valid() && ev.wheel != 0.f) {
                      const float cur = el::nodeScrollOffset(scroll_ref.peek());
                      el::setScrollOffset(scroll_ref.peek(), std::max(0.f, cur - ev.wheel * 48.f));
                      el::requestCompose();
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    el::ui::ScrollProps hsp;
                    hsp.axis = el::Orientation::Horizontal;
                    hsp.showBar = false;
                    scroll_ref.mutate() = el::ui::Scroll(hsp, el::Mod().fillMaxSize(), [&]() {
                      el::ui::Row(
                          el::Mod().fillMaxHeight().gapSize(4.f).padding(0.f, 0.f, 20.f, 0.f).alignItems(el::Align::Center),
                          [&]() {
                            for (const auto& it : bar.items) {
                              el::ui::Key(fnv1aSlot("hb_it:" + bar.plugin_id + ":" + it.id), [&]() {
                                auto hovered = el::ui::UseState(false);
                                const bool hot = hovered.get();
                                const el::Color bg = it.active ? pal.bg_surface : (hot ? pal.bg_hover : el::Color(0u));
                                const el::Color brd = it.active ? pal.border_card : el::Color(0u);

                                auto emitTab = [&]() {
                                  const bool has_dot = (it.running || it.status == "idle" || !it.dot_color.empty());
                                  const float reserve = (has_dot ? 12.f : 0.f) + (!it.icon.empty() ? 18.f : 0.f) +
                                                        (!it.badge.empty() ? 48.f : 0.f) + (it.closable ? 23.f : 0.f);
                                  const float title_max_w = std::clamp(192.f - reserve, 72.f, 138.f);

                                  el::ui::Row(
                                      el::Mod()
                                          .fixedHeight(26.f)
                                          .maxSize(214.f, 26.f)
                                          .background(bg)
                                          .border(brd, it.active ? 1.f : 0.f)
                                          .radius(8.f)
                                          .padding(8.f, 0.f, it.closable ? 4.f : 8.f, 0.f)
                                          .gapSize(5.f)
                                          .alignItems(el::Align::Center)
                                          .cursorShape(el::CursorShape::Hand),
                                      [ctrl, pid = bar.plugin_id, tid = it.id, closable = it.closable, hovered](el::Event& ev) mutable {
                                        if (ev.type == el::EventType::PointerEnter) hovered.set(true);
                                        else if (ev.type == el::EventType::PointerLeave) hovered.set(false);
                                        else if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                          ctrl->uiPluginHost().dispatchSlotAction(pid, "chat.header_bar", "tab_click",
                                                                                  {{"id", tid}});
                                          return true;
                                        } else if (closable && ev.type == el::EventType::PointerDown && ev.button == 1) {
                                          ctrl->uiPluginHost().dispatchSlotAction(pid, "chat.header_bar", "tab_close",
                                                                                  {{"id", tid}});
                                          return true;
                                        }
                                        return false;
                                      },
                                      [&]() {
                                        if (has_dot) {
                                          el::Color dcol = it.running ? pal.accent : pal.text_muted;
                                          if (!it.dot_color.empty()) {
                                            dcol = parseHexColorOr(it.dot_color, dcol);
                                          }
                                          const bool filled = it.running || !it.dot_color.empty();
                                          el::ui::Box(el::Mod()
                                                          .fixedWidth(6.5f)
                                                          .fixedHeight(6.5f)
                                                          .radius(3.25f)
                                                          .background(filled ? dcol : el::Color(0u))
                                                          .border(filled ? el::Color(0u) : pal.text_muted,
                                                                  filled ? 0.f : 1.1f));
                                        }
                                        if (!it.icon.empty()) {
                                          renderPluginSemanticIcon(it.icon, 13.f,
                                                                   it.active ? pal.accent : pal.text_secondary);
                                        }
                                        // 持有宽字符串生命周期，避免 TextProps::content (wstring_view) 悬垂
                                        const std::wstring title_w = utf::utf8ToWide(it.title);
                                        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                                        tf.size = 12.5f;
                                        tf.weight = it.active ? 500 : 400;
                                        el::ui::TextProps tp{title_w, el::Tk::kFontBase,
                                                             it.active ? el::Tk::kColorTextPrimary
                                                                       : el::Tk::kColorTextSecondary};
                                        tp.fontSpec = &tf;
                                        tp.maxLines = 1;
                                        tp.ellipsis = true;
                                        tp.wrap = false;
                                        el::ui::Text(tp, el::Mod().maxSize(title_max_w, 20.f));

                                        if (!it.badge.empty()) {
                                          const std::wstring badge_w = utf::utf8ToWide(it.badge);
                                          el::ui::Box(
                                              el::Mod()
                                                  .padding(5.f, 0.f)
                                                  .fixedHeight(16.f)
                                                  .background(pal.accent_soft)
                                                  .radius(6.f)
                                                  .alignItems(el::Align::Center)
                                                  .justifyContent(el::Justify::Center),
                                              [&]() {
                                                el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                                                bf.size = 10.5f;
                                                bf.weight = 600;
                                                el::ui::TextProps bp{badge_w, el::Tk::kFontBase, el::Tk::kColorPrimary};
                                                bp.fontSpec = &bf;
                                                bp.maxLines = 1;
                                                bp.wrap = false;
                                                el::ui::Text(bp);
                                              });
                                        }

                                        // 可关闭标签常驻预留 18px 关闭槽，防止悬停时整条标签栏横向抖动
                                        if (it.closable) {
                                          if (it.active || hot) {
                                            renderRowInlineIconBtn(
                                                18.f, DshIcon::WinClose, 10.f, pal.text_muted, pal.text_primary,
                                                [ctrl, pid = bar.plugin_id, tid = it.id]() {
                                                  ctrl->uiPluginHost().dispatchSlotAction(pid, "chat.header_bar",
                                                                                          "tab_close", {{"id", tid}});
                                                });
                                          } else {
                                            el::ui::Box(el::Mod().fixedWidth(18.f).fixedHeight(18.f));
                                          }
                                        }
                                      });
                                };

                                if (!it.tooltip.empty()) {
                                  renderDshTooltip(utf::utf8ToWide(it.tooltip), el::Placement::BelowCenter, emitTab, {}, 450);
                                } else {
                                  emitTab();
                                }
                              });
                            }
                          });
                    });

                    // 右侧 18px 水平渐隐遮罩提示横向可滚动（不阻断命中）
                    el::ui::PaintBoxProps mask;
                    mask.paint = [c0 = pal.bg_canvas.withAlpha(0.f), c1 = pal.bg_canvas](el::Canvas& cv,
                                                                                         const el::Rect& r) {
                      const float w = std::min(18.f, r.w);
                      const el::Rect fr{r.right() - w, r.y, w, r.h};
                      cv.fillRectGradient(fr, el::LinearGradient::horizontal(fr, c0, c1));
                    };
                    el::ui::PaintBox(mask, el::Mod().fillMaxSize());
                  });

              // 右侧固定尾部操作按钮（如新建标签 / 清空等）
              if (!bar.trailing_actions.empty()) {
                el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                  for (const auto& act : bar.trailing_actions) {
                    el::ui::Key(fnv1aSlot("hb_act:" + bar.plugin_id + ":" + act.id), [&]() {
                      auto emitBtn = [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod()
                                .fixedHeight(24.f)
                                .minSize(24.f, 24.f)
                                .padding(act.label.empty() ? 5.f : 8.f, 0.f)
                                .gapSize(4.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            el::Color(0u), pal.bg_hover, 7.f, el::Color(0u), 0.f,
                            [ctrl, pid = bar.plugin_id, aid = act.id](el::Event& ev) {
                              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                ctrl->uiPluginHost().dispatchSlotAction(pid, "chat.header_bar", "trailing_action",
                                                                        {{"id", aid}});
                                return true;
                              }
                              return false;
                            },
                            [&]() {
                              if (!act.icon.empty()) renderPluginSemanticIcon(act.icon, 13.f, pal.text_secondary);
                              if (!act.label.empty()) {
                                const std::wstring act_lbl_w = utf::utf8ToWide(act.label);
                                el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
                                af.size = 12.f;
                                el::ui::TextProps ap{act_lbl_w, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                                ap.fontSpec = &af;
                                ap.maxLines = 1;
                                ap.wrap = false;
                                el::ui::Text(ap);
                              }
                            });
                      };
                      if (!act.tooltip.empty()) {
                        renderDshTooltip(utf::utf8ToWide(act.tooltip), el::Placement::BelowEnd, emitBtn, {}, 400);
                      } else {
                        emitBtn();
                      }
                    });
                  }
                });
              }
            });
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
      });
    });
  }
}

// 渲染聊天区右上角悬浮可折叠状态卡（多插件按 gap=8px 垂直堆叠，空白区完全点击穿透）
void renderChatPluginCornerOverlays(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    float panel_end_inset) {
  auto store = ctrl->uiPluginHost().uiContributions();
  if (!store) return;
  const auto overlays = store->listCornerOverlays();
  if (overlays.empty()) return;

  auto collapse_overrides = el::ui::UseMemo<std::shared_ptr<std::unordered_map<std::string, bool>>>(
      0x434F524Eu, []() { return std::make_shared<std::unordered_map<std::string, bool>>(); });

  el::EmitSpec wrap;
  wrap.kind = el::ComponentKind::Box;
  wrap.layout = el::LayoutKind::Row;
  wrap.hitTestable = false;

  el::Emit(
      wrap,
      el::Mod()
          .fillMaxSize()
          .padding(0.f, 10.f, 14.f + panel_end_inset, 0.f)
          .justifyContent(el::Justify::End)
          .alignItems(el::Align::Start),
      [&]() {
        el::EmitSpec col_spec;
        col_spec.kind = el::ComponentKind::Box;
        col_spec.layout = el::LayoutKind::Column;
        col_spec.hitTestable = false;

        el::Emit(col_spec, el::Mod().gapSize(8.f).alignItems(el::Align::End), [&]() {
          bool any_expanded_default = false;
          for (const auto& ov : overlays) {
            const std::string key = ov.plugin_id + ":" + ov.overlay_id;
            bool collapsed = ov.collapsed;
            if (auto it = collapse_overrides->find(key); it != collapse_overrides->end()) {
              collapsed = it->second;
            } else {
              // 多张卡片并存时默认至多展开 1 张，防止大面积遮挡聊天正文
              if (!collapsed) {
                if (any_expanded_default) collapsed = true;
                else any_expanded_default = true;
              }
            }

            el::ui::Key(fnv1aSlot("cov:" + key), [&]() {
              el::ui::Column(
                  el::Mod()
                      .fixedWidth(collapsed ? 220.f : 276.f)
                      .maxSize(276.f, 320.f)
                      .background(pal.bg_elevated)
                      .border(pal.border_card, 1.f)
                      .radius(12.f)
                      .padding(10.f, 8.f)
                      .gapSize(6.f),
                  [](el::Event& ev) {
                    if (ev.type == el::EventType::PointerDown) {
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    // 标题栏：图标 + 标题 + 计数徽标 + 折叠切换
                    el::ui::Row(
                        el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                        [collapse_overrides, key, collapsed](el::Event& ev) {
                          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                            (*collapse_overrides)[key] = !collapsed;
                            el::requestCompose();
                            ev.stop();
                            return true;
                          }
                          return false;
                        },
                        [&]() {
                          renderPluginSemanticIcon(ov.icon.empty() ? "grid" : ov.icon, 13.5f, pal.accent);
                          const std::wstring ov_title_w = utf::utf8ToWide(ov.title);
                          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                          tf.size = 12.5f;
                          tf.weight = 600;
                          el::ui::TextProps tp{ov_title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                          tp.fontSpec = &tf;
                          tp.maxLines = 1;
                          tp.ellipsis = true;
                          el::ui::Text(tp, el::Mod().growWeight(1.f));

                          if (!ov.badge.empty()) {
                            const std::wstring ov_badge_w = utf::utf8ToWide(ov.badge);
                            el::ui::Box(
                                el::Mod()
                                    .padding(5.f, 1.f)
                                    .background(pal.accent_soft)
                                    .radius(6.f)
                                    .alignItems(el::Align::Center),
                                [&]() {
                                  el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                                  bf.size = 11.f;
                                  bf.weight = 600;
                                  el::ui::TextProps bp{ov_badge_w, el::Tk::kFontBase, el::Tk::kColorPrimary};
                                  bp.fontSpec = &bf;
                                  bp.maxLines = 1;
                                  bp.wrap = false;
                                  el::ui::Text(bp);
                                });
                          }
                          renderDshIcon(collapsed ? DshIcon::ChevronDown : DshIcon::ChevronUp, 12.f, pal.text_muted);
                        });

                    if (!collapsed) {
                      if (!ov.summary.empty()) {
                        const std::wstring sum_w = utf::utf8ToWide(ov.summary);
                        el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                        sf.size = 11.5f;
                        el::ui::TextProps sp{sum_w, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        sp.fontSpec = &sf;
                        sp.maxLines = 2;
                        sp.ellipsis = true;
                        el::ui::Text(sp, el::Mod().fillMaxWidth());
                      }

                      if (!ov.items.empty()) {
                        el::ui::ScrollProps sp;
                        sp.showBar = true;
                        el::ui::Scroll(sp, el::Mod().fillMaxWidth().maxSize(256.f, 180.f), [&]() {
                          el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                            for (const auto& item : ov.items) {
                              el::ui::Key(fnv1aSlot("covi:" + key + ":" + item.id), [&]() {
                                el::Color dot_col = pal.text_muted;
                                if (item.status == "in_progress") dot_col = pal.accent;
                                else if (item.status == "done") dot_col = pal.success;
                                else if (item.status == "failed") dot_col = pal.danger;

                                renderHoverSurface(
                                    el::LayoutKind::Row,
                                    el::Mod()
                                        .fillMaxWidth()
                                        .padding(6.f, 4.f)
                                        .gapSize(6.f)
                                        .alignItems(el::Align::Center)
                                        .cursorShape(el::CursorShape::Hand),
                                    el::Color(0u), pal.bg_hover, 7.f, el::Color(0u), 0.f,
                                    [ctrl, pid = ov.plugin_id, oid = ov.overlay_id, iid = item.id](el::Event& ev) {
                                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                        ctrl->uiPluginHost().dispatchSlotAction(pid, "chat.corner_overlay",
                                                                                "item_click",
                                                                                {{"overlayId", oid}, {"itemId", iid}});
                                        ev.stop();
                                        return true;
                                      }
                                      return false;
                                    },
                                    [&]() {
                                      el::ui::Box(el::Mod().fixedWidth(7.f).fixedHeight(7.f).background(dot_col).radius(3.5f));
                                      const std::wstring item_w = utf::utf8ToWide(item.text);
                                      el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                                      lf.size = 12.f;
                                      el::ui::TextProps lp{item_w, el::Tk::kFontBase,
                                                           item.status == "done" ? el::Tk::kColorTextPlaceholder
                                                                                 : el::Tk::kColorTextPrimary};
                                      lp.fontSpec = &lf;
                                      lp.maxLines = 2;
                                      lp.ellipsis = true;
                                      el::ui::Text(lp, el::Mod().growWeight(1.f));
                                    });
                              });
                            }
                          });
                        });
                      }

                      if (!ov.actions.empty()) {
                        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).justifyContent(el::Justify::End), [&]() {
                          for (const auto& act : ov.actions) {
                            const std::wstring act_w = utf::utf8ToWide(act.label.empty() ? act.id : act.label);
                            el::ui::ButtonProps bp;
                            bp.label = act_w;
                            bp.size = el::ControlSize::Sm;
                            bp.onClick = [ctrl, pid = ov.plugin_id, oid = ov.overlay_id, aid = act.id]() {
                              ctrl->uiPluginHost().dispatchSlotAction(pid, "chat.corner_overlay", "action_click",
                                                                      {{"overlayId", oid}, {"actionId", aid}});
                            };
                            el::ui::Button(bp);
                          }
                        });
                      }
                    }
                  });
            });
          }
        });
      });
}

}  // namespace dsh::ui
