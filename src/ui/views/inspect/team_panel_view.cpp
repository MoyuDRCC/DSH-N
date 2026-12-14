#include "ui/views/inspect/inspect_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/inspect/jobs_panel_view.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

constexpr size_t kPanelFoldLimit = 5;

uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

void renderMenuItemSurface(const DshPalette& pal,
                           float height,
                           std::function<void()> on_click,
                           el::Slot content) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(height)
          .padding(8.f, 0.f)
          .gapSize(8.f)
          .alignItems(el::Align::Center)
          .cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
      [on_click = std::move(on_click)](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (on_click) on_click();
          ev.stop();
          return true;
        }
        return false;
      },
      std::move(content));
}

// 对齐原版 TeamBoard.tsx listOrder：进行中(原序) -> 待处理(原序) -> 已完成(倒序)
std::vector<const agent::TeamTaskView*> buildOrderedVisibleTasks(const agent::TeamProjection& proj) {
  std::vector<const agent::TeamTaskView*> in_prog;
  std::vector<const agent::TeamTaskView*> pending;
  std::vector<const agent::TeamTaskView*> completed;
  for (const auto& t : proj.tasks) {
    if (t.status == "deleted") continue;
    if (t.status == "in_progress") in_prog.push_back(&t);
    else if (t.status == "pending") pending.push_back(&t);
    else if (t.status == "completed") completed.push_back(&t);
  }
  std::reverse(completed.begin(), completed.end());

  std::vector<const agent::TeamTaskView*> out;
  out.reserve(in_prog.size() + pending.size() + completed.size());
  out.insert(out.end(), in_prog.begin(), in_prog.end());
  out.insert(out.end(), pending.begin(), pending.end());
  out.insert(out.end(), completed.begin(), completed.end());
  return out;
}

std::wstring buildTaskProgressSummary(const std::vector<const agent::TeamTaskView*>& tasks, bool en) {
  size_t completed = 0;
  size_t active = 0;
  size_t pending = 0;
  for (const auto* t : tasks) {
    if (t->status == "completed") ++completed;
    else if (t->status == "in_progress") ++active;
    else ++pending;
  }
  std::vector<std::wstring> parts;
  if (completed > 0) {
    parts.push_back(std::to_wstring(completed) + (en ? L" completed" : L" 已完成"));
  }
  if (active > 0) {
    parts.push_back(std::to_wstring(active) + (en ? L" in progress" : L" 进行中"));
  }
  if (pending > 0) {
    parts.push_back(std::to_wstring(pending) + (en ? L" pending" : L" 待处理"));
  }
  std::wstring joined;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) joined += L" · ";
    joined += parts[i];
  }
  return joined;
}

std::wstring formatSubagentDuration(int64_t ms) {
  if (ms <= 0) return {};
  if (ms < 1000) return std::to_wstring(ms) + L"ms";
  if (ms < 60000) {
    return std::to_wstring((ms + 50) / 1000) + L"." +
           std::to_wstring(((ms + 50) % 1000) / 100) + L"s";
  }
  const int64_t total_sec = (ms + 500) / 1000;
  const int64_t mins = total_sec / 60;
  const int64_t secs = total_sec % 60;
  if (secs == 0) return std::to_wstring(mins) + L"m";
  return std::to_wstring(mins) + L"m " + std::to_wstring(secs) + L"s";
}

std::wstring formatSubagentTokens(int64_t tokens) {
  if (tokens <= 0) return {};
  if (tokens >= 1000000) {
    return std::to_wstring((tokens + 50000) / 1000000) + L"." +
           std::to_wstring(((tokens + 50000) % 1000000) / 100000) + L"M";
  }
  if (tokens >= 10000) return std::to_wstring((tokens + 500) / 1000) + L"K";
  if (tokens >= 1000) {
    return std::to_wstring((tokens + 50) / 1000) + L"." +
           std::to_wstring(((tokens + 50) % 1000) / 100) + L"K";
  }
  return std::to_wstring(tokens);
}

struct OrderedSubagentRow {
  const SubagentSpawnRecord* record = nullptr;
  int depth = 0;
  int64_t duration_ms = 0;
};

// 按父子血缘与运行状态整理子代理列表：同层运行中优先、最近在前，嵌套子代理紧随父级缩进展示
std::vector<OrderedSubagentRow> buildOrderedSubagentRows(
    const std::vector<SubagentSpawnRecord>& spawns,
    const std::vector<SessionListRow>& sessions) {
  std::unordered_map<std::string_view, const SessionListRow*> sess_by_id;
  sess_by_id.reserve(sessions.size());
  for (const auto& s : sessions) {
    if (!s.id.empty()) sess_by_id[s.id] = &s;
  }

  std::unordered_set<std::string_view> listed_ids;
  listed_ids.reserve(spawns.size());
  for (const auto& sp : spawns) {
    if (!sp.child_session_id.empty()) listed_ids.insert(sp.child_session_id);
  }

  const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();

  auto resolveDuration = [&](const SubagentSpawnRecord& sp) -> int64_t {
    if (sp.duration_ms > 0) return sp.duration_ms;
    auto it = sess_by_id.find(sp.child_session_id);
    if (it == sess_by_id.end() || it->second->created_ms <= 0) return 0;
    if (sp.running) return std::max<int64_t>(0, now_ms - it->second->created_ms);
    if (it->second->modified_ms > it->second->created_ms) {
      return it->second->modified_ms - it->second->created_ms;
    }
    return 0;
  };

  std::unordered_map<std::string_view, std::vector<const SubagentSpawnRecord*>> children_by_parent;
  std::vector<const SubagentSpawnRecord*> roots;
  roots.reserve(spawns.size());
  for (const auto& sp : spawns) {
    std::string_view parent_id;
    if (auto it = sess_by_id.find(sp.child_session_id); it != sess_by_id.end()) {
      parent_id = it->second->parent_session_id;
    }
    if (!parent_id.empty() && parent_id != sp.child_session_id && listed_ids.contains(parent_id)) {
      children_by_parent[parent_id].push_back(&sp);
    } else {
      roots.push_back(&sp);
    }
  }

  auto orderSiblings = [](const std::vector<const SubagentSpawnRecord*>& src) {
    std::vector<const SubagentSpawnRecord*> ordered;
    ordered.reserve(src.size());
    for (auto it = src.rbegin(); it != src.rend(); ++it) {
      if ((*it)->running) ordered.push_back(*it);
    }
    for (auto it = src.rbegin(); it != src.rend(); ++it) {
      if (!(*it)->running) ordered.push_back(*it);
    }
    return ordered;
  };

  std::vector<OrderedSubagentRow> out;
  out.reserve(spawns.size());
  std::unordered_set<const SubagentSpawnRecord*> visited;
  visited.reserve(spawns.size());

  auto appendTree = [&](auto& self, const SubagentSpawnRecord* sp, int depth) -> void {
    if (!sp || !visited.insert(sp).second) return;
    out.push_back({sp, depth, resolveDuration(*sp)});
    if (depth >= 4) return;
    if (auto it = children_by_parent.find(sp->child_session_id); it != children_by_parent.end()) {
      for (const auto* child : orderSiblings(it->second)) {
        self(self, child, depth + 1);
      }
    }
  };

  for (const auto* root : orderSiblings(roots)) {
    appendTree(appendTree, root, 0);
  }
  for (auto it = spawns.rbegin(); it != spawns.rend(); ++it) {
    if (!visited.contains(&(*it))) {
      out.push_back({&(*it), 0, resolveDuration(*it)});
    }
  }
  return out;
}

std::wstring buildSubagentProgressSummary(const std::vector<SubagentSpawnRecord>& spawns, bool en) {
  size_t running = 0;
  size_t done = 0;
  size_t failed = 0;
  for (const auto& sp : spawns) {
    if (sp.running) ++running;
    else if (sp.failed) ++failed;
    else ++done;
  }
  std::vector<std::wstring> parts;
  if (done > 0) parts.push_back(std::to_wstring(done) + (en ? L" completed" : L" 已完成"));
  if (running > 0) parts.push_back(std::to_wstring(running) + (en ? L" in progress" : L" 进行中"));
  if (failed > 0) parts.push_back(std::to_wstring(failed) + (en ? L" failed" : L" 失败"));
  std::wstring joined;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) joined += L" · ";
    joined += parts[i];
  }
  return joined;
}

void renderSectionHeader(std::wstring_view title, std::wstring_view progress) {
  el::ui::Row(el::Mod().fillMaxWidth().padding(6.f, 2.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
    el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
    hf.size = 12.f;
    hf.weight = 600;
    el::ui::TextProps hp{title, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
    hp.fontSpec = &hf;
    el::ui::Text(hp);

    el::ui::Box(el::Mod().growWeight(1.f));
    if (!progress.empty()) {
      el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
      pf.size = 11.5f;
      el::ui::TextProps pp{progress, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      pp.fontSpec = &pf;
      pp.maxLines = 1;
      pp.ellipsis = true;
      el::ui::Text(pp);
    }
  });
}

void renderFoldRow(const DshPalette& pal, bool unfolded, size_t hidden_count, bool en, std::function<void()> on_toggle) {
  const std::wstring lbl = unfolded
                               ? (en ? L"Show less" : L"收起")
                               : (en ? (L"Show " + std::to_wstring(hidden_count) + L" more")
                                     : (L"显示其余 " + std::to_wstring(hidden_count) + L" 个"));
  renderMenuItemSurface(pal, 28.f, std::move(on_toggle), [&]() {
    renderDshIcon(unfolded ? DshIcon::ChevronUp : DshIcon::ChevronDown, 13.f, pal.text_tertiary);
    el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
    ff.size = 12.f;
    el::ui::TextProps fp{lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
    fp.fontSpec = &ff;
    el::ui::Text(fp);
  });
}

}  // namespace

void renderModelMenuTeamRow(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            std::function<void()> on_open_pane) {
  if (!ctrl->canConfigureTeamMode()) return;
  const bool enabled = ctrl->isTeamModeEnabled();
  const std::wstring_view state_lbl = enabled ? ctrl->tr(L"开启", L"On") : ctrl->tr(L"关闭", L"Off");

  renderMenuItemSurface(pal, 34.f, std::move(on_open_pane), [&]() {
    el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
    lf.size = 13.f;
    el::ui::TextProps lp{ctrl->tr(L"智能体团队协作", L"Agent teamwork"),
                         el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    lp.fontSpec = &lf;
    el::ui::Text(lp);

    el::ui::Box(el::Mod().growWeight(1.f));
    el::FontSpec vf = el::Tok::font(el::Tk::kFontBase);
    vf.size = 12.5f;
    el::ui::TextProps vp{state_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
    vp.fontSpec = &vf;
    el::ui::Text(vp);
    renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_muted);
  });
}

void renderModelMenuTeamPane(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             std::function<void()> on_back,
                             std::function<void()> on_dismiss_popover) {
  const bool cur_on = ctrl->isTeamModeEnabled();
  auto applyToggle = [ctrl, on_dismiss_popover](bool next_on) {
    if (!next_on && !ctrl->activeSessionId().empty() &&
        (ctrl->activeTurnCount() > 0 || ctrl->isAgentRunning())) {
      if (on_dismiss_popover) on_dismiss_popover();
    }
    ctrl->requestSetTeamMode(next_on);
  };

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
    renderMenuItemSurface(pal, 30.f, std::move(on_back), [&]() {
      renderDshIcon(DshIcon::ChevronLeft, 13.5f, pal.text_secondary);
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 13.f;
      hf.weight = 600;
      el::ui::TextProps hp{ctrl->tr(L"智能体团队协作", L"Agent teamwork"),
                           el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      hp.fontSpec = &hf;
      el::ui::Text(hp);
    });

    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

    // 左侧标签与右侧 Switch 分离响应点击，避免 Switch 滑块点击冒泡导致二次翻转（对齐 TeamModeToggle.tsx）
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(36.f)
            .padding(8.f, 0.f)
            .gapSize(10.f)
            .alignItems(el::Align::Center),
        el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f, {},
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .growWeight(1.f)
                  .fillMaxHeight()
                  .alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), el::Color(0u), 0.f, el::Color(0u), 0.f,
              [cur_on, applyToggle](el::Event& ev) {
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  applyToggle(!cur_on);
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                lf.size = 13.f;
                lf.weight = 500;
                el::ui::TextProps lp{ctrl->tr(L"开启智能体团队协作", L"Enable agent teamwork"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                lp.fontSpec = &lf;
                el::ui::Text(lp);
              });

          el::ui::SwitchProps sw;
          sw.checked = cur_on;
          sw.onChange = [applyToggle](bool v) { applyToggle(v); };
          el::ui::Switch(sw);
        });

    el::ui::Box(el::Mod().fillMaxWidth().padding(8.f, 2.f, 8.f, 6.f), [&]() {
      el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
      df.size = 12.f;
      df.lineHeight = 18.f;
      el::ui::TextProps dp{
          ctrl->tr(L"通过共享任务板协调多个智能体的分工与进度，复杂任务表现更佳，token 开销也相应更高。",
                   L"Coordinate work and progress across agents with a shared task board for better results on complex tasks, with correspondingly higher token costs."),
          el::Tk::kFontBase, el::Tk::kColorTextSecondary};
      dp.fontSpec = &df;
      el::ui::Text(dp, el::Mod().fillMaxWidth());
    });
  });
}

void renderTeamDisableConfirmModal(const std::shared_ptr<AppController>& ctrl) {
  el::ui::DialogProps dp;
  dp.title = ctrl->tr(L"确认关闭智能体团队协作？", L"Disable agent teamwork?");
  dp.width = 440.f;
  dp.onClose = [ctrl]() { ctrl->cancelDisableTeamMode(); };
  el::ui::Dialog(
      dp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
          bf.size = 13.5f;
          bf.lineHeight = 20.f;

          el::ui::TextProps p1{
              ctrl->tr(L"对话过程中关闭智能体团队协作，将停止共享任务工具和团队协调指令。",
                       L"Disabling agent teamwork during a conversation stops the use of shared task tools and team coordination instructions."),
              el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          p1.fontSpec = &bf;
          el::ui::Text(p1, el::Mod().fillMaxWidth());

          el::ui::TextProps p2{
              ctrl->tr(L"关闭后可能影响缓存复用、增加后续 token 用量与开销，并影响当前任务的协作效果。",
                       L"Disabling it may affect cache reuse, increase subsequent token usage and costs, and affect collaboration on the current task."),
              el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          p2.fontSpec = &bf;
          el::ui::Text(p2, el::Mod().fillMaxWidth());
        });
      },
      ctrl->isTeamDisableConfirmOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel_btn;
          cancel_btn.label = ctrl->tr(L"取消", L"Cancel");
          cancel_btn.onClick = [ctrl]() { ctrl->cancelDisableTeamMode(); };
          el::ui::Button(cancel_btn);

          el::ui::ButtonProps ok_btn;
          ok_btn.label = ctrl->tr(L"确认关闭", L"Disable");
          ok_btn.type = el::ui::ButtonType::Danger;
          ok_btn.onClick = [ctrl]() { ctrl->confirmDisableTeamMode(); };
          el::ui::Button(ok_btn);
        });
      });
}

void renderSessionTeamAndSubagentsChip(const std::shared_ptr<AppController>& ctrl,
                                       const DshPalette& pal) {
  const auto& spawns = ctrl->spawnedSubagents();
  const auto& team = ctrl->activeTeamProjection();
  const auto ordered_tasks = team.enabled ? buildOrderedVisibleTasks(team) : std::vector<const agent::TeamTaskView*>{};
  const int running_jobs = countRunningSessionJobs(ctrl->activeSessionId());
  const bool has_subagents = !spawns.empty();
  const bool has_team_section = !ctrl->activeSubagentLineage().is_subagent && team.enabled &&
                                (!ordered_tasks.empty() || team.failure.has_value());
  const bool has_jobs_section = running_jobs > 0;
  el::ui::Key(0xD506u, [&]() {
  if (!has_subagents && !has_team_section && !has_jobs_section) return;

  const bool en = ctrl->isEnglish();
  const bool session_live = ctrl->isSessionRunningLive(ctrl->activeSessionId());
  bool any_running_sub = false;
  for (const auto& sp : spawns) {
    if (sp.running) {
      any_running_sub = true;
      break;
    }
  }
  bool any_active_task = false;
  for (const auto* t : ordered_tasks) {
    if (t->status == "in_progress") {
      any_active_task = true;
      break;
    }
  }

  std::wstring chip_text;
  if (has_subagents) {
    chip_text = std::to_wstring(spawns.size()) +
                std::wstring(en ? (spawns.size() == 1 ? L" subagent" : L" subagents") : L" 个子代理");
  }
  if (!ordered_tasks.empty()) {
    if (!chip_text.empty()) chip_text += L" · ";
    chip_text += std::to_wstring(ordered_tasks.size()) +
                 std::wstring(en ? (ordered_tasks.size() == 1 ? L" task" : L" tasks") : L" 项共享任务");
  }
  if (running_jobs > 0) {
    if (!chip_text.empty()) chip_text += L" · ";
    chip_text += std::to_wstring(running_jobs) +
                 std::wstring(en ? (running_jobs == 1 ? L" job" : L" jobs") : L" 个后台作业");
  }
  if (chip_text.empty()) {
    chip_text = std::wstring(ctrl->tr(L"共享任务", L"Shared tasks"));
  }

  auto open_st = el::ui::UseState(false);
  auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());
  // 按 Session 保持折叠选择（对齐 TeamBoard.tsx useStore unfolded），切换会话时重置任务展开态
  auto sub_unfolded_by_sess = el::ui::UseState(std::unordered_map<std::string, bool>{});
  auto task_unfolded_by_sess = el::ui::UseState(std::unordered_map<std::string, bool>{});
  auto seen_session_id = el::ui::UseState(std::string{});
  auto expanded_task_id = el::ui::UseState(std::string{});
  if (seen_session_id.peek() != ctrl->activeSessionId()) {
    seen_session_id.mutate() = ctrl->activeSessionId();
    expanded_task_id.mutate().clear();
  }

  el::ui::PopoverProps pp;
  pp.placement = el::Placement::BelowStart;
  pp.trigger = el::ui::PopoverTrigger::Click;
  pp.showArrow = false;
  pp.autoClose = true;
  pp.width = 336.f;
  pp.onReady = [hide_fn](std::function<void()> h) {
    if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
  };
  pp.onOpenChange = [open_st](bool open) mutable { open_st.set(open); };

    el::ui::Popover(
        pp,
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fixedHeight(22.f)
                  .padding(8.f, 0.f)
                  .gapSize(5.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              open_st.get() ? pal.bg_hover : pal.accent_soft,
              pal.bg_hover,
              999.f, el::Color(0u), 0.f,
              [](el::Event& ev) {
                // 消费左键按下防止冒泡到父容器
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
              if ((any_running_sub || any_active_task || running_jobs > 0) && !open_st.get()) {
                // 仅当前会话实时运行时播放脉冲光晕，历史离线会话的未完成任务保持静态圆点
                renderStatusPulseDot(6.f, pal.accent, session_live || running_jobs > 0);
              }
              el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
              sf.size = 11.5f;
              sf.weight = 500;
              el::ui::TextProps sp{chip_text, el::Tk::kFontBase, el::Tk::kColorPrimary};
              sp.fontSpec = &sf;
              el::ui::Text(sp);
              renderAnimatedChevron(open_st.get(), 10.5f, pal.accent);
            });
      },
      [&]() {
        const std::string sid = ctrl->activeSessionId();
        const bool sub_unfolded = sub_unfolded_by_sess.get().contains(sid) && sub_unfolded_by_sess.get().at(sid);
        const bool task_unfolded = task_unfolded_by_sess.get().contains(sid) && task_unfolded_by_sess.get().at(sid);
        const std::string cur_exp_tid = expanded_task_id.get();

        el::ui::Scroll(
            el::ui::ScrollProps{},
            el::Mod().fillMaxWidth().maxSize(336.f, 420.f),
            [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                // 1) 「子智能体」分栏（order 200：运行中排最前，嵌套子代理随父级缩进，附耗时/Token 摘要胶囊）
                if (has_subagents) {
                  const auto ordered_subs = buildOrderedSubagentRows(spawns, ctrl->sessions());

                  renderSectionHeader(ctrl->tr(L"子智能体", L"Subagents"),
                                      buildSubagentProgressSummary(spawns, en));

                  // 仅对顶层子代理（depth == 0）施加折叠阈值，避免嵌套孙子代理把同级顶层子代理挤到折叠区外
                  size_t root_count = 0;
                  size_t fold_cutoff = ordered_subs.size();
                  for (size_t i = 0; i < ordered_subs.size(); ++i) {
                    if (ordered_subs[i].depth == 0) {
                      ++root_count;
                      if (root_count == kPanelFoldLimit + 1 && fold_cutoff == ordered_subs.size()) {
                        fold_cutoff = i;
                      }
                    }
                  }
                  const bool sub_foldable = root_count > (kPanelFoldLimit + 1);
                  const size_t sub_count = (sub_foldable && !sub_unfolded) ? fold_cutoff : ordered_subs.size();

                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                    for (size_t i = 0; i < sub_count; ++i) {
                      const auto& row = ordered_subs[i];
                      const auto* sp = row.record;
                      std::wstring title = !sp->role_title.empty()
                                               ? sp->role_title
                                               : (!sp->name.empty() ? sp->name : utf::utf8ToWide(sp->child_session_id));
                      if (!sp->name.empty() && sp->name != title) {
                        title += L" (" + sp->name + L")";
                      }
                      const std::wstring dur_w = formatSubagentDuration(row.duration_ms);
                      const std::wstring tok_w = formatSubagentTokens(sp->total_tokens);
                      std::wstring meta_badge;
                      if (!dur_w.empty() && !tok_w.empty()) {
                        meta_badge = dur_w + L" · " + tok_w;
                      } else if (!dur_w.empty()) {
                        meta_badge = dur_w;
                      } else if (!tok_w.empty()) {
                        meta_badge = tok_w;
                      }

                      const el::Color dot_col = sp->running ? pal.accent
                                                            : (sp->failed ? el::Color(0xFFEF4444u) : pal.success);
                      el::ui::Key(fnv1a64("sub:" + sp->child_session_id), [&]() {
                        renderMenuItemSurface(
                            pal, 28.f,
                            [ctrl, hide_fn, cid = sp->child_session_id]() {
                              if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                              if (!cid.empty()) ctrl->selectSession(cid);
                            },
                            [&]() {
                              if (row.depth > 0) {
                                const float indent_w = static_cast<float>(std::min(row.depth, 3)) * 12.f;
                                el::ui::Box(el::Mod().fixedWidth(indent_w));
                                el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                                bf.size = 11.f;
                                el::ui::TextProps bp{L"↳", el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                bp.fontSpec = &bf;
                                el::ui::Text(bp);
                              }
                              renderStatusPulseDot(6.f, dot_col, session_live && sp->running);
                              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                              tf.size = 12.5f;
                              el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                              tp.fontSpec = &tf;
                              tp.maxLines = 1;
                              tp.ellipsis = true;
                              el::ui::Text(tp, el::Mod().growWeight(1.f));
                              if (!meta_badge.empty()) {
                                el::ui::Box(
                                    el::Mod()
                                        .background(pal.bg_subtle)
                                        .radius(4.f)
                                        .padding(5.f, 1.f)
                                        .alignItems(el::Align::Center),
                                    [&]() {
                                      el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
                                      mf.size = 10.5f;
                                      el::ui::TextProps mp{meta_badge, el::Tk::kFontMono,
                                                           el::Tk::kColorTextPlaceholder};
                                      mp.fontSpec = &mf;
                                      mp.wrap = false;
                                      el::ui::Text(mp);
                                    });
                              }
                              renderSmallIconBtn(
                                  20.f, [&]() { renderDshIcon(DshIcon::PanelRight, 11.5f, pal.text_tertiary); },
                                  [ctrl, hide_fn, cid = sp->child_session_id, title]() {
                                    if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                                    if (!cid.empty()) ctrl->openSessionInDock(cid, title);
                                  });
                              renderDshIcon(DshIcon::ChevronRight, 12.f, pal.text_muted);
                            });
                      });
                    }

                    if (sub_foldable) {
                      renderFoldRow(
                          pal, sub_unfolded, root_count - kPanelFoldLimit, en,
                          [sub_unfolded_by_sess, sid, sub_unfolded]() mutable {
                            auto map = sub_unfolded_by_sess.peek();
                            map[sid] = !sub_unfolded;
                            sub_unfolded_by_sess.set(std::move(map));
                          });
                    }
                  });
                }

                if (has_subagents && has_team_section) {
                  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
                }

                // 2) 「共享任务」分栏（order 250：严格对齐 TeamBoard.tsx，仅在存在可见任务或错误时渲染）
                if (has_team_section) {
                  renderSectionHeader(ctrl->tr(L"共享任务", L"Shared tasks"),
                                      buildTaskProgressSummary(ordered_tasks, en));

                  if (team.failure.has_value()) {
                    el::ui::Row(
                        el::Mod()
                            .fillMaxWidth()
                            .background(el::Color(0x18EF4444u))
                            .radius(8.f)
                            .padding(8.f, 6.f)
                            .gapSize(6.f)
                            .alignItems(el::Align::Center),
                        [&]() {
                          renderStatusPulseDot(6.f, el::Color(0xFFEF4444u), false);
                          const std::wstring err_txt =
                              (en ? L"Invalid persisted task record: " : L"任务记录无效：") +
                              utf::utf8ToWide(*team.failure);
                          el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                          ef.size = 12.f;
                          el::ui::TextProps ep{err_txt, el::Tk::kFontBase, el::Tk::kColorDanger};
                          ep.fontSpec = &ef;
                          el::ui::Text(ep, el::Mod().growWeight(1.f));
                        });
                  }

                  if (!ordered_tasks.empty()) {
                    // 仅当能收起 2 个及以上任务时启用折叠（ordered.size() > 6）
                    const bool task_foldable = ordered_tasks.size() > (kPanelFoldLimit + 1);
                    const size_t task_count =
                        (task_foldable && !task_unfolded) ? kPanelFoldLimit : ordered_tasks.size();

                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                      for (size_t i = 0; i < task_count; ++i) {
                        const auto* task = ordered_tasks[i];
                        const bool is_exp = (cur_exp_tid == task->id);
                        const bool blocked = (task->status == "pending" && !task->ready);
                        const std::wstring owner_w =
                            task->owner_name.has_value()
                                ? utf::utf8ToWide(*task->owner_name)
                                : (task->owner_id.has_value()
                                       ? utf::utf8ToWide(*task->owner_id)
                                       : std::wstring(ctrl->tr(L"未分配", L"Unowned")));

                        el::Color dot_col = pal.text_muted;
                        std::wstring status_w(ctrl->tr(L"待处理", L"Pending"));
                        if (blocked) {
                          dot_col = el::Color(0xFFF59E0Bu);
                          status_w = std::wstring(ctrl->tr(L"被依赖阻塞", L"Blocked by dependencies"));
                        } else if (task->status == "in_progress") {
                          dot_col = pal.accent;
                          status_w = std::wstring(ctrl->tr(L"进行中", L"In progress"));
                        } else if (task->status == "completed") {
                          dot_col = pal.success;
                          status_w = std::wstring(ctrl->tr(L"已完成", L"Completed"));
                        }

                        const std::wstring subj_w = utf::utf8ToWide(task->subject);
                        const std::wstring desc_w = utf::utf8ToWide(task->description);

                        el::ui::Key(fnv1a64("task:" + task->id), [&]() {
                          el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                            el::ui::TooltipProps tip;
                            std::wstring tip_str = subj_w + L"\n" +
                                                   (en ? L"Status: " : L"状态：") + status_w + L"\n" +
                                                   (en ? L"Owner: " : L"负责人：") + owner_w;
                            if (!desc_w.empty()) {
                              tip_str += L"\n" + utf::utf8ToWide(utf::truncateUtf8Safe(task->description, 120, "…"));
                            }
                            tip.text = tip_str;
                            tip.placement = el::Placement::LeftStart;
                            tip.maxWidth = 280.f;
                            tip.showAfter = 450;
                            tip.showArrow = false;
                            tip.disabled = is_exp;

                            el::ui::Tooltip(tip, [&]() {
                              renderMenuItemSurface(
                                  pal, 28.f,
                                  [expanded_task_id, tid = task->id, is_exp]() mutable {
                                    expanded_task_id.set(is_exp ? std::string{} : tid);
                                  },
                                  [&]() {
                                    renderStatusPulseDot(6.f, dot_col, session_live && task->status == "in_progress");
                                    el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                                    sf.size = 12.5f;
                                    el::ui::TextProps sp{subj_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                    sp.fontSpec = &sf;
                                    sp.maxLines = 1;
                                    sp.ellipsis = true;
                                    el::ui::Text(sp, el::Mod().growWeight(1.f));
                                    renderDshIcon(is_exp ? DshIcon::ChevronUp : DshIcon::ChevronDown,
                                                  12.5f, pal.text_tertiary);
                                  });
                            });

                            if (is_exp) {
                              el::ui::Column(
                                  el::Mod()
                                      .fillMaxWidth()
                                      .padding(22.f, 2.f, 8.f, 6.f)
                                      .gapSize(4.f),
                                  [&]() {
                                    if (!desc_w.empty()) {
                                      el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                                      df.size = 12.f;
                                      df.lineHeight = 17.f;
                                      el::ui::TextProps dp{desc_w, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                                      dp.fontSpec = &df;
                                      el::ui::Text(dp, el::Mod().fillMaxWidth());
                                    }

                                    el::ui::Row(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                                      el::FontSpec olf = el::Tok::font(el::Tk::kFontBase);
                                      olf.size = 11.5f;
                                      el::ui::TextProps ol{en ? L"Owner: " : L"负责人: ",
                                                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                      ol.fontSpec = &olf;
                                      el::ui::Text(ol);

                                      el::ui::TextProps ov{owner_w, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                                      ov.fontSpec = &olf;
                                      ov.maxLines = 1;
                                      ov.ellipsis = true;
                                      el::ui::Text(ov, el::Mod().growWeight(1.f));
                                    });

                                    for (const auto& warn : task->write_scope_warnings) {
                                      const std::wstring warn_w = L"⚠ " + utf::utf8ToWide(warn);
                                      el::FontSpec wf = el::Tok::font(el::Tk::kFontBase);
                                      wf.size = 11.f;
                                      el::ui::TextProps wp{warn_w,
                                                           el::Tk::kFontBase, el::Tk::kColorWarning};
                                      wp.fontSpec = &wf;
                                      el::ui::Text(wp, el::Mod().fillMaxWidth());
                                    }
                                  });
                            }
                          });
                        });
                      }

                      if (task_foldable) {
                        renderFoldRow(
                            pal, task_unfolded, ordered_tasks.size() - kPanelFoldLimit, en,
                            [task_unfolded_by_sess, sid, task_unfolded]() mutable {
                              auto map = task_unfolded_by_sess.peek();
                              map[sid] = !task_unfolded;
                              task_unfolded_by_sess.set(std::move(map));
                            });
                      }
                    });
                  }
                }

                // 3) 「后台作业」分栏（统一挂载至会话状态面板，支持展开日志预览与两段式确认终止）
                if (has_subagents || has_team_section) {
                  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
                }
                renderJobsSection(ctrl, pal, false);
              });
            });
      });
  });
}

}  // namespace dsh::ui
