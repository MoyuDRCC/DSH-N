#include "ui/views/inspect/timeline_views.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "el/ui/file_dialog.h"
#include "el/widgets/interaction.h"
#include "plugin/builtins/timeline_store.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace dsh::ui {
namespace {

constexpr size_t kMaxCheckpointBytes = 2u * 1024u * 1024u;

uint64_t taHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  return h;
}

void emitActTxt(std::wstring_view txt,
                el::TokenId font,
                el::TokenId col,
                float sz,
                int weight = 400,
                bool tabular = false,
                int max_lines = 0,
                el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  fs.size = sz;
  fs.weight = weight;
  fs.lineHeight = 0.f;
  fs.tabularNums = tabular;
  el::ui::TextProps tp{txt, font, col};
  tp.fontSpec = &fs;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

std::string formatIsoUtcMs(int64_t ms) {
  std::time_t tt = static_cast<std::time_t>(std::max<int64_t>(0, ms) / 1000);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &tt);
#else
  gmtime_r(&tt, &utc);
#endif
  char buf[32]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                utc.tm_hour, utc.tm_min, utc.tm_sec);
  return buf;
}

std::string joinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out += " ";
    out += lines[i];
  }
  return out;
}

// 统一计算工作控制按钮的状态、文案、Tooltip 与可用性（对齐原版 TaskActions.tsx）
struct ControlUiSnapshot {
  bool available = false;
  bool waiting = false;
  bool retry = false;
  std::string action;  // "pause" | "resume"
  std::wstring button_text;
  std::wstring aria_label;
  std::wstring tooltip;
};

ControlUiSnapshot deriveControlUi(const plugin::SessionTimelineView& view,
                                  const plugin::TimelineTreeView& tree,
                                  const plugin::TimelineTaskNode* task,
                                  std::string_view status,
                                  int64_t now_ms,
                                  bool en) {
  using namespace plugin::timeline_detail;
  ControlUiSnapshot out;
  const bool whole_plan = (task == nullptr);
  const std::string kind = whole_plan ? "tree" : "task";
  const std::string target_id = whole_plan ? tree.id : task->id;

  bool has_live_task = false;
  for (const auto& t : tree.tasks) {
    if (t.status != "retired") { has_live_task = true; break; }
  }
  out.available = (status != "done" && status != "retired" && has_live_task);

  const auto* receipt = findPendingControl(view.annotations, kind, tree.id, target_id, view.trees, now_ms);
  if (!receipt) receipt = findLatestControl(view.annotations, kind, tree.id, target_id);

  const bool unconfirmed = (receipt != nullptr && receipt->control_outcome.empty());
  out.waiting = (receipt != nullptr && unconfirmed && (now_ms - receipt->created_ms) < kControlWaitMs);
  out.retry = (receipt != nullptr && (unconfirmed || receipt->control_outcome == "answered"));
  out.action = (out.retry && receipt != nullptr) ? receipt->control_action
                                                 : (status == "active" ? "pause" : "resume");

  const bool pause = (out.action == "pause");
  const bool requesting = (status != "done" && !out.waiting && !out.retry);
  if (status == "done") {
    out.button_text = en ? L"Completed" : L"已完成";
  } else if (out.waiting) {
    out.button_text = pause ? (en ? L"Pause requested" : L"等待暂停确认")
                            : (en ? L"Continue requested" : L"等待继续确认");
  } else if (out.retry) {
    out.button_text = pause ? (en ? L"Request pause again" : L"再次请求暂停")
                            : (en ? L"Request continue again" : L"再次请求继续");
  } else {
    out.button_text = pause ? (en ? L"Request pause" : L"请求暂停")
                            : (en ? L"Request continue" : L"请求继续");
  }

  out.aria_label = (whole_plan && requesting)
                       ? (pause ? (en ? L"Request pause for this plan" : L"请求暂停此任务树")
                                : (en ? L"Request continue for this plan" : L"请求继续此任务树"))
                       : out.button_text;

  if (out.waiting) {
    const bool unknown_deliv = (receipt != nullptr && receipt->control_delivery == "unknown");
    out.tooltip = out.aria_label + L" · " +
                  (unknown_deliv ? (en ? L"Delivery unconfirmed" : L"未确认送达")
                                 : (en ? L"Awaiting plan update." : L"等待计划更新"));
  } else if (out.retry) {
    out.tooltip = out.aria_label + L" · " +
                  (en ? L"State is not confirmed. Check the conversation and saved reply before sending another request."
                      : L"尚未确认状态。再次请求前，请检查对话与已保存的回复");
  } else {
    out.tooltip = out.aria_label + L" · " +
                  (en ? L"Handled after the current step." : L"智能体完成当前步骤后处理");
  }
  return out;
}

// 派发工作控制请求：先落盘控制批注（含 2 分钟防重与对账），再经 steer/queue 通知智能体并回写 delivery
bool dispatchControlAction(IUiHostBridge& bridge,
                           const std::shared_ptr<plugin::TimelineService>& svc,
                           const plugin::SessionTimelineView& view,
                           const std::string& sid,
                           const std::string& kind,
                           const std::string& tree_id,
                           const std::string& target_id,
                           const std::string& action,
                           bool en) {
  const bool pause = (action == "pause");
  const std::string req_text = pause
      ? (en ? "At a safe checkpoint, pause active and pending tasks in this scope and record why. Keep saved progress and existing blockers. Continue other requested work if any, or finish the turn."
            : "请在安全节点暂停此范围内进行中或待开始的任务，并记录原因。保留已保存的进度和现有阻塞状态。如果还有用户要求的其他工作，请继续处理，否则结束本轮。")
      : (en ? "Continue the selected work, preserving progress. Check blocked dependencies and activate an eligible leaf before working."
            : "继续所选范围内的任务，保留进度。先检查阻塞依赖，再将可执行叶任务设为进行中。");
  const auto res = svc->addControlRequest(sid, kind, tree_id, target_id, action, req_text);
  if (!res.error.empty()) return false;
  if (!res.should_dispatch) return true;

  const std::string header = en ? "Timeline · Work controls" : "时间线 · 工作控制";
  const std::string ctx = buildTimelineContextMessage(view, kind, tree_id, target_id, res.annotation.id, en);
  const std::string tail = en
      ? "Record any task state changes. Use the reply reference with timeline_reply to report the outcome or blocker."
      : "记录任务状态的变化，再使用回复引用通过 timeline_reply 说明结果或阻碍。";
  const std::string msg = header + "\n\n" + ctx + "\n\n" + req_text + "\n" + tail;
  const bool delivered = bridge.sendTimelineFollowUp(msg);
  svc->recordControlDelivery(sid, res.annotation.id, delivered ? "accepted" : "unknown");
  return true;
}

std::wstring priorityLabelText(std::string_view p, bool en) {
  if (p == "P0") return en ? L"Urgent" : L"紧急";
  if (p == "P1") return en ? L"High" : L"高";
  if (p == "P2") return en ? L"Medium" : L"中";
  if (p == "P3") return en ? L"Low" : L"低";
  return en ? L"None" : L"无";
}

el::TokenId priorityTextToken(std::string_view p) noexcept {
  if (p == "P0") return el::Tk::kColorDanger;
  if (p == "P1") return el::Tk::kColorWarning;
  if (p == "P2") return el::Tk::kColorPrimary;
  return el::Tk::kColorTextSecondary;
}

}  // namespace

void exportTimelineTreeToFile(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::TimelineService>& svc,
                              const std::string& session_id,
                              const plugin::TimelineTreeView& tree,
                              std::wstring* error_out) {
  const bool en = bridge.isEnglish();
  const std::string json_txt = svc->exportTreeJson(session_id, tree.id);
  if (json_txt.empty()) {
    if (error_out) *error_out = en ? L"Could not export this task tree." : L"未能导出任务树。";
    return;
  }
  std::string safe = tree.title.empty() ? tree.id : tree.title;
  for (char& ch : safe) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u < 0x20u || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
        ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
      ch = '-';
    }
  }
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::SaveFile;
  opt.title = en ? L"Export task tree" : L"导出任务树";
  opt.defaultName = utf::utf8ToWide(safe.substr(0, 80) + ".timeline.json");
  opt.filters = {{en ? L"Timeline JSON (*.json)" : L"时间线 JSON (*.json)", L"*.json"}};
  auto picked = el::ui::showFileDialog(opt);
  if (picked.empty() || picked.front().empty()) return;
  std::ofstream out(compat::toNativeLongPath(std::filesystem::path(picked.front())), std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    if (error_out) *error_out = en ? L"Could not write export file." : L"无法写入导出文件。";
    return;
  }
  out.write(json_txt.data(), static_cast<std::streamsize>(json_txt.size()));
  bridge.showToast(en ? L"Exported task tree JSON" : L"已导出任务树 JSON", false);
}

std::string buildTimelineContextMessage(const plugin::SessionTimelineView& view,
                                        std::string_view target_kind,
                                        std::string_view tree_id,
                                        std::string_view target_id,
                                        std::string_view annotation_id,
                                        bool en) {
  std::vector<std::string> lines;
  if (target_kind == "report") {
    const plugin::TimelineReportEntry* rep = nullptr;
    for (const auto& r : view.reports) if (r.id == target_id) { rep = &r; break; }
    if (rep) {
      lines.push_back((en ? "Report: " : "报告: ") + formatIsoUtcMs(rep->start_ms) + " – " +
                      formatIsoUtcMs(rep->end_ms) + " (" + rep->id + ")");
      if (!rep->highlights.empty()) {
        lines.push_back((en ? "Progress: " : "进展: ") + joinLines(rep->highlights));
      }
      if (!rep->uncertainties.empty()) {
        lines.push_back((en ? "Open questions: " : "待定事项: ") + joinLines(rep->uncertainties));
      }
      if (!rep->user_actions.empty()) {
        lines.push_back((en ? "Things you can do: " : "你可以做的事: ") + joinLines(rep->user_actions));
      }
    } else {
      lines.push_back((en ? "Report: " : "报告: ") + std::string(target_id));
    }
  } else {
    const plugin::TimelineTreeView* tree = nullptr;
    const plugin::TimelineTaskNode* task = nullptr;
    for (const auto& tr : view.trees) {
      if (tr.id == tree_id) {
        tree = &tr;
        if (target_kind == "task") {
          for (const auto& t : tr.tasks) if (t.id == target_id) { task = &t; break; }
        }
        break;
      }
    }
    if (target_kind == "task") {
      std::string tline = (en ? "Task: " : "任务: ");
      if (task) {
        tline += task->title + " (" + task->id + ") · " + utf::wideToUtf8(localizeTimelineStatus(task->status, en));
      } else {
        tline += std::string(target_id);
      }
      lines.push_back(std::move(tline));
    }
    lines.push_back((en ? "Plan: " : "计划: ") +
                    (tree ? (tree->title + " (" + tree->id + ")") : std::string(tree_id)));
    const std::string& note_or_desc = task
        ? (!task->note.empty() ? task->note : task->description)
        : (tree ? tree->description : std::string{});
    if (!note_or_desc.empty()) {
      const bool is_note = (task != nullptr && !task->note.empty());
      lines.push_back((is_note ? (en ? "Latest update: " : "最近进展: ")
                               : (en ? "Details: " : "详情: ")) +
                      utf::truncateUtf8Safe(note_or_desc, 200, "…"));
    }
  }
  lines.push_back((en ? "Reply reference: " : "回复引用: ") + std::string(annotation_id));

  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out.push_back('\n');
    out += lines[i];
  }
  return out;
}

void renderTimelinePlanControlButton(IUiHostBridge& bridge,
                                     const std::shared_ptr<plugin::TimelineService>& svc,
                                     const plugin::SessionTimelineView& view,
                                     const plugin::TimelineTreeView& tree,
                                     std::string_view overall_status,
                                     const DshPalette& pal,
                                     std::function<void(std::wstring)> on_error) {
  const bool en = bridge.isEnglish();
  const std::string& sid = bridge.activeSessionId();
  const ControlUiSnapshot st = deriveControlUi(view, tree, nullptr, overall_status, nowEpochMs(), en);
  if (!st.available) return;

  const bool pause = (st.action == "pause");
  const el::Color btn_col = st.waiting ? pal.text_secondary : (pause ? pal.warning : pal.success);
  const bool disabled = st.waiting;

  renderDshTooltip(st.tooltip, el::Placement::AboveStart, [&]() {
    el::ui::Stack(el::Mod().fixedWidth(30.f).fixedHeight(30.f), [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fixedWidth(30.f).fixedHeight(30.f).alignItems(el::Align::Center)
              .justifyContent(el::Justify::Center)
              .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
          st.waiting ? pal.bg_subtle : btn_col.withAlpha(0.10f),
          disabled ? pal.bg_subtle : btn_col.withAlpha(0.18f),
          12.f,
          st.waiting ? pal.border_l1 : btn_col.withAlpha(0.30f),
          1.f,
          disabled
              ? el::EventFn{}
              : el::ui::makeClickHandler([&bridge, svc, view, sid, tid = tree.id, act = st.action, en, on_error = std::move(on_error)]() {
                  const bool ok = dispatchControlAction(bridge, svc, view, sid, "tree", tid, tid, act, en);
                  if (on_error) {
                    on_error(ok ? std::wstring{}
                                : std::wstring(en ? L"Could not confirm the request. Check the conversation before retrying."
                                                  : L"未能确认请求是否发送，请先检查对话再重试"));
                  }
                  bridge.requestRecompose();
                }),
          [&]() {
            if (st.waiting) {
              emitActTxt(L"…", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 14.f, 500);
            } else {
              renderDshIcon(pause ? DshIcon::PauseBars : DshIcon::PlayTriangle, 16.f, btn_col);
            }
          },
          el::Color(0u), false, disabled);

      // 超时未确认或 answered 状态：右上角叠加 5px 警告色重试圆点（对齐 .timeline-playback-retry top:3px end:3px）
      if (st.retry && !st.waiting) {
        el::EmitSpec dot_wrap;
        dot_wrap.kind = el::ComponentKind::Box;
        dot_wrap.layout = el::LayoutKind::Row;
        dot_wrap.hitTestable = false;
        el::Emit(dot_wrap,
                 el::Mod().fillMaxSize().padding(0.f, 3.f, 3.f, 0.f)
                     .alignItems(el::Align::Start).justifyContent(el::Justify::End),
                 [&]() {
                   el::ui::Box(el::Mod().fixedWidth(5.f).fixedHeight(5.f).radius(2.5f).background(pal.warning));
                 });
      }
    });
  }, {}, 300);
}

void renderTimelineTaskActionBar(IUiHostBridge& bridge,
                                 const std::shared_ptr<plugin::TimelineService>& svc,
                                 const plugin::SessionTimelineView& view,
                                 const plugin::TimelineTreeView& tree,
                                 const plugin::TimelineTaskNode& task,
                                 std::string_view effective_status,
                                 bool note_open,
                                 std::function<void()> on_toggle_note,
                                 const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  const float ctrl_fs = bridge.contentFontSizePx() * 0.9f;
  const std::string& sid = bridge.activeSessionId();
  const bool retired = (effective_status == "retired");
  const bool is_done = (effective_status == "done");

  auto prio_open = el::ui::UseState(false);
  auto prio_hide = el::ui::UseState(std::make_shared<std::function<void()>>());
  auto inline_err = el::ui::UseState(std::wstring{});
  auto last_stamp = el::ui::UseState<int64_t>(0);
  auto last_status = el::ui::UseState(std::string(effective_status));
  if (last_stamp.peek() != task.updated_ms || last_status.peek() != effective_status) {
    last_stamp.mutate() = task.updated_ms;
    last_status.mutate() = std::string(effective_status);
    inline_err.mutate().clear();
  }

  // 解析父级继承优先级（用于菜单末项展示「继承: Px」或「无」）
  std::string parent_prio;
  if (!task.parent.empty()) {
    for (const auto& t : tree.tasks) {
      if (t.id == task.parent) { parent_prio = t.effective_priority; break; }
    }
  }
  const std::string& shown_prio = task.effective_priority;
  const ControlUiSnapshot ctrl = deriveControlUi(view, tree, &task, effective_status, nowEpochMs(), en);
  const bool pause = (ctrl.action == "pause");
  const bool ctrl_disabled = !ctrl.available || ctrl.waiting;

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Stretch), [&]() {
      // 1) 优先级选择器（非受控 Click Popover，由 Popover 统一接管点击开关避免 PointerDown/Up 双重切换）
      const std::wstring prio_hint = en
          ? L"P0 changes notify the running agent promptly. Group priorities apply to children unless they have their own. Priority does not resume paused work."
          : L"P0 会马上通知运行中的智能体，P1–P3 在智能体挑下一项任务时生效。没单独设置的子任务沿用父任务的优先级；优先级不会让暂停的任务恢复";
      const bool open_val = prio_open.get();
      el::ui::PopoverProps pp;
      pp.placement = el::Placement::AboveStart;
      pp.trigger = el::ui::PopoverTrigger::Click;
      pp.onOpenChange = [prio_open](bool next) mutable { prio_open.set(next); };
      pp.onReady = [prio_hide](std::function<void()> fn) {
        if (prio_hide.peek()) *prio_hide.peek() = std::move(fn);
      };
      pp.showArrow = false;
      pp.autoClose = true;
      pp.menuSurface = true;
      pp.disabled = retired;
      pp.width = 176.f;
      pp.anchorMargin = 4.f;
      pp.paddingX = 4.f;
      pp.paddingY = 4.f;
      pp.radius = 10.f;

      auto closePrioMenu = [prio_hide]() {
        if (prio_hide.peek() && *prio_hide.peek()) (*prio_hide.peek())();
      };
      auto applyPriority = [svc, &bridge, sid, tid = tree.id, tkid = task.id, cur_own = task.priority,
                            en, inline_err, closePrioMenu](const std::string& p_str) mutable {
        // 未变更自身显式优先级时直接关闭菜单，避免重复写事件或重复触发 P0 通知（对齐 TaskActions.tsx:109）
        if (p_str == cur_own) {
          closePrioMenu();
          return;
        }
        (void)svc->setTaskPriority(sid, tid, tkid, p_str);
        bool persisted = false;
        if (const auto snap = svc->snapshot()) {
          if (auto sit = snap->by_session.find(sid); sit != snap->by_session.end()) {
            for (const auto& tr : sit->second.trees) {
              if (tr.id != tid) continue;
              for (const auto& tk : tr.tasks) {
                if (tk.id == tkid) {
                  persisted = (tk.priority == p_str);
                  break;
                }
              }
              break;
            }
          }
        }
        if (!persisted) {
          inline_err.set(en ? L"Could not confirm the priority change. Check the current value before retrying."
                            : L"未能确认优先级更改，请先检查当前值再重试");
        } else {
          inline_err.set(L"");
        }
        closePrioMenu();
        bridge.requestRecompose();
      };

      el::ui::Box(el::Mod().growWeight(1.4f), [&]() {
        el::ui::Popover(
            pp,
            [&]() {
              renderDshTooltip(prio_hint, el::Placement::AboveStart, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxSize().minSize(0.f, 40.f).padding(6.f, 8.f).gapSize(4.f).clipContent()
                        .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                        .cursorShape(retired ? el::CursorShape::Arrow : el::CursorShape::Hand),
                    open_val ? pal.accent.withAlpha(0.08f) : pal.bg_canvas,
                    retired ? pal.bg_canvas : pal.bg_hover,
                    12.f,
                    open_val ? pal.accent : pal.border_l1,
                    0.5f,
                    {},
                    [&]() {
                      renderDshIcon(DshIcon::LayersStack, 13.5f, retired ? pal.text_muted : pal.text_secondary);
                      emitActTxt(en ? L"Priority:" : L"优先级:", el::Tk::kFontBase,
                                 retired ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextSecondary, ctrl_fs, 400, false, 1);
                      const el::Color pc = shown_prio.empty() ? pal.text_secondary : timelinePriorityColor(shown_prio, pal);
                      el::ui::Box(
                          el::Mod().padding(5.f, 1.f).radius(4.f)
                              .background(shown_prio.empty() ? pal.bg_subtle : pc.withAlpha(0.14f)),
                          [&]() {
                            emitActTxt(shown_prio.empty() ? (en ? L"None" : L"无") : utf::utf8ToWide(shown_prio),
                                       shown_prio.empty() ? el::Tk::kFontBase : el::Tk::kFontMono,
                                       priorityTextToken(shown_prio), ctrl_fs, 500);
                          });
                      renderDshIcon(DshIcon::ChevronsUpDown, 11.f, pal.text_tertiary);
                    },
                    el::Color(0u), false, retired);
              }, {}, 400);
            },
            [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                for (const char* p : {"P0", "P1", "P2", "P3"}) {
                  const bool sel = (task.priority == p);
                  const el::Color pc = timelinePriorityColor(p, pal);
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fillMaxWidth().padding(8.f, 6.f).gapSize(8.f)
                          .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      sel ? pal.accent_soft : el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                      el::ui::makeClickHandler([applyPriority, p_str = std::string(p)]() mutable {
                        applyPriority(p_str);
                      }),
                      [&]() {
                        el::ui::Box(
                            el::Mod().padding(5.f, 1.f).radius(4.f).background(pc.withAlpha(0.14f)),
                            [&]() {
                              emitActTxt(utf::utf8ToWide(p), el::Tk::kFontMono, priorityTextToken(p), 11.f, 600);
                            });
                        emitActTxt(priorityLabelText(p, en), el::Tk::kFontBase, el::Tk::kColorTextPrimary,
                                   12.f, sel ? 600 : 400, false, 1, el::Mod().growWeight(1.f));
                        if (sel) renderDshIcon(DshIcon::CheckMark, 13.f, pal.accent);
                      });
                }
                el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
                const bool none_sel = task.priority.empty();
                const std::wstring none_lbl = parent_prio.empty()
                    ? std::wstring(en ? L"None" : L"无")
                    : (std::wstring(en ? L"Inherited: " : L"继承: ") + utf::utf8ToWide(parent_prio));
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().padding(8.f, 6.f).gapSize(8.f)
                        .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    none_sel ? pal.accent_soft : el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([applyPriority]() mutable {
                      applyPriority("");
                    }),
                    [&]() {
                      emitActTxt(none_lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary,
                                 12.f, none_sel ? 600 : 400, false, 1, el::Mod().growWeight(1.f));
                      if (none_sel) renderDshIcon(DshIcon::CheckMark, 13.f, pal.accent);
                    });
              });
            });
      });

      // 2) 任务暂停 / 继续 / 等待确认 / 重试控制按钮（对齐 TaskActions.tsx:121-134：waiting 态仍保留图标，无 5px 重试圆点）
      el::ui::Box(el::Mod().growWeight(1.f), [&]() {
        renderDshTooltip(ctrl.tooltip, el::Placement::AboveCenter, [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fillMaxSize().minSize(0.f, 40.f).padding(8.f, 8.f).gapSize(6.f)
                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                  .cursorShape(ctrl_disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
              pal.bg_canvas,
              ctrl_disabled ? pal.bg_canvas : pal.bg_hover,
              12.f,
              pal.border_l1,
              0.5f,
              ctrl_disabled
                  ? el::EventFn{}
                  : el::ui::makeClickHandler([&bridge, svc, view, sid, tid = tree.id, tkid = task.id,
                                              act = ctrl.action, en, inline_err]() mutable {
                      const bool ok = dispatchControlAction(bridge, svc, view, sid, "task", tid, tkid, act, en);
                      if (!ok) {
                        inline_err.set(en ? L"Could not confirm the request. Check the conversation before retrying."
                                          : L"未能确认请求是否发送，请先检查对话再重试");
                      } else {
                        inline_err.set(L"");
                      }
                      bridge.requestRecompose();
                    }),
              [&]() {
                if (is_done) {
                  renderDshIcon(DshIcon::CheckMark, 14.f, pal.success);
                } else {
                  renderDshIcon(pause ? DshIcon::PauseBars : DshIcon::PlayTriangle, 14.f,
                                retired ? pal.text_muted : (pause ? pal.warning : pal.success));
                }
                emitActTxt(ctrl.button_text, el::Tk::kFontBase,
                           ctrl_disabled ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary,
                           ctrl_fs, 500, false, 2);
              },
              el::Color(0u), false, ctrl_disabled);
        }, {}, 300);
      });

      // 3) 讨论按钮（retired 状态禁用）
      el::ui::Box(el::Mod().growWeight(1.f), [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fillMaxSize().minSize(0.f, 40.f).padding(8.f, 8.f).gapSize(6.f)
                .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                .cursorShape(retired ? el::CursorShape::Arrow : el::CursorShape::Hand),
            note_open ? pal.accent.withAlpha(0.08f) : pal.bg_canvas,
            retired ? pal.bg_canvas : pal.bg_hover,
            12.f,
            note_open ? pal.accent : pal.border_l1,
            0.5f,
            retired ? el::EventFn{} : el::ui::makeClickHandler(std::move(on_toggle_note)),
            [&]() {
              renderDshIcon(DshIcon::EditPen, 14.f,
                            retired ? pal.text_muted : (note_open ? pal.accent : pal.text_secondary));
              emitActTxt(en ? L"Discussion" : L"讨论", el::Tk::kFontBase,
                         retired ? el::Tk::kColorTextPlaceholder
                                 : (note_open ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary),
                         ctrl_fs, 500);
            },
            el::Color(0u), false, retired);
      });
    });

    if (!inline_err.get().empty()) {
      emitActTxt(inline_err.get(), el::Tk::kFontBase, el::Tk::kColorDanger, ctrl_fs);
    }
  });
}

void renderTimelineTransferDialog(IUiHostBridge& bridge,
                                  const std::shared_ptr<plugin::TimelineService>& svc,
                                  const plugin::SessionTimelineView& view,
                                  const plugin::TimelineSnapshot& snap,
                                  TimelineSessionUiState& ui,
                                  const std::shared_ptr<TimelineTransferDialogState>& state,
                                  const DshPalette& pal) {
  if (!state) return;
  const bool open = (state->mode != TimelineTransferMode::None);
  const bool en = bridge.isEnglish();
  const float fs = bridge.contentFontSizePx();
  const bool running = bridge.isSessionRunning();
  const std::string& sid = bridge.activeSessionId();
  const bool is_remove = (state->mode == TimelineTransferMode::Remove);

  const plugin::TimelineTreeView* del_tree = nullptr;
  if (is_remove) {
    for (const auto& tr : view.trees) {
      if (tr.id == state->delete_tree_id) { del_tree = &tr; break; }
    }
  }

  el::ui::Key(taHash("tl_transfer_dialog"), [&]() {
    el::ui::DialogProps dp;
    dp.title = is_remove ? (en ? L"Delete task tree" : L"删除任务树")
                         : (en ? L"Import task tree" : L"导入任务树");
    dp.width = 460.f;
    dp.closeOnClickModal = true;
    dp.onClose = [state, &bridge]() {
      state->mode = TimelineTransferMode::None;
      bridge.requestRecompose();
    };

    const bool can_submit = !running && (is_remove ? (del_tree != nullptr) : state->preview.ok);

    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            if (is_remove && del_tree) {
              const std::wstring hint = en
                  ? (L"Delete \"" + utf::utf8ToWide(del_tree->title) +
                     L"\" and its discussions from this session? To restore the tree, import an exported copy. The conversation and reports stay. The agent receives a message about the removal.")
                  : (L"删除本会话中的「" + utf::utf8ToWide(del_tree->title) +
                     L"」及其讨论？可导入此前导出的副本恢复任务树。对话和报告会保留，智能体会收到删除通知。");
              emitActTxt(hint, el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs);
            } else {
              emitActTxt(en ? L"Choose a .timeline.json file saved with \"Export task tree\". It is imported as a separate task tree."
                            : L"选择用「导出任务树」保存的 .timeline.json 文件，导入后是一棵独立的任务树。",
                         el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs);

              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                el::ui::ButtonProps pick_b{en ? L"Choose file…" : L"选择文件…"};
                pick_b.size = el::ControlSize::Sm;
                pick_b.onClick = [state, &bridge, en]() {
                  el::ui::FileDialogOptions opt;
                  opt.mode = el::ui::FileDialogMode::OpenFile;
                  opt.multiple = false;
                  opt.title = en ? L"Choose checkpoint file" : L"选择时间线检查点文件";
                  opt.filters = {{en ? L"Timeline JSON (*.json)" : L"时间线 JSON (*.json)", L"*.json"}};
                  auto picked = el::ui::showFileDialog(opt);
                  if (picked.empty() || picked.front().empty()) return;
                  const std::filesystem::path fp(picked.front());
                  std::error_code ec;
                  const auto fsz = std::filesystem::file_size(fp, ec);
                  state->preview = {};
                  state->file_content.clear();
                  state->file_name = utf::wideToUtf8(fp.filename().wstring());
                  if (!ec && fsz > kMaxCheckpointBytes) {
                    state->error_msg = en ? L"Timeline checkpoint exceeds 2 MiB." : L"时间线检查点文件不能超过 2 MiB。";
                    bridge.requestRecompose();
                    return;
                  }
                  std::ifstream in(compat::toNativeLongPath(fp), std::ios::binary);
                  if (!in.is_open()) {
                    state->error_msg = en ? L"Could not read selected file." : L"无法读取选中的检查点文件。";
                    bridge.requestRecompose();
                    return;
                  }
                  std::ostringstream buf;
                  buf << in.rdbuf();
                  state->file_content = buf.str();
                  state->preview = plugin::previewTimelineCheckpointJson(state->file_content);
                  state->error_msg = state->preview.ok ? std::wstring{} : utf::utf8ToWide(state->preview.error);
                  bridge.requestRecompose();
                };
                el::ui::Button(pick_b);
              });

              if (state->preview.ok) {
                el::ui::Column(
                    el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_l1, 0.5f)
                        .radius(12.f).padding(12.f, 10.f).gapSize(3.f),
                    [&]() {
                      emitActTxt(utf::utf8ToWide(state->preview.title), el::Tk::kFontBase,
                                 el::Tk::kColorTextPrimary, fs, 600, false, 1);
                      emitActTxt(utf::utf8ToWide(state->file_name), el::Tk::kFontMono,
                                 el::Tk::kColorTextSecondary, fs * 0.85f, 400, false, 1);
                      const std::wstring summary = (en ? L"Tasks: " : L"任务数：") +
                                                   std::to_wstring(state->preview.task_count) + L" · " +
                                                   formatTimelineProgressPct(state->preview.progress, snap.progress_decimals) + L"%";
                      emitActTxt(summary, el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.9f, 400, true);
                    });
              }

              el::ui::CheckboxProps cb_cont;
              cb_cont.checked = state->continue_after;
              cb_cont.label = en ? L"Ask the agent to continue after import (posts a message to the conversation)"
                                 : L"导入后让智能体接着做（会在对话里发一条消息）";
              cb_cont.size = el::ControlSize::Sm;
              cb_cont.onChange = [state, &bridge](bool v) {
                state->continue_after = v;
                bridge.requestRecompose();
              };
              el::ui::Checkbox(cb_cont);

              el::ui::CheckboxProps cb_copy;
              cb_copy.checked = state->copy_as_new;
              cb_copy.label = en ? L"Create another copy if already imported" : L"重复导入时创建另一个副本";
              cb_copy.size = el::ControlSize::Sm;
              cb_copy.onChange = [state, &bridge](bool v) {
                state->copy_as_new = v;
                bridge.requestRecompose();
              };
              el::ui::Checkbox(cb_copy);
            }

            if (running) {
              emitActTxt(en ? L"Wait for the current turn to finish, or stop it first."
                            : L"请等这一轮结束，或先停止生成",
                         el::Tk::kFontBase, el::Tk::kColorWarning, fs * 0.9f);
            }
            if (!state->error_msg.empty()) {
              emitActTxt(state->error_msg, el::Tk::kFontBase, el::Tk::kColorDanger, fs * 0.9f);
            }
          });
        },
        open,
        [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).justifyContent(el::Justify::End), [&]() {
            if (is_remove && del_tree) {
              el::ui::ButtonProps exp_b{en ? L"Export task tree" : L"导出任务树"};
              exp_b.size = el::ControlSize::Sm;
              exp_b.onClick = [&bridge, svc, sid, tr = *del_tree, state]() {
                exportTimelineTreeToFile(bridge, svc, sid, tr, &state->error_msg);
                bridge.requestRecompose();
              };
              el::ui::Button(exp_b);
            }

            el::ui::ButtonProps can_b{en ? L"Cancel" : L"取消"};
            can_b.size = el::ControlSize::Sm;
            can_b.onClick = [state, &bridge]() {
              state->mode = TimelineTransferMode::None;
              bridge.requestRecompose();
            };
            el::ui::Button(can_b);

            el::ui::ButtonProps sub_b{is_remove ? (en ? L"Delete task tree" : L"删除任务树")
                                                : (en ? L"Import task tree" : L"导入任务树")};
            sub_b.size = el::ControlSize::Sm;
            sub_b.type = is_remove ? el::ui::ButtonType::Danger : el::ui::ButtonType::Primary;
            sub_b.plain = is_remove;
            sub_b.disabled = !can_submit;
            sub_b.onClick = [&bridge, svc, &ui, sid, state, is_remove, en]() {
              if (is_remove) {
                const std::string tid = state->delete_tree_id;
                const auto rm = svc->removeTree(sid, tid, false);
                if (!rm.error.empty()) {
                  state->error_msg = utf::utf8ToWide(rm.error);
                  bridge.requestRecompose();
                  return;
                }
                bool notify_warn = false;
                if (rm.removed && !rm.draft && !rm.notification_prompt.empty()) {
                  notify_warn = !bridge.sendTimelineFollowUp(rm.notification_prompt);
                }
                cleanupTimelineStateForRemovedTree(ui, tid);
                ui.notice_msg = notify_warn
                    ? std::wstring(en ? L"The tree change was saved. Check the conversation before sending another request."
                                      : L"任务树的更改已保存，但没能确认智能体是否收到通知")
                    : std::wstring{};
                state->mode = TimelineTransferMode::None;
                bridge.requestRecompose();
              } else {
                const auto imp = svc->importTreeJson(sid, state->file_content, state->copy_as_new, state->continue_after);
                if (!imp.error.empty()) {
                  state->error_msg = utf::utf8ToWide(imp.error);
                  bridge.requestRecompose();
                  return;
                }
                bool notify_warn = false;
                if (state->continue_after && !imp.continuation_prompt.empty()) {
                  notify_warn = !bridge.sendTimelineFollowUp(imp.continuation_prompt);
                }
                ui.selected_tree_id = imp.tree_id;
                ui.active_tab = 0;
                ui.detail_stack_tasks.clear();
                ui.notice_msg = notify_warn
                    ? std::wstring(en ? L"The tree change was saved. Check the conversation before sending another request."
                                      : L"任务树的更改已保存，但没能确认智能体是否收到通知")
                    : std::wstring{};
                state->mode = TimelineTransferMode::None;
                bridge.showToast(en ? L"Timeline task tree imported" : L"已导入时间线任务树", false);
                bridge.requestRecompose();
              }
            };
            el::ui::Button(sub_b);
          });
        });
  });
}

void renderTimelineTaskRowHeaderInline(IUiHostBridge& bridge,
                                       const TimelineTaskReceiptSummary& rc,
                                       bool is_open,
                                       float secondary_fs,
                                       float row_lh,
                                       el::TokenId title_tok,
                                       const DshPalette& pal) {
  el::ui::Row(
      el::Mod().growWeight(1.f).fixedHeight(row_lh).gapSize(8.f).alignItems(el::Align::Center).clipContent(),
      [&]() {
        if (!is_open) {
          el::ui::Box(el::Mod().fixedWidth(6.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center), [&]() {
            el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
          });
          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
          sf.size = secondary_fs;
          sf.lineHeight = row_lh;
          el::ui::TextProps tp{rc.title, el::Tk::kFontBase, title_tok};
          tp.fontSpec = &sf;
          tp.maxLines = 1;
          tp.ellipsis = true;
          tp.wrap = false;
          el::ui::Text(tp, el::Mod().growWeight(1.f));

          el::FontSpec pf = sf;
          pf.tabularNums = true;
          const float pw = std::ceil(el::measureText(rc.change_text, pf, 400.f, false).w) + 2.f;
          el::ui::TextProps pp{rc.change_text, el::Tk::kFontBase, title_tok};
          pp.fontSpec = &pf;
          pp.wrap = false;
          el::ui::Text(pp, el::Mod().fixedWidth(pw));
        } else {
          el::ui::Box(el::Mod().growWeight(1.f));
        }
      });
  renderDshTooltip(bridge.isEnglish() ? L"Open task tree" : L"打开任务树", el::Placement::AboveEnd, [&]() {
    el::EventFn open_ev = [&bridge, sid = bridge.activeSessionId(), tid = rc.tree_id](el::Event& ev) -> bool {
      if (ev.type == el::EventType::PointerDown && ev.button == 0) { ev.stop(); return true; }
      if (ev.type == el::EventType::PointerUp && ev.button == 0) {
        ev.stop();
        openTimelineTreeOrTask(bridge, sid, tid);
        return true;
      }
      return false;
    };
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod().fixedWidth(24.f).fixedHeight(24.f).alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
        el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, std::move(open_ev),
        [&]() { renderDshIcon(DshIcon::ExternalLink, 13.f, pal.text_tertiary); });
  }, {}, 400);
}

}  // namespace dsh::ui
