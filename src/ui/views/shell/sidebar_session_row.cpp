#include "ui/views/shell/sidebar_internal.h"

#include "base/utf.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/widgets/view_common.h"

#include <cmath>
#include <vector>

namespace dsh::ui {

SessionRowBadge resolveSessionRowBadge(const std::shared_ptr<AppController>& ctrl,
                                       const SessionListRow& row,
                                       const SidebarFrameCtx& frame_ctx) noexcept {
  SessionRowBadge out;
  out.show_schedule_mark = (!row.archived && row.has_schedule);
  if (row.archived) {
    out.dot = SessionDotState::Idle;
    return out;
  }

  const bool is_active = (row.id == ctrl->activeSessionId());
  const bool active_plan_review =
      is_active && ctrl->pendingUserQuestion().has_value() && ctrl->pendingUserQuestion()->isPlanReview();
  if ((is_active && ctrl->pendingApproval().has_value()) || row.pending_interaction == "approval") {
    out.dot = SessionDotState::Warning;
    out.compact_pending_label = ctrl->tr(L"待审批", L"Approve");
  } else if (active_plan_review || row.pending_interaction == "plan") {
    out.dot = SessionDotState::Warning;
    out.compact_pending_label = ctrl->tr(L"计划待审", L"Review");
  } else if ((is_active && ctrl->pendingUserQuestion().has_value()) || row.pending_interaction == "question") {
    out.dot = SessionDotState::Warning;
    out.compact_pending_label = ctrl->tr(L"待回答", L"Reply");
  } else if (frame_ctx.isSessionLive(row)) {
    out.dot = SessionDotState::Ongoing;
  } else if (row.failed) {
    out.dot = SessionDotState::Error;
  } else if (row.unread) {
    out.dot = SessionDotState::Done;
  }
  return out;
}

ResolvedSessionStatus resolveSessionStatus(const std::shared_ptr<AppController>& ctrl,
                                           const SessionListRow& row,
                                           const SidebarFrameCtx& frame_ctx) {
  ResolvedSessionStatus out;
  out.show_schedule_mark = (!row.archived && row.has_schedule);

  const bool is_active = (row.id == ctrl->activeSessionId());
  const bool running_live = frame_ctx.isSessionExecuting(row);

  // 1) 待交互状态（最高优先级）
  const bool active_plan_review =
      is_active && ctrl->pendingUserQuestion().has_value() && ctrl->pendingUserQuestion()->isPlanReview();
  if ((is_active && ctrl->pendingApproval().has_value()) || row.pending_interaction == "approval") {
    out.compact_pending_label = std::wstring(ctrl->tr(L"待审批", L"Approve"));
    out.lines.push_back({SessionDotState::Warning, std::wstring(ctrl->tr(L"等待审批", L"Waiting for approval"))});
  } else if (active_plan_review || row.pending_interaction == "plan") {
    out.compact_pending_label = std::wstring(ctrl->tr(L"计划待审", L"Review"));
    out.lines.push_back({SessionDotState::Warning, std::wstring(ctrl->tr(L"计划待审", L"Plan review"))});
  } else if ((is_active && ctrl->pendingUserQuestion().has_value()) || row.pending_interaction == "question") {
    out.compact_pending_label = std::wstring(ctrl->tr(L"待回答", L"Reply"));
    out.lines.push_back({SessionDotState::Warning, std::wstring(ctrl->tr(L"等待回答", L"Waiting for answer"))});
  } else if (running_live) {
    out.lines.push_back({SessionDotState::Ongoing, std::wstring(ctrl->tr(L"进行中", L"Running"))});
  }

  // 2) 运行中子智能体可与主状态并列展示（直接读共享目录，不依赖某次行快照是否已刷新）
  const int running_subagents = frame_ctx.runningSubagents(row);
  if (running_subagents > 0) {
    const std::wstring sub_lbl =
        ctrl->isEnglish()
            ? (running_subagents == 1
                   ? L"1 subagent running"
                   : (std::to_wstring(running_subagents) + L" subagents running"))
            : (std::to_wstring(running_subagents) + L" 个子智能体运行中");
    out.lines.push_back({SessionDotState::Ongoing, sub_lbl});
  }

  // 3) 完成提醒（运行出错 / 未读，归档行不展示）
  if (!row.archived) {
    if (row.failed) {
      out.lines.push_back({SessionDotState::Error, std::wstring(ctrl->tr(L"运行出错", L"Failed"))});
    } else if (row.unread) {
      out.lines.push_back({SessionDotState::Done, std::wstring(ctrl->tr(L"未读", L"Unread"))});
    }
  }

  if (out.lines.empty()) {
    out.lines.push_back({SessionDotState::Idle, std::wstring(ctrl->tr(L"空闲", L"Idle"))});
  }
  out.dot = row.archived ? SessionDotState::Idle : out.lines.front().dot;
  return out;
}

void renderSessionLeadingSlot(const DshPalette& pal, const SessionRowBadge& badge) {
  el::ui::Box(
      el::Mod()
          .fixedWidth(16.f)
          .fixedHeight(16.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        if (badge.dot != SessionDotState::Idle) {
          // Ongoing 使用中性灰 tertiary，Done 使用绿色
          el::Color dot_col = pal.text_tertiary;
          if (badge.dot == SessionDotState::Warning) dot_col = pal.warning;
          else if (badge.dot == SessionDotState::Done) dot_col = pal.done_dot;
          else if (badge.dot == SessionDotState::Error) dot_col = pal.danger;
          renderStateDot(badge.dot, dot_col, 0.f);
        } else if (badge.show_schedule_mark) {
          renderDshIcon(DshIcon::CalendarClock, 12.f, pal.text_muted);
        }
      });
}

void renderSessionListRow(const std::shared_ptr<AppController>& ctrl,
                          const DshPalette& pal,
                          const SessionListRow& row,
                          const std::string& scope_key,
                          bool selected,
                          bool indented,
                          int tree_depth,
                          const std::shared_ptr<SidebarDragState>& drag,
                          const std::shared_ptr<HoverCardGroupState>& hc_group,
                          const std::shared_ptr<SidebarFlipTracker>& flip,
                          float flip_slot_y,
                          el::State<el::NodeRef> scroll_node,
                          const std::shared_ptr<SidebarScrollHandoff>& handoff,
                          const SidebarFrameCtx& frame_ctx) {
  auto hovered = el::ui::UseState(false);
  auto keyboard_focused = el::ui::UseState(false);
  auto ctx_open = el::ui::UseState(false);
  auto dd_open = el::ui::UseState(false);
  auto last_click_ms = el::ui::UseState(0.0);
  auto flash_tick = usePaintTick();
  const DshPalette* pal_ptr = &pal;

  if (ctx_open.peek()) hc_group->keepMenuAlive("s-ctx:" + row.id);
  if (dd_open.peek()) hc_group->keepMenuAlive("s-dd:" + row.id);
  const bool any_row_menu_open_peek = ctx_open.peek() || dd_open.peek();
  const bool is_blank = row.blank;
  const std::wstring_view display_title =
      is_blank ? ctrl->tr(L"新会话", L"New Session") : std::wstring_view(row.title);
  const float pad_left = kSidebarRowPadL + (indented ? static_cast<float>(tree_depth) * kSidebarDepthStep : 0.f);
  const SessionRowBadge badge = resolveSessionRowBadge(ctrl, row, frame_ctx);
  const double now_ms = el::animationNowMs();
  const std::string flip_key = "s:" + row.id;
  const SidebarFlipTracker::RowMotion motion =
      flip ? flip->stepRow(flip_key, flip_slot_y, now_ms, pad_left, display_title, false, false, false)
           : SidebarFlipTracker::RowMotion{};

  // 直接消费单帧共享插件快照，零锁表零深拷贝
  std::shared_ptr<std::unordered_map<std::wstring, plugin::ContributedMenuItem>> sess_plugin_menus;
  const auto& raw_sess_menus = frame_ctx.sessionPluginMenus();
  if (!is_blank && !raw_sess_menus.empty()) {
    PluginMenuEvalCtx sctx;
    sctx.in_group_mode = !frame_ctx.active_plugin_mode_id.empty();
    sctx.has_groups = frame_ctx.hasAnyGroups();
    sctx.is_remote = row.cwd.starts_with("ssh://");
    sctx.is_archived = row.archived;
    sctx.is_pinned = row.pinned;
    sctx.is_running = frame_ctx.isSessionLive(row);
    for (const auto& pm : raw_sess_menus) {
      if (!evalPluginMenuWhen(pm.when, sctx)) continue;
      if (!sess_plugin_menus) {
        sess_plugin_menus = std::make_shared<std::unordered_map<std::wstring, plugin::ContributedMenuItem>>();
      }
      const std::wstring wkey = L"spm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
      (*sess_plugin_menus)[wkey] = pm;
    }
  }

  auto runCmd = [ctrl, sid = row.id, title = row.title, cwd = row.cwd, is_arch = row.archived,
                 is_pin = row.pinned, sess_plugin_menus](const std::wstring& cmd) {
    if (cmd == L"pin") ctrl->togglePinSession(sid);
    else if (cmd == L"open_dock") ctrl->openSessionInDock(sid, title);
    else if (cmd == L"open_dock_bg") ctrl->openSessionInDock(sid, title, {}, el::dock::OpenMode::BackgroundLazy);
    else if (cmd == L"open_dock_eager") ctrl->openSessionInDock(sid, title, {}, el::dock::OpenMode::BackgroundEager);
    else if (cmd == L"rename") ctrl->openRenameForSession(sid);
    else if (cmd == L"unread") ctrl->toggleSessionUnread(sid);
    else if (cmd == L"fork") ctrl->forkSessionById(sid);
    else if (cmd == L"copy_id") ctrl->copySessionId(sid);
    else if (cmd == L"delete") ctrl->requestDeleteSession(sid);
    else if (cmd == L"archive") {
      if (is_arch) ctrl->setSessionArchived(sid, false);
      else ctrl->requestArchiveSession(sid);
    } else if (sess_plugin_menus) {
      if (auto it = sess_plugin_menus->find(cmd); it != sess_plugin_menus->end()) {
        ctrl->uiPluginHost().dispatchSlotAction(it->second.plugin_id, "session.context", it->second.action_id,
                                                {{"menuId", it->second.menu_id},
                                                 {"sessionId", sid},
                                                 {"title", utf::wideToUtf8(title)},
                                                 {"cwd", cwd},
                                                 {"archived", is_arch},
                                                 {"pinned", is_pin}});
      }
    }
  };

  // 3 组菜单（操作 | 复制 Session ID | 归档会话）；空白行跳过菜单规格构建
  auto row_specs = std::make_shared<std::vector<SidebarMenuSpec>>();
  std::vector<el::ui::ContextMenuItem> ctx_items;
  if (!is_blank) {
    row_specs->reserve(8);
    if (!row.archived) {
      row_specs->push_back({L"pin",
                            row.pinned ? std::wstring(ctrl->tr(L"取消置顶", L"Unpin session"))
                                       : std::wstring(ctrl->tr(L"置顶会话", L"Pin session")),
                            row.pinned ? DshIcon::PinFilled : DshIcon::PinOutline, false, false, {}});
    }
    row_specs->push_back({L"open_dock", std::wstring(ctrl->tr(L"在侧栏打开", L"Open in sidebar")),
                          DshIcon::PanelRight, false, false, {}});
    row_specs->push_back({L"open_dock_bg", std::wstring(ctrl->tr(L"后台打开（懒加载）", L"Open in background")),
                          DshIcon::PanelRight, false, false, {}});
    row_specs->push_back({L"open_dock_eager", std::wstring(ctrl->tr(L"后台预加载", L"Preload in background")),
                          DshIcon::PanelRight, false, false, {}});
    row_specs->push_back({L"rename", std::wstring(ctrl->tr(L"重命名", L"Rename")), DshIcon::EditPen,
                          false, false, frame_ctx.sc_rename});
    if (!row.archived) {
      row_specs->push_back({L"unread",
                            row.unread ? std::wstring(ctrl->tr(L"标为已读", L"Mark as read"))
                                       : std::wstring(ctrl->tr(L"标为未读", L"Mark as unread")),
                            row.unread ? DshIcon::MailRead : DshIcon::MailUnread, false, false,
                            frame_ctx.sc_toggle_read});
    }
    row_specs->push_back({L"fork", std::wstring(ctrl->tr(L"分叉会话", L"Fork session")), DshIcon::GitFork,
                          false, false, frame_ctx.sc_fork, !ctrl->canForkSession(row)});
    row_specs->push_back({L"copy_id", std::wstring(ctrl->tr(L"复制 Session ID", L"Copy Session ID")),
                          DshIcon::Copy, true, false, {}});
    if (sess_plugin_menus && !sess_plugin_menus->empty()) {
      bool first_pm = true;
      for (const auto& pm : raw_sess_menus) {
        const std::wstring wkey = L"spm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
        if (!sess_plugin_menus->contains(wkey)) continue;
        const std::wstring wlbl = utf::utf8ToWide(
            ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
        row_specs->push_back({wkey, wlbl, DshIcon::Puzzle, pm.divided || first_pm, pm.danger, {}, pm.disabled,
                              pm.icon.empty() ? "puzzle" : pm.icon});
        first_pm = false;
      }
    }
    row_specs->push_back({L"archive",
                          row.archived ? std::wstring(ctrl->tr(L"取消归档", L"Unarchive"))
                                       : std::wstring(ctrl->tr(L"归档会话", L"Archive session")),
                          row.archived ? DshIcon::Unarchive : DshIcon::ArchiveBox, true, false,
                          row.archived ? std::wstring{} : frame_ctx.sc_archive});
    row_specs->push_back({L"delete", std::wstring(ctrl->tr(L"删除会话", L"Delete session")),
                          DshIcon::Trash, true, true, {}, false});
    fillDropdownAndContextItems(*row_specs, nullptr, &ctx_items);
  }

  el::ui::ContextMenuProps cmp;
  cmp.items = &ctx_items;
  cmp.minWidth = 208.f;
  cmp.disabled = is_blank;
  cmp.onVisibleChange = [ctx_open, hc_group, menu_id = "s-ctx:" + row.id](bool open) mutable {
    ctx_open.set(open);
    hc_group->setMenuOpen(menu_id, open);
  };
  cmp.itemSlot = [pal_ptr, row_specs](const el::ui::ContextMenuItem& item) {
    renderSidebarMenuItemRow(*pal_ptr, *row_specs, item.key, item.label, item.danger, item.disabled);
  };
  cmp.onCommand = runCmd;

  el::ui::Column(el::Mod().fillMaxWidth().padding(kSidebarRowInsetX, 0.f), [&]() {
    const el::ui::PopoverProps pop =
        makeSidebarHoverCardProps(hc_group, "s:" + row.id, drag->active || any_row_menu_open_peek);

    el::ui::Popover(
        pop,
        [&]() {
          el::ui::ContextMenu(
              cmp,
              [&]() {
                // 定位脉冲高亮在纯绘制期 drawOver + 30fps 局部脏区重绘，避免全窗重组
                struct RevealFlashVisual : el::VisualBase {
                  std::shared_ptr<AppController> ctrl;
                  std::string sid;
                  el::Color accent;
                  std::shared_ptr<PaintTick> tick;
                };
                auto fvis = std::make_shared<RevealFlashVisual>();
                fvis->ctrl = ctrl;
                fvis->sid = row.id;
                fvis->accent = pal.accent;
                fvis->tick = flash_tick;

                // 行外壳保留在 Scope 外，维持稳定的 NodeRef、FLIP 位姿、键盘焦点模态与拖拽事件处理
                el::Modifier shell_mod = el::Mod()
                                             .fillMaxWidth()
                                             .fixedHeight(32.f)
                                             .radius(12.f)
                                             .cursorShape(el::CursorShape::Hand);
                if (std::fabs(motion.dy) > 0.25f) shell_mod.translate(0.f, motion.dy);
                if (motion.opacity < 0.995f) shell_mod.opacity(motion.opacity);

                el::EmitSpec row_spec;
                row_spec.kind = el::ComponentKind::Box;
                row_spec.layout = el::LayoutKind::Stack;
                row_spec.hitTestable = true;
                row_spec.focusable = true;
                row_spec.visual = fvis;
                row_spec.drawOver = [](const void* vp, el::Canvas& cv) {
                  const auto& v = *static_cast<const RevealFlashVisual*>(vp);
                  const float t = v.ctrl->revealFlashProgress(v.sid, el::animationNowMs());
                  if (t <= 0.01f) return;
                  cv.fillRoundRect(v.bounds, 12.f, v.accent.withAlpha(0.16f * t));
                  cv.strokeRoundRect(v.bounds.inset(0.5f), 12.f, v.accent.withAlpha(0.55f * t), 1.f);
                  schedulePaintTick(v.tick, v.bounds, 1.f, 1.0 / 30.0);
                };
                row_spec.onEvent =
                    [ctrl, id = row.id, cur_title = std::wstring(display_title), is_pinned = row.pinned,
                     is_arch = row.archived, is_blank, scope_key, hovered, keyboard_focused,
                     hc_group, last_click_ms, drag](el::Event& ev) mutable {
                      if (ev.type == el::EventType::PointerEnter) {
                        if (!hovered.peek()) hovered.set(true);
                        return false;
                      }
                      if (ev.type == el::EventType::PointerLeave) {
                        if (hovered.peek()) hovered.set(false);
                        last_click_ms.mutate() = 0.0;  // 离开行重置双击计时，防跨行或失焦误触重命名
                        return false;
                      }
                      if (ev.type == el::EventType::FocusIn) {
                        // 列表容器捕获任意键 PointerDown 会调用 clearKeyboardFocus，从而区分键盘与鼠标焦点模态
                        if (!keyboard_focused.peek()) keyboard_focused.set(true);
                        hc_group->setKeyboardFocus([keyboard_focused]() mutable {
                          if (keyboard_focused.valid() && keyboard_focused.peek()) {
                            keyboard_focused.set(false);
                          }
                        });
                        return false;
                      }
                      if (ev.type == el::EventType::FocusOut) {
                        if (keyboard_focused.peek()) keyboard_focused.set(false);
                        return false;
                      }
                      if (ev.type == el::EventType::KeyDown) {
                        if (ev.vk == el::Key::kTab) {
                          // 点击悬停行后按 Tab 进入行内子按钮时主动转为键盘焦点模态，防止移出鼠标导致子按钮卸载失焦
                          if (!keyboard_focused.peek()) {
                            keyboard_focused.set(true);
                            hc_group->setKeyboardFocus([keyboard_focused]() mutable {
                              if (keyboard_focused.valid() && keyboard_focused.peek()) {
                                keyboard_focused.set(false);
                              }
                            });
                          }
                          return false;
                        }
                        if (!ev.ctrl && !ev.alt && !ev.shift &&
                            (ev.vk == el::Key::kEnter || ev.vk == el::Key::kSpace)) {
                          ctrl->selectSession(id);
                          return true;
                        }
                        return false;
                      }
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        if (!is_arch && !is_blank) {
                          drag->kind = SidebarDragState::Kind::Session;
                          drag->active = false;
                          drag->drag_id = id;
                          drag->scope_key = scope_key;
                          drag->drag_pinned = is_pinned;
                          drag->start_y = ev.windowPos.y;
                          drag->pointer_x = ev.windowPos.x;
                          drag->pointer_y = ev.windowPos.y;
                          drag->preview_title = cur_title;
                          drag->preview_icon = is_pinned ? DshIcon::PinFilled : DshIcon::QueueChat;
                        }
                        return true;
                      }
                      if (ev.type == el::EventType::PointerMove) {
                        if (drag->kind == SidebarDragState::Kind::Session && drag->drag_id == id) {
                          // 向右拖出侧边栏边界时自动切换为跨栏会话拖放，支持直接投入输入框引用（@session:<id>）或右侧 Dock 打开
                          if (ev.windowPos.x > ctrl->sidebarWidth() - 4.f && !el::isDragging()) {
                            el::DragPayload payload;
                            payload.mimeType = "application/x-dsh-session";
                            payload.summary = cur_title;
                            payload.data = std::make_shared<std::string>(id);
                            drag->reset();
                            el::beginDrag(std::move(payload));
                            el::requestCompose();
                            return true;
                          }
                          if (!drag->active && std::abs(ev.windowPos.y - drag->start_y) > 5.f) {
                            drag->active = true;
                            drag->notifyPreviewMove(ev.windowPos.x, ev.windowPos.y);
                            drag->updateDropTarget(ev.windowPos.y);
                            drag->notifyTargetChange();
                          } else if (drag->active) {
                            drag->notifyPreviewMove(ev.windowPos.x, ev.windowPos.y);
                            if (drag->updateDropTarget(ev.windowPos.y)) {
                              drag->notifyTargetChange();
                            }
                          }
                        }
                        return false;
                      }
                      if (ev.type == el::EventType::PointerUp) {
                        if (ev.button != 0) {
                          if (drag->kind == SidebarDragState::Kind::Session && drag->drag_id == id) {
                            drag->reset();
                            drag->notifyTargetChange();
                            return true;
                          }
                          return false;
                        }
                        if (drag->kind == SidebarDragState::Kind::Session && drag->drag_id == id) {
                          const bool was_dragging = drag->active;
                          const std::string src = drag->drag_id;
                          const std::string dst = drag->drop_target_id;
                          const std::string sc = drag->scope_key;
                          const bool after = drag->drop_after;
                          drag->reset();
                          if (was_dragging) {
                            if (!dst.empty() && src != dst) ctrl->reorderSession(sc, src, dst, after);
                            else el::requestCompose();
                            return true;
                          }
                        }
                        if (!ev.bounds.contains(ev.windowPos)) return true;
                        const double now = el::animationNowMs();
                        if (!is_arch && !is_blank && now - last_click_ms.peek() < 320.0) {
                          last_click_ms.mutate() = 0.0;
                          ctrl->openRenameForSession(id);
                          return true;
                        }
                        last_click_ms.mutate() = now;
                        ctrl->selectSession(id);
                        return true;
                      }
                      return false;
                    };

                const el::NodeRef row_ref = el::Emit(
                    row_spec,
                    std::move(shell_mod),
                    [&]() {
                      // 仅将依赖 hovered/keyboard_focused/菜单开关的行内视觉与悬停动作区隔离在内层 Scope
                      el::ui::Scope([&]() {
                        const bool any_row_menu_open = ctx_open.get() || dd_open.get();
                        const bool is_hover = hovered.get() || any_row_menu_open || keyboard_focused.get();
                        const el::Color row_bg = (selected || is_hover) ? pal.bg_hover : el::Color(0u);
                        const el::Color fade_bg =
                            (row_bg.a() > 0) ? row_bg.compositeOver(pal.bg_sidebar) : pal.bg_sidebar;

                        el::Modifier row_mod = el::Mod()
                                                   .fillMaxSize()
                                                   .background(row_bg)
                                                   .radius(12.f)
                                                   .padding(pad_left, 0.f, 8.f, 0.f)
                                                   .gapSize(6.f)
                                                   .alignItems(el::Align::Center);

                        el::ui::Row(std::move(row_mod), [&]() {
                          if (is_blank) {
                            el::ui::Box(el::Mod().fixedWidth(16.f).fixedHeight(16.f));
                          } else {
                            renderSessionLeadingSlot(pal, badge);
                          }
                          // 会话标题保持常规字重 400
                          el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
                          rf.size = 14.f;
                          rf.weight = 400;
                          const el::TokenId title_tok =
                              row.archived ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary;
                          renderHoverMarqueeText(display_title, rf, title_tok, is_hover,
                                                 el::Mod().growWeight(1.f), fade_bg);

                          if (!is_blank && is_hover) {
                            // 紧凑 .rowActions：20px 命中盒 + 8px 间距，释放更多标题可视宽度
                            el::ui::Row(
                                el::Mod().gapSize(8.f).alignItems(el::Align::Center).padding(4.f, 0.f, 0.f, 0.f),
                                [&]() {
                                  std::vector<el::ui::DropdownItem> d_items;
                                  fillDropdownAndContextItems(*row_specs, &d_items, nullptr);

                                  el::ui::DropdownProps dp;
                                  dp.items = &d_items;
                                  dp.placement = el::Placement::BelowEnd;
                                  dp.minWidth = 208.f;
                                  dp.onVisibleChange = [dd_open, hc_group, menu_id = "s-dd:" + row.id](bool open) mutable {
                                    dd_open.set(open);
                                    hc_group->setMenuOpen(menu_id, open);
                                  };
                                  dp.itemSlot = [pal_ptr, row_specs](const el::ui::DropdownItem& item) {
                                    renderSidebarMenuItemRow(*pal_ptr, *row_specs, item.key, item.label, item.danger, item.disabled);
                                  };
                                  dp.onCommand = runCmd;
                                  el::ui::Dropdown(dp, [&]() {
                                    renderRowInlineIconBtn(20.f, DshIcon::MoreHorizontal, 14.f,
                                                           pal.text_tertiary, pal.text_primary, nullptr);
                                  });

                                  const bool row_tip_disabled = any_row_menu_open || hc_group->hasOpenMenu();
                                  renderDshTooltip(
                                      row.archived ? ctrl->tr(L"取消归档", L"Unarchive")
                                                   : ctrl->tr(L"归档会话", L"Archive session"),
                                      el::Placement::BelowEnd,
                                      [&]() {
                                        renderRowInlineIconBtn(
                                            20.f, row.archived ? DshIcon::Unarchive : DshIcon::ArchiveBox,
                                            14.f, pal.text_tertiary, pal.text_primary,
                                            [ctrl, sid = row.id, is_arch = row.archived]() {
                                              if (is_arch) ctrl->setSessionArchived(sid, false);
                                              else ctrl->requestArchiveSession(sid);
                                            });
                                      },
                                      {}, 500, row_tip_disabled);

                                  if (!row.archived) {
                                    renderDshTooltip(
                                        row.pinned ? ctrl->tr(L"取消置顶", L"Unpin")
                                                   : ctrl->tr(L"置顶会话", L"Pin session"),
                                        el::Placement::BelowEnd,
                                        [&]() {
                                          renderRowInlineIconBtn(
                                              20.f, row.pinned ? DshIcon::PinFilled : DshIcon::PinOutline,
                                              14.f, pal.text_tertiary, pal.text_primary,
                                              [ctrl, sid = row.id]() { ctrl->togglePinSession(sid); });
                                        },
                                        {}, 500, row_tip_disabled);
                                  }
                                });
                          } else if (!is_blank) {
                            // 标题与右侧微标/时间/置顶区保持视觉留白；无徽标插件时零锁跳过
                            const auto session_badges =
                                (frame_ctx.hasSessionBadges() && ctrl->uiPluginHost().uiContributions())
                                    ? ctrl->uiPluginHost().uiContributions()->sessionBadgesFor(row.id)
                                    : std::vector<plugin::SessionBadgeItem>{};
                            el::ui::Row(
                                el::Mod().gapSize(6.f).alignItems(el::Align::Center).padding(6.f, 0.f, 0.f, 0.f),
                                [&]() {
                                  for (size_t bi = 0; bi < session_badges.size() && bi < 2; ++bi) {
                                    const auto& bd = session_badges[bi];
                                    const el::Color bcol = parseHexColorOr(bd.color, pal.accent);
                                    if (!bd.icon.empty()) {
                                      renderPluginSemanticIcon(bd.icon, 11.5f, bcol);
                                    } else {
                                      el::ui::Box(el::Mod().fixedWidth(7.f).fixedHeight(7.f).background(bcol).radius(3.5f));
                                    }
                                  }
                                  if (!badge.compact_pending_label.empty()) {
                                    el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                                    pf.size = 10.f;
                                    pf.weight = 400;
                                    el::ui::TextProps pp{badge.compact_pending_label, el::Tk::kFontBase,
                                                         el::Tk::kColorTextPlaceholder};
                                    pp.fontSpec = &pf;
                                    el::ui::Text(pp);
                                  } else {
                                    const std::wstring age = ctrl->formatRelativeAge(row.modified_ms, frame_ctx.now_epoch_ms);
                                    if (!age.empty()) {
                                      el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
                                      af.size = 10.f;
                                      el::ui::TextProps ap{age, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                      ap.fontSpec = &af;
                                      ap.maxLines = 1;
                                      el::ui::Text(ap);
                                    }
                                  }
                                  if (row.pinned && !row.archived) {
                                    renderDshIcon(DshIcon::PinFilled, 14.f, pal.text_muted);
                                  }
                                });
                          }
                        });
                      });
                    });
                drag->registerRow(SidebarDragState::Kind::Session, row.id, scope_key, {},
                                  row.pinned, !row.archived && !is_blank, row_ref, {}, is_blank);

                // 定位或搜索选中后将目标会话居中滚入可见视口，并同步交接器偏移
                if (row_ref.valid() && ctrl->pendingRevealSessionId() == row.id) {
                  ctrl->acknowledgeSessionReveal(row.id);
                  el::postDelayed(0.0, [row_ref, scroll_node, handoff]() {
                    const el::NodeRef sref = scroll_node.valid() ? scroll_node.peek() : el::NodeRef{};
                    el::Rect sr{}, rr{};
                    if (sref.valid() && row_ref.valid() &&
                        el::nodeRect(sref, &sr) && el::nodeRect(row_ref, &rr) && sr.h > 0.f) {
                      const float cur = el::nodeScrollOffset(sref);
                      const float target =
                          std::max(0.f, cur + (rr.y + rr.h * 0.5f) - (sr.y + sr.h * 0.5f));
                      el::setScrollOffset(sref, target);
                      if (handoff) handoff->list_scroll_y = el::nodeScrollOffset(sref);
                      if (handoff) handoff->notifyChanged();
                    } else if (row_ref.valid()) {
                      el::scrollNodeIntoView(row_ref, 24.f);
                      if (handoff) handoff->notifyChanged();
                    }
                  });
                }
              },
              el::Mod().fillMaxWidth());
        },
        [&]() {
          // 仅在悬浮卡片实际展开时按需构造详细状态栈，常规列表帧零字符串分配
          const ResolvedSessionStatus full_st = resolveSessionStatus(ctrl, row, frame_ctx);
          renderSessionHoverCardContent(ctrl, pal, row, full_st);
        });
  });
}

// 渲染单个工作区分组标题行（实心三角旋转箭头、... 菜单 + 右键菜单、+ 新会话、800ms 深色 HoverCard、FLIP 与拖拽排序）
void renderWorkspaceGroupRow(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const WorkspaceGroup& group,
                             bool expanded,
                             bool is_active_ws,
                             const std::shared_ptr<SidebarDragState>& drag,
                             const std::shared_ptr<HoverCardGroupState>& hc_group,
                             const std::shared_ptr<SidebarFlipTracker>& flip,
                             float flip_slot_y,
                             std::function<void()> on_before_collapse,
                             const SidebarFrameCtx& frame_ctx,
                             const std::string& plugin_group_id,
                             int depth_override,
                             const std::string* parent_key_override) {
  auto hovered = el::ui::UseState(false);
  auto ctx_open = el::ui::UseState(false);
  auto dd_open = el::ui::UseState(false);
  const DshPalette* pal_ptr = &pal;
  const std::string ws_ctx_id = "ws-ctx:" + group.key;
  const std::string ws_dd_id = "ws-dd:" + group.key;
  if (ctx_open.peek()) hc_group->keepMenuAlive(ws_ctx_id);
  if (dd_open.peek()) hc_group->keepMenuAlive(ws_dd_id);
  const bool any_row_menu_open_peek = ctx_open.peek() || dd_open.peek();
  const bool can_manage = (group.key != "__ungrouped__");
  const bool is_ssh_ws = group.path.starts_with("ssh://");
  const bool can_reveal = !is_ssh_ws && !group.path.empty();
  const int eff_depth = (depth_override >= 0) ? depth_override : group.depth;
  const std::string& eff_parent_key = parent_key_override ? *parent_key_override : group.parent_key;
  const float pad_left = kSidebarRowPadL + static_cast<float>(eff_depth) * kSidebarDepthStep;
  const double now_ms = el::animationNowMs();
  const std::string flip_key = "ws:" + group.key;
  const SidebarFlipTracker::RowMotion motion =
      flip ? flip->stepRow(flip_key, flip_slot_y, now_ms, pad_left, group.name, true, is_ssh_ws, expanded)
           : SidebarFlipTracker::RowMotion{};
  const std::wstring& new_sess_sc = frame_ctx.sc_new_session;

  // 直接消费单帧共享插件快照，零锁表零深拷贝
  std::shared_ptr<std::unordered_map<std::wstring, plugin::ContributedMenuItem>> ws_plugin_menus;
  const auto& raw_ws_menus = frame_ctx.workspacePluginMenus();
  std::string resolved_group_id = plugin_group_id;
  if (can_manage && !raw_ws_menus.empty()) {
    const std::string& active_mode = frame_ctx.active_plugin_mode_id;
    if (resolved_group_id.empty()) {
      for (const auto& m : frame_ctx.groupModes()) {
        if (active_mode.empty() || m.full_mode_id == active_mode) {
          resolved_group_id = plugin::UiContributionStore::resolveWorkspaceGroup(m, group.workspace_id, group.key);
          if (!resolved_group_id.empty()) break;
        }
      }
    }
    PluginMenuEvalCtx wctx;
    wctx.has_groups = frame_ctx.hasAnyGroups();
    wctx.in_group_mode = !active_mode.empty();
    wctx.in_drill_mode = !active_mode.empty() && ctrl->sidebarGroupView() == "drill";
    wctx.is_assigned = !resolved_group_id.empty();
    wctx.is_remote = is_ssh_ws;
    for (const auto& pm : raw_ws_menus) {
      if (!evalPluginMenuWhen(pm.when, wctx)) continue;
      if (!ws_plugin_menus) {
        ws_plugin_menus = std::make_shared<std::unordered_map<std::wstring, plugin::ContributedMenuItem>>();
      }
      const std::wstring wkey = L"wpm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
      (*ws_plugin_menus)[wkey] = pm;
    }
  }

  auto runWsCmd = [ctrl, key = group.key, ws_id = group.workspace_id, ws_path = group.path,
                   ws_name = utf::wideToUtf8(group.name), resolved_group_id, ws_plugin_menus](const std::wstring& cmd) {
    if (cmd == L"edit") ctrl->openEditWorkspaceModal(ws_id.empty() ? key : ws_id);
    else if (cmd == L"reveal") ctrl->revealWorkspaceInExplorer(ws_path);
    else if (cmd == L"archive_all") ctrl->archiveAllSessionsInWorkspace(key);
    else if (cmd == L"delete") ctrl->openDeleteWorkspaceModal(key);
    else if (ws_plugin_menus) {
      if (auto it = ws_plugin_menus->find(cmd); it != ws_plugin_menus->end()) {
        ctrl->uiPluginHost().dispatchSlotAction(it->second.plugin_id, "workspace.context", it->second.action_id,
                                                {{"menuId", it->second.menu_id},
                                                 {"workspaceId", ws_id},
                                                 {"path", ws_path},
                                                 {"pathKey", key},
                                                 {"name", ws_name},
                                                 {"currentGroupId", resolved_group_id}});
      }
    }
  };

  // workspace context menu 顺序（编辑工作区 / 在文件夹显示 / 归档所有会话 / [插件菜单] / 分隔+删除工作区）
  const bool has_unarchived = can_manage && group.has_unarchived_sessions;
  auto ws_specs = std::make_shared<std::vector<SidebarMenuSpec>>();
  ws_specs->reserve(6);
  ws_specs->push_back({L"edit", std::wstring(ctrl->tr(L"编辑工作区…", L"Edit workspace…")), DshIcon::EditPen, false, false, {}, false});
  ws_specs->push_back({L"reveal", std::wstring(ctrl->tr(L"在文件夹显示", L"Show in Folder")), DshIcon::FolderOpen, false, false, {}, !can_reveal});
  ws_specs->push_back({L"archive_all", std::wstring(ctrl->tr(L"归档所有会话", L"Archive all sessions")), DshIcon::ArchiveBox, false, false, {}, !has_unarchived});
  if (ws_plugin_menus && !ws_plugin_menus->empty()) {
    bool first_pm = true;
    for (const auto& pm : raw_ws_menus) {
      const std::wstring wkey = L"wpm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
      if (!ws_plugin_menus->contains(wkey)) continue;
      const std::wstring wlbl = utf::utf8ToWide(
          ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
      ws_specs->push_back({wkey, wlbl, DshIcon::Puzzle, pm.divided || first_pm, pm.danger, {}, pm.disabled,
                           pm.icon.empty() ? "grid" : pm.icon});
      first_pm = false;
    }
  }
  ws_specs->push_back({L"delete", std::wstring(ctrl->tr(L"删除工作区", L"Remove workspace")), DshIcon::Trash, true, true, {}, false});
  std::vector<el::ui::ContextMenuItem> ws_ctx;
  fillDropdownAndContextItems(*ws_specs, nullptr, &ws_ctx);

  el::ui::ContextMenuProps cmp;
  cmp.items = &ws_ctx;
  cmp.minWidth = 160.f;
  cmp.disabled = !can_manage;
  cmp.onVisibleChange = [ctx_open, hc_group, menu_id = "ws-ctx:" + group.key](bool open) mutable {
    ctx_open.set(open);
    hc_group->setMenuOpen(menu_id, open);
  };
  cmp.itemSlot = [pal_ptr, ws_specs](const el::ui::ContextMenuItem& item) {
    renderSidebarMenuItemRow(*pal_ptr, *ws_specs, item.key, item.label, item.danger, item.disabled);
  };
  cmp.onCommand = runWsCmd;

  // 统一归一化未分类桶 ID 为 "__unassigned__"，与 registerRow 保持一致，确保同桶相邻无操作插入线正确抑制
  const std::string norm_gid = plugin_group_id.empty() ? std::string("__unassigned__") : plugin_group_id;

  auto renderRowBody = [&]() {
    el::ui::ContextMenu(
        cmp,
        [&]() {
          el::Modifier shell_mod = el::Mod()
                                       .fillMaxWidth()
                                       .fixedHeight(32.f)
                                       .cursorShape(el::CursorShape::Hand);
          if (std::fabs(motion.dy) > 0.25f) shell_mod.translate(0.f, motion.dy);
          if (motion.opacity < 0.995f) shell_mod.opacity(motion.opacity);

          const el::NodeRef row_ref = el::ui::Stack(
              std::move(shell_mod),
              [ctrl, key = group.key, ws_id = group.workspace_id, parent_key = eff_parent_key,
               title = group.name, cur_gid = norm_gid,
               is_ssh_ws, expanded, can_manage, hovered,
               drag, on_before_collapse = std::move(on_before_collapse)](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerEnter) {
                  if (!hovered.peek()) hovered.set(true);
                  return false;
                }
                if (ev.type == el::EventType::PointerLeave) {
                  if (hovered.peek()) hovered.set(false);
                  return false;
                }
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  if (can_manage) {
                    drag->kind = SidebarDragState::Kind::Workspace;
                    drag->active = false;
                    drag->drag_id = key;
                    drag->drag_ws_id = ws_id;
                    drag->drag_parent_key = parent_key;
                    drag->drag_group_id = cur_gid;
                    drag->start_y = ev.windowPos.y;
                    drag->pointer_x = ev.windowPos.x;
                    drag->pointer_y = ev.windowPos.y;
                    drag->preview_title = title;
                    drag->preview_icon =
                        is_ssh_ws ? DshIcon::TerminalPrompt : DshIcon::FolderClosed;
                  }
                  return true;
                }
                if (ev.type == el::EventType::PointerMove) {
                  if (drag->kind == SidebarDragState::Kind::Workspace && drag->drag_id == key) {
                    if (!drag->active && std::abs(ev.windowPos.y - drag->start_y) > 5.f) {
                      drag->active = true;
                      drag->notifyPreviewMove(ev.windowPos.x, ev.windowPos.y);
                      drag->updateDropTarget(ev.windowPos.y);
                      drag->notifyTargetChange();
                    } else if (drag->active) {
                      drag->notifyPreviewMove(ev.windowPos.x, ev.windowPos.y);
                      if (drag->updateDropTarget(ev.windowPos.y)) {
                        drag->notifyTargetChange();
                      }
                    }
                  }
                  return false;
                }
                if (ev.type == el::EventType::PointerUp) {
                  if (ev.button != 0) {
                    if (drag->kind == SidebarDragState::Kind::Workspace && drag->drag_id == key) {
                      drag->reset();
                      drag->notifyTargetChange();
                      return true;
                    }
                    return false;
                  }
                  if (drag->kind == SidebarDragState::Kind::Workspace && drag->drag_id == key) {
                    const bool was_dragging = drag->active;
                    const bool cross_mode = drag->cross_group_mode;
                    const std::string full_mode_id = drag->active_plugin_mode_id;
                    const std::string src = drag->drag_id;
                    const std::string src_ws_id = drag->drag_ws_id;
                    const std::string src_gid_norm = drag->drag_group_id;
                    const std::string dst = drag->drop_target_id;
                    const std::string dst_gid_raw = drag->drop_group_id;
                    const bool after = drag->drop_after;
                    drag->reset();
                    if (was_dragging) {
                      if (cross_mode && !full_mode_id.empty()) {
                        const bool changed_group = (!dst_gid_raw.empty() && dst_gid_raw != src_gid_norm);
                        const std::string dst_gid = (dst_gid_raw == "__unassigned__") ? std::string{} : dst_gid_raw;
                        if (changed_group) {
                          if (auto cstore = ctrl->uiPluginHost().uiContributions()) {
                            if (auto msnap = cstore->findSidebarGroupMode(full_mode_id)) {
                              const uint64_t seq = cstore->nextActionSeq();
                              std::vector<std::string> keys;
                              if (!src_ws_id.empty()) keys.push_back(src_ws_id);
                              keys.push_back(src);
                              cstore->applyOptimisticAssign(full_mode_id, keys, dst_gid, seq);
                              ctrl->uiPluginHost().dispatchSlotAction(
                                  msnap->plugin_id, "sidebar.workspace_groups", "assign_workspace",
                                  {{"modeId", msnap->mode_id},
                                   {"actionSeq", seq},
                                   {"workspaceId", src_ws_id},
                                   {"pathKey", src},
                                   {"groupId", dst_gid}});
                            }
                          }
                        }
                        if (!dst.empty() && src != dst) {
                          ctrl->reorderWorkspace(src, dst, after);
                        } else {
                          el::requestCompose();
                        }
                      } else {
                        if (!dst.empty() && src != dst) ctrl->reorderWorkspace(src, dst, after);
                        else el::requestCompose();
                      }
                      return true;
                    }
                  }
                  if (ev.bounds.contains(ev.windowPos)) {
                    if (expanded && on_before_collapse) on_before_collapse();
                    ctrl->toggleWorkspaceGroup(key);
                  }
                  return true;
                }
                return false;
              },
              [&]() {
                // 内层 Scope 隔离工作区标题行悬停视觉、菜单状态与动作按钮
                el::ui::Scope([&]() {
                  const bool any_row_menu_open = ctx_open.get() || dd_open.get();
                  const bool is_hover = hovered.get() || any_row_menu_open;
                  el::ui::Row(
                      el::Mod()
                          .fillMaxSize()
                          .background(is_hover ? pal.bg_hover : el::Color(0u))
                          .radius(12.f)
                          .padding(pad_left, 0.f, 8.f, 0.f)
                          .gapSize(6.f)
                          .alignItems(el::Align::Center),
                      [&]() {
                        el::ui::Box(
                            el::Mod()
                                .fixedWidth(16.f)
                                .fixedHeight(16.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center),
                            [&]() {
                              if (is_hover) {
                                renderTriangleChevron(expanded, 9.5f, pal.text_muted);
                              } else if (is_ssh_ws) {
                                renderDshIcon(DshIcon::TerminalPrompt, 14.5f,
                                              is_active_ws ? pal.accent : pal.text_tertiary);
                              } else if (expanded) {
                                renderDshIcon(DshIcon::FolderOpen, 15.f,
                                              is_active_ws ? pal.accent : pal.text_tertiary);
                              } else {
                                renderVecIcon(L"folder", 14.5f,
                                              is_active_ws ? pal.accent : pal.text_tertiary);
                              }
                            });

                        el::FontSpec gf = el::Tok::font(el::Tk::kFontBase);
                        gf.size = 14.f;
                        gf.weight = 400;
                        el::ui::TextProps gtp{group.name, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        gtp.fontSpec = &gf;
                        gtp.maxLines = 1;
                        gtp.ellipsis = true;
                        el::ui::Text(gtp, el::Mod().growWeight(1.f));

                        // 外部插件注册的工作区标记插槽（workspace.mark）：悬停时仍保持挂载使 Tooltip 可稳定触达，并支持 icon + 彩色截断 badge
                        if (can_manage && frame_ctx.hasWorkspaceMarks()) {
                          el::ui::Key(0x57534D4B01ULL, [&]() {
                            if (auto cstore = ctrl->uiPluginHost().uiContributions()) {
                              const auto marks = cstore->workspaceMarksFor(group.workspace_id, group.key);
                              renderWorkspaceMarks(marks, pal, ctrl->isEnglish(), 0x57534D4B10ULL,
                                                   13.f, el::Placement::RightCenter);
                            }
                          });
                        }

                        if (is_hover) {
                          el::ui::Key(0x57534D4B02ULL, [&]() {
                          el::ui::Row(
                              el::Mod().gapSize(12.f).alignItems(el::Align::Center).padding(4.f, 0.f, 0.f, 0.f),
                              [&]() {
                                if (can_manage) {
                                  std::vector<el::ui::DropdownItem> ws_menu;
                                  fillDropdownAndContextItems(*ws_specs, &ws_menu, nullptr);
                                  el::ui::DropdownProps dp;
                                  dp.items = &ws_menu;
                                  dp.placement = el::Placement::BelowEnd;
                                  dp.minWidth = 160.f;
                                  dp.onVisibleChange = [dd_open, hc_group, menu_id = "ws-dd:" + group.key](bool open) mutable {
                                    dd_open.set(open);
                                    hc_group->setMenuOpen(menu_id, open);
                                  };
                                  dp.itemSlot = [pal_ptr, ws_specs](const el::ui::DropdownItem& item) {
                                    renderSidebarMenuItemRow(*pal_ptr, *ws_specs, item.key, item.label, item.danger, item.disabled);
                                  };
                                  dp.onCommand = runWsCmd;
                                  el::ui::Dropdown(dp, [&]() {
                                    renderRowInlineIconBtn(20.f, DshIcon::MoreHorizontal, 14.f,
                                                           pal.text_tertiary, pal.text_primary, nullptr);
                                  });
                                }

                                if (!group.path.empty()) {
                                  renderDshTooltip(
                                      ctrl->tr(L"新会话", L"New Session"),
                                      el::Placement::BelowEnd,
                                      [&]() {
                                        renderRowInlineIconBtn(
                                            20.f, DshIcon::NewChat, 14.f, pal.text_tertiary, pal.text_primary,
                                            [ctrl, ws_path = group.path]() {
                                              ctrl->createNewSessionInWorkspace(ws_path);
                                            });
                                      },
                                      new_sess_sc, 500, any_row_menu_open || hc_group->hasOpenMenu());
                                }
                              });
                          });
                        }
                      });
                });
              });
          drag->registerRow(SidebarDragState::Kind::Workspace, group.key, {}, eff_parent_key,
                            false, can_manage, row_ref, norm_gid);
        },
        el::Mod().fillMaxWidth());
  };

  el::ui::Column(el::Mod().fillMaxWidth().padding(kSidebarRowInsetX, 0.f), [&]() {
    // 「未分组」无真实工作区元信息，不挂载 HoverCard
    if (!can_manage) {
      renderRowBody();
    } else {
      const el::ui::PopoverProps pop =
          makeSidebarHoverCardProps(hc_group, "ws:" + group.key, drag->active || any_row_menu_open_peek);
      el::ui::Popover(pop, renderRowBody, [&]() { renderWorkspaceHoverCardContent(ctrl, group); });
    }
  });
}

}  // namespace dsh::ui
