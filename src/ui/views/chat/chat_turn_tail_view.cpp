#include "ui/views/chat/chat_turn_tail_view.h"

#include "base/time_utils.h"
#include "agent/multi/tz_zoneinfo.h"
#include "base/utf.h"
#include "ui/views/schedules/schedule_format.h"
#include "plugin/services/action_cards_service.h"
#include "ui/surface/slot_surface.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/chat/chat_views.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

void emitTailText(std::wstring_view text, float size, el::TokenId color_tok, int weight = 400,
                  bool one_line = false, el::Modifier mod = {}) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.weight = weight;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  if (one_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

std::wstring formatTokensShort(int64_t tok) {
  if (tok < 1000) return std::to_wstring(tok);
  auto fmtScaled = [](int64_t val, int64_t unit, const wchar_t* suf) -> std::wstring {
    const double scaled = static_cast<double>(val) / static_cast<double>(unit);
    if (scaled >= 99.95) {
      return std::to_wstring(static_cast<int64_t>(std::llround(scaled))) + suf;
    }
    const int64_t tenths = static_cast<int64_t>(std::llround(scaled * 10.0));
    if (tenths % 10 == 0) return std::to_wstring(tenths / 10) + suf;
    return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10) + suf;
  };
  if (tok < 1'000'000) return fmtScaled(tok, 1000, L"K");
  return fmtScaled(tok, 1'000'000, L"M");
}

std::wstring findTurnAssistantReplyText(const std::vector<ChatDisplayItem>& items, int turn) {
  for (auto it = items.rbegin(); it != items.rend(); ++it) {
    if (it->turn == turn && it->kind == ChatDisplayItem::Kind::Assistant && !it->body.empty()) {
      return stripActionCardFencesForDisplay(it->body, false);
    }
  }
  return {};
}

// 从已投影的 tool_meta 提取计划文档（同时覆盖独立 exit_plan_mode 与 PTC run_code 产出的 planReview，且跳过失败调用）
struct ExtractedPlanDoc {
  uint64_t stable_id = 0;
  std::wstring title;
  std::wstring markdown;
};

std::vector<ExtractedPlanDoc> collectTurnPlanDocs(const std::shared_ptr<AppController>& ctrl, int turn) {
  std::vector<ExtractedPlanDoc> out;
  for (const auto& it : ctrl->activeItems()) {
    if (it.turn != turn || it.kind != ChatDisplayItem::Kind::ToolCall || it.is_error) continue;
    if (!it.tool_has_plan_review || !it.hasToolMeta()) continue;
    const nlohmann::json meta = it.parseToolMeta();

    const nlohmann::json* plan_obj = nullptr;
    if (meta.contains("planReview") && meta["planReview"].is_object()) {
      plan_obj = &meta["planReview"];
    } else if (it.tool_card_type == "plan_review") {
      plan_obj = &meta;
    }
    if (!plan_obj) continue;

    std::string raw_md = plan_obj->value("plan", plan_obj->value("content", std::string{}));
    if (raw_md.empty()) continue;

    std::string raw_title = plan_obj->value("title", std::string{});
    ExtractedPlanDoc doc;
    doc.stable_id = it.stable_id;
    doc.title = raw_title.empty() ? std::wstring(ctrl->tr(L"实施方案", L"Implementation plan"))
                                  : utf::utf8ToWide(raw_title);
    doc.markdown = utf::utf8ToWide(raw_md);
    out.push_back(std::move(doc));
  }
  return out;
}

}  // namespace

void renderTurnTailItem(const std::shared_ptr<AppController>& ctrl,
                        const ChatDisplayItem& item,
                        const DshPalette& pal,
                        float body_fs,
                        float content_w) {
  const float delta = body_fs - 14.f;
  const float btn_sz = 28.f + delta;
  const float ic_sz = 16.f + delta;
  auto tail_hover = el::ui::UseState(false);
  auto usage_open = el::ui::UseState(false);
  auto branch_tip_open = el::ui::UseState(false);
  const auto stream_ctx = el::ui::UseContext<ChatStreamRefContext>();

  const bool hot = tail_hover.get() || usage_open.get() || branch_tip_open.get();
  const float row_target_alpha = (item.is_final_turn || hot) ? 1.f : 0.f;

  el::ui::Column(
      el::Mod().fillMaxWidth().gapSize(16.f),
      [tail_hover](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) tail_hover.set(true);
        else if (ev.type == el::EventType::PointerLeave) tail_hover.set(false);
        return false;
      },
      [&]() {
        el::ui::Key(0xC7A1u, [&]() {
          if (ctrl->config().show_code_work_view && !item.changed_files.empty()) {
            renderTurnChangedFilesCard(ctrl, item.turn, item.changed_files, pal);
          }
        });
        el::ui::Key(0xC7A2u, [&]() {
          if (!item.deliverables.empty()) {
            renderTurnDeliverablesGrid(ctrl, item.deliverables, pal);
          }
        });

        // 对齐原版 ScheduleTurnCard：关联实时任务状态，已删除显示禁用态，存活点击在右侧 Dock 打开
        const bool en_tail = ctrl->isEnglish();
        const std::string sys_tz_tail = agent::detectSystemIanaTimeZone();
        for (size_t si = 0; si < item.created_schedules.size(); ++si) {
          const auto& sc = item.created_schedules[si];
          el::ui::Key(0xC7A28000ULL + si, [&]() {
            const std::string tid = sc.value("id", std::string{});
            const ScheduledItemView* live = tid.empty() ? nullptr : ctrl->findScheduledItem(tid);
            const bool deleted = (!tid.empty() && live == nullptr);
            const std::wstring name =
                live ? (!live->title.empty() ? live->title : live->prompt)
                     : utf::utf8ToWide(sc.value("title", sc.value("name", std::string{"Schedule"})));
            std::wstring freq;
            if (deleted) {
              freq = std::wstring(ctrl->tr(L"已删除", L"Deleted"));
            } else if (live) {
              freq = formatScheduleFrequency(*live, en_tail, sys_tz_tail, true);
            } else {
              freq = formatScheduleFrequencyFromJson(sc, en_tail, sys_tz_tail);
            }
            if (freq.empty()) {
              freq = std::wstring(ctrl->tr(L"定时任务已创建", L"Scheduled task created"));
            }

            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(60.f)
                    .padding(10.f, 10.f, 14.f, 10.f)
                    .gapSize(12.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(deleted ? el::CursorShape::Arrow : el::CursorShape::Hand)
                    .opacity(deleted ? 0.55f : 1.f),
                pal.bg_card_fill, deleted ? pal.bg_card_fill : pal.bg_card_fill_hover,
                16.f, pal.border_l1, 0.5f,
                deleted ? el::EventFn{}
                        : el::ui::makeActivatableHandler([ctrl, tid]() {
                            if (!tid.empty()) ctrl->openScheduleTaskInDock(tid);
                            else ctrl->setActivePage(MainPage::Schedules);
                          }),
                [&]() {
                  el::ui::Box(
                      el::Mod()
                          .fixedWidth(40.f)
                          .fixedHeight(40.f)
                          .radius(10.f)
                          .background(pal.bg_card_tile)
                          .border(pal.border_l1, 0.5f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center),
                      [&]() { renderDshIcon(DshIcon::CalendarClock, 18.f, deleted ? pal.text_muted : pal.accent); });
                  el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                    emitTailText(name, 13.5f, el::Tk::kColorTextPrimary, 500, true);
                    emitTailText(freq, 11.5f, el::Tk::kColorTextPlaceholder, 400, true);
                  });
                  if (!deleted) {
                    el::ui::Box(
                        el::Mod()
                            .fixedHeight(28.f)
                            .padding(10.f, 0.f)
                            .radius(8.f)
                            .background(pal.bg_elevated)
                            .border(pal.border_card, 0.5f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center),
                        [&]() { emitTailText(ctrl->tr(L"打开", L"Open"), 12.f, el::Tk::kColorTextPrimary, 500); });
                  }
                },
                deleted ? el::Color(0u) : pal.bg_active, !deleted, deleted);
          });
        }

        // 持久轮尾计划文档卡（点击在右侧 Dock 标签页并排打开审阅，对齐原版 PlanCard）
        const auto plan_docs = collectTurnPlanDocs(ctrl, item.turn);
        for (const auto& pd : plan_docs) {
          el::ui::Key(0xC7A30000ULL ^ pd.stable_id, [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(60.f)
                    .padding(10.f, 10.f, 14.f, 10.f)
                    .gapSize(12.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                pal.bg_card_fill, pal.bg_card_fill_hover, 16.f, pal.border_l1, 0.5f,
                el::ui::makeActivatableHandler([ctrl, md = pd.markdown, title = pd.title]() {
                  ctrl->openPlanInDock(title, md);
                }),
                [&]() {
                  el::ui::Box(
                      el::Mod()
                          .fixedWidth(40.f)
                          .fixedHeight(40.f)
                          .radius(10.f)
                          .background(pal.bg_card_tile)
                          .border(pal.border_l1, 0.5f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center),
                      [&]() { renderFileTypeBadge(L"plan.md", 22.f); });
                  el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                    emitTailText(pd.title, 13.5f, el::Tk::kColorTextPrimary, 500, true);
                    emitTailText(ctrl->tr(L"计划文档", L"Plan document"), 11.5f,
                                 el::Tk::kColorTextPlaceholder, 400, true);
                  });
                  el::ui::Box(
                      el::Mod()
                          .fixedHeight(28.f)
                          .padding(10.f, 0.f)
                          .radius(8.f)
                          .background(pal.bg_elevated)
                          .border(pal.border_card, 0.5f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center),
                      [&]() { emitTailText(ctrl->tr(L"在侧边栏打开", L"Open in sidebar"), 12.f, el::Tk::kColorTextPrimary, 500); });
                },
                pal.bg_active, true);
          });
        }

        // 收集本轮全部定稿助手消息中含有的推荐卡片（排除中断残片，对齐原版 closing === null 隐藏操作栏）
        std::vector<const ChatDisplayItem*> action_assts;
        bool has_asst_reply = item.has_asst_reply;
        for (const auto& it : ctrl->activeItems()) {
          if (it.turn != item.turn || it.kind != ChatDisplayItem::Kind::Assistant || it.body.empty()) continue;
          if (!it.interrupted) {
            has_asst_reply = true;
            if ((it.body.find(L"```") != std::wstring::npos || it.body.find(L"~~~") != std::wstring::npos) &&
                containsInsensitiveW(it.body, L"action-card")) {
              const auto probe = plugin::extractActionCardFences(utf::wideToUtf8(it.body), "probe", false);
              if (!probe.proposals.empty()) {
                action_assts.push_back(&it);
              }
            }
          }
        }
        for (size_t ai = 0; ai < action_assts.size(); ++ai) {
          el::ui::Key(0xC7A50000ULL ^ action_assts[ai]->stable_id, [&]() {
            renderAssistantActionCards(ctrl, *action_assts[ai], pal);
          });
        }

        // 对齐原版 TurnTailNodeView：本轮无助手正文回复（closing === null）时隐藏轮尾操作栏
        if (!has_asst_reply) return;

        // 整条轮尾操作栏（-6px 视觉左对齐、8px 间距、随 font_delta 缩放、节点级零重组悬停显隐）
        el::EmitSpec tail_row;
        tail_row.kind = el::ComponentKind::Box;
        tail_row.layout = el::LayoutKind::Row;
        tail_row.hitTestable = false;
        tail_row.inert = !(item.is_final_turn || hot);
        tail_row.transition.mask = el::kTransOpacity;
        tail_row.transition.durationMs = 95;
        el::Emit(
            tail_row,
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(btn_sz)
                .margin(el::Edges(-6.f, 0.f, 0.f, 0.f))
                .gapSize(8.f)
                .alignItems(el::Align::Center)
                .opacity(row_target_alpha),
            [&]() {
              el::ui::Key(0xD520u, [&]() {
                renderCopyFeedbackIconBtn(
                    ctrl, findTurnAssistantReplyText(ctrl->activeItems(), item.turn),
                    ctrl->tr(L"复制回答", L"Copy reply"),
                    ctrl->tr(L"已复制", L"Copied"),
                    btn_sz, ic_sz, pal.text_tertiary, pal.text_primary, pal.success, 1.5);
              });

              el::ui::Key(0xD525u, [&]() {
                if (!item.assistant_msg_id.empty()) {
                  renderDshTooltip(
                      item.feedback > 0 ? ctrl->tr(L"取消标记", L"Remove rating")
                                        : ctrl->tr(L"好的回答", L"Good response"),
                      el::Placement::BelowCenter,
                      [&]() {
                        renderSmallIconBtn(
                            btn_sz,
                            [&]() {
                              renderDshIcon(item.feedback > 0 ? DshIcon::ThumbsUpFilled : DshIcon::ThumbsUp,
                                            ic_sz, pal.text_tertiary);
                            },
                            [ctrl, id = item.stable_id, cur_fb = item.feedback]() {
                              if (cur_fb > 0) ctrl->setItemFeedback(id, 1);
                              else ctrl->openFeedbackDialog(id, 1);
                            },
                            false);
                      },
                      {}, 350);

                  renderDshTooltip(
                      item.feedback < 0 ? ctrl->tr(L"取消标记", L"Remove rating")
                                        : ctrl->tr(L"有问题的回答", L"Bad response"),
                      el::Placement::BelowCenter,
                      [&]() {
                        renderSmallIconBtn(
                            btn_sz,
                            [&]() {
                              renderDshIcon(item.feedback < 0 ? DshIcon::ThumbsDownFilled : DshIcon::ThumbsDown,
                                            ic_sz, pal.text_tertiary);
                            },
                            [ctrl, id = item.stable_id, cur_fb = item.feedback]() {
                              if (cur_fb < 0) ctrl->setItemFeedback(id, -1);
                              else ctrl->openFeedbackDialog(id, -1);
                            },
                            false);
                      },
                      {}, 350);
                }
              });

              // 对齐原版 TurnTailNodeView：仅在会话允许分叉时显示入口；仅正式结束且以非空正文收尾的轮次可点击
              const bool fork_allowed = ctrl->canForkSession(ctrl->activeSessionId());
              const bool can_fork = item.can_fork_turn;
              el::ui::Key(0xD527u, [&]() {
                if (!fork_allowed) return;
                if (can_fork) {
                  if (branch_tip_open.peek()) branch_tip_open.set(false);
                  renderDshTooltip(
                      ctrl->tr(L"在新对话中分支", L"Branch into a new conversation"),
                      el::Placement::BelowCenter,
                      [&]() {
                        renderSmallIconBtn(
                            btn_sz,
                            [&]() { renderDshIcon(DshIcon::GitFork, ic_sz, pal.text_tertiary); },
                            [ctrl, seq = item.end_seq]() {
                              ctrl->forkSessionAtSeq(seq);
                            });
                      },
                      {}, 350);
                } else {
                  DshRichTooltipOpts tip_opts;
                  tip_opts.placement = el::Placement::BelowCenter;
                  tip_opts.delay_ms = 350;
                  tip_opts.open_on_click = true;
                  tip_opts.dismiss_epoch = stream_ctx.scroll_dismiss_epoch;
                  tip_opts.open_counter = stream_ctx.open_click_tooltips;
                  tip_opts.on_open_change = [branch_tip_open](bool open) mutable {
                    if (branch_tip_open.valid() && branch_tip_open.peek() != open) {
                      branch_tip_open.set(open);
                    }
                  };
                  renderDshRichTooltip(
                      ctrl->tr(L"仅可从已完成轮次的最后一条消息分支",
                               L"Available only on the last message of a completed turn"),
                      tip_opts,
                      [&]() {
                        el::ui::Box(
                            el::Mod().fixedWidth(btn_sz).fixedHeight(btn_sz).opacity(0.4f)
                                .cursorShape(el::CursorShape::Arrow)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() { renderDshIcon(DshIcon::GitFork, ic_sz, pal.text_tertiary); });
                      });
                }
              });

              el::ui::Key(0xD526u, [&]() {
                ctrl->uiPluginHost().renderMessageActionsSlot(
                    findTurnAssistantReplyText(ctrl->activeItems(), item.turn), pal);
              });

              if ((item.turn_tokens > 0 && ctrl->config().show_usage_stats) || !item.timestamp_label.empty()) {
                el::ui::Box(el::Mod().fixedWidth(4.f));
              }

              el::ui::Key(0xD522u, [&]() {
                if (item.turn_tokens > 0 && ctrl->config().show_usage_stats) {
                  const bool show_usage_text = (content_w >= 480.f);
                  el::ui::PopoverProps upop;
                  upop.trigger = el::ui::PopoverTrigger::Click;
                  upop.placement = el::Placement::AboveStart;
                  upop.showArrow = false;
                  upop.menuSurface = true;
                  upop.paddingX = 16.f;
                  upop.paddingY = 16.f;
                  upop.anchorMargin = 8.f;
                  upop.width = measureTurnUsagePopoverWidth(ctrl, item.usage_breakdown);
                  upop.onOpenChange = [usage_open](bool o) mutable { usage_open.set(o); };
                  el::ui::Popover(
                      upop,
                      [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod().fixedHeight(btn_sz).padding(show_usage_text ? 8.f : 6.f, 0.f).gapSize(5.f)
                                .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                            usage_open.get() ? pal.bg_hover : el::Color(0u),
                            pal.bg_hover, 8.f, el::Color(0u), 0.f, {},
                            [&]() {
                              renderDshIcon(DshIcon::DatabaseModels, 15.f + delta,
                                            usage_open.get() ? pal.text_secondary : pal.text_tertiary);
                              if (show_usage_text) {
                                const std::wstring tok_s =
                                    std::wstring(ctrl->tr(L"用量 ", L"Usage ")) +
                                    formatTokensShort(item.turn_tokens) + L" tok";
                                emitTailText(tok_s, 12.f, el::Tk::kColorTextPlaceholder);
                              }
                            });
                      },
                      [ctrl, ub = item.usage_breakdown, pal]() {
                        renderTurnUsagePopoverContent(ctrl, ub, pal);
                      });
                }
              });

              if (!item.timestamp_label.empty()) {
                emitTailText(item.timestamp_label, 12.f, el::Tk::kColorTextPlaceholder);
              }
              // React 座位 conversation.chat.turnTail / conversation.chat.assistant-actions：轮尾操作栏右侧。
              // 轮尾栏是悬停显隐的（非热态 opacity→0），只在最终轮或悬停时挂载，避免逐轮常驻 WebView。
              if (item.is_final_turn || hot) {
                // 注：conversation.chat.assistant-actions 是 message.actions 的 rc.4 别名（DynamicActions 原生胶囊），不是 SurfaceReact 槽位，由 renderMessageActionsSlot 原生渲染。
          for (const char* seat_name : {"conversation.chat.turnTail"}) {
                  if (!ctrl->uiPluginHost().seatHasEntries(seat_name)) continue;
                  if (auto seat = ctrl->uiPluginHost().seatSurface(seat_name)) {
                    seat->bindToCurrentWindow();
                    const uint64_t seat_key = std::string(seat_name) == "conversation.chat.turnTail" ? 0x53435454u : 0x53434141u;
                    el::ui::Key(seat_key, [seat]() {
                      el::ui::NativeWebViewProps wp;
                      wp.controller = seat->controller();
                      wp.visible = true;
                      wp.showToolbar = false;
                      wp.devTools = true;
                      wp.airspaceAutoHide = true;
                      el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(28.f));
                    });
                  }
                }
              }

            });
      });
}

}  // namespace dsh::ui
