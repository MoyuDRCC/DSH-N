#include "ui/views/chat/chat_views.h"
#include "ui/views/chat/session_panel_view.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/views/schedules/schedule_format.h"
#include "ui/surface/slot_surface.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/inspect/inspect_views.h"
#include "ui/widgets/view_common.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

namespace {

// 构造顶栏「更多操作 (...)」与「标题右键」分离菜单数据
struct SessionHeaderMenuData {
  std::vector<el::ui::DropdownItem> dd_items;
  std::vector<el::ui::ContextMenuItem> ctx_items;
  std::unordered_map<std::wstring, DshIcon> icons;
  std::unordered_map<std::wstring, std::wstring> shortcuts;
  std::function<void(const std::wstring&)> on_command;
};

struct SessionHeaderMeta {
  std::string sid;
  std::string cwd;
  bool pinned = false;
  bool unread = false;
  bool archived = false;
};

SessionHeaderMeta resolveSessionHeaderMeta(const std::shared_ptr<AppController>& ctrl,
                                           std::string target_sid = {}) {
  SessionHeaderMeta meta;
  meta.sid = target_sid.empty() ? ctrl->activeSessionId() : std::move(target_sid);
  meta.cwd = ctrl->activeWorkspaceUtf8();
  for (const auto& s : ctrl->sessions()) {
    if (s.id == meta.sid) {
      meta.pinned = s.pinned;
      meta.unread = s.unread;
      meta.archived = s.archived;
      if (!s.cwd.empty()) meta.cwd = s.cwd;
      break;
    }
  }
  return meta;
}

SessionHeaderMenuData buildSessionHeaderMenu(const std::shared_ptr<AppController>& ctrl,
                                             const SessionHeaderMeta& meta) {
  SessionHeaderMenuData m;
  const std::string& sid = meta.sid;
  const bool is_pinned = meta.pinned;
  const bool is_unread = meta.unread;
  const bool is_archived = meta.archived;
  const std::string& sess_cwd = meta.cwd;
  const bool is_local_ws = !sess_cwd.empty() && !sess_cwd.starts_with("ssh://");

  auto pushDd = [&](std::wstring key, std::wstring label, DshIcon ic,
                    bool disabled = false, bool divided = false, bool danger = false,
                    std::vector<el::ui::DropdownItem> kids = {}) {
    m.icons[key] = ic;
    m.dd_items.push_back({std::move(key), std::move(label), {}, disabled, divided, danger, false, std::move(kids)});
  };
  auto pushCtx = [&](std::wstring key, std::wstring label, DshIcon ic,
                     bool disabled = false, bool divided = false, bool danger = false,
                     std::wstring sc = {}, std::vector<el::ui::ContextMenuItem> kids = {}) {
    m.icons[key] = ic;
    if (!sc.empty()) m.shortcuts[key] = sc;
    m.ctx_items.push_back({std::move(key), std::move(label), {}, std::move(sc), disabled, divided, danger, std::move(kids)});
  };

  // 共享「在应用中打开 >」二级子菜单
  const auto dir_apps = ctrl->detectInstalledDirectoryApps();
  std::vector<el::ui::DropdownItem> open_dd_kids;
  std::vector<el::ui::ContextMenuItem> open_ctx_kids;
  for (const auto& app : dir_apps) {
    const std::wstring akey = L"open_app:" + utf::utf8ToWide(app.id);
    m.icons[akey] = (app.id == "explorer") ? DshIcon::FolderOpen : DshIcon::ExternalLink;
    open_dd_kids.push_back({akey, app.label, {}, !is_local_ws, false, false});
    open_ctx_kids.push_back({akey, app.label, {}, {}, !is_local_ws, false, false});
  }

  // 右上角「...」菜单：复制为 Markdown / 下载会话日志 / 复制 Session ID / 在应用中打开 > / 提交反馈
  pushDd(L"copy_md", std::wstring(ctrl->tr(L"复制为 Markdown", L"Copy as Markdown")), DshIcon::Copy,
         ctrl->activeItems().empty(), false, false);
  pushDd(L"export_log", std::wstring(ctrl->tr(L"下载会话日志", L"Download session log")), DshIcon::ArrowDown,
         sid.empty(), false, false);
  pushDd(L"copy_id", std::wstring(ctrl->tr(L"复制 Session ID", L"Copy Session ID")), DshIcon::Copy,
         sid.empty(), false, false);
  pushDd(L"open_in", std::wstring(ctrl->tr(L"在应用中打开", L"Open in")), DshIcon::ExternalLink,
         !is_local_ws, true, false, std::move(open_dd_kids));
  pushDd(L"feedback", std::wstring(ctrl->tr(L"提交反馈", L"Feedback")), DshIcon::InfoCircle,
         false, true, false);

  // 标题右键菜单：置顶 / 重命名 / 未读 / 分叉 / 复制 ID / 在应用中打开 > / 归档
  if (!is_archived) {
    pushCtx(L"pin",
            is_pinned ? std::wstring(ctrl->tr(L"取消置顶", L"Unpin session"))
                      : std::wstring(ctrl->tr(L"置顶会话", L"Pin session")),
            is_pinned ? DshIcon::PinFilled : DshIcon::PinOutline);
  }
  pushCtx(L"rename", std::wstring(ctrl->tr(L"重命名", L"Rename")), DshIcon::EditPen,
          false, false, false, formatShortcutDisplay(ctrl->config(), "session.rename"));
  if (!is_archived) {
    pushCtx(L"unread",
            is_unread ? std::wstring(ctrl->tr(L"标为已读", L"Mark as read"))
                      : std::wstring(ctrl->tr(L"标为未读", L"Mark as unread")),
            is_unread ? DshIcon::MailRead : DshIcon::MailUnread);
  }
  pushCtx(L"fork", std::wstring(ctrl->tr(L"分叉会话", L"Fork session")), DshIcon::GitFork,
          !ctrl->canForkSession(sid), false, false, formatShortcutDisplay(ctrl->config(), "session.fork"));
  pushCtx(L"copy_id", std::wstring(ctrl->tr(L"复制 Session ID", L"Copy Session ID")),
          DshIcon::Copy, sid.empty(), true, false);
  pushCtx(L"open_in", std::wstring(ctrl->tr(L"在应用中打开", L"Open in")), DshIcon::ExternalLink,
          !is_local_ws, false, false, {}, std::move(open_ctx_kids));
  pushCtx(L"archive",
          is_archived ? std::wstring(ctrl->tr(L"取消归档", L"Unarchive"))
                      : std::wstring(ctrl->tr(L"归档会话", L"Archive session")),
          is_archived ? DshIcon::Unarchive : DshIcon::ArchiveBox,
          sid.empty(), true, false, formatShortcutDisplay(ctrl->config(), "session.archive"));

  m.on_command = [ctrl, sid, sess_cwd, is_archived](const std::wstring& cmd) {
    if (cmd.starts_with(L"open_app:")) {
      ctrl->openWorkspaceInApp(utf::wideToUtf8(cmd.substr(9)), sess_cwd);
    } else if (cmd == L"copy_md") {
      ctrl->copyActiveSessionAsMarkdown();
    } else if (cmd == L"feedback") {
      ctrl->openFeedbackDialog(0u, 0);
    } else if (cmd == L"rename" && !sid.empty()) {
      ctrl->openRenameForSession(sid);
    } else if (cmd == L"fork" && !sid.empty()) {
      if (sid == ctrl->activeSessionId()) ctrl->forkActiveSession();
      else ctrl->forkSessionById(sid);
    } else if (cmd == L"pin" && !sid.empty()) {
      ctrl->togglePinSession(sid);
    } else if (cmd == L"unread" && !sid.empty()) {
      ctrl->toggleSessionUnread(sid);
    } else if (cmd == L"copy_id" && !sid.empty()) {
      ctrl->copySessionId(sid);
    } else if (cmd == L"export_log" && !sid.empty()) {
      ctrl->exportActiveSessionLog();
    } else if (cmd == L"archive" && !sid.empty()) {
      if (is_archived) ctrl->setSessionArchived(sid, false);
      else ctrl->requestArchiveSession(sid);
    }
  };
  return m;
}

void renderSessionHeaderMenuRow(const DshPalette& pal,
                                const std::shared_ptr<SessionHeaderMenuData>& meta,
                                std::wstring_view key,
                                std::wstring_view label,
                                bool danger,
                                bool disabled,
                                bool has_children) {
  DshIcon ic = DshIcon::EditPen;
  if (auto it = meta->icons.find(std::wstring(key)); it != meta->icons.end()) ic = it->second;
  std::wstring_view sc;
  if (auto it = meta->shortcuts.find(std::wstring(key)); it != meta->shortcuts.end()) sc = it->second;

  el::ui::Row(
      el::Mod().fillMaxWidth().fillMaxHeight().padding(8.f, 0.f).gapSize(6.f).alignItems(el::Align::Center),
      [&]() {
        const el::Color ic_col = disabled ? pal.text_muted : (danger ? pal.danger : pal.text_secondary);
        const auto txt_tok = disabled ? el::Tk::kColorTextDisabled
                                      : (danger ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary);
        renderDshIcon(ic, 14.f, ic_col);
        el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
        mf.size = 13.f;
        el::ui::TextProps tp{label, el::Tk::kFontBase, txt_tok};
        tp.fontSpec = &mf;
        tp.wrap = false;
        tp.maxLines = 1;
        el::ui::Text(tp, el::Mod().growWeight(1.f));
        if (!sc.empty()) {
          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
          sf.size = 11.5f;
          el::ui::TextProps sp{sc, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          sp.fontSpec = &sf;
          sp.wrap = false;
          sp.maxLines = 1;
          el::ui::Text(sp);
        }
        if (has_children) {
          renderVecIcon(L"chevron-right", 12.f, disabled ? pal.text_muted : pal.text_tertiary);
        }
      });
}

// 顶栏当前会话定时任务快捷入口（28x28 纯图标圆钮，仅 1 条时直开详情，多条展示 336px 浮层）
void renderSessionSchedulesHeaderBtn(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const std::string& sid = ctrl->activeSessionId();
  if (sid.empty()) return;
  auto mine = ctrl->activeSchedulesForSession(sid);
  if (mine.empty()) return;

  const bool en = ctrl->isEnglish();
  const int64_t now_ms = nowEpochMs();
  const std::string sys_tz = agent::detectSystemIanaTimeZone();

  // 仅存在单条定时任务时点击直接以右侧 Dock 页签打开任务详情
  if (mine.size() == 1u) {
    const std::string sole_id = mine.front()->id;
    el::ui::Key(0xD5081u, [&]() {
      renderDshTooltip(
          ctrl->tr(L"查看会话定时任务", L"Open session schedule"),
          el::Placement::BelowEnd,
          [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 14.f, el::Color(0u), 0.f,
                el::ui::makeClickHandler([ctrl, sole_id]() {
                  ctrl->openScheduleTaskInDock(sole_id);
                }),
                [&]() { renderDshIcon(DshIcon::CalendarClock, 16.f, pal.text_secondary); });
          },
          {}, 400);
    });
    return;
  }

  // 多任务按逾期优先、其次按最近下次运行时间升序排序
  std::stable_sort(mine.begin(), mine.end(), [now_ms](const ScheduledItemView* a, const ScheduledItemView* b) {
    const int64_t na = taskEffectiveNextRunMs(*a);
    const int64_t nb = taskEffectiveNextRunMs(*b);
    const bool oa = (na > 0 && na <= now_ms);
    const bool ob = (nb > 0 && nb <= now_ms);
    if (oa != ob) return oa;
    if (na > 0 && nb > 0) return na < nb;
    return na > nb;
  });

  el::ui::Key(0xD508u, [&]() {
    auto open_st = el::ui::UseState(false);
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());
    auto clock_tick = el::ui::UseState<uint64_t>(0u);
    auto timer_armed = el::ui::UseState(false);

    // 仅在浮层展开时启用 1 秒倒计时刷新，收起时零定时器
    if (open_st.get() && !timer_armed.peek()) {
      timer_armed.mutate() = true;
      el::postDelayed(1.0, [open_st, clock_tick, timer_armed]() mutable {
        if (!timer_armed.valid() || !clock_tick.valid()) return;
        timer_armed.mutate() = false;
        if (open_st.valid() && open_st.peek()) {
          clock_tick.set(clock_tick.peek() + 1u);
        }
      });
    }
    (void)clock_tick.get();

    el::ui::PopoverProps pp;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.placement = el::Placement::BelowEnd;
    pp.showArrow = false;
    pp.menuSurface = true;
    pp.paddingX = 4.f;
    pp.paddingY = 4.f;
    pp.anchorMargin = 4.f;
    pp.autoClose = true;
    pp.width = 336.f;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };
    pp.onOpenChange = [open_st](bool v) mutable { open_st.set(v); };

    el::ui::Popover(
        pp,
        [&]() {
          const std::wstring tip =
              en ? (std::to_wstring(mine.size()) + L" active automations")
                 : (std::to_wstring(mine.size()) + L" 个已开启的自动化任务");
          renderDshTooltip(
              tip,
              el::Placement::BelowEnd,
              [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                    open_st.get() ? pal.bg_hover : el::Color(0u),
                    pal.bg_hover, 14.f, el::Color(0u), 0.f, {},
                    [&]() { renderDshIcon(DshIcon::CalendarClock, 16.f, pal.text_secondary); });
              },
              {}, 400, open_st.get());
        },
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().padding(6.f).gapSize(4.f), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().padding(4.f, 2.f).alignItems(el::Align::Center), [&]() {
              el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
              hf.size = 13.f;
              hf.lineHeight = 20.f;
              hf.weight = 500;
              el::ui::TextProps hp{ctrl->tr(L"会话定时任务", L"Session schedules"),
                                   el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              hp.fontSpec = &hf;
              el::ui::Text(hp, el::Mod().growWeight(1.f));
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(24.f).padding(6.f, 0.f).alignItems(el::Align::Center)
                      .cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                  el::ui::makeClickHandler([ctrl, hide_fn]() {
                    if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                    ctrl->setActivePage(MainPage::Schedules);
                  }),
                  [&]() {
                    el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                    lf.size = 12.f;
                    lf.lineHeight = 18.f;
                    el::ui::TextProps lp{ctrl->tr(L"管理全部", L"Manage all"),
                                         el::Tk::kFontBase, el::Tk::kColorPrimary};
                    lp.fontSpec = &lf;
                    el::ui::Text(lp);
                  });
            });

            for (const auto* s : mine) {
              const std::string tid = s->id;
              const int64_t next_ms = taskEffectiveNextRunMs(*s);
              const bool overdue = (next_ms > 0 && next_ms <= now_ms);
              const std::wstring freq = formatScheduleFrequency(*s, en, sys_tz, true);
              std::wstring next_line;
              if (next_ms > 0) {
                const auto parts = formatNextRunParts(next_ms, now_ms, en);
                next_line = (en ? L"Next: " : L"下次 ") + parts.absolute;
                if (!parts.relative.empty()) next_line += L" " + parts.relative;
              }

              el::ui::Key(std::hash<std::string>{}("hdr_sched:" + tid), [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fillMaxWidth()
                        .padding(8.f, 7.f)
                        .gapSize(8.f)
                        .alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    overdue ? pal.warning.withAlpha(0.10f) : el::Color(0u),
                    overdue ? pal.warning.withAlpha(0.16f) : pal.bg_hover,
                    10.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([ctrl, tid, hide_fn]() {
                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                      ctrl->openScheduleTaskInDock(tid);
                    }),
                    [&]() {
                      el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                        tf.size = 13.f;
                        tf.lineHeight = 19.f;
                        tf.weight = 500;
                        const std::wstring title = !s->title.empty() ? s->title : s->prompt;
                        el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        tp.fontSpec = &tf;
                        tp.maxLines = 1;
                        tp.ellipsis = true;
                        el::ui::Text(tp);

                        if (!freq.empty()) {
                          el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
                          ff.size = 11.5f;
                          ff.lineHeight = 16.f;
                          el::ui::TextProps fp{freq, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                          fp.fontSpec = &ff;
                          fp.maxLines = 1;
                          fp.ellipsis = true;
                          el::ui::Text(fp);
                        }

                        if (!next_line.empty()) {
                          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                          sf.size = 11.5f;
                          sf.lineHeight = 16.f;
                          el::ui::TextProps sp{next_line, el::Tk::kFontBase,
                                               overdue ? warnLabelToken() : el::Tk::kColorTextPlaceholder};
                          sp.fontSpec = &sf;
                          sp.maxLines = 1;
                          sp.ellipsis = true;
                          el::ui::Text(sp);
                        }
                      });

                      renderDshTooltip(
                          ctrl->tr(L"删除任务", L"Delete task"),
                          el::Placement::AboveCenter,
                          [&]() {
                            renderSmallIconBtn(
                                24.f,
                                [&]() { renderDshIcon(DshIcon::Trash, 13.f, pal.text_tertiary); },
                                [ctrl, tid]() { (void)ctrl->deleteScheduledTask(tid); });
                          },
                          {}, 400);
                    });
              });
            }
          });
        });
  });
}

// 顶栏子代理血缘面包屑与同级子代理切换器（附标题右键菜单）
void renderSessionTitleOrLineage(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 const std::shared_ptr<SessionHeaderMenuData>& hdr_menu) {
  el::ui::ContextMenuProps title_ctx;
  title_ctx.items = &hdr_menu->ctx_items;
  title_ctx.minWidth = 216.f;
  title_ctx.onCommand = hdr_menu->on_command;
  title_ctx.itemSlot = [pal, hdr_menu](const el::ui::ContextMenuItem& item) {
    renderSessionHeaderMenuRow(pal, hdr_menu, item.key, item.label, item.danger, item.disabled, !item.children.empty());
  };

  const auto& lin = ctrl->activeSubagentLineage();
  if (!lin.is_subagent) {
    el::ui::ContextMenu(title_ctx, [&]() {
      el::ui::Box(el::Mod().padding(8.f, 4.f).minSize(0.f, 20.f), [&]() {
        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
        tf.size = 14.f;
        tf.lineHeight = 20.f;
        tf.weight = 500;
        el::ui::TextProps tp{ctrl->activeSessionTitle(), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &tf;
        tp.maxLines = 1;
        tp.ellipsis = true;
        const float title_max_w = std::max(120.f, std::min(420.f, resolveCenterPaneWidth(ctrl) - 180.f));
        el::ui::Text(tp, el::Mod().maxSize(title_max_w, 20.f));
      });
    });

    renderSessionTeamAndSubagentsChip(ctrl, pal);
    return;
  }

  el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
    // 多级祖先：从根到祖父依次可点击；超过两层时首尾保留，中段收进键盘可达的菜单。
    auto render_ancestor_sep = [&]() {
      el::ui::TextProps ap_sep{L"/", el::Tk::kFontBase, el::Tk::kColorTextDisabled};
      el::FontSpec ap_sep_f = el::Tok::font(el::Tk::kFontBase);
      ap_sep_f.size = 13.5f;
      ap_sep.fontSpec = &ap_sep_f;
      el::ui::Text(ap_sep);
    };
    auto ancestor_title = [&](const SubagentLineageCrumb& anc) {
      // anc.title 已由 AppController 用共享 catalog 的 role/name 校正；只用真实会话标题覆盖，不让占位 raw id 反向覆盖。
      std::wstring title = anc.title;
      const std::wstring idw = utf::utf8ToWide(anc.session_id);
      for (const auto& sr : ctrl->sessions()) {
        if (sr.id != anc.session_id || sr.title.empty()) continue;
        const bool placeholder = sr.title.size() <= idw.size() && idw.compare(0, sr.title.size(), sr.title) == 0;
        if (!placeholder) title = sr.title;
        break;
      }
      return title;
    };
    const size_t anc_count = lin.ancestors.size();
    for (size_t ai = 0; ai < anc_count; ++ai) {
      if (anc_count > 2 && ai > 0 && ai + 1 < anc_count) {
        if (ai == 1) {
          // 折叠中段不再丢失：点击或聚焦后 Enter/Space 展开菜单，选择后回到该祖先会话。
          std::vector<el::ui::DropdownItem> hidden_items;
          for (size_t hi = 1; hi + 1 < anc_count; ++hi) {
            const auto& hidden = lin.ancestors[hi];
            if (hidden.session_id.empty()) continue;
            hidden_items.push_back({utf::utf8ToWide(hidden.session_id), ancestor_title(hidden)});
          }
          if (!hidden_items.empty()) {
            el::ui::DropdownProps hp;
            hp.items = &hidden_items;
            hp.placement = el::Placement::BelowStart;
            hp.minWidth = 180.f;
            hp.onCommand = [ctrl](std::wstring sid) {
              if (!sid.empty()) ctrl->selectSession(utf::wideToUtf8(sid));
            };
            el::ui::Dropdown(hp, [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(28.f).padding(5.f, 0.f).gapSize(2.f)
                      .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, {},
                  [&]() {
                    el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                    mf.size = 13.5f;
                    el::ui::TextProps more{L"…", el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                    more.fontSpec = &mf;
                    el::ui::Text(more);
                    renderDshIcon(DshIcon::ChevronDown, 10.f, pal.text_tertiary);
                  });
            });
          }
          render_ancestor_sep();
        }
        continue;
      }
      const auto& anc = lin.ancestors[ai];
      if (anc.session_id.empty()) continue;
      const std::wstring anc_title = ancestor_title(anc);
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fixedHeight(28.f).padding(6.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
          el::ui::makeActivatableHandler([ctrl, aid = anc.session_id]() { ctrl->selectSession(aid); }),
          [&]() {
            el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
            af.size = 13.5f;
            el::ui::TextProps ap{anc_title, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            ap.fontSpec = &af;
            ap.maxLines = 1;
            ap.ellipsis = true;
            el::ui::Text(ap, el::Mod().maxSize(180.f, 22.f));
          },
          el::Color(0u), true);
      render_ancestor_sep();
    }
    // 父会话面包屑绑定到父会话 ID 的专属右键菜单，避免在子代理页右键父标题误操作子代理
    const SessionHeaderMeta parent_meta = resolveSessionHeaderMeta(ctrl, lin.parent_session_id);
    auto parent_menu = std::make_shared<SessionHeaderMenuData>(
        buildSessionHeaderMenu(ctrl, parent_meta));
    el::ui::ContextMenuProps parent_ctx;
    parent_ctx.items = &parent_menu->ctx_items;
    parent_ctx.minWidth = 216.f;
    parent_ctx.onCommand = parent_menu->on_command;
    parent_ctx.itemSlot = [pal, parent_menu](const el::ui::ContextMenuItem& it) {
      renderSessionHeaderMenuRow(pal, parent_menu, it.key, it.label, it.danger, it.disabled,
                                 !it.children.empty());
    };
    el::ui::ContextMenu(parent_ctx, [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fixedHeight(28.f).padding(6.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
          [ctrl, pid = lin.parent_session_id](el::Event& ev) {
            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
              if (!pid.empty()) ctrl->selectSession(pid);
              ev.stop();
              return true;
            }
            return false;
          },
          [&]() {
            el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
            pf.size = 13.5f;
            el::ui::TextProps pp{lin.parent_title, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            pp.fontSpec = &pf;
            pp.maxLines = 1;
            pp.ellipsis = true;
            el::ui::Text(pp, el::Mod().maxSize(220.f, 22.f));
          });
    });

    el::FontSpec sepf = el::Tok::font(el::Tk::kFontBase);
    sepf.size = 13.5f;
    el::ui::TextProps sepp{L"/", el::Tk::kFontBase, el::Tk::kColorTextDisabled};
    sepp.fontSpec = &sepf;
    el::ui::Text(sepp);

    std::vector<el::ui::DropdownItem> sib_items;
    for (const auto& sb : lin.siblings) {
      if (sb.child_session_id.empty() || sb.external || sb.mode == "external") continue;
      std::wstring lbl = !sb.role_title.empty() ? sb.role_title : (!sb.agent_type.empty() ? sb.agent_type : L"subagent");
      if (sb.child_session_id == ctrl->activeSessionId()) lbl = L"✓ " + lbl;
      sib_items.push_back({utf::utf8ToWide(sb.child_session_id), std::move(lbl)});
    }
    // 当前子代理自己已派生的直接子智能体（实时来自 active projection）；缩进区分层级。
    bool has_usable_child = false;
    for (const auto& ch : lin.children) {
      if (ch.child_session_id.empty() || ch.external || ch.mode == "external") continue;
      has_usable_child = true;
      std::wstring lbl = !ch.role_title.empty() ? ch.role_title : (!ch.agent_type.empty() ? ch.agent_type : L"subagent");
      sib_items.push_back({utf::utf8ToWide(ch.child_session_id), L"  ↳ " + lbl});
    }

    const std::wstring cur_lbl = !lin.self_role.empty() ? lin.self_role : ctrl->activeSessionTitle();
    if (sib_items.size() > 1 || has_usable_child) {
      el::ui::Key(0xD505u, [&]() {
        auto sub_open = el::ui::UseState(false);
        el::ui::DropdownProps dp;
        dp.items = &sib_items;
        dp.placement = el::Placement::BelowStart;
        dp.onVisibleChange = [sub_open](bool o) mutable { sub_open.set(o); };
        dp.onCommand = [ctrl](std::wstring cid) { ctrl->selectSession(utf::wideToUtf8(cid)); };
        el::ui::ContextMenu(title_ctx, [&]() {
          el::ui::Dropdown(dp, [&]() {
            // 子代理切换触发器：28px 无框透明按钮 + ChevronsUpDown 双箭头
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedHeight(28.f).padding(6.f, 0.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                sub_open.get() ? pal.bg_hover : el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, {},
                [&]() {
                  el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                  cf.size = 14.f;
                  cf.weight = 500;
                  el::ui::TextProps cp{cur_lbl, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  cp.fontSpec = &cf;
                  cp.maxLines = 1;
                  cp.ellipsis = true;
                  el::ui::Text(cp, el::Mod().maxSize(220.f, 22.f));
                  renderDshIcon(DshIcon::ChevronsUpDown, 13.f, pal.text_tertiary);
                });
          });
        });
      });
    } else {
      el::ui::ContextMenu(title_ctx, [&]() {
        el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
        cf.size = 14.f;
        cf.weight = 500;
        el::ui::TextProps cp{cur_lbl, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        cp.fontSpec = &cf;
        cp.maxLines = 1;
        cp.ellipsis = true;
        el::ui::Text(cp, el::Mod().maxSize(220.f, 24.f));
      });
    }
  });
}

}  // namespace

void renderChatSessionHeader(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const std::wstring& dock_shortcut) {
  // 单次解析活跃会话元数据并按依赖键记忆化顶栏菜单数据，避免滚动/流式帧重复重建 20+ 菜单项
  const SessionHeaderMeta cur_meta = resolveSessionHeaderMeta(ctrl);
  uint64_t menu_key = 14695981039346656037ULL;
  auto mixMenu = [&](uint64_t v) noexcept {
    menu_key ^= v + 0x9E3779B97F4A7C15ULL + (menu_key << 6) + (menu_key >> 2);
  };
  mixMenu(std::hash<std::string>{}(cur_meta.sid));
  mixMenu(std::hash<std::string>{}(cur_meta.cwd));
  mixMenu(static_cast<uint64_t>(cur_meta.pinned) |
          (static_cast<uint64_t>(cur_meta.unread) << 1) |
          (static_cast<uint64_t>(cur_meta.archived) << 2) |
          (static_cast<uint64_t>(ctrl->activeItems().empty()) << 3) |
          (static_cast<uint64_t>(ctrl->isEnglish()) << 4) |
          (static_cast<uint64_t>(ctrl->canForkSession(cur_meta.sid)) << 5));
  mixMenu(std::hash<std::wstring>{}(formatShortcutDisplay(ctrl->config(), "session.rename")));
  mixMenu(std::hash<std::wstring>{}(formatShortcutDisplay(ctrl->config(), "session.fork")));
  mixMenu(std::hash<std::wstring>{}(formatShortcutDisplay(ctrl->config(), "session.archive")));
  const auto hdr_menu = el::ui::UseMemo<std::shared_ptr<SessionHeaderMenuData>>(
      menu_key, [&]() { return std::make_shared<SessionHeaderMenuData>(buildSessionHeaderMenu(ctrl, cur_meta)); });
  const bool show_code_work_view = ctrl->config().show_code_work_view;
  const bool stats_tab_enabled = ctrl->isPluginActive("session-inspector");
  const bool show_tabs = show_code_work_view || stats_tab_enabled;
  // 若目标页签已隐藏，安全回退至对话页签
  if ((!stats_tab_enabled && ctrl->activeConversationTab() == ConversationTab::Statistics) ||
      (!show_code_work_view && ctrl->activeConversationTab() == ConversationTab::Trajectory)) {
    ctrl->setConversationTab(ConversationTab::Chat);
  }

  // React 座位：会话顶栏、标题前导、会话头与子代理血缘
  ctrl->uiPluginHost().renderSeat(pal,
      "conversation.header,conversation.header.leading,conversation.session.header,conversation.session.header.lineage", 36.f);

  // 活跃会话顶栏第 1 行（总高 76px：10px 顶距 + 30px 标题行 + 10px 间距 + 25px 标签栏 + 0.5px 底线）
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(show_tabs ? 40.f : 50.f)
          .padding(20.f, 10.f, 12.f, show_tabs ? 0.f : 10.f)
          .gapSize(10.f)
          .alignItems(el::Align::Center),
      [&]() {
        el::ui::Row(
            el::Mod().growWeight(1.f).minSize(0.f, 28.f).gapSize(10.f).alignItems(el::Align::Center).clipContent(),
            [&]() {
              renderSessionTitleOrLineage(ctrl, pal, hdr_menu);

              const auto& rec_preset = ctrl->activeSessionRecordedPreset();
              if (!ctrl->isActiveSessionPresetSelectable() && rec_preset.has_value() && !rec_preset->empty()) {
                const std::string& sess_preset = *rec_preset;
                const bool compact_preset = (resolveCenterPaneWidth(ctrl) < 460.f);
                el::ui::Key(0xD507u, [&]() {
                  const std::wstring sess_preset_lbl = ctrl->presetDisplayLabel(sess_preset);
                  const std::wstring sess_preset_desc = ctrl->presetDisplayDescription(sess_preset);
                  const std::wstring tip_text =
                      compact_preset
                          ? (sess_preset_desc.empty()
                                 ? sess_preset_lbl
                                 : (sess_preset_lbl + L" · " + sess_preset_desc))
                          : (sess_preset_desc.empty()
                                 ? std::wstring(ctrl->tr(L"本任务的 Agent 预设，在任务开始时确定",
                                                         L"The agent preset chosen when this task started"))
                                 : sess_preset_desc);
                  renderDshTooltip(
                      tip_text,
                      el::Placement::BelowStart,
                      [&]() {
                        // 预设标签：窄于 460px 时收拢为纯图标并保留 Tooltip
                        el::ui::Row(
                            el::Mod()
                                .fixedHeight(22.f)
                                .maxSize(compact_preset ? 22.f : 180.f, 22.f)
                                .padding(0.f, 0.f, compact_preset ? 0.f : 2.f, 0.f)
                                .gapSize(4.f)
                                .alignItems(el::Align::Center),
                            [&]() {
                              renderDshIcon(DshIcon::BotPreset, 14.f, pal.text_tertiary);
                              if (!compact_preset) {
                                el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                                pf.size = 12.f;
                                pf.lineHeight = 22.f;
                                el::ui::TextProps pp{sess_preset_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                pp.fontSpec = &pf;
                                pp.maxLines = 1;
                                pp.ellipsis = true;
                                el::ui::Text(pp, el::Mod().maxSize(156.f, 22.f));
                              }
                            });
                      },
                      {}, 400);
                });
              }
            });

        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          // React 座位 conversation.session.header.utilities / .actions：会话头部右侧插件组件（无条目时不占位）
          for (const char* seat_name : {"conversation.session.header.utilities", "conversation.session.header.actions", "conversation.session.header.corner"}) {
            if (!ctrl->uiPluginHost().seatHasEntries(seat_name)) continue;
            if (auto seat = ctrl->uiPluginHost().seatSurface(seat_name)) {
              seat->bindToCurrentWindow();
              const std::string seat_key_name(seat_name);
              const uint64_t seat_ui_key = seat_key_name == "conversation.session.header.utilities" ? 0x53454855u
                                          : seat_key_name == "conversation.session.header.actions" ? 0x53454841u
                                                                                                : 0x53454843u;
              el::ui::Key(seat_ui_key, [seat]() {
                el::ui::NativeWebViewProps wp;
                wp.controller = seat->controller();
                wp.visible = true;
                wp.showToolbar = false;
                wp.devTools = true;
                wp.airspaceAutoHide = true;
                el::ui::NativeWebView(wp, el::Mod().fixedWidth(120.f).fixedHeight(28.f));
              });
            }
          }
          el::ui::Key(0xD509u, [&]() { renderSessionIslandToggle(ctrl, pal); });
          renderSessionSchedulesHeaderBtn(ctrl, pal);

          el::ui::Key(0xD504u, [&]() {
            auto more_open = el::ui::UseState(false);
            el::ui::DropdownProps sdp;
            sdp.items = &hdr_menu->dd_items;
            sdp.placement = el::Placement::BelowEnd;
            sdp.minWidth = 216.f;
            sdp.onVisibleChange = [more_open](bool o) mutable { more_open.set(o); };
            sdp.itemSlot = [pal, hdr_menu](const el::ui::DropdownItem& item) {
              renderSessionHeaderMenuRow(pal, hdr_menu, item.key, item.label, item.danger, item.disabled, !item.children.empty());
            };
            sdp.onCommand = hdr_menu->on_command;
            renderDshTooltip(
                ctrl->tr(L"更多操作", L"More actions"),
                el::Placement::BelowEnd,
                [&]() {
                  el::ui::Dropdown(sdp, [&]() {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod()
                            .fixedWidth(28.f)
                            .fixedHeight(28.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center)
                            .cursorShape(el::CursorShape::Hand),
                        more_open.get() ? pal.bg_hover : el::Color(0u),
                        pal.bg_hover, 8.f, el::Color(0u), 0.f, {},
                        [&]() { renderDshIcon(DshIcon::MoreHorizontal, 15.f, pal.text_secondary); });
                  });
                },
                {}, 500, more_open.get());
          });

          if (!ctrl->isDockOpen()) {
            el::ui::Key(0xD503u, [&]() {
              renderDshTooltip(
                  ctrl->tr(L"打开侧边栏", L"Open sidebar"),
                  el::Placement::BelowEnd,
                  [&]() {
                    renderSmallIconBtn(
                        28.f,
                        [&]() { renderDshIcon(DshIcon::PanelRight, 15.f, pal.text_secondary); },
                        [ctrl]() { ctrl->toggleDock(); });
                  },
                  dock_shortcut, 500);
            });
          }
        });
      });

  // 活跃会话顶栏第 2 行：按配置与插件状态挂载「对话」「轨迹」「统计」页签 + 「...」更多视图菜单
  if (show_tabs) {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(35.f)
            .padding(28.f, 0.f, 20.f, 0.f)
            .gapSize(20.f)
            .alignItems(el::Align::Center),
        [&]() {
          std::vector<SlidingTabItem> tabs = {
              {static_cast<int>(ConversationTab::Chat), ctrl->tr(L"对话", L"Chat")},
          };
          if (show_code_work_view) {
            tabs.push_back({static_cast<int>(ConversationTab::Trajectory), ctrl->tr(L"轨迹", L"Trajectory")});
          }
          if (stats_tab_enabled) {
            tabs.push_back({static_cast<int>(ConversationTab::Statistics), ctrl->tr(L"统计", L"Statistics")});
          }
          const int cur_tab = static_cast<int>(ctrl->activeConversationTab());
          renderSlidingUnderlineTabs(
              tabs,
              cur_tab,
              pal.accent,
              35.f,
              32.f,
              13.f,
              [ctrl](int k) { ctrl->setConversationTab(static_cast<ConversationTab>(k)); });

          // 视图更多菜单：22×22 触发器 + 13px 横三点，展开「浏览更多插件 / 创建你的插件」
          el::ui::Key(0xD50Bu, [&]() {
            auto views_open = el::ui::UseState(false);
            std::vector<el::ui::DropdownItem> view_items = {
                {L"browse_plugins", std::wstring(ctrl->tr(L"浏览更多插件", L"Browse other plugins"))},
                {L"create_plugin", std::wstring(ctrl->tr(L"创建你的插件", L"Create your plugin"))},
            };
            el::ui::DropdownProps vdp;
            vdp.items = &view_items;
            vdp.placement = el::Placement::BelowStart;
            vdp.minWidth = 220.f;
            vdp.onVisibleChange = [views_open](bool o) mutable { views_open.set(o); };
            vdp.itemSlot = [pal](const el::ui::DropdownItem& item) {
              const DshIcon ic = (item.key == L"create_plugin") ? DshIcon::PlusThin : DshIcon::Puzzle;
              el::ui::Row(
                  el::Mod().fillMaxWidth().fillMaxHeight().padding(8.f, 0.f).gapSize(8.f).alignItems(el::Align::Center),
                  [&]() {
                    renderDshIcon(ic, 15.f, pal.text_secondary);
                    el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                    mf.size = 13.f;
                    mf.lineHeight = 20.f;
                    el::ui::TextProps tp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    tp.fontSpec = &mf;
                    el::ui::Text(tp, el::Mod().growWeight(1.f));
                  });
            };
            vdp.onCommand = [ctrl](std::wstring cmd) {
              if (cmd == L"browse_plugins") ctrl->openPluginsPage();
              else if (cmd == L"create_plugin") ctrl->startCreatePluginDraft();
            };

            renderDshTooltip(
                ctrl->tr(L"更多视图", L"More views"),
                el::Placement::BelowStart,
                [&]() {
                  el::ui::Dropdown(vdp, [&]() {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod()
                            .fixedWidth(22.f)
                            .fixedHeight(22.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center)
                            .cursorShape(el::CursorShape::Hand),
                        views_open.get() ? pal.bg_hover : el::Color(0u),
                        pal.bg_hover, 6.f, el::Color(0u), 0.f, {},
                        [&]() { renderDshIcon(DshIcon::MoreHorizontal, 13.f, pal.text_secondary); });
                  });
                },
                {}, 400, views_open.get());
          });
          // React 座位 conversation.session.header.views.actions：视图页签行右侧的插件动作（无条目时不占位）
          if (ctrl->uiPluginHost().seatHasEntries("conversation.session.header.views.actions")) {
            if (auto seat = ctrl->uiPluginHost().seatSurface("conversation.session.header.views.actions")) {
              seat->bindToCurrentWindow();
              el::ui::Key(0x53454856u, [seat]() {
                el::ui::NativeWebViewProps wp;
                wp.controller = seat->controller();
                wp.visible = true;
                wp.showToolbar = false;
                wp.devTools = true;
                wp.airspaceAutoHide = true;
                el::ui::NativeWebView(wp, el::Mod().fixedWidth(120.f).fixedHeight(28.f));
              });
            }
          }
        });
  }
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
}

}  // namespace dsh::ui
