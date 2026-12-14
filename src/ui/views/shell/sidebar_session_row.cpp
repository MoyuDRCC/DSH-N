#include "ui/views/shell/sidebar_internal.h"

#include "base/utf.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/widgets/view_common.h"

#include <cmath>
#include <vector>

namespace dsh::ui {

ResolvedSessionStatus resolveSessionStatus(const std::shared_ptr<AppController>& ctrl,
                                           const SessionListRow& row) {
  ResolvedSessionStatus out;
  out.show_schedule_mark = (!row.archived && row.has_schedule);

  const bool is_active = (row.id == ctrl->activeSessionId());
  const bool running_live = ctrl->isSessionActivelyExecuting(row.id);

  // 1) 待交互状态（最高优先级）
  if ((is_active && ctrl->pendingApproval().has_value()) || row.pending_interaction == "approval") {
    out.compact_pending_label = std::wstring(ctrl->tr(L"待审批", L"Approve"));
    out.lines.push_back({SessionDotState::Warning, std::wstring(ctrl->tr(L"等待审批", L"Waiting for approval"))});
  } else if ((is_active && ctrl->pendingPlanReview().has_value()) || row.pending_interaction == "plan") {
    out.compact_pending_label = std::wstring(ctrl->tr(L"计划待审", L"Review"));
    out.lines.push_back({SessionDotState::Warning, std::wstring(ctrl->tr(L"计划待审", L"Plan review"))});
  } else if ((is_active && ctrl->pendingUserQuestion().has_value()) || row.pending_interaction == "question") {
    out.compact_pending_label = std::wstring(ctrl->tr(L"待回答", L"Reply"));
    out.lines.push_back({SessionDotState::Warning, std::wstring(ctrl->tr(L"等待回答", L"Waiting for answer"))});
  } else if (running_live) {
    out.lines.push_back({SessionDotState::Ongoing, std::wstring(ctrl->tr(L"进行中", L"Running"))});
  }

  // 2) 运行中子智能体可与主状态并列展示
  if (row.running_subagents > 0) {
    const std::wstring sub_lbl =
        ctrl->isEnglish()
            ? (row.running_subagents == 1
                   ? L"1 subagent running"
                   : (std::to_wstring(row.running_subagents) + L" subagents running"))
            : (std::to_wstring(row.running_subagents) + L" 个子智能体运行中");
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

void renderSessionLeadingSlot(const DshPalette& pal, const ResolvedSessionStatus& st) {
  el::ui::Box(
      el::Mod()
          .fixedWidth(16.f)
          .fixedHeight(16.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        if (st.dot != SessionDotState::Idle) {
          // 对齐原版 StateDot.module.css：Ongoing 使用中性灰 tertiary，Done 使用绿色
          el::Color dot_col = pal.text_tertiary;
          if (st.dot == SessionDotState::Warning) dot_col = pal.warning;
          else if (st.dot == SessionDotState::Done) dot_col = pal.done_dot;
          else if (st.dot == SessionDotState::Error) dot_col = pal.danger;
          renderStateDot(st.dot, dot_col, 16.f);
        } else if (st.show_schedule_mark) {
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
                          const std::shared_ptr<SidebarScrollHandoff>& handoff) {
  auto hovered = el::ui::UseState(false);
  auto ctx_open = el::ui::UseState(false);
  auto dd_open = el::ui::UseState(false);
  auto last_click_ms = el::ui::UseState(0.0);

  if (ctx_open.get()) hc_group->keepMenuAlive("s-ctx:" + row.id);
  if (dd_open.get()) hc_group->keepMenuAlive("s-dd:" + row.id);
  const bool any_row_menu_open = ctx_open.get() || dd_open.get();
  const float pad_left = indented ? (20.f + static_cast<float>(tree_depth) * 12.f) : 9.f;
  const ResolvedSessionStatus st = resolveSessionStatus(ctrl, row);
  const double now_ms = el::animationNowMs();
  const std::string flip_key = "s:" + row.id;
  const SidebarFlipTracker::RowMotion motion =
      flip ? flip->stepRow(flip_key, flip_slot_y, now_ms) : SidebarFlipTracker::RowMotion{};

  // 收集外部插件注册到 session.context 的上下文菜单项（0ms 本地 when 条件求值）
  auto sess_plugin_menus = std::make_shared<std::unordered_map<std::wstring, plugin::ContributedMenuItem>>();
  if (auto cstore = ctrl->uiPluginHost().uiContributions()) {
    PluginMenuEvalCtx sctx;
    sctx.in_group_mode = !ctrl->activePluginGroupModeId().empty();
    sctx.has_groups = !cstore->listSidebarGroupModes().empty();
    sctx.is_remote = row.cwd.starts_with("ssh://");
    sctx.is_archived = row.archived;
    sctx.is_pinned = row.pinned;
    sctx.is_running = ctrl->isSessionRunningLive(row.id);
    for (const auto& pm : cstore->listMenus("session.context")) {
      if (!evalPluginMenuWhen(pm.when, sctx)) continue;
      const std::wstring wkey = L"spm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
      (*sess_plugin_menus)[wkey] = pm;
    }
  }

  auto runCmd = [ctrl, sid = row.id, title = row.title, cwd = row.cwd, is_arch = row.archived,
                 is_pin = row.pinned, sess_plugin_menus](const std::wstring& cmd) {
    if (cmd == L"pin") ctrl->togglePinSession(sid);
    else if (cmd == L"open_dock") ctrl->openSessionInDock(sid, title);
    else if (cmd == L"rename") ctrl->openRenameForSession(sid);
    else if (cmd == L"unread") ctrl->toggleSessionUnread(sid);
    else if (cmd == L"fork") ctrl->forkSessionById(sid);
    else if (cmd == L"copy_id") ctrl->copySessionId(sid);
    else if (cmd == L"archive") {
      if (is_arch) ctrl->setSessionArchived(sid, false);
      else ctrl->requestArchiveSession(sid);
    } else if (auto it = sess_plugin_menus->find(cmd); it != sess_plugin_menus->end()) {
      ctrl->uiPluginHost().dispatchSlotAction(it->second.plugin_id, "session.context", it->second.action_id,
                                              {{"menuId", it->second.menu_id},
                                               {"sessionId", sid},
                                               {"title", utf::wideToUtf8(title)},
                                               {"cwd", cwd},
                                               {"archived", is_arch},
                                               {"pinned", is_pin}});
    }
  };

  // 对齐原版 context-menus.tsx：3 组菜单（操作 | 复制 Session ID | 归档会话）+ 动态快捷键提示，归档为常规字色
  const auto& cfg = ctrl->config();
  std::vector<SidebarMenuSpec> row_specs;
  if (!row.archived) {
    row_specs.push_back({L"pin",
                         row.pinned ? std::wstring(ctrl->tr(L"取消置顶", L"Unpin session"))
                                    : std::wstring(ctrl->tr(L"置顶会话", L"Pin session")),
                         row.pinned ? DshIcon::PinFilled : DshIcon::PinOutline, false, false, {}});
  }
  row_specs.push_back({L"open_dock", std::wstring(ctrl->tr(L"在侧栏打开", L"Open in sidebar")),
                       DshIcon::PanelRight, false, false, {}});
  row_specs.push_back({L"rename", std::wstring(ctrl->tr(L"重命名", L"Rename")), DshIcon::EditPen,
                       false, false, formatShortcutDisplay(cfg, "session.rename")});
  if (!row.archived) {
    row_specs.push_back({L"unread",
                         row.unread ? std::wstring(ctrl->tr(L"标为已读", L"Mark as read"))
                                    : std::wstring(ctrl->tr(L"标为未读", L"Mark as unread")),
                         row.unread ? DshIcon::MailRead : DshIcon::MailUnread, false, false,
                         formatShortcutDisplay(cfg, "session.toggleRead")});
  }
  row_specs.push_back({L"fork", std::wstring(ctrl->tr(L"分叉会话", L"Fork session")), DshIcon::GitFork,
                       false, false, formatShortcutDisplay(cfg, "session.fork")});
  row_specs.push_back({L"copy_id", std::wstring(ctrl->tr(L"复制 Session ID", L"Copy Session ID")),
                       DshIcon::Copy, true, false, {}});
  if (auto cstore = ctrl->uiPluginHost().uiContributions(); cstore && !sess_plugin_menus->empty()) {
    bool first_pm = true;
    for (const auto& pm : cstore->listMenus("session.context")) {
      const std::wstring wkey = L"spm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
      if (!sess_plugin_menus->contains(wkey)) continue;
      const std::wstring wlbl = utf::utf8ToWide(
          ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
      row_specs.push_back({wkey, wlbl, DshIcon::Puzzle, pm.divided || first_pm, pm.danger, {}, pm.disabled,
                           pm.icon.empty() ? "puzzle" : pm.icon});
      first_pm = false;
    }
  }
  row_specs.push_back({L"archive",
                       row.archived ? std::wstring(ctrl->tr(L"取消归档", L"Unarchive"))
                                    : std::wstring(ctrl->tr(L"归档会话", L"Archive session")),
                       row.archived ? DshIcon::Unarchive : DshIcon::ArchiveBox, true, false,
                       row.archived ? std::wstring{} : formatShortcutDisplay(cfg, "session.archive")});

  std::vector<el::ui::ContextMenuItem> ctx_items;
  fillDropdownAndContextItems(row_specs, nullptr, &ctx_items);

  el::ui::ContextMenuProps cmp;
  cmp.items = &ctx_items;
  cmp.minWidth = 208.f;
  cmp.onVisibleChange = [ctx_open, hc_group, menu_id = "s-ctx:" + row.id](bool open) mutable {
    ctx_open.set(open);
    hc_group->setMenuOpen(menu_id, open);
  };
  cmp.itemSlot = [pal, row_specs](const el::ui::ContextMenuItem& item) {
    renderSidebarMenuItemRow(pal, row_specs, item.key, item.label, item.danger, item.disabled);
  };
  cmp.onCommand = runCmd;

  const bool show_drop_before = (drag->active && drag->kind == SidebarDragState::Kind::Session &&
                                 drag->scope_key == scope_key && drag->drop_target_id == row.id &&
                                 !drag->drop_after);
  const bool show_drop_after = (drag->active && drag->kind == SidebarDragState::Kind::Session &&
                                drag->scope_key == scope_key && drag->drop_target_id == row.id &&
                                drag->drop_after);

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    if (show_drop_before) renderDropInsertionMarker(pal.accent);

    const std::string hc_id = "s:" + row.id;
    el::ui::PopoverProps pop;
    pop.trigger = el::ui::PopoverTrigger::Hover;
    pop.placement = el::Placement::RightStart;
    pop.width = 244.f;
    pop.paddingX = 16.f;
    pop.paddingY = 12.f;
    pop.anchorMargin = 8.f;
    pop.showBorder = false;
    pop.animate = false;
    pop.customBg = HoverCardGroupState::kHoverCardBg;
    pop.showAfter = hc_group->isWarm() ? 0 : 800;
    pop.hideAfter = HoverCardGroupState::kHideGraceMs;
    pop.showArrow = false;
    pop.effect = el::ui::TooltipEffect::Dark;
    pop.disabled = drag->active || any_row_menu_open || hc_group->hasOpenMenu();
    pop.onReady = [hc_group, hc_id](std::function<void()> hide) {
      hc_group->activate(hc_id, std::move(hide));
    };
    pop.onHide = [hc_group, hc_id]() { hc_group->deactivate(hc_id); };
    pop.onPanelHoverChange = [hc_group, hc_id](bool ph) { hc_group->setPanelHovered(hc_id, ph); };

    el::ui::Popover(
        pop,
        [&]() {
          el::ui::ContextMenu(
              cmp,
              [&]() {
                const float flash_t = ctrl->revealFlashProgress(row.id, now_ms);
                if (flash_t > 0.01f) el::requestCompose();

                // 行外壳保留在 Scope 外，维持稳定的 NodeRef、FLIP 位姿与指针/拖拽事件处理
                el::Modifier shell_mod = el::Mod()
                                             .fillMaxWidth()
                                             .fixedHeight(32.f)
                                             .cursorShape(el::CursorShape::Hand);
                if (std::fabs(motion.dy) > 0.25f) shell_mod.translate(0.f, motion.dy);
                if (motion.opacity < 0.995f) shell_mod.opacity(motion.opacity);

                const el::NodeRef row_ref = el::ui::Stack(
                    std::move(shell_mod),
                    [ctrl, id = row.id, cur_title = row.title, is_pinned = row.pinned,
                     is_arch = row.archived, scope_key, hovered,
                     last_click_ms, drag](el::Event& ev) mutable {
                      if (ev.type == el::EventType::PointerEnter) {
                        if (!hovered.peek()) hovered.set(true);
                        return false;
                      }
                      if (ev.type == el::EventType::PointerLeave) {
                        if (hovered.peek()) hovered.set(false);
                        last_click_ms.mutate() = 0.0;  // 离开行重置双击计时，防跨行或失焦误触重命名
                        return false;
                      }
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        if (!is_arch) {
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
                          drag->pointer_x = ev.windowPos.x;
                          drag->pointer_y = ev.windowPos.y;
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
                            drag->updateDropTarget(ev.windowPos.y);
                            el::requestCompose();
                          } else if (drag->active) {
                            drag->updateDropTarget(ev.windowPos.y);
                            el::requestCompose();
                          }
                        }
                        return false;
                      }
                      if (ev.type == el::EventType::PointerUp) {
                        if (ev.button != 0) {
                          if (drag->kind == SidebarDragState::Kind::Session && drag->drag_id == id) {
                            drag->reset();
                            el::requestCompose();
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
                        if (!is_arch && now - last_click_ms.peek() < 320.0) {
                          last_click_ms.mutate() = 0.0;
                          ctrl->openRenameForSession(id);
                          return true;
                        }
                        last_click_ms.mutate() = now;
                        ctrl->selectSession(id);
                        return true;
                      }
                      return false;
                    },
                    [&]() {
                      // 仅将依赖 hovered.get() 的行内视觉与悬停动作区隔离在内层 Scope，避免单行悬停重绘整棵侧栏
                      el::ui::Scope([&]() {
                        const bool is_hover = hovered.get() || any_row_menu_open;
                        el::Color row_bg = (selected || is_hover) ? pal.bg_hover : el::Color(0u);
                        if (flash_t > 0.01f) {
                          const el::Color base_bg =
                              (row_bg.a() > 0) ? compositeOver(row_bg, pal.bg_sidebar) : pal.bg_sidebar;
                          row_bg = compositeOver(pal.accent.withAlpha(0.16f * flash_t), base_bg);
                        }
                        const el::Color fade_bg =
                            (row_bg.a() > 0) ? compositeOver(row_bg, pal.bg_sidebar) : pal.bg_sidebar;

                        el::Modifier row_mod = el::Mod()
                                                   .fillMaxSize()
                                                   .background(row_bg)
                                                   .radius(12.f)
                                                   .padding(pad_left, 0.f, 6.f, 0.f)
                                                   .gapSize(6.f)
                                                   .alignItems(el::Align::Center);
                        if (flash_t > 0.01f) row_mod.border(pal.accent.withAlpha(0.55f * flash_t), 1.f);

                        el::ui::Row(std::move(row_mod), [&]() {
                          renderSessionLeadingSlot(pal, st);

                          // 对齐原版 Rows.module.css：会话标题保持常规字重 400
                          el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
                          rf.size = 14.f;
                          rf.weight = 400;
                          const el::TokenId title_tok =
                              row.archived ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary;
                          renderHoverMarqueeText(row.title, rf, title_tok, is_hover,
                                                 el::Mod().growWeight(1.f), fade_bg);

                          if (is_hover) {
                            // 对齐原版 .rowActions：12px 间距、14px 图标、无蓝色染标
                            el::ui::Row(
                                el::Mod().gapSize(12.f).alignItems(el::Align::Center).padding(6.f, 0.f, 0.f, 0.f),
                                [&]() {
                                  std::vector<el::ui::DropdownItem> d_items;
                                  fillDropdownAndContextItems(row_specs, &d_items, nullptr);

                                  el::ui::DropdownProps dp;
                                  dp.items = &d_items;
                                  dp.placement = el::Placement::BelowEnd;
                                  dp.minWidth = 208.f;
                                  dp.onVisibleChange = [dd_open, hc_group, menu_id = "s-dd:" + row.id](bool open) mutable {
                                    dd_open.set(open);
                                    hc_group->setMenuOpen(menu_id, open);
                                  };
                                  dp.itemSlot = [pal, row_specs](const el::ui::DropdownItem& item) {
                                    renderSidebarMenuItemRow(pal, row_specs, item.key, item.label, item.danger, item.disabled);
                                  };
                                  dp.onCommand = runCmd;
                                  el::ui::Dropdown(dp, [&]() {
                                    renderRowInlineIconBtn(24.f, DshIcon::MoreHorizontal, 14.f,
                                                           pal.text_tertiary, pal.text_primary, nullptr);
                                  });

                                  const bool row_tip_disabled = any_row_menu_open || hc_group->hasOpenMenu();
                                  renderDshTooltip(
                                      row.archived ? ctrl->tr(L"取消归档", L"Unarchive")
                                                   : ctrl->tr(L"归档会话", L"Archive session"),
                                      el::Placement::BelowEnd,
                                      [&]() {
                                        renderRowInlineIconBtn(
                                            24.f, row.archived ? DshIcon::Unarchive : DshIcon::ArchiveBox,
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
                                              24.f, row.pinned ? DshIcon::PinFilled : DshIcon::PinOutline,
                                              14.f, pal.text_tertiary, pal.text_primary,
                                              [ctrl, sid = row.id]() { ctrl->togglePinSession(sid); });
                                        },
                                        {}, 500, row_tip_disabled);
                                  }
                                });
                          } else {
                            // 对齐原版 Rows.module.css：标题与右侧微标/时间/置顶区保持 12px 间距
                            const auto session_badges =
                                ctrl->uiPluginHost().uiContributions()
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
                                  if (!st.compact_pending_label.empty()) {
                                    el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                                    pf.size = 10.f;
                                    pf.weight = 400;
                                    el::ui::TextProps pp{st.compact_pending_label, el::Tk::kFontBase,
                                                         el::Tk::kColorTextPlaceholder};
                                    pp.fontSpec = &pf;
                                    el::ui::Text(pp);
                                  } else {
                                    const std::wstring age = ctrl->formatRelativeAge(row.modified_ms);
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
                                  row.pinned, !row.archived, row_ref);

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
                      el::requestCompose();
                    } else if (row_ref.valid()) {
                      el::scrollNodeIntoView(row_ref, 24.f);
                      el::requestCompose();
                    }
                  });
                }
              },
              el::Mod().fillMaxWidth());
        },
        [&]() { renderSessionHoverCardContent(ctrl, pal, row, st); });

    if (show_drop_after) renderDropInsertionMarker(pal.accent);
  });
}

void renderSearchResultItemRow(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const SessionListRow& row,
                               bool selected) {
  auto hovered = el::ui::UseState(false);
  const ResolvedSessionStatus st = resolveSessionStatus(ctrl, row);
  const float ws_max_w = std::max(64.f, (ctrl->sidebarWidth() - 56.f) * 0.4f);

  el::ui::Stack(
      el::Mod().fillMaxWidth().minSize(0.f, 48.f).cursorShape(el::CursorShape::Hand),
      [ctrl, id = row.id, hovered](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) {
          if (!hovered.peek()) hovered.set(true);
        } else if (ev.type == el::EventType::PointerLeave) {
          if (hovered.peek()) hovered.set(false);
        } else if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          ctrl->revealAndSelectSession(id);
          return true;
        }
        return false;
      },
      [&]() {
        // 内层 Scope 隔离搜索结果行悬停背景与取消归档按钮，避免指针划过重建整页搜索列表
        el::ui::Scope([&]() {
          const bool is_hover = hovered.get();
          const el::Color row_bg = (selected || is_hover) ? pal.bg_hover : el::Color(0u);
          el::ui::Column(
              el::Mod()
                  .fillMaxWidth()
                  .minSize(0.f, 48.f)
                  .background(row_bg)
                  .radius(16.f)
                  .padding(9.f, 4.f)
                  .gapSize(2.f)
                  .justifyContent(el::Justify::Center),
              [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                  renderSessionLeadingSlot(pal, st);
                  el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                  tf.size = 14.f;
                  tf.weight = 400;
                  el::ui::TextProps tp{row.title, el::Tk::kFontBase,
                                       row.archived ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary};
                  tp.fontSpec = &tf;
                  tp.maxLines = 1;
                  tp.ellipsis = true;
                  el::ui::Text(tp, el::Mod().growWeight(1.f));

                  if (row.archived && is_hover) {
                    renderDshTooltip(
                        ctrl->tr(L"取消归档", L"Unarchive"),
                        el::Placement::BelowEnd,
                        [&]() {
                          renderRowInlineIconBtn(
                              20.f, DshIcon::Unarchive, 14.f, pal.text_tertiary, pal.text_primary,
                              [ctrl, sid = row.id]() { ctrl->setSessionArchived(sid, false); });
                        });
                  }
                });

                // 对齐原版 Rows.module.css .searchResultMeta：工作区名（最多 40% 宽）与内容摘要分列 6px 间距，不拼点号
                el::ui::Row(
                    el::Mod().fillMaxWidth().padding(22.f, 0.f, 0.f, 0.f).gapSize(6.f).alignItems(el::Align::Center),
                    [&]() {
                      const std::wstring ws_lbl = row.workspace_label.empty()
                                                      ? std::wstring(ctrl->tr(L"未分组", L"Ungrouped"))
                                                      : row.workspace_label;
                      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                      sf.size = 12.f;
                      el::ui::TextProps wp{ws_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                      wp.fontSpec = &sf;
                      wp.maxLines = 1;
                      wp.ellipsis = true;
                      if (row.search_snippet.empty()) {
                        el::ui::Text(wp, el::Mod().fillMaxWidth());
                      } else {
                        el::ui::Text(wp, el::Mod().maxSize(ws_max_w, 22.f));
                        el::ui::TextProps sp{row.search_snippet, el::Tk::kFontBase,
                                             row.archived ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextSecondary};
                        sp.fontSpec = &sf;
                        sp.maxLines = 1;
                        sp.ellipsis = true;
                        el::ui::Text(sp, el::Mod().growWeight(1.f));
                      }
                    });
              });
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
                             const std::string& plugin_group_id) {
  auto hovered = el::ui::UseState(false);
  auto ctx_open = el::ui::UseState(false);
  auto dd_open = el::ui::UseState(false);
  const std::string ws_ctx_id = "ws-ctx:" + group.key;
  const std::string ws_dd_id = "ws-dd:" + group.key;
  if (ctx_open.get()) hc_group->keepMenuAlive(ws_ctx_id);
  if (dd_open.get()) hc_group->keepMenuAlive(ws_dd_id);
  const bool any_row_menu_open = ctx_open.get() || dd_open.get();
  const bool can_manage = (group.key != "__ungrouped__");
  const bool is_ssh_ws = group.path.starts_with("ssh://");
  const bool can_reveal = !is_ssh_ws && !group.path.empty();
  const float pad_left = 9.f + static_cast<float>(group.depth) * 12.f;
  const double now_ms = el::animationNowMs();
  const std::string flip_key = "ws:" + group.key;
  const SidebarFlipTracker::RowMotion motion =
      flip ? flip->stepRow(flip_key, flip_slot_y, now_ms) : SidebarFlipTracker::RowMotion{};
  const std::wstring new_sess_sc = formatShortcutDisplay(ctrl->config(), "session.new");

  // 收集外部插件注册到 workspace.context 的上下文菜单项（如「移至分类…」）
  auto ws_plugin_menus = std::make_shared<std::unordered_map<std::wstring, plugin::ContributedMenuItem>>();
  std::string resolved_group_id = plugin_group_id;
  if (auto cstore = ctrl->uiPluginHost().uiContributions(); cstore && can_manage) {
    const std::string active_mode = ctrl->activePluginGroupModeId();
    bool has_any_groups = false;
    for (const auto& m : cstore->listSidebarGroupModes()) {
      if (!m.groups.empty()) has_any_groups = true;
      if (resolved_group_id.empty() && (active_mode.empty() || m.full_mode_id == active_mode)) {
        resolved_group_id = plugin::UiContributionStore::resolveWorkspaceGroup(m, group.workspace_id, group.key);
      }
    }
    PluginMenuEvalCtx wctx;
    wctx.has_groups = has_any_groups;
    wctx.in_group_mode = !active_mode.empty();
    wctx.in_drill_mode = !active_mode.empty() && ctrl->sidebarGroupView() == "drill";
    wctx.is_assigned = !resolved_group_id.empty();
    wctx.is_remote = is_ssh_ws;
    for (const auto& pm : cstore->listMenus("workspace.context")) {
      if (!evalPluginMenuWhen(pm.when, wctx)) continue;
      const std::wstring wkey = L"wpm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
      (*ws_plugin_menus)[wkey] = pm;
    }
  }

  auto runWsCmd = [ctrl, key = group.key, ws_id = group.workspace_id, ws_path = group.path,
                   ws_name = utf::wideToUtf8(group.name), resolved_group_id, ws_plugin_menus](const std::wstring& cmd) {
    if (cmd == L"rename") ctrl->openRenameWorkspaceModal(key);
    else if (cmd == L"reveal") ctrl->revealWorkspaceInExplorer(ws_path);
    else if (cmd == L"delete") ctrl->openDeleteWorkspaceModal(key);
    else if (auto it = ws_plugin_menus->find(cmd); it != ws_plugin_menus->end()) {
      ctrl->uiPluginHost().dispatchSlotAction(it->second.plugin_id, "workspace.context", it->second.action_id,
                                              {{"menuId", it->second.menu_id},
                                               {"workspaceId", ws_id},
                                               {"path", ws_path},
                                               {"pathKey", key},
                                               {"name", ws_name},
                                               {"currentGroupId", resolved_group_id}});
    }
  };

  // 对齐原版 workspace context menu 顺序（重命名 / 在文件夹显示 / [插件菜单] / 分隔+删除工作区）
  std::vector<SidebarMenuSpec> ws_specs = {
      {L"rename", std::wstring(ctrl->tr(L"重命名", L"Rename")), DshIcon::EditPen, false, false, {}, false},
      {L"reveal", std::wstring(ctrl->tr(L"在文件夹显示", L"Show in Folder")), DshIcon::FolderOpen, false, false, {}, !can_reveal},
  };
  if (auto cstore = ctrl->uiPluginHost().uiContributions(); cstore && !ws_plugin_menus->empty()) {
    bool first_pm = true;
    for (const auto& pm : cstore->listMenus("workspace.context")) {
      const std::wstring wkey = L"wpm:" + utf::utf8ToWide(pm.plugin_id + ":" + pm.menu_id);
      if (!ws_plugin_menus->contains(wkey)) continue;
      const std::wstring wlbl = utf::utf8ToWide(
          ctrl->isEnglish() ? (pm.label_en.empty() ? pm.label_zh : pm.label_en) : pm.label_zh);
      ws_specs.push_back({wkey, wlbl, DshIcon::Puzzle, pm.divided || first_pm, pm.danger, {}, pm.disabled,
                          pm.icon.empty() ? "grid" : pm.icon});
      first_pm = false;
    }
  }
  ws_specs.push_back({L"delete", std::wstring(ctrl->tr(L"删除工作区", L"Remove workspace")), DshIcon::Trash, true, true, {}, false});
  std::vector<el::ui::ContextMenuItem> ws_ctx;
  fillDropdownAndContextItems(ws_specs, nullptr, &ws_ctx);

  el::ui::ContextMenuProps cmp;
  cmp.items = &ws_ctx;
  cmp.minWidth = 160.f;
  cmp.disabled = !can_manage;
  cmp.onVisibleChange = [ctx_open, hc_group, menu_id = "ws-ctx:" + group.key](bool open) mutable {
    ctx_open.set(open);
    hc_group->setMenuOpen(menu_id, open);
  };
  cmp.itemSlot = [pal, ws_specs](const el::ui::ContextMenuItem& item) {
    renderSidebarMenuItemRow(pal, ws_specs, item.key, item.label, item.danger, item.disabled);
  };
  cmp.onCommand = runWsCmd;

  const bool show_drop_before = (drag->active && drag->kind == SidebarDragState::Kind::Workspace &&
                                 drag->drop_target_id == group.key && !drag->drop_after);
  const bool show_drop_after = (drag->active && drag->kind == SidebarDragState::Kind::Workspace &&
                                drag->drop_target_id == group.key && drag->drop_after);

  auto renderRowBody = [&]() {
    el::ui::ContextMenu(
        cmp,
        [&]() {
          // 工作区行外壳保留在 Scope 外，确保拖拽行表、FLIP 位姿与菜单存活状态每帧完整采集
          el::Modifier shell_mod = el::Mod()
                                       .fillMaxWidth()
                                       .fixedHeight(32.f)
                                       .cursorShape(el::CursorShape::Hand);
          if (std::fabs(motion.dy) > 0.25f) shell_mod.translate(0.f, motion.dy);
          if (motion.opacity < 0.995f) shell_mod.opacity(motion.opacity);

          const el::NodeRef row_ref = el::ui::Stack(
              std::move(shell_mod),
              [ctrl, key = group.key, ws_id = group.workspace_id, parent_key = group.parent_key,
               title = group.name, cur_gid = plugin_group_id,
               is_ssh_ws = group.path.starts_with("ssh://"), expanded, can_manage, hovered,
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
                    drag->pointer_x = ev.windowPos.x;
                    drag->pointer_y = ev.windowPos.y;
                    if (!drag->active && std::abs(ev.windowPos.y - drag->start_y) > 5.f) {
                      drag->active = true;
                      drag->updateDropTarget(ev.windowPos.y);
                      el::requestCompose();
                    } else if (drag->active) {
                      drag->updateDropTarget(ev.windowPos.y);
                      el::requestCompose();
                    }
                  }
                  return false;
                }
                if (ev.type == el::EventType::PointerUp) {
                  if (ev.button != 0) {
                    if (drag->kind == SidebarDragState::Kind::Workspace && drag->drag_id == key) {
                      drag->reset();
                      el::requestCompose();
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
                    const std::string src_gid = drag->drag_group_id;
                    const std::string dst = drag->drop_target_id;
                    const std::string dst_gid_raw = drag->drop_group_id;
                    const bool after = drag->drop_after;
                    drag->reset();
                    if (was_dragging) {
                      if (cross_mode && !full_mode_id.empty()) {
                        const std::string dst_gid = (dst_gid_raw == "__unassigned__") ? std::string{} : dst_gid_raw;
                        const bool changed_group = (!dst_gid_raw.empty() && dst_gid != src_gid);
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
                // 内层 Scope 隔离工作区标题行悬停视觉与动作按钮，避免划过工作区头波及同级会话行
                el::ui::Scope([&]() {
                  const bool is_hover = hovered.get() || any_row_menu_open;
                  el::ui::Row(
                      el::Mod()
                          .fillMaxSize()
                          .background(is_hover ? pal.bg_hover : el::Color(0u))
                          .radius(12.f)
                          .padding(pad_left, 0.f, 4.f, 0.f)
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

                        if (is_hover) {
                          el::ui::Row(
                              el::Mod().gapSize(12.f).alignItems(el::Align::Center).padding(4.f, 0.f, 0.f, 0.f),
                              [&]() {
                                if (can_manage) {
                                  std::vector<el::ui::DropdownItem> ws_menu;
                                  fillDropdownAndContextItems(ws_specs, &ws_menu, nullptr);
                                  el::ui::DropdownProps dp;
                                  dp.items = &ws_menu;
                                  dp.placement = el::Placement::BelowEnd;
                                  dp.minWidth = 160.f;
                                  dp.onVisibleChange = [dd_open, hc_group, menu_id = "ws-dd:" + group.key](bool open) mutable {
                                    dd_open.set(open);
                                    hc_group->setMenuOpen(menu_id, open);
                                  };
                                  dp.itemSlot = [pal, ws_specs](const el::ui::DropdownItem& item) {
                                    renderSidebarMenuItemRow(pal, ws_specs, item.key, item.label, item.danger, item.disabled);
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
                        }
                      });
                });
              });
          drag->registerRow(SidebarDragState::Kind::Workspace, group.key, {}, group.parent_key,
                            false, can_manage, row_ref,
                            plugin_group_id.empty() ? std::string("__unassigned__") : plugin_group_id);
        },
        el::Mod().fillMaxWidth());
  };

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    if (show_drop_before) renderDropInsertionMarker(pal.accent);

    // 对齐原版 Rows.tsx：「未分组」无真实工作区元信息，不挂载 HoverCard
    if (!can_manage) {
      renderRowBody();
    } else {
      const std::string hc_id = "ws:" + group.key;
      el::ui::PopoverProps pop;
      pop.trigger = el::ui::PopoverTrigger::Hover;
      pop.placement = el::Placement::RightStart;
      pop.width = 244.f;
      pop.paddingX = 16.f;
      pop.paddingY = 12.f;
      pop.anchorMargin = 8.f;
      pop.showBorder = false;
      pop.animate = false;
      pop.customBg = HoverCardGroupState::kHoverCardBg;
      pop.showAfter = hc_group->isWarm() ? 0 : 800;
      pop.hideAfter = HoverCardGroupState::kHideGraceMs;
      pop.showArrow = false;
      pop.effect = el::ui::TooltipEffect::Dark;
      pop.disabled = drag->active || any_row_menu_open || hc_group->hasOpenMenu();
      pop.onReady = [hc_group, hc_id](std::function<void()> hide) {
        hc_group->activate(hc_id, std::move(hide));
      };
      pop.onHide = [hc_group, hc_id]() { hc_group->deactivate(hc_id); };
      pop.onPanelHoverChange = [hc_group, hc_id](bool ph) { hc_group->setPanelHovered(hc_id, ph); };

      el::ui::Popover(pop, renderRowBody, [&]() { renderWorkspaceHoverCardContent(ctrl, group); });
    }

    if (show_drop_after) renderDropInsertionMarker(pal.accent);
  });
}

}  // namespace dsh::ui
