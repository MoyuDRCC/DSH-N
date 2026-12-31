#include "ui/views/chat/session_panel_view.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "exec/runtime/job_manager.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/model/activity_rules.h"
#include "ui/model/session_panel_budget.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace dsh::ui {

namespace {

bool primaryPointerDown() noexcept {
#ifdef _WIN32
  return (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
#else
  return true;
#endif
}

uint64_t hashStr64(std::string_view sv) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char ch : sv) {
    h ^= ch;
    h *= 1099511628211ULL;
  }
  return h;
}

// 将本地化模板中的占位符替换成实际值（例如退出码 {code}）。
std::wstring trWithValue(const std::shared_ptr<AppController>& ctrl,
                         const wchar_t* zh, const wchar_t* en,
                         std::wstring_view token, const std::wstring& value) {
  std::wstring out(ctrl->tr(zh, en));
  const std::wstring tok(token);
  const size_t pos = out.find(tok);
  if (pos != std::wstring::npos) out.replace(pos, tok.size(), value);
  return out;
}

// 后台任务悬停命令预览：最多约 200 字符，超出以省略号收尾。
constexpr size_t kJobHoverCommandMaxChars = 200;
std::wstring truncateJobCommand(const std::wstring& command) {
  if (command.size() <= kJobHoverCommandMaxChars) return command;
  return command.substr(0, kJobHoverCommandMaxChars) + L"…";
}

el::Color dotColorForStatus(SessionActivityStatus st, const DshPalette& pal) noexcept {
  switch (st) {
    case SessionActivityStatus::Attention: return pal.warning;
    case SessionActivityStatus::Running:  return pal.accent;
    case SessionActivityStatus::Waiting:  return pal.text_muted;
    case SessionActivityStatus::Done:     return pal.success;
    case SessionActivityStatus::Failed:   return pal.danger;
    case SessionActivityStatus::Canceled: return pal.text_muted;
    case SessionActivityStatus::Inactive: return pal.text_muted;
  }
  return pal.text_muted;
}

std::wstring_view statusLabelFor(SessionActivityStatus st, const std::shared_ptr<AppController>& ctrl) noexcept {
  switch (st) {
    case SessionActivityStatus::Attention: return ctrl->tr(L"需要处理", L"Needs attention");
    case SessionActivityStatus::Running:  return ctrl->tr(L"运行中", L"Running");
    case SessionActivityStatus::Waiting:  return ctrl->tr(L"等待中", L"Waiting");
    case SessionActivityStatus::Done:     return ctrl->tr(L"已完成", L"Done");
    case SessionActivityStatus::Failed:   return ctrl->tr(L"失败", L"Failed");
    case SessionActivityStatus::Canceled: return ctrl->tr(L"已取消", L"Canceled");
    case SessionActivityStatus::Inactive: return ctrl->tr(L"未运行", L"Inactive");
  }
  return ctrl->tr(L"未运行", L"Inactive");
}

DshIcon mapExternalActionIcon(std::string_view name) noexcept {
  if (name == "panel-right" || name == "sidebar") return DshIcon::PanelRight;
  if (name == "external-link" || name == "goto") return DshIcon::ExternalLink;
  if (name == "play") return DshIcon::PlayTriangle;
  if (name == "stop") return DshIcon::StopSquare;
  if (name == "refresh") return DshIcon::Refresh;
  if (name == "copy") return DshIcon::Copy;
  if (name == "eye") return DshIcon::Eye;
  if (name == "trash") return DshIcon::Trash;
  if (name == "settings") return DshIcon::SettingsGear;
  return DshIcon::ChevronRight;
}

void drawActivityStatusIcon(SessionActivityStatus st, const DshPalette& pal, bool blocked) {
  if (st == SessionActivityStatus::Running) {
    renderStateDot(SessionDotState::Ongoing, pal.text_tertiary, 14.f);
    return;
  }
  DshIcon icon = DshIcon::CircleOutline;
  el::Color col = pal.text_tertiary;
  switch (st) {
    case SessionActivityStatus::Attention: icon = DshIcon::WarningTriangle; col = pal.warning; break;
    case SessionActivityStatus::Waiting: icon = DshIcon::CircleOutline; col = blocked ? pal.warning : pal.text_tertiary; break;
    case SessionActivityStatus::Done: icon = DshIcon::CheckCircle; col = pal.success; break;
    case SessionActivityStatus::Failed: icon = DshIcon::CloseCircle; col = pal.danger; break;
    case SessionActivityStatus::Canceled: icon = DshIcon::StopSquare; col = pal.text_tertiary; break;
    default: icon = DshIcon::CircleOutline; col = pal.text_tertiary; break;
  }
  renderDshIcon(icon, 14.f, col);
}

// 点击活动行主体触发的主导航动作（子智能体主行点击跳转主对话，行尾按钮在侧边栏打开）
void triggerSectionRowAction(const std::shared_ptr<AppController>& ctrl,
                             const SessionPanelSection& sec,
                             const SessionPanelRow& row) {
  if (!row.clickable) return;
  if (sec.id == "change-requests") {
    ctrl->openDockTab(L"forge", ctrl->tr(L"变更请求", L"Change requests"));
  } else if (sec.id == "subagents" && !row.target_id.empty()) {
    ctrl->selectSession(row.target_id);
  } else if (sec.id == "sidechat" && !row.target_id.empty()) {
    ctrl->openSessionInDock(row.target_id, row.title);
  }
  ctrl->setSessionPanelOverlayOpen(false);
  restoreSessionPanelToggleFocus(false);
}

// 渲染活动行左侧悬浮详情卡内容（标题、状态行、描述正文）
void renderActivityHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    const SessionPanelSection& sec,
                                    const SessionPanelRow& row,
                                    const std::wstring& trail_label) {
  const ActivityTranslator tr_fn = [ctrl](const wchar_t* zh, const wchar_t* en) {
    return std::wstring(ctrl->tr(zh, en));
  };
  // 后台任务悬停标题优先 description，缺省用本地化类型名；列表行标题仍可能是完整命令。
  const std::wstring& hover_title =
      (sec.id == "background-jobs" && !row.hover_title.empty()) ? row.hover_title : row.title;
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
    tf.size = 14.f;
    tf.lineHeight = 20.f;
    tf.weight = 400;
    el::ui::TextProps ttp{hover_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    ttp.fontSpec = &tf;
    ttp.maxLines = 2;
    ttp.ellipsis = true;
    el::ui::Text(ttp, el::Mod().fillMaxWidth());

    el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
      if (sec.id == "environment" && row.may_edit_workspace) {
        renderDshIcon(DshIcon::CubePlaceholder, 14.f, pal.text_tertiary);
      } else {
        drawActivityStatusIcon(row.status, pal, row.blocked);
      }
      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
      sf.size = 12.f;
      sf.lineHeight = 20.f;
      // 活动可提供专用状态文案（CUA/任务/子智能体）；后台任务已含进度/终态原因/退出码优先级。
      std::wstring status_label;
      if (!row.status_text.empty()) {
        status_label = row.status_text;
      } else {
        status_label = std::wstring(statusLabelFor(row.status, ctrl));
      }
      el::ui::TextProps stp{status_label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      stp.fontSpec = &sf;
      el::ui::Text(stp);
      if (!trail_label.empty() && trail_label != status_label) {
        el::ui::TextProps sep{L"·", el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        sep.fontSpec = &sf;
        el::ui::Text(sep);
        el::FontSpec trf = el::Tok::font(el::Tk::kFontBase);
        trf.size = 12.f;
        trf.lineHeight = 20.f;
        trf.tabularNums = true;
        el::ui::TextProps trp{trail_label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        trp.fontSpec = &trf;
        el::ui::Text(trp);
      }
    });

    if (sec.id == "background-jobs") {
      // 后台任务悬停卡正文：等宽命令预览（最多 4 行），不展示输出预览文本。
      if (!row.command.empty()) {
        const std::wstring command_preview = truncateJobCommand(row.command);
        el::FontSpec df = el::Tok::font(el::Tk::kFontMono);
        df.size = 11.5f;
        df.lineHeight = 16.f;
        el::ui::TextProps dtp{command_preview, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
        dtp.fontSpec = &df;
        dtp.maxLines = 4;
        dtp.ellipsis = true;
        el::ui::Text(dtp, el::Mod().fillMaxWidth());
      }
    } else if (sec.id == "shared-tasks") {
      // 共享任务悬停描述行：负责人行 + 任务描述，最多 6 行。
      std::wstring lines = row.detail.empty()
                               ? std::wstring{}
                               : trWithValue(ctrl, L"负责人：{name}", L"Owner: {name}", L"{name}", row.detail);
      if (!row.extra_detail.empty()) {
        if (!lines.empty()) lines += L"\n";
        lines += row.extra_detail;
      }
      if (!lines.empty()) {
        el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
        df.size = 12.f;
        df.lineHeight = 16.f;
        el::ui::TextProps dtp{lines, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        dtp.fontSpec = &df;
        dtp.maxLines = 6;
        dtp.ellipsis = true;
        el::ui::Text(dtp, el::Mod().fillMaxWidth());
      }
    } else {
      if (!row.hover_detail.empty()) {
        el::FontSpec hdf = el::Tok::font(el::Tk::kFontBase);
        hdf.size = 12.f;
        hdf.lineHeight = 16.f;
        el::ui::TextProps hdtp{row.hover_detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        hdtp.fontSpec = &hdf;
        hdtp.maxLines = 6;
        hdtp.ellipsis = true;
        el::ui::Text(hdtp, el::Mod().fillMaxWidth());
      }
      if (!row.detail.empty()) {
        el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
        df.size = 12.f;
        df.lineHeight = 16.f;
        el::ui::TextProps dtp{row.detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        dtp.fontSpec = &df;
        dtp.maxLines = 6;
        dtp.ellipsis = true;
        el::ui::Text(dtp, el::Mod().fillMaxWidth());
      }
      if (!row.extra_detail.empty() && row.extra_detail != row.detail) {
        el::FontSpec ef = el::Tok::font(sec.id == "environment" ? el::Tk::kFontMono : el::Tk::kFontBase);
        ef.size = 11.5f;
        ef.lineHeight = 16.f;
        el::ui::TextProps etp{row.extra_detail,
                              sec.id == "environment" ? el::Tk::kFontMono : el::Tk::kFontBase,
                              el::Tk::kColorTextPlaceholder};
        etp.fontSpec = &ef;
        etp.maxLines = 6;
        etp.ellipsis = true;
        el::ui::Text(etp, el::Mod().fillMaxWidth());
      }
    }
    const bool show_duration = row.has_duration && !isActivityActiveGroup(row.status);
    if (row.has_tokens || show_duration) {
      el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
      ff.size = 12.f;
      ff.lineHeight = 20.f;
      ff.tabularNums = true;
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
        auto add_fact = [&](DshIcon icon, const std::wstring& label) {
          el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
            renderDshIcon(icon, 14.f, pal.text_tertiary);
            el::ui::TextProps ftp{label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            ftp.fontSpec = &ff;
            el::ui::Text(ftp);
          });
        };
        if (row.has_tokens) add_fact(DshIcon::DatabaseModels, formatActivityTokens(row.total_tokens, tr_fn));
        if (show_duration) add_fact(DshIcon::CalendarClock, formatActivityDuration(row.duration_ms, tr_fn));
      });
    }
  });
}

}  // namespace

namespace detail {

DshIcon iconForSessionPanelSection(std::string_view sec_id) noexcept {
  if (sec_id == "environment") return DshIcon::FolderOpen;
  if (sec_id == "change-requests") return DshIcon::GitFork;
  if (sec_id == "subagents") return DshIcon::BotPreset;
  if (sec_id == "sidechat") return DshIcon::QueueChat;
  if (sec_id == "shared-tasks") return DshIcon::QueueChat;
  if (sec_id == "background-jobs") return DshIcon::TerminalPrompt;
  if (sec_id == "computer-use-apps") return DshIcon::CursorPointer;
  return DshIcon::InfoCircle;
}

// 面板行同时接受鼠标点击与键盘 Enter/Space（焦点由 renderHoverSurface 的 focusable 提供）
el::EventFn makeRowActivationHandler(el::State<bool> hover_st, bool clickable, std::function<void()> on_click,
                                      std::function<void()> on_leave = {}) {
  auto activate = el::ui::makeActivatableHandler(std::move(on_click));
  return [hover_st, clickable, activate = std::move(activate), on_leave = std::move(on_leave)](el::Event& ev) mutable {
    if (ev.type == el::EventType::PointerEnter) { hover_st.set(true); return false; }
    if (ev.type == el::EventType::PointerLeave) {
      hover_st.set(false);
      if (on_leave) on_leave();
      return false;
    }
    if (!clickable) return false;
    return activate(ev);
  };
}


void renderSessionPanelContent(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const SessionPanelSnapshot& snap,
                               float panel_w,
                               float max_h) {
  auto expanded_rows = el::ui::UseState(std::unordered_map<std::string, std::string>{});
  auto expanded_folds = el::ui::UseState(std::unordered_set<std::string>{});
  auto collapsed_sections = el::ui::UseState(std::unordered_set<std::string>{});
  // 环境额外目录展开：-1 跟随默认（有不可用其他目录时自动展开），0/1 为用户选择。
  auto env_extra_expanded = el::ui::UseState(-1);
  auto drag_section_id = el::ui::UseState(std::string{});
  auto drag_start_y = el::ui::UseState(0.f);
  auto drag_drop_target = el::ui::UseState(std::string{});
  auto drag_drop_after = el::ui::UseState(false);
  auto live_tick_pending = el::ui::UseState(false);
  auto stop_confirm_job = el::ui::UseState(std::string{});
  auto stop_failed_job = el::ui::UseState(std::string{});
  auto stop_failed_until = el::ui::UseState<int64_t>(0);
  auto panel_session = el::ui::UseState(ctrl->activeSessionId());
  if (panel_session.get() != ctrl->activeSessionId()) {
    // 展开/折叠等瞬态属于当前会话，切换会话后不沿用上一会话的 UI 状态。
    expanded_rows.set({});
    expanded_folds.set({});
    collapsed_sections.set({});
    env_extra_expanded.set(-1);
    drag_section_id.set({});
    drag_drop_target.set({});
    drag_drop_after.set(false);
    stop_confirm_job.set({});
    stop_failed_job.set({});
    stop_failed_until.set(0);
    panel_session.set(ctrl->activeSessionId());
  }
  // 面板级共享悬浮卡分组协调器：同列表行间切换 0ms 热态即显，离开面板后 180ms 冷却
  auto hc_group = el::ui::UseMemo<std::shared_ptr<el::ui::HoverCardGroup>>(
      0x5EC40001ULL, []() { return std::make_shared<el::ui::HoverCardGroup>(); });
  auto contrib_store = ctrl->uiPluginHost().uiContributions();

  // 合并持久化顺序（environment 固定首位，其余分栏支持上下排序）
  std::vector<const SessionPanelSection*> ordered_secs;
  std::vector<std::string> ordered_ids;
  ordered_secs.reserve(snap.sections.size());
  ordered_ids.reserve(snap.sections.size());
  for (const auto& s : snap.sections) {
    if (s.id == "environment") {
      ordered_secs.push_back(&s);
      ordered_ids.push_back(s.id);
    }
  }
  const auto& saved_ord = ctrl->sessionPanelSectionOrder();
  for (const auto& oid : saved_ord) {
    if (oid == "environment") continue;
    for (const auto& s : snap.sections) {
      if (s.id == oid) {
        ordered_secs.push_back(&s);
        ordered_ids.push_back(s.id);
        break;
      }
    }
  }
  for (const auto& s : snap.sections) {
    if (s.id == "environment") continue;
    if (std::find(ordered_secs.begin(), ordered_secs.end(), &s) == ordered_secs.end()) {
      ordered_secs.push_back(&s);
      ordered_ids.push_back(s.id);
    }
  }
  // 记录每个分栏的窗口矩形，供拖拽时按指针落点半区计算 before/after 目标。
  auto section_refs = el::ui::UseState(std::make_shared<std::vector<el::NodeRef>>()).peek();
  section_refs->assign(ordered_secs.size(), el::NodeRef{});

  el::EmitSpec sspec;
  sspec.kind = el::ComponentKind::Box;
  sspec.layout = el::LayoutKind::Scroll;
  sspec.scroll.axis = el::Orientation::Vertical;
  sspec.scroll.showBar = true;
  sspec.hitTestable = true;
  sspec.onEvent = el::ui::makeHoverCardListHandler(hc_group);
  el::Emit(
      sspec, el::Mod().fillMaxWidth().maxSize(panel_w, max_h),
      [&]() {
        el::ui::Column(
            el::Mod().fillMaxWidth().padding(8.f, 6.f).gapSize(0.f),
            [&]() {
              // 会话面板活动项、环境行、分区与分区动作插件槽位
              ctrl->uiPluginHost().renderSeat(pal, "conversation.session.panel.activity.icon,conversation.session.panel.activity.item.status,conversation.session.panel.activity.item.details,conversation.session.panel.activity.item.content,conversation.session.panel.environment.row,conversation.session.panel.section,conversation.session.panel.section.actions", 36.f);
              if (snap.sections.empty()) {
                el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                ef.size = 12.f;
                ef.lineHeight = 18.f;
                el::ui::TextProps etp{ctrl->tr(L"当前会话暂无活动项", L"No active items in this session"),
                                      el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                etp.fontSpec = &ef;
                el::ui::Text(etp, el::Mod().padding(6.f, 8.f));
                return;
              }

              // 预先按 10 项可见预算计算自动折叠集合
              std::vector<SessionPanelBudgetSection> budget_inputs;
              budget_inputs.reserve(ordered_secs.size());
              for (const auto* sp : ordered_secs) {
                SessionPanelBudgetSection bs;
                bs.id = sp->id;
                bs.items.reserve(sp->activity ? sp->rows.size() : 0);
                // 用户手动折叠标题后，该分栏全部条目退出预算，避免把别的分栏误折叠
                if (sp->activity && !collapsed_sections.get().contains(sp->id)) {
                  for (const auto& r : sp->rows) {
                    SessionPanelBudgetItem bi;
                    bi.active = isActivityActiveGroup(r.status);
                    bi.active_tier = (r.status == SessionActivityStatus::Attention) ? 0
                                     : (r.status == SessionActivityStatus::Running ? 1
                                        : (r.status == SessionActivityStatus::Waiting ? 2 : 3));
                    bi.time_ms = r.time.kind == ActivityTimeKind::Timestamp ? r.time.at_ms : 0;
                    bi.weight = r.fold_weight;
                    bs.items.push_back(bi);
                  }
                }
                budget_inputs.push_back(std::move(bs));
              }
              const auto auto_collapsed_secs = selectAutoCollapsedPanelSections(budget_inputs, 10);

              // 计时只跟随实际显示的条目：有运行项 1s，否则有已结束相对时间 30s，否则不挂 timer。
              std::vector<const SessionPanelRow*> visible_rows;
              for (size_t i = 0; i < ordered_secs.size(); ++i) {
                const auto* sp = ordered_secs[i];
                if (!sp->activity || collapsed_sections.get().contains(sp->id)) continue;
                size_t shown = 0, hidden = 0;
                const bool folded = computeSectionFoldSplit(budget_inputs[i].items, shown, hidden) &&
                                   auto_collapsed_secs.contains(sp->id) &&
                                   !expanded_folds.get().contains(sp->id);
                const size_t count = folded ? shown : sp->rows.size();
                for (size_t ri = 0; ri < count; ++ri) visible_rows.push_back(&sp->rows[ri]);
              }
              const int clock_ms = activityClockIntervalMs(visible_rows);
              if (clock_ms > 0 && !live_tick_pending.peek()) {
                live_tick_pending.mutate() = true;
                el::postDelayed(static_cast<double>(clock_ms) / 1000.0, [live_tick_pending]() mutable {
                  if (!live_tick_pending.valid()) return;
                  live_tick_pending.mutate() = false;
                  el::requestCompose();
                });
              }

              for (size_t sec_idx = 0; sec_idx < ordered_secs.size(); ++sec_idx) {
                const auto& sec = *ordered_secs[sec_idx];
                const bool sec_collapsed = collapsed_sections.get().contains(sec.id);
                const auto& sec_budget = budget_inputs[sec_idx];
                const auto ext_actions =
                    contrib_store ? contrib_store->sessionPanelActivityActions(sec.id)
                                  : std::vector<plugin::SessionPanelActivityActionItem>{};
                const bool slot_occupied = (sec.id == "subagents") || !ext_actions.empty();

                el::ui::Key(0x5EC00000ULL ^ hashStr64(sec.id), [&]() {
                  if (sec_idx > 0) {
                    el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 6.f), [&]() {
                      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
                    });
                  }
                  const bool movable = (sec.id != "environment");
                  const size_t first_movable_idx =
                      (!ordered_secs.empty() && ordered_secs.front()->id == "environment") ? 1u : 0u;
                  const bool drop_before = drag_drop_target.get() == sec.id && !drag_drop_after.get();
                  const bool drop_after = drag_drop_target.get() == sec.id && drag_drop_after.get();
                  if (drop_before) {
                    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(2.f).background(pal.accent));
                  }
                  auto section_drag_event = [drag_section_id, drag_drop_target, drag_drop_after, ctrl, ordered_ids, sec_idx, section_refs, sid = sec.id](el::Event& ev) mutable -> bool {
                    if (ev.type == el::EventType::DragEnd) {
                      drag_section_id.set({}); drag_drop_target.set({}); drag_drop_after.set(false);
                      return false;
                    }
                    if (ev.drag == nullptr || ev.drag->mimeType != "application/x-dsh-session-panel-section") return false;
                    const std::string* src = static_cast<const std::string*>(ev.drag->data.get());
                    if (src == nullptr) return false;
                    if (ev.type == el::EventType::DragLeave) {
                      if (drag_drop_target.peek() == sid && sec_idx < section_refs->size()) {
                        el::Rect r{};
                        const bool inside = el::nodeWindowRect((*section_refs)[sec_idx], &r) &&
                                           ev.windowPos.x >= r.x && ev.windowPos.x < r.x + r.w &&
                                           ev.windowPos.y >= r.y && ev.windowPos.y < r.y + r.h;
                        if (!inside) { drag_drop_target.set({}); drag_drop_after.set(false); }
                      }
                      return false;
                    }
                    if (ev.type != el::EventType::DragEnter && ev.type != el::EventType::DragOver &&
                        ev.type != el::EventType::Drop) return false;
                    if (*src == sid) {
                      if (!drag_drop_target.peek().empty()) { drag_drop_target.set({}); drag_drop_after.set(false); }
                      ev.dropEffect = el::DropEffect::Move; ev.stop(); return true;
                    }
                    const bool after = (sid == "environment") || ev.pos.y >= ev.bounds.h * 0.5f;
                    if (ev.type == el::EventType::Drop) {
                      auto next_ids = ordered_ids;
                      if (moveActivitySection(next_ids, *src, sid, after)) ctrl->setSessionPanelSectionOrder(std::move(next_ids));
                      drag_section_id.set({}); drag_drop_target.set({}); drag_drop_after.set(false);
                      ev.dropEffect = el::DropEffect::Move; ev.stop(); return true;
                    }
                    if (drag_drop_target.peek() != sid || drag_drop_after.peek() != after) {
                      drag_drop_target.set(sid); drag_drop_after.set(after);
                    }
                    ev.dropEffect = el::DropEffect::Move; ev.stop();
                    return true;
                  };
                  const el::NodeRef section_node = el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), std::move(section_drag_event), [&]() {
                    auto head_hover = el::ui::UseState(false);
                    auto head_focus = el::ui::UseState(false);
                    auto grip_hover = el::ui::UseState(false);
                    // 分栏标题 + 悬停排序控件 + 计数
                    auto toggleSection = [collapsed_sections, sid = sec.id]() mutable {
                      auto next = collapsed_sections.peek();
                      if (next.contains(sid)) next.erase(sid);
                      else next.insert(sid);
                      collapsed_sections.set(std::move(next));
                    };
                    auto activateSection = el::ui::makeActivatableHandler(std::move(toggleSection));
                    auto head_events = [head_hover, head_focus, activateSection = std::move(activateSection)](el::Event& ev) mutable {
                      if (ev.type == el::EventType::PointerEnter) { head_hover.set(true); return false; }
                      if (ev.type == el::EventType::PointerLeave) { head_hover.set(false); return false; }
                      if (ev.type == el::EventType::FocusIn) { head_focus.set(true); return false; }
                      if (ev.type == el::EventType::FocusOut) { head_focus.set(false); return false; }
                      return activateSection(ev);
                    };
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fillMaxWidth().fixedHeight(24.f).padding(6.f, 0.f).gapSize(6.f)
                            .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                        el::Color(0u), el::Color(0u), 6.f, el::Color(0u), 0.f,
                        std::move(head_events),
                        [&]() {
                          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                          hf.size = 12.f;
                          hf.lineHeight = 18.f;
                          hf.weight = 500;
                          el::ui::TextProps htp{sec.label, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                          htp.fontSpec = &hf;
                          htp.maxLines = 1;
                          htp.ellipsis = true;
                          el::ui::Text(htp);
                          // 活动分栏和变更请求分栏标题旁展示总项数徽标，不显示 active/total 或自造摘要
                          size_t heading_count = sec.rows.size();
                          if (sec.id == "change-requests" && !sec.change_requests.empty()) heading_count = sec.change_requests.size();
                          if ((sec.activity || sec.id == "change-requests") && heading_count > 0) {
                            const std::wstring cnt = std::to_wstring(heading_count);
                            el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                            cf.size = 11.f;
                            cf.lineHeight = 16.f;
                            cf.weight = 500;
                            cf.tabularNums = true;
                            el::ui::Box(el::Mod().fixedHeight(16.f).minSize(16.f, 16.f).padding(5.f, 0.f).radius(999.f)
                                             .background(pal.bg_hover).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                         [&]() {
                                           el::ui::TextProps ctp{cnt, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                                           ctp.fontSpec = &cf;
                                           el::ui::Text(ctp);
                                         });
                          }
                          // 折叠箭头仅在标题行悬停/聚焦或已折叠时显示，指向下一状态
                          el::ui::Box(el::Mod().fixedWidth(16.f).fixedHeight(18.f)
                                          .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                      [&]() {
                                        if (sec_collapsed || head_hover.get() || head_focus.get()) {
                                          renderDshIcon(sec_collapsed ? DshIcon::ChevronRight : DshIcon::ChevronDown,
                                                        14.f, pal.text_tertiary);
                                        }
                                      });
                          el::ui::Box(el::Mod().growWeight(1.f));
                          // 悬停时标题行右端显示拖动手柄：上下拖动超过阈值即与相邻分栏交换
                          if (movable && (head_hover.get() || drag_section_id.get() == sec.id) &&
                              ordered_ids.size() - first_movable_idx > 1) {
                            el::ui::Key(0x5EC0A020ULL, [&]() {
                              renderHoverSurface(
                                  el::LayoutKind::Row,
                                  el::Mod().fixedWidth(14.f).fixedHeight(18.f).alignItems(el::Align::Center)
                                      .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::SizeNS),
                                  el::Color(0u), el::Color(0u), 4.f, el::Color(0u), 0.f,
                                  [drag_section_id, drag_start_y, drag_drop_target, drag_drop_after, section_refs, sec_idx, grip_hover, sid = sec.id](el::Event& ev) mutable {
                                    if (ev.type == el::EventType::PointerEnter) { grip_hover.set(true); return false; }
                                    if (ev.type == el::EventType::PointerLeave) { grip_hover.set(false); return false; }
                                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                      drag_section_id.set(sid);
                                      drag_start_y.set(ev.windowPos.y);
                                      drag_drop_target.set({});
                                      drag_drop_after.set(false);
                                      ev.stop();
                                      return true;
                                    }
                                    if (drag_section_id.peek() != sid) return false;
                                    if (ev.type == el::EventType::PointerMove) {
                                      if (!primaryPointerDown()) {
                                        drag_section_id.set({}); drag_drop_target.set({}); drag_drop_after.set(false);
                                        return false;
                                      }
                                      if (std::abs(ev.windowPos.y - drag_start_y.peek()) >= 4.f && !el::isDragging()) {
                                        el::DragPayload payload;
                                        payload.mimeType = "application/x-dsh-session-panel-section";
                                        payload.data = std::make_shared<std::string>(sid);
                                        el::NodeRef source{};
                                        if (section_refs && sec_idx < section_refs->size()) source = (*section_refs)[sec_idx];
                                        el::beginDrag(std::move(payload), source);
                                      }
                                      ev.stop();
                                      return true;
                                    }
                                    if (ev.type == el::EventType::PointerUp) {
                                      drag_section_id.set({}); drag_drop_target.set({}); drag_drop_after.set(false);
                                      ev.stop();
                                      return true;
                                    }
                                    if (ev.type == el::EventType::DragEnd) {
                                      drag_section_id.set({}); drag_drop_target.set({}); drag_drop_after.set(false);
                                      return false;
                                    }
                                    return false;
                                  },
                                  [&]() {
                                    // 上游 grip:hover 只换图标色，不画底色；拖动期间保持手柄可见。
                                    const bool active = grip_hover.get() || drag_section_id.get() == sec.id;
                                    renderDshIcon(DshIcon::DragHandle, 12.f,
                                                  active ? pal.text_primary : pal.text_tertiary);
                                  });
                            });
                          }
                        }, el::Color(0u), true);

                    const bool is_jobs_sec = (sec.id == "background-jobs");
                    const SessionPanelRow* env_main_row = nullptr;
                    if (sec.id == "environment") {
                      for (const auto& er : sec.rows) {
                        if (er.environment_main) { env_main_row = &er; break; }
                      }
                    }
                    const bool env_has_extra = env_main_row != nullptr && env_main_row->environment_extra_count > 0;
                    const bool env_expanded = env_has_extra &&
                        (env_extra_expanded.peek() == -1 ? env_main_row->environment_extra_unavailable > 0
                                                         : env_extra_expanded.peek() == 1);
                    const bool is_team_sec = (sec.id == "shared-tasks");
                    size_t fold_shown = sec.rows.size();
                    size_t fold_hidden = 0;
                    const bool eligible_fold = computeSectionFoldSplit(sec_budget.items, fold_shown, fold_hidden);
                    const bool can_fold = eligible_fold && auto_collapsed_secs.contains(sec.id);
                    const bool is_exp = expanded_folds.get().contains(sec.id);
                    const size_t visible_cnt = sec_collapsed ? 0 : ((can_fold && !is_exp) ? fold_shown : sec.rows.size());

                    auto emitSingleRow = [&](const SessionPanelRow& row, size_t idx_salt) {
                      if (sec.id == "environment" && row.environment_folder && !row.environment_main && !env_expanded) return;
                      const std::string rkey_str = sec.id + ":" + row.id + ":" + std::to_string(idx_salt);
                      const bool env_main_extra = sec.id == "environment" && row.environment_folder &&
                                                  row.environment_main && row.environment_extra_count > 0;
                      const bool env_child = sec.id == "environment" && row.environment_folder && !row.environment_main;
                      const bool can_inline_expand =
                          row.expandable || (is_jobs_sec && row.has_output);
                      const auto exp_it = expanded_rows.get().find(sec.id);
                      const bool row_expanded = can_inline_expand && exp_it != expanded_rows.get().end() &&
                                                exp_it->second == rkey_str;
                      const bool row_running = isActivityInProgress(row.status);
                      const bool interactive_row = row.clickable || can_inline_expand || env_main_extra;

                      const std::wstring trail = activityRowTime(row, nowEpochMs(), ActivityTranslator(
                          [ctrl](const wchar_t* zh, const wchar_t* en) { return std::wstring(ctrl->tr(zh, en)); }));
                      const bool stop_failed = row.may_stop && stop_failed_job.get() == row.id &&
                                               nowEpochMs() <= stop_failed_until.get();

                      el::ui::Key(0x5EC10000ULL ^ hashStr64(rkey_str), [&]() {
                        auto row_hover = el::ui::UseState(false);
                        auto row_focus = el::ui::UseState(false);
                        auto on_actions = el::ui::UseState(false);
                        auto on_stop_btn = el::ui::UseState(false);
                        auto ctx_menu_open = el::ui::UseState(false);

                        // 构造行级右键上下文菜单（释放行尾列给 actions 槽位）
                        std::vector<el::ui::ContextMenuItem> ctx_items;
                        if (sec.id == "subagents" && !row.target_id.empty() && !row.external) {
                          ctx_items.push_back({L"open_main", std::wstring(ctrl->tr(L"打开", L"Open")), L"arrow-right"});
                          ctx_items.push_back({L"open_sidebar", std::wstring(ctrl->tr(L"在侧边栏打开", L"Open in sidebar")), L"panel-right"});
                        } else if (row.clickable &&
                                   (sec.id == "change-requests" || sec.id == "sidechat" ||
                                    (sec.id == "subagents" && !row.external))) {
                          // 只有真正有 triggerSectionRowAction 的分栏才提供通用「打开」；后台任务无右键菜单。
                          ctx_items.push_back({L"open", std::wstring(ctrl->tr(L"打开", L"Open")), L"panel-right"});
                        }
                        if (sec.id == "change-requests" && !row.target_id.empty()) {
                          ctx_items.push_back({L"open_url", std::wstring(ctrl->tr(L"在浏览器中打开", L"Open in browser")), L"external-link"});
                        }
                        if (sec.id == "sidechat" && !row.target_id.empty()) {
                          ctx_items.push_back({L"rename", std::wstring(ctrl->tr(L"重命名", L"Rename")), L"edit"});
                          ctx_items.push_back({L"copy_id", std::wstring(ctrl->tr(L"复制 Session ID", L"Copy Session ID")), L"copy"});
                          ctx_items.push_back({L"archive", std::wstring(ctrl->tr(L"归档会话", L"Archive session")), L"archive"});
                        }
                        if (sec.id == "environment" && !row.target_id.empty()) {
                          if (row.target_id.rfind("ssh://", 0) != 0) {
                            ctx_items.push_back({L"reveal_path", std::wstring(ctrl->tr(L"在文件夹显示", L"Show in folder")), L"folder-open"});
                          }
                          ctx_items.push_back({L"copy_path", std::wstring(ctrl->tr(L"复制文件夹路径", L"Copy folder path")), L"copy"});
                        }

                        el::ui::ContextMenuProps cm;
                        cm.items = &ctx_items;
                        cm.minWidth = 156.f;
                        cm.onVisibleChange = [ctx_menu_open](bool o) mutable { ctx_menu_open.set(o); };
                        cm.onCommand = [ctrl, sec, row](const std::wstring& cmd) {
                          if (cmd == L"open_main" || cmd == L"open") {
                            triggerSectionRowAction(ctrl, sec, row);
                          } else if (cmd == L"open_sidebar" && !row.target_id.empty()) {
                            ctrl->openSessionInDock(row.target_id, row.title);
                            ctrl->setSessionPanelOverlayOpen(false);
                            restoreSessionPanelToggleFocus(false);
                          } else if (cmd == L"open_url") {
                            ctrl->openExternalPath(utf::utf8ToWide(row.target_id));
                          } else if (cmd == L"reveal_path") {
                            ctrl->revealPathInFileManager(utf::utf8ToWide(row.target_id));
                          } else if (cmd == L"copy_path") {
                            ctrl->copyTextWithToast(utf::utf8ToWide(row.target_id), std::wstring(ctrl->tr(L"已复制路径", L"Copied path")));
                          } else if (cmd == L"rename" && sec.id == "sidechat" && !row.target_id.empty()) {
                            ctrl->setSessionPanelOverlayOpen(false);
                            ctrl->openRenameForSession(row.target_id);
                          } else if (cmd == L"copy_id" && sec.id == "sidechat" && !row.target_id.empty()) {
                            ctrl->copySessionId(row.target_id);
                          } else if (cmd == L"archive" && sec.id == "sidechat" && !row.target_id.empty()) {
                            ctrl->requestArchiveSession(row.target_id);
                          }
                        };

                        // 左侧详情 HoverCard（side="start" gap=16 surface="theme" grouped）
                        el::ui::PopoverProps pop;
                        pop.trigger = el::ui::PopoverTrigger::Hover;
                        pop.placement = el::Placement::LeftStart;
                        pop.width = 248.f;
                        pop.paddingX = 12.f;
                        pop.paddingY = 10.f;
                        pop.anchorMargin = 16.f;
                        pop.showArrow = false;
                        pop.showBorder = true;
                        pop.animate = false;
                        pop.customBg = pal.bg_surface;
                        pop.showAfter = 450;
                        pop.hideAfter = 120;
                        pop.group = hc_group;
                        pop.disabled = sec.id == "environment" || row_expanded || on_actions.get() || on_stop_btn.get() || ctx_menu_open.get();

                        std::function<void()> row_on_click = [ctrl, sec, row, can_inline_expand, env_main_extra, env_expanded, env_extra_expanded, expanded_rows, rkey_str]() mutable {
                          if (env_main_extra) {
                            env_extra_expanded.set(env_expanded ? 0 : 1);
                          } else if (can_inline_expand) {
                            auto next = expanded_rows.peek();
                            auto it = next.find(sec.id);
                            if (it != next.end() && it->second == rkey_str) next.erase(it);
                            else next[sec.id] = rkey_str;
                            expanded_rows.set(std::move(next));
                          } else {
                            triggerSectionRowAction(ctrl, sec, row);
                          }
                        };
                        auto row_activate = makeRowActivationHandler(row_hover, interactive_row, row_on_click,
                            [stop_confirm_job, jid = row.id]() mutable {
                              if (stop_confirm_job.get() == jid) stop_confirm_job.set({});
                            });
                        auto row_events = [row_focus, row_activate = std::move(row_activate)](el::Event& ev) mutable {
                          if (ev.type == el::EventType::FocusIn) { row_focus.set(true); return false; }
                          if (ev.type == el::EventType::FocusOut) { row_focus.set(false); return false; }
                          return row_activate(ev);
                        };
                        el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                          el::ui::Popover(
                              pop,
                              [&]() {
                                el::ui::ContextMenu(cm, [&]() {
                                  auto row_sem = el::ui::SemanticsOf(el::Role::ListItem).label(row.title);
                                  if (interactive_row) row_sem.invoke(row_on_click);
                                  if (can_inline_expand) row_sem.expanded(row_expanded);
                                  el::ui::WithSemantics(row_sem, [&]() {
                                  auto row_mod = el::Mod().fillMaxWidth().minSize(0.f, 28.f);
                                  if (env_child) row_mod.padding(12.f, 4.f, 6.f, 4.f).gapSize(6.f);
                                  else row_mod.padding(6.f, 4.f).gapSize(8.f);
                                  row_mod.alignItems(el::Align::Center)
                                         .cursorShape(interactive_row ? el::CursorShape::Hand : el::CursorShape::Arrow);
                                  renderHoverSurface(
                                      el::LayoutKind::Row,
                                      row_mod,
                                      el::Color(0u), interactive_row ? pal.bg_hover : el::Color(0u), 6.f,
                                      el::Color(0u), 0.f,
                                      row_events,
                                      [&]() {
                                        // 0) 环境额外目录：树线连接主目录；末行同样在行中高处折向图标。
                                        if (env_child) {
                                          el::ui::Row(el::Mod().fixedWidth(8.f).fixedHeight(20.f)
                                                          .alignItems(el::Align::Center).gapSize(0.f),
                                                      [&]() {
                                                        el::ui::Box(el::Mod().fixedWidth(1.f).fixedHeight(20.f)
                                                                         .background(pal.border_hairline));
                                                        el::ui::Box(el::Mod().fixedWidth(7.f).fixedHeight(1.f)
                                                                         .background(pal.border_hairline));
                                                      });
                                        }
                                        // 1) 统一行首状态图标：仅活动自定义 PNG 可覆盖，不用分栏图标冒充状态
                                        el::ui::Box(el::Mod().fixedWidth(16.f).fixedHeight(20.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center), [&]() {
                                          if (!row.icon_png_path.empty()) {
                                            const std::wstring icon_path_w = utf::utf8ToWide(row.icon_png_path);
                                            el::ui::ImageProps ip;
                                            ip.src = icon_path_w;
                                            ip.fit = el::ui::ImageFit::Contain;
                                            el::ui::Image(ip, el::Mod().fixedWidth(16.f).fixedHeight(16.f).radius(3.f));
                                          } else if (sec.id == "environment" && row.may_edit_workspace) {
                                            renderDshIcon(DshIcon::CubePlaceholder, 14.f, pal.text_tertiary);
                                          } else if (sec.id == "environment" && row.environment_folder) {
                                            renderDshIcon(row.environment_unavailable ? DshIcon::WarningTriangle : DshIcon::FolderClosed,
                                                          16.f, row.environment_unavailable ? pal.warning : pal.text_tertiary);
                                          } else {
                                            drawActivityStatusIcon(row.status, pal, row.blocked);
                                          }
                                        });

                                        // 2) 主体单行：环境行显示工作区/目录与徽标；活动行只显示标题，摘要在悬停卡
                                        if (sec.id == "environment" && row.environment_folder) {
                                          auto badge = [&](const std::wstring& text, bool attention) {
                                            el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                                            bf.size = 11.f; bf.lineHeight = 16.f; bf.weight = 500; bf.tabularNums = true;
                                            el::ui::Box(el::Mod().fixedHeight(16.f).minSize(16.f, 16.f).padding(5.f, 0.f)
                                                            .radius(999.f).background(attention ? pal.warning.withAlpha(0.12f) : pal.bg_hover)
                                                            .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                                        [&]() {
                                                          el::ui::TextProps bp{text, el::Tk::kFontBase,
                                                                               attention ? el::Tk::kColorWarning : el::Tk::kColorTextSecondary};
                                                          bp.fontSpec = &bf;
                                                          el::ui::Text(bp);
                                                        });
                                          };
                                          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                                          tf.size = 13.f; tf.lineHeight = 20.f;
                                          std::wstring role;
                                          if (row.environment_main) {
                                            role = row.environment_unavailable
                                                ? std::wstring(ctrl->tr(L"主目录不可用", L"Main folder unavailable"))
                                                : std::wstring(ctrl->tr(L"主目录", L"Main folder"));
                                          } else {
                                            role = row.environment_unavailable
                                                ? std::wstring(ctrl->tr(L"目录不可用", L"Folder unavailable"))
                                                : std::wstring(ctrl->tr(L"目录", L"Folder"));
                                          }
                                          std::wstring tip = role + L"\n" + row.extra_detail;
                                          el::ui::Row(el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
                                            renderDshTooltip(tip, el::Placement::LeftStart, [&]() {
                                              el::ui::TextProps ttp{row.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                              ttp.fontSpec = &tf; ttp.maxLines = 1; ttp.ellipsis = true;
                                              el::ui::Text(ttp);
                                            }, {}, 500);
                                            if (row.environment_unavailable) {
                                              badge(std::wstring(ctrl->tr(L"不可用", L"Unavailable")), true);
                                            }
                                            if (row.environment_main && row.environment_extra_count > 0) {
                                              const std::wstring count_label = L"+" + std::to_wstring(row.environment_extra_count);
                                              badge(count_label, row.environment_extra_unavailable > 0);
                                            }
                                            const bool hide_parent = row.environment_unavailable ||
                                                (row.environment_main && row.environment_extra_count > 0);
                                            if (!hide_parent && !row.detail.empty()) {
                                              el::ui::TextProps sep{L"·", el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                              sep.fontSpec = &tf;
                                              el::ui::Text(sep);
                                              el::ui::TextProps ptp{row.detail, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                              ptp.fontSpec = &tf; ptp.maxLines = 1; ptp.ellipsis = true;
                                              el::ui::Text(ptp, el::Mod().growWeight(1.f));
                                            } else {
                                              el::ui::Box(el::Mod().growWeight(1.f));
                                            }
                                          });
                                        } else if (sec.id == "environment" && row.may_edit_workspace) {
                                          const std::wstring tip = std::wstring(ctrl->tr(L"工作区环境", L"Workspace environment")) +
                                                                   L"\n" + row.title;
                                          el::ui::Row(el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
                                            renderDshTooltip(tip, el::Placement::LeftStart, [&]() {
                                              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                                              tf.size = 13.f; tf.lineHeight = 20.f;
                                              el::ui::TextProps ttp{row.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                              ttp.fontSpec = &tf; ttp.maxLines = 1; ttp.ellipsis = true;
                                              el::ui::Text(ttp);
                                            }, {}, 500);
                                            el::ui::Box(el::Mod().growWeight(1.f));
                                            if (!row.workspace_id.empty()) {
                                              el::ui::Key(0x5EC70001ULL ^ hashStr64(row.workspace_id), [&]() {
                                                renderDshTooltip(
                                                    ctrl->tr(L"编辑工作区", L"Edit workspace"),
                                                    el::Placement::BelowEnd,
                                                    [&]() {
                                                      renderRowInlineIconBtn(
                                                          22.f, DshIcon::EditPen, 14.f,
                                                          pal.text_tertiary, pal.text_primary,
                                                          [ctrl, ws_id = row.workspace_id]() {
                                                            ctrl->openEditWorkspaceModal(ws_id);
                                                          });
                                                    },
                                                    {}, 500);
                                              });
                                            }
                                          });
                                        } else {
                                          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                                          tf.size = 13.f;
                                          tf.lineHeight = 20.f;
                                          el::ui::TextProps ttp{row.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                          ttp.fontSpec = &tf; ttp.maxLines = 1; ttp.ellipsis = true;
                                          el::ui::Text(ttp, el::Mod().growWeight(1.f));
                                        }

                                        // 环境目录行的 More 菜单：悬停/聚焦时显示，与上游目录菜单动作一致。
                                        if (sec.id == "environment" && row.environment_folder && !row.target_id.empty() &&
                                            (row_hover.get() || row_focus.get())) {
                                          std::vector<el::ui::DropdownItem> dir_items;
                                          const bool remote_dir = row.target_id.rfind("ssh://", 0) == 0;
                                          if (!remote_dir) dir_items.push_back({L"reveal", std::wstring(ctrl->tr(L"在文件夹显示", L"Show in folder")), {}, false, false});
                                          dir_items.push_back({L"copy", std::wstring(ctrl->tr(L"复制文件夹路径", L"Copy folder path")), {}, false, false});
                                          el::ui::DropdownProps ddp;
                                          ddp.items = &dir_items;
                                          ddp.placement = el::Placement::BelowEnd;
                                          ddp.minWidth = 176.f;
                                          ddp.onCommand = [ctrl, path = row.target_id](std::wstring cmd) {
                                            if (cmd == L"reveal") ctrl->revealPathInFileManager(utf::utf8ToWide(path));
                                            else if (cmd == L"copy") ctrl->copyTextWithToast(utf::utf8ToWide(path), std::wstring(ctrl->tr(L"已复制路径", L"Copied path")));
                                          };
                                          el::ui::Dropdown(ddp, [&]() {
                                            renderHoverSurface(
                                                el::LayoutKind::Row,
                                                el::Mod().fixedWidth(24.f).fixedHeight(24.f).alignItems(el::Align::Center)
                                                    .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                                                el::Color(0u), pal.bg_hover, 5.f, el::Color(0u), 0.f,
                                                [](el::Event& ev) {
                                                  if (ev.type == el::EventType::PointerDown && ev.button == 0) { ev.stop(); return true; }
                                                  return false;
                                                },
                                                [&]() { renderDshIcon(DshIcon::MoreHorizontal, 15.f, pal.text_tertiary); },
                                                el::Color(0u), true);
                                          });
                                        }

                                        // 3) 尾部时长/固定标签 + 可停止任务的两击式停止控件（上游规范）
                                        const bool show_job_stop = row.may_stop && row_running;
                                        const bool stop_armed = show_job_stop && (stop_confirm_job.get() == row.id);
                                        if (show_job_stop && (row_hover.get() || row_focus.get() || on_stop_btn.get() || stop_armed || stop_failed)) {
                                          const bool stop_pill = stop_armed || stop_failed;
                                          const std::wstring stop_tip =
                                              stop_failed ? std::wstring(ctrl->tr(L"无法停止", L"Could not stop"))
                                                          : std::wstring(stop_armed ? ctrl->tr(L"再次点击停止", L"Click again to stop")
                                                                                   : ctrl->tr(L"停止", L"Stop"));
                                          const std::wstring stop_button_label =
                                              stop_failed ? stop_tip : std::wstring(ctrl->tr(L"停止", L"Stop"));
                                          auto stop_action = [ctrl, stop_confirm_job, stop_failed_job, stop_failed_until, on_stop_btn,
                                                              jid = row.id, stop_armed]() mutable {
                                            if (!stop_armed) {
                                              stop_confirm_job.set(jid);
                                            } else {
                                              stop_confirm_job.set({});
                                              on_stop_btn.set(false);
                                              bool accepted = false;
                                              auto stopped = exec::BackgroundJobManager::shared().requestStopJob(
                                                  jid, ctrl->activeSessionId(), &accepted, "cancelled by the user");
                                              if (!stopped || !accepted) {
                                                const int64_t until = nowEpochMs() + 4000;
                                                stop_failed_job.set(jid);
                                                stop_failed_until.set(until);
                                                el::postDelayed(4.05, [stop_failed_job, stop_failed_until, jid, until]() mutable {
                                                  if (!stop_failed_job.valid() || !stop_failed_until.valid()) return;
                                                  if (stop_failed_until.peek() == until) {
                                                    stop_failed_job.set({});
                                                    stop_failed_until.set(0);
                                                    el::requestCompose();
                                                  }
                                                });
                                              } else {
                                                stop_failed_job.set({});
                                                stop_failed_until.set(0);
                                              }
                                              ctrl->requestRecompose();
                                            }
                                          };
                                          auto stop_activate = el::ui::makeActivatableHandler(stop_action);
                                          auto stop_events = [on_stop_btn, stop_confirm_job, jid = row.id,
                                                              stop_activate = std::move(stop_activate)](el::Event& ev) mutable {
                                            if (ev.type == el::EventType::FocusIn) { on_stop_btn.set(true); return false; }
                                            if (ev.type == el::EventType::FocusOut) {
                                              on_stop_btn.set(false);
                                              if (stop_confirm_job.peek() == jid) stop_confirm_job.set({});
                                              return false;
                                            }
                                            if (ev.type == el::EventType::PointerEnter) { on_stop_btn.set(true); return false; }
                                            if (ev.type == el::EventType::PointerLeave) {
                                              on_stop_btn.set(false);
                                              return false;
                                            }
                                            if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEscape) {
                                              if (stop_confirm_job.peek() != jid) return false;  // 未武装时交给浮层关闭
                                              stop_confirm_job.set({});
                                              ev.stop();
                                              return true;
                                            }
                                            return stop_activate(ev);
                                          };
                                          renderDshTooltip(stop_tip, el::Placement::BelowEnd, [&]() {
                                            auto stop_sem = el::ui::SemanticsOf(el::Role::Button).label(stop_tip).invoke(stop_action);
                                            el::ui::WithSemantics(stop_sem, [&]() {
                                              renderHoverSurface(
                                                  el::LayoutKind::Row,
                                                  stop_pill ? el::Mod().fixedHeight(20.f).padding(6.f, 0.f)
                                                                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand)
                                                            : el::Mod().fixedWidth(24.f).fixedHeight(24.f)
                                                                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                                                                  .cursorShape(el::CursorShape::Hand),
                                                  // 未武装：透明底纯图标；武装/失败：danger 12% 底色文字药丸。
                                                  stop_pill ? pal.danger.withAlpha(0.12f) : el::Color(0u),
                                                  stop_pill ? pal.danger.withAlpha(0.18f) : el::Color(0u),
                                                  stop_pill ? 6.f : 4.f,
                                                  el::Color(0u), 0.f,
                                                  std::move(stop_events),
                                                  [&]() {
                                                    if (stop_pill) {
                                                      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                                                      sf.size = 11.f;
                                                      sf.weight = 500;
                                                      el::ui::TextProps sp{stop_button_label, el::Tk::kFontBase, el::Tk::kColorDanger};
                                                      sp.fontSpec = &sf;
                                                      el::ui::Text(sp);
                                                    } else {
                                                      // 未武装为纯 stop 图标（12px、三级色、无底色、悬停危险色）。
                                                      renderDshIcon(DshIcon::StopSquare, 12.f,
                                                                    on_stop_btn.get() ? pal.danger : pal.text_tertiary);
                                                    }
                                                  },
                                                  el::Color(0u), true);
                                            });
                                          }, {}, 500);
                                        } else if (!trail.empty()) {
                                          el::FontSpec trf = el::Tok::font(el::Tk::kFontBase);
                                          trf.size = 12.f;
                                          trf.lineHeight = 20.f;
                                          trf.tabularNums = true;
                                          el::ui::TextProps trp{trail, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                          trp.fontSpec = &trf;
                                          el::ui::Text(trp);
                                        }

                                        // 4) 行尾 actions 槽位（conversation.session.panel.activity.item.actions）：
                                        //    占用后替代装饰性 goto 箭头；鼠标移入时抑制行级 HoverCard，移回行体按完整延迟重启
                                        const bool has_subagent_open =
                                            (sec.id == "subagents" && !row.target_id.empty() && !row.external);
                                        const bool show_goto_fallback = (!slot_occupied && row.clickable && !can_inline_expand);
                                        if (has_subagent_open || !ext_actions.empty()) {
                                          el::EmitSpec act_wrap;
                                          act_wrap.kind = el::ComponentKind::Box;
                                          act_wrap.layout = el::LayoutKind::Row;
                                          act_wrap.hitTestable = true;
                                          act_wrap.onEvent = [on_actions](el::Event& ev) mutable {
                                            if (ev.type == el::EventType::PointerEnter) { on_actions.set(true); return false; }
                                            if (ev.type == el::EventType::PointerLeave) { on_actions.set(false); return false; }
                                            return false;
                                          };
                                          el::Emit(act_wrap, el::Mod().alignItems(el::Align::Center).gapSize(2.f), [&]() {
                                            if (has_subagent_open) {
                                              el::ui::Key(0x5EC50001ULL, [&]() {
                                                renderDshTooltip(
                                                    ctrl->tr(L"在侧边栏打开", L"Open in sidebar"),
                                                    el::Placement::BelowEnd,
                                                    [&]() {
                                                      renderRowInlineIconBtn(
                                                          24.f, DshIcon::ChevronRight, 14.f,
                                                          pal.text_tertiary, pal.text_primary,
                                                          [ctrl, tid = row.target_id, title = row.title]() {
                                                            ctrl->openSessionInDock(tid, title);
                                                            ctrl->setSessionPanelOverlayOpen(false);
                                                            restoreSessionPanelToggleFocus(false);
                                                          });
                                                    },
                                                    {}, 500);
                                              });
                                            }
                                            for (size_t ai = 0; ai < ext_actions.size(); ++ai) {
                                              const auto& ea = ext_actions[ai];
                                              el::ui::Key(0x5EC60000ULL ^ hashStr64(ea.plugin_id + ":" + ea.id) ^ ai, [&]() {
                                                const std::wstring tip = utf::utf8ToWide(
                                                    ctrl->isEnglish() ? ea.tooltip_en : ea.tooltip_zh);
                                                renderDshTooltip(
                                                    tip, el::Placement::BelowEnd,
                                                    [&]() {
                                                      renderRowInlineIconBtn(
                                                          24.f, mapExternalActionIcon(ea.icon), 14.f,
                                                          pal.text_tertiary, pal.text_primary,
                                                          ea.disabled
                                                              ? std::function<void()>{}
                                                              : std::function<void()>([ctrl, ea, sec_id = sec.id, item_id = row.id, target_id = row.target_id]() {
                                                                  ctrl->uiPluginHost().dispatchSlotAction(
                                                                      ea.plugin_id,
                                                                      "conversation.session.panel.activity.item.actions",
                                                                      ea.action_id,
                                                                      {{"activityId", sec_id},
                                                                       {"itemId", item_id},
                                                                       {"targetId", target_id},
                                                                       {"sessionId", ctrl->activeSessionId()}});
                                                                  ctrl->setSessionPanelOverlayOpen(false);
                                                                  restoreSessionPanelToggleFocus(false);
                                                                }));
                                                    },
                                                    {}, 500, ea.disabled);
                                              });
                                            }
                                          });
                                        } else if (show_goto_fallback) {
                                          // 装饰性跳转箭头：不拦截点击，让点击直达整行导航
                                          el::EmitSpec gspec;
                                          gspec.kind = el::ComponentKind::Box;
                                          gspec.layout = el::LayoutKind::Row;
                                          gspec.hitTestable = false;
                                          el::Emit(gspec,
                                                   el::Mod().fixedWidth(16.f).fixedHeight(20.f)
                                                       .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                                   [&]() { renderDshIcon(DshIcon::ExternalLink, 13.f, pal.text_tertiary); });
                                        }

                                        // 5) 展开折叠箭头始终位于行尾 actions 槽位之后
                                        if (can_inline_expand) {
                                          el::EmitSpec cspec;
                                          cspec.kind = el::ComponentKind::Box;
                                          cspec.layout = el::LayoutKind::Row;
                                          cspec.hitTestable = false;
                                          el::Emit(cspec,
                                                   el::Mod().fixedWidth(16.f).fixedHeight(20.f)
                                                       .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                                   [&]() { renderSpringChevron(row_expanded, 12.f, pal.text_tertiary, true); });
                                        }
                                      },
                                      interactive_row ? pal.bg_active : el::Color(0u), interactive_row);
                                  });
                                });
                              },
                              [&]() { renderActivityHoverCardContent(ctrl, pal, sec, row, trail); });

                          if (can_inline_expand) {
                            renderAnimatedDisclosure(row_expanded, [&]() {
              std::wstring body_txt = row.extra_detail;
              std::wstring trunc_notice;
              if (is_jobs_sec) {
                                auto peeked = exec::BackgroundJobManager::shared().peekOutputTail(
                                    row.id, 64u * 1024u, ctrl->activeSessionId());
                                if (!peeked) {
                                  body_txt = trWithValue(ctrl, L"实时输出流中断：{error}",
                                                         L"live output stream interrupted: {error}", L"{error}",
                                                         utf::utf8ToWide(peeked.error().message));
                                } else {
                                  const auto& chunk = peeked.value();
                                  if (chunk.truncated) {
                                    trunc_notice = ctrl->tr(L"……较早的输出已丢弃……", L"… earlier output dropped …");
                                  }
                                  // stdout/stderr 拼接为单流，不插入 [stderr] 分隔标记。
                                  std::string merged = chunk.stdout_delta;
                                  if (!chunk.stderr_delta.empty()) {
                                    if (!merged.empty() && merged.back() != '\n') merged.push_back('\n');
                                    merged += chunk.stderr_delta;
                                  }
                                  body_txt = merged.empty() ? std::wstring(ctrl->tr(L"（无输出）", L"(no output)"))
                                                            : utf::utf8ToWide(merged);
                                }
              } else if (is_team_sec) {
                if (!row.extra_detail.empty()) body_txt = row.extra_detail;
                if (!row.detail.empty()) {
                  if (!body_txt.empty()) body_txt += L"\n\n";
                  body_txt += trWithValue(ctrl, L"负责人：{name}", L"Owner: {name}", L"{name}", row.detail);
                }
              }
                              el::ui::Box(el::Mod().fillMaxWidth().padding(28.f, 2.f, 6.f, 4.f), [&]() {
                                el::ui::Box(
                                    el::Mod().fillMaxWidth().background(pal.bg_subtle)
                                        .border(pal.border_hairline, 0.5f).radius(8.f).padding(8.f, 6.f),
                                    [&]() {
                                      el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                                        if (is_jobs_sec) {
                                          // 顶部完整命令（等宽换行）与复制按钮（复制命令而非输出）。
                                          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                                            const std::wstring command_text = row.command.empty() ? row.title : row.command;
                                            el::FontSpec cf = el::Tok::font(el::Tk::kFontMono);
                                            cf.size = 11.5f;
                                            cf.lineHeight = 16.f;
                                            el::ui::TextProps ctp{command_text, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                                            ctp.fontSpec = &cf;
                                            ctp.selectable = true;
                                            el::ui::Text(ctp, el::Mod().growWeight(1.f));
                                            if (!row.command.empty()) {
                                              renderCopyFeedbackIconBtn(ctrl, row.command,
                                                                        ctrl->tr(L"复制", L"Copy"),
                                                                        ctrl->tr(L"已复制", L"Copied"),
                                                                        22.f, 14.f, pal.text_tertiary, pal.text_primary, pal.success);
                                            }
                                          });
                                          // 状态行：实时进度/终态原因/状态词（hub 已按上游优先级合成，退出码不再重复拼接）。
                                          std::wstring status_line = !row.status_text.empty()
                                                                         ? row.status_text
                                                                         : std::wstring(statusLabelFor(row.status, ctrl));
                                          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                                          sf.size = 11.f;
                                          sf.lineHeight = 16.f;
                                          el::ui::TextProps stp{status_line, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                          stp.fontSpec = &sf;
                                          el::ui::Text(stp, el::Mod().fillMaxWidth());
                                          if (!trunc_notice.empty()) {
                                            el::ui::TextProps ntp{trunc_notice, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                            ntp.fontSpec = &sf;
                                            el::ui::Text(ntp, el::Mod().fillMaxWidth());
                                          }
                                        }
                                        (void)renderBoundedScrollContainer(
                                            is_jobs_sec ? 288.f : 140.f, false, pal.bg_subtle, 0.f, 0.f, 0.f,
                                            [&]() {
                                              el::FontSpec bf = el::Tok::font(is_jobs_sec ? el::Tk::kFontMono : el::Tk::kFontBase);
                                              bf.size = 11.5f;
                                              bf.lineHeight = 16.f;
                                              el::ui::TextProps bp{body_txt,
                                                                   is_jobs_sec ? el::Tk::kFontMono : el::Tk::kFontBase,
                                                                   el::Tk::kColorTextSecondary};
                                              bp.fontSpec = &bf;
                                              bp.selectable = true;
                                              el::ui::Text(bp, el::Mod().fillMaxWidth());
                                            });
                                      });
                                    });
                              });
                            });
                          }
                        });
                      });
                    };

                    if (sec.id == "change-requests" && !sec_collapsed) {
                      renderSessionPanelChangeRequests(ctrl, pal, sec, panel_w);
                    }
                    // 旧调用方只提供 rows 时保留行渲染；卡片流存在时由卡片渲染接管。
                    if (sec.id != "change-requests" || sec.change_requests.empty()) {
                    for (size_t i = 0; i < visible_cnt; ++i) emitSingleRow(sec.rows[i], i);

                    if (can_fold && !sec_collapsed) {
                      const std::wstring fold_lbl =
                          is_exp
                              ? std::wstring(ctrl->tr(L"收起", L"Show less"))
                              : std::wstring(ctrl->tr(L"展开", L"Show more"));
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fillMaxWidth().fixedHeight(28.f).padding(6.f, 0.f).gapSize(8.f)
                              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                          [expanded_folds, sid = sec.id](el::Event& ev) {
                            if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                            auto next = expanded_folds.peek();
                            if (!next.erase(sid)) next.insert(sid);
                            expanded_folds.set(std::move(next));
                            ev.stop();
                            return true;
                          },
                          [&]() {
                            el::ui::Box(
                                el::Mod().fixedWidth(16.f).fixedHeight(16.f)
                                    .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                [&]() {
                                  renderDshIcon(is_exp ? DshIcon::ChevronUp : DshIcon::ChevronDown,
                                                14.f, pal.text_tertiary);
                                });
                            el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
                            ff.size = 12.f;
                            ff.lineHeight = 18.f;
                            el::ui::TextProps ftp{fold_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                            ftp.fontSpec = &ff;
                            el::ui::Text(ftp);
                          });
                    }
                    }
                  });
                  if (sec_idx < section_refs->size()) (*section_refs)[sec_idx] = section_node;
                  if (drop_after) {
                    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(2.f).background(pal.accent));
                  }
                });
              }
            });
      });
}

}  // namespace detail
}  // namespace dsh::ui
