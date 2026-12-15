#include "ui/views/chat/session_panel_view.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "exec/runtime/job_manager.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/model/session_panel_budget.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

uint64_t hashStr64(std::string_view sv) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char ch : sv) {
    h ^= ch;
    h *= 1099511628211ULL;
  }
  return h;
}

el::Color dotColorForStatus(SessionActivityStatus st, const DshPalette& pal) noexcept {
  switch (st) {
    case SessionActivityStatus::Running:
    case SessionActivityStatus::Stopping: return pal.accent;
    case SessionActivityStatus::Queued:   return pal.warning;
    case SessionActivityStatus::Done:     return pal.success;
    case SessionActivityStatus::Failed:   return pal.danger;
    case SessionActivityStatus::Inactive: return pal.text_muted;
  }
  return pal.text_muted;
}

std::wstring_view statusLabelFor(SessionActivityStatus st, const std::shared_ptr<AppController>& ctrl) noexcept {
  switch (st) {
    case SessionActivityStatus::Running:  return ctrl->tr(L"运行中", L"Running");
    case SessionActivityStatus::Stopping: return ctrl->tr(L"正在停止", L"Stopping");
    case SessionActivityStatus::Queued:   return ctrl->tr(L"等待中", L"Waiting");
    case SessionActivityStatus::Done:     return ctrl->tr(L"已完成", L"Done");
    case SessionActivityStatus::Failed:   return ctrl->tr(L"失败", L"Failed");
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

std::wstring formatJobElapsedCompact(int64_t started_ms, int64_t finished_ms, bool running) {
  if (started_ms <= 0) return {};
  const int64_t end_ms = running ? nowEpochMs() : (finished_ms > started_ms ? finished_ms : nowEpochMs());
  const int64_t sec = std::max<int64_t>(0, (end_ms - started_ms) / 1000);
  if (sec < 60) return std::to_wstring(sec) + L"s";
  const int64_t min = sec / 60;
  const int64_t rem = sec % 60;
  if (min < 60) return std::to_wstring(min) + L"m" + std::to_wstring(rem) + L"s";
  return std::to_wstring(min / 60) + L"h" + std::to_wstring(min % 60) + L"m";
}

// 点击活动行主体触发的主导航动作（对齐原版：子智能体主行点击跳转主对话，行尾按钮在侧边栏打开）
void triggerSectionRowAction(const std::shared_ptr<AppController>& ctrl,
                             const SessionPanelSection& sec,
                             const SessionPanelRow& row) {
  if (!row.clickable) return;
  if (sec.id == "environment" && !row.target_id.empty()) {
    ctrl->revealWorkspaceInExplorer(row.target_id);
  } else if (sec.id == "forge") {
    ctrl->openDockTab(L"forge", ctrl->tr(L"变更请求", L"Change requests"));
  } else if (sec.id == "subagents" && !row.target_id.empty()) {
    ctrl->selectSession(row.target_id);
  } else if (sec.id == "sidechats" && !row.target_id.empty()) {
    ctrl->openSessionInDock(row.target_id, row.title);
  } else if (sec.id == "jobs") {
    ctrl->openDockTab(L"terminal", ctrl->tr(L"终端", L"Terminal"));
  } else if (sec.id == "cua") {
    ctrl->openCuaPipWindow();
  }
  ctrl->setSessionPanelOverlayOpen(false);
}

// 渲染活动行左侧悬浮详情卡内容（对齐原版 PanelDetails：标题、状态行、描述正文）
void renderActivityHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    const SessionPanelSection& sec,
                                    const SessionPanelRow& row,
                                    const std::wstring& trail_label) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
    tf.size = 13.f;
    tf.lineHeight = 18.f;
    tf.weight = 500;
    el::ui::TextProps ttp{row.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    ttp.fontSpec = &tf;
    ttp.maxLines = 2;
    ttp.ellipsis = true;
    el::ui::Text(ttp, el::Mod().fillMaxWidth());

    if (row.status != SessionActivityStatus::Inactive || !trail_label.empty()) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
        if (row.status != SessionActivityStatus::Inactive) {
          const el::Color dot_col = row.blocked ? pal.warning : dotColorForStatus(row.status, pal);
          el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).background(dot_col));
          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
          sf.size = 12.f;
          sf.lineHeight = 16.f;
          el::ui::TextProps stp{statusLabelFor(row.status, ctrl), el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          stp.fontSpec = &sf;
          el::ui::Text(stp);
        }
        if (!trail_label.empty() && trail_label != statusLabelFor(row.status, ctrl)) {
          el::FontSpec trf = el::Tok::font(el::Tk::kFontMono);
          trf.size = 11.5f;
          trf.lineHeight = 16.f;
          trf.tabularNums = true;
          el::ui::TextProps trp{trail_label, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
          trp.fontSpec = &trf;
          el::ui::Text(trp);
        }
      });
    }

    if (!row.detail.empty()) {
      el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
      df.size = 12.f;
      df.lineHeight = 17.f;
      el::ui::TextProps dtp{row.detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
      dtp.fontSpec = &df;
      dtp.maxLines = 3;
      dtp.ellipsis = true;
      el::ui::Text(dtp, el::Mod().fillMaxWidth());
    }

    if (sec.id != "jobs" && !row.extra_detail.empty() && row.extra_detail != row.detail) {
      el::FontSpec ef = el::Tok::font(sec.id == "environment" ? el::Tk::kFontMono : el::Tk::kFontBase);
      ef.size = 11.5f;
      ef.lineHeight = 16.f;
      el::ui::TextProps etp{row.extra_detail,
                            sec.id == "environment" ? el::Tk::kFontMono : el::Tk::kFontBase,
                            el::Tk::kColorTextPlaceholder};
      etp.fontSpec = &ef;
      etp.maxLines = 2;
      etp.ellipsis = true;
      el::ui::Text(etp, el::Mod().fillMaxWidth());
    }
  });
}

}  // namespace

namespace detail {

DshIcon iconForSessionPanelSection(std::string_view sec_id) noexcept {
  if (sec_id == "environment") return DshIcon::FolderOpen;
  if (sec_id == "forge") return DshIcon::GitFork;
  if (sec_id == "subagents") return DshIcon::BotPreset;
  if (sec_id == "sidechats") return DshIcon::SplitColumns;
  if (sec_id == "team") return DshIcon::QueueChat;
  if (sec_id == "jobs") return DshIcon::LayersStack;
  if (sec_id == "cua") return DshIcon::WindowOutline;
  return DshIcon::InfoCircle;
}

void renderSessionPanelContent(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const SessionPanelSnapshot& snap,
                               float panel_w,
                               float max_h) {
  auto expanded_rows = el::ui::UseState(std::unordered_set<std::string>{});
  auto settled_jobs_open = el::ui::UseState(false);
  auto stop_confirm_job = el::ui::UseState(std::string{});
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
                bs.items.reserve(sp->rows.size());
                const double sec_weight =
                    (sp->id == "environment") ? 3.0
                    : (sp->id == "subagents" || sp->id == "sidechats" || sp->id == "cua") ? 1.5
                    : 1.0;
                for (const auto& r : sp->rows) {
                  SessionPanelBudgetItem bi;
                  bi.active = isActivityInProgress(r.status) || r.status == SessionActivityStatus::Queued;
                  bi.active_tier = (r.status == SessionActivityStatus::Stopping) ? 0
                                   : (r.status == SessionActivityStatus::Running ? 1
                                      : (r.status == SessionActivityStatus::Queued ? 2 : 3));
                  bi.time_ms = std::max({r.last_used_at_ms, r.started_at_ms, r.finished_at_ms});
                  bi.weight = bi.active ? (sec_weight * 2.0) : sec_weight;
                  bs.items.push_back(bi);
                }
                budget_inputs.push_back(std::move(bs));
              }
              const auto auto_collapsed_secs = selectAutoCollapsedPanelSections(budget_inputs, 10);

              for (size_t sec_idx = 0; sec_idx < ordered_secs.size(); ++sec_idx) {
                const auto& sec = *ordered_secs[sec_idx];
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
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                    auto head_hover = el::ui::UseState(false);
                    // 分栏标题 + 悬停排序控件 + 计数
                    el::ui::Row(
                        el::Mod().fillMaxWidth().fixedHeight(24.f).padding(6.f, 0.f).gapSize(4.f).alignItems(el::Align::Center),
                        [head_hover](el::Event& ev) mutable {
                          if (ev.type == el::EventType::PointerEnter) { head_hover.set(true); return false; }
                          if (ev.type == el::EventType::PointerLeave) { head_hover.set(false); return false; }
                          return false;
                        },
                        [&]() {
                          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                          hf.size = 12.f;
                          hf.lineHeight = 18.f;
                          hf.weight = 500;
                          el::ui::TextProps htp{sec.label, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                          htp.fontSpec = &hf;
                          el::ui::Text(htp, el::Mod().growWeight(1.f));

                          el::ui::Key(0x5EC0A001ULL, [&]() {
                            if (movable && head_hover.get() && ordered_ids.size() - first_movable_idx > 1) {
                              auto moveSec = [ctrl, ordered_ids, sec_idx](int delta) {
                                const int tgt = static_cast<int>(sec_idx) + delta;
                                if (tgt < 0 || static_cast<size_t>(tgt) >= ordered_ids.size()) return;
                                auto next_ids = ordered_ids;
                                std::swap(next_ids[sec_idx], next_ids[static_cast<size_t>(tgt)]);
                                ctrl->setSessionPanelSectionOrder(std::move(next_ids));
                              };
                              el::ui::Key(0x5EC0A010ULL, [&]() {
                                if (sec_idx > first_movable_idx) {
                                  renderRowInlineIconBtn(18.f, DshIcon::ChevronUp, 11.f,
                                                         pal.text_muted, pal.text_primary,
                                                         [moveSec]() { moveSec(-1); });
                                }
                              });
                              el::ui::Key(0x5EC0A011ULL, [&]() {
                                if (sec_idx + 1 < ordered_ids.size()) {
                                  renderRowInlineIconBtn(18.f, DshIcon::ChevronDown, 11.f,
                                                         pal.text_muted, pal.text_primary,
                                                         [moveSec]() { moveSec(1); });
                                }
                              });
                            }
                          });

                          if (!sec.count_summary.empty() || sec.rows.size() > 1 || sec.active_count > 0) {
                            const std::wstring cnt =
                                !sec.count_summary.empty()
                                    ? sec.count_summary
                                    : (sec.active_count > 0
                                           ? (std::to_wstring(sec.active_count) + L"/" +
                                              std::to_wstring(sec.rows.size()))
                                           : std::to_wstring(sec.rows.size()));
                            el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                            cf.size = 11.5f;
                            cf.lineHeight = 18.f;
                            el::ui::TextProps ctp{cnt, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                            ctp.fontSpec = &cf;
                            ctp.maxLines = 1;
                            ctp.ellipsis = true;
                            el::ui::Text(ctp);
                          }
                        });

                    const bool is_jobs_sec = (sec.id == "jobs");
                    const bool is_team_sec = (sec.id == "team");
                    size_t fold_shown = sec.rows.size();
                    size_t fold_hidden = 0;
                    const bool eligible_fold =
                        !is_jobs_sec && computeSectionFoldSplit(sec_budget.items, fold_shown, fold_hidden);
                    const bool can_fold = eligible_fold && auto_collapsed_secs.contains(sec.id);
                    const bool is_exp = ctrl->isSessionPanelSectionExpanded(sec.id);
                    const size_t visible_cnt = (can_fold && !is_exp) ? fold_shown : sec.rows.size();

                    std::vector<const SessionPanelRow*> live_rows;
                    std::vector<const SessionPanelRow*> settled_rows;
                    if (is_jobs_sec) {
                      for (const auto& r : sec.rows) {
                        if (isActivityInProgress(r.status)) live_rows.push_back(&r);
                        else settled_rows.push_back(&r);
                      }
                    }

                    auto emitSingleRow = [&](const SessionPanelRow& row, size_t idx_salt) {
                      const std::string rkey_str = sec.id + ":" + row.id + ":" + std::to_string(idx_salt);
                      const bool can_inline_expand =
                          (is_team_sec && !row.extra_detail.empty()) || is_jobs_sec;
                      const bool row_expanded = can_inline_expand && expanded_rows.get().contains(rkey_str);
                      const bool row_running = isActivityInProgress(row.status);
                      const bool interactive_row = row.clickable || can_inline_expand;
                      const bool two_line = !row.detail.empty();

                      std::wstring trail = row.trailing;
                      if (row.status == SessionActivityStatus::Stopping) {
                        trail = std::wstring(ctrl->tr(L"正在停止", L"Stopping"));
                      } else if (is_jobs_sec && row.started_at_ms > 0) {
                        trail = formatJobElapsedCompact(row.started_at_ms, row.finished_at_ms, row_running);
                      }

                      el::ui::Key(0x5EC10000ULL ^ hashStr64(rkey_str), [&]() {
                        auto row_hover = el::ui::UseState(false);
                        auto on_actions = el::ui::UseState(false);
                        auto on_stop_btn = el::ui::UseState(false);
                        auto ctx_menu_open = el::ui::UseState(false);

                        // 构造行级右键上下文菜单（替代旧版悬停 ... 按钮，释放行尾列给 actions 槽位）
                        std::vector<el::ui::ContextMenuItem> ctx_items;
                        if (sec.id == "subagents" && !row.target_id.empty()) {
                          ctx_items.push_back({L"open_main", std::wstring(ctrl->tr(L"打开", L"Open")), L"arrow-right"});
                          ctx_items.push_back({L"open_sidebar", std::wstring(ctrl->tr(L"在侧边栏打开", L"Open in sidebar")), L"panel-right"});
                        } else if (row.clickable) {
                          ctx_items.push_back({L"open", std::wstring(ctrl->tr(L"打开", L"Open")), L"panel-right"});
                        }
                        if (sec.id == "environment" && !row.extra_detail.empty()) {
                          ctx_items.push_back({L"copy_path", std::wstring(ctrl->tr(L"复制完整路径", L"Copy full path")), L"copy"});
                        }
                        ctx_items.push_back({L"copy", std::wstring(ctrl->tr(L"复制标题", L"Copy title")), L"copy"});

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
                          } else if (cmd == L"copy_path") {
                            ctrl->copyTextWithToast(row.extra_detail, std::wstring(ctrl->tr(L"已复制路径", L"Copied path")));
                          } else if (cmd == L"copy") {
                            ctrl->copyTextWithToast(row.title, std::wstring(ctrl->tr(L"已复制", L"Copied")));
                          }
                        };

                        // 左侧详情 HoverCard（对齐原版 ActivitySection.tsx：side="start" gap=16 surface="theme" grouped）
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
                        pop.disabled = row_expanded || on_actions.get() || on_stop_btn.get() || ctx_menu_open.get();

                        el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                          el::ui::Popover(
                              pop,
                              [&]() {
                                el::ui::ContextMenu(cm, [&]() {
                                  renderHoverSurface(
                                      el::LayoutKind::Row,
                                      el::Mod()
                                          .fillMaxWidth()
                                          .minSize(0.f, 28.f)
                                          .padding(6.f, 4.f)
                                          .gapSize(8.f)
                                          .alignItems(el::Align::Center)
                                          .cursorShape(interactive_row ? el::CursorShape::Hand : el::CursorShape::Arrow),
                                      el::Color(0u), interactive_row ? pal.bg_hover : el::Color(0u), 8.f,
                                      el::Color(0u), 0.f,
                                      makeHoverClickHandler(
                                          row_hover, interactive_row,
                                          [ctrl, sec, row, can_inline_expand, expanded_rows, rkey_str]() mutable {
                                            if (can_inline_expand) {
                                              auto next = expanded_rows.peek();
                                              if (next.contains(rkey_str)) next.erase(rkey_str);
                                              else next.insert(rkey_str);
                                              expanded_rows.set(std::move(next));
                                            } else {
                                              triggerSectionRowAction(ctrl, sec, row);
                                            }
                                          }),
                                      [&]() {
                                        // 1) 行首图标 / 状态点
                                        if (!row.icon_png_path.empty()) {
                                          const std::wstring icon_path_w = utf::utf8ToWide(row.icon_png_path);
                                          el::ui::ImageProps ip;
                                          ip.src = icon_path_w;
                                          ip.fit = el::ui::ImageFit::Contain;
                                          el::ui::Image(ip, el::Mod().fixedWidth(16.f).fixedHeight(16.f).radius(3.f));
                                        } else {
                                          renderDshIcon(iconForSessionPanelSection(sec.id), 16.f, pal.text_secondary);
                                        }

                                        // 2) 主体标题与副行摘要
                                        el::ui::Column(el::Mod().growWeight(1.f).gapSize(1.f), [&]() {
                                          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                                          tf.size = 13.f;
                                          tf.lineHeight = 20.f;
                                          el::ui::TextProps ttp{row.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                          ttp.fontSpec = &tf;
                                          ttp.maxLines = 1;
                                          ttp.ellipsis = true;
                                          el::ui::Text(ttp);
                                          if (two_line) {
                                            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                                            df.size = 12.f;
                                            df.lineHeight = 17.f;
                                            el::ui::TextProps dtp{row.detail, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                            dtp.fontSpec = &df;
                                            dtp.maxLines = 1;
                                            dtp.ellipsis = true;
                                            el::ui::Text(dtp);
                                          }
                                        });

                                        // 3) 尾部时长/状态标签 + 运行中作业两段式停止按钮
                                        const bool show_job_stop = (is_jobs_sec && row_running);
                                        const bool stop_armed = show_job_stop && (stop_confirm_job.get() == row.id);
                                        if (show_job_stop && (row_hover.get() || stop_armed)) {
                                          el::EmitSpec stop_wrap;
                                          stop_wrap.kind = el::ComponentKind::Box;
                                          stop_wrap.layout = el::LayoutKind::Row;
                                          stop_wrap.hitTestable = true;
                                          stop_wrap.onEvent = [on_stop_btn](el::Event& ev) mutable {
                                            if (ev.type == el::EventType::PointerEnter) { on_stop_btn.set(true); return false; }
                                            if (ev.type == el::EventType::PointerLeave) { on_stop_btn.set(false); return false; }
                                            return false;
                                          };
                                          el::Emit(stop_wrap, el::Mod(), [&]() {
                                            renderHoverSurface(
                                                el::LayoutKind::Row,
                                                el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center)
                                                    .cursorShape(el::CursorShape::Hand),
                                                stop_armed ? pal.danger.withAlpha(0.16f) : pal.bg_subtle,
                                                stop_armed ? pal.danger.withAlpha(0.24f) : pal.bg_hover,
                                                6.f, stop_armed ? pal.danger.withAlpha(0.45f) : pal.border_hairline, 0.5f,
                                                el::ui::makeClickHandler([ctrl, stop_confirm_job, on_stop_btn, jid = row.id, stop_armed]() mutable {
                                                  if (!stop_armed) {
                                                    stop_confirm_job.set(jid);
                                                  } else {
                                                    stop_confirm_job.set({});
                                                    on_stop_btn.set(false);
                                                    (void)exec::BackgroundJobManager::shared().killJob(jid, ctrl->activeSessionId());
                                                    ctrl->requestRecompose();
                                                  }
                                                }),
                                                [&]() {
                                                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                                                  sf.size = 11.f;
                                                  sf.weight = stop_armed ? 600 : 400;
                                                  el::ui::TextProps sp{stop_armed ? ctrl->tr(L"再次点击停止", L"Click again to stop")
                                                                                  : ctrl->tr(L"停止", L"Stop"),
                                                                       el::Tk::kFontBase,
                                                                       stop_armed ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary};
                                                  sp.fontSpec = &sf;
                                                  el::ui::Text(sp);
                                                });
                                          });
                                        } else if (!trail.empty()) {
                                          el::FontSpec trf = el::Tok::font(el::Tk::kFontMono);
                                          trf.size = 11.5f;
                                          trf.lineHeight = 17.f;
                                          trf.tabularNums = true;
                                          el::ui::TextProps trp{trail, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                                          trp.fontSpec = &trf;
                                          el::ui::Text(trp);
                                        }

                                        if (row.status != SessionActivityStatus::Inactive) {
                                          const el::Color dot_col =
                                              row.blocked ? pal.warning : dotColorForStatus(row.status, pal);
                                          el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).background(dot_col));
                                        }

                                        // 4) 行尾 actions 槽位（conversation.session.panel.activity.item.actions）：
                                        //    占用后替代装饰性 goto 箭头；鼠标移入时抑制行级 HoverCard，移回行体按完整延迟重启
                                        const bool has_subagent_open = (sec.id == "subagents" && !row.target_id.empty());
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
                              },
                              [&]() { renderActivityHoverCardContent(ctrl, pal, sec, row, trail); });

                          if (can_inline_expand) {
                            renderAnimatedDisclosure(row_expanded, [&]() {
                              std::wstring body_txt = row.extra_detail;
                              if (is_jobs_sec) {
                                auto peeked = exec::BackgroundJobManager::shared().peekOutput(
                                    row.id, ctrl->activeSessionId());
                                if (peeked) {
                                  std::string merged = peeked.value().stdout_delta + peeked.value().stderr_delta;
                                  if (!merged.empty()) body_txt = utf::utf8ToWide(merged);
                                }
                                if (body_txt.empty()) {
                                  body_txt = std::wstring(ctrl->tr(L"暂无输出", L"No output yet"));
                                }
                              }
                              el::ui::Box(el::Mod().fillMaxWidth().padding(28.f, 2.f, 6.f, 4.f), [&]() {
                                el::ui::Box(
                                    el::Mod().fillMaxWidth().background(pal.bg_subtle)
                                        .border(pal.border_hairline, 0.5f).radius(8.f).padding(8.f, 6.f),
                                    [&]() {
                                      (void)renderBoundedScrollContainer(
                                          140.f, false, pal.bg_subtle, 0.f, 0.f, 0.f,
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
                          }
                        });
                      });
                    };

                    if (is_jobs_sec) {
                      for (size_t i = 0; i < live_rows.size(); ++i) emitSingleRow(*live_rows[i], i);
                      if (!settled_rows.empty()) {
                        el::ui::Key(0x5EC30001ULL, [&]() {
                          el::ui::Row(
                              el::Mod().fillMaxWidth().fixedHeight(24.f).padding(6.f, 0.f).gapSize(6.f).alignItems(el::Align::Center),
                              [&]() {
                                renderHoverSurface(
                                    el::LayoutKind::Row,
                                    el::Mod().growWeight(1.f).fixedHeight(22.f).gapSize(4.f)
                                        .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                                    el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                                    el::ui::makeClickHandler([settled_jobs_open]() mutable {
                                      settled_jobs_open.set(!settled_jobs_open.peek());
                                    }),
                                    [&]() {
                                      renderSpringChevron(settled_jobs_open.get(), 10.f, pal.text_tertiary, true);
                                      const std::wstring slbl =
                                          ctrl->isEnglish()
                                              ? (L"Settled (" + std::to_wstring(settled_rows.size()) + L")")
                                              : (L"已结束（" + std::to_wstring(settled_rows.size()) + L"）");
                                      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                                      sf.size = 11.5f;
                                      el::ui::TextProps sp{slbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                      sp.fontSpec = &sf;
                                      el::ui::Text(sp);
                                    });
                                std::vector<std::string> clear_ids;
                                clear_ids.reserve(settled_rows.size());
                                for (const auto* sr : settled_rows) clear_ids.push_back(sr->id);
                                renderHoverSurface(
                                    el::LayoutKind::Row,
                                    el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center)
                                        .cursorShape(el::CursorShape::Hand),
                                    el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                                    el::ui::makeClickHandler([ctrl, ids = std::move(clear_ids)]() {
                                      ctrl->markSettledJobsCleared(ctrl->activeSessionId(), ids);
                                    }),
                                    [&]() {
                                      el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                                      cf.size = 11.f;
                                      el::ui::TextProps cp{ctrl->tr(L"清除", L"Clear"),
                                                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                      cp.fontSpec = &cf;
                                      el::ui::Text(cp);
                                    });
                              });
                          renderAnimatedDisclosure(settled_jobs_open.get(), [&]() {
                            el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                              for (size_t i = 0; i < settled_rows.size(); ++i) {
                                emitSingleRow(*settled_rows[i], 1000u + i);
                              }
                            });
                          });
                        });
                      }
                    } else {
                      for (size_t i = 0; i < visible_cnt; ++i) emitSingleRow(sec.rows[i], i);
                    }

                    if (can_fold) {
                      const std::wstring fold_lbl =
                          is_exp
                              ? std::wstring(ctrl->tr(L"收起", L"Show less"))
                              : (ctrl->isEnglish()
                                     ? (L"Show " + std::to_wstring(fold_hidden) + L" more")
                                     : (L"展开其余 " + std::to_wstring(fold_hidden) + L" 项"));
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fillMaxWidth().fixedHeight(28.f).padding(6.f, 0.f).gapSize(8.f)
                              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                          [ctrl, sid = sec.id](el::Event& ev) {
                            if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                            ctrl->toggleSessionPanelSectionExpanded(sid);
                            ev.stop();
                            return true;
                          },
                          [&]() {
                            el::ui::Box(
                                el::Mod().fixedWidth(16.f).fixedHeight(16.f)
                                    .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                [&]() {
                                  renderDshIcon(is_exp ? DshIcon::ChevronUp : DshIcon::ChevronDown,
                                                13.f, pal.text_tertiary);
                                });
                            el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
                            ff.size = 12.f;
                            ff.lineHeight = 18.f;
                            el::ui::TextProps ftp{fold_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                            ftp.fontSpec = &ff;
                            el::ui::Text(ftp);
                          });
                    }
                  });
                });
              }
            });
      });
}

}  // namespace detail
}  // namespace dsh::ui
