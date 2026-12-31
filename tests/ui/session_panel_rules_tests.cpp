#include "agent/team_state.h"
#include "exec/runtime/job_manager.h"
#include "ui/model/activity_rules.h"
#include "ui/model/session_activity_hub.h"
#include "ui/model/session_panel_budget.h"
#include "ui/model/session_projector.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace dsh::ui;
using dsh::agent::TeamProjection;
using dsh::agent::TeamTaskView;
namespace plugin = dsh::plugin;

namespace {

int g_failures = 0;

#define CHECK(expr) do { if (!(expr)) { std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n'; ++g_failures; } } while (0)

const SessionPanelSection* findSection(const SessionPanelSnapshot& snap, std::string_view id) {
  for (const auto& s : snap.sections) if (s.id == id) return &s;
  return nullptr;
}

bool hasIslandPart(const SessionPanelSnapshot& snap, std::string_view id) {
  for (const auto& p : snap.island_parts) if (p.section_id == id) return true;
  return false;
}

void testCanonicalSectionsAndStatuses() {
  std::vector<SubagentSpawnRecord> subs(4);
  subs[0].child_session_id = "child-running"; subs[0].role_title = L"审查"; subs[0].running = true; subs[0].prompt_preview = L"扫描"; subs[0].total_tokens = 1200;
  subs[1].child_session_id = "child-failed"; subs[1].running = false; subs[1].failed = true;
  subs[2].child_session_id = "child-done"; subs[2].running = false; subs[2].duration_ms = 83000;
  subs[2].last_turn_completed = true; subs[2].started_at_ms = 1000; subs[2].ended_at_ms = 5000;
  subs[3].child_session_id = "grandchild"; subs[3].parent_session_id = "child-done"; subs[3].depth = 1;
  subs[3].role_title = L"孙代理"; subs[3].last_turn_completed = true; subs[3].ended_at_ms = 1700000005000LL;

  std::vector<SessionListRow> sessions(3);
  sessions[0].id = "side-1"; sessions[0].origin = "side"; sessions[0].parent_session_id = "root"; sessions[0].title = L"旁路";
  sessions[0].pending_interaction = "approval"; sessions[0].modified_ms = 1700000000000LL;
  sessions[1].id = "side-2"; sessions[1].origin = "side"; sessions[1].parent_session_id = "root"; sessions[1].running_bg = true;
  // 孙代理由完整 catalog 记录提供，不再由 all_sessions 猜测补入。
  sessions[2].id = "grandchild"; sessions[2].origin = "subagent"; sessions[2].parent_session_id = "child-done";
  sessions[2].title = L"孙代理"; sessions[2].modified_ms = 1700000005000LL;

  TeamProjection team;
  team.enabled = false;
  TeamTaskView disabled_task; disabled_task.id = "hidden"; disabled_task.status = "in_progress"; disabled_task.subject = "disabled";
  team.tasks.push_back(disabled_task);

  std::vector<SessionJobSummary> jobs(4);
  auto setJob = [&](size_t i, const char* id, std::wstring cmd, SessionJobState st, int code,
                    int64_t started, int64_t finished, std::wstring preview, bool has_output) {
    jobs[i].id = id; jobs[i].command = std::move(cmd); jobs[i].state = st; jobs[i].exit_code = code;
    jobs[i].started_at_ms = started; jobs[i].finished_at_ms = finished;
    jobs[i].output_preview = std::move(preview); jobs[i].has_output = has_output;
  };
  setJob(0, "j1", L"sleep 10", SessionJobState::Running, 0, 1000, 0, L"preview", true);
  jobs[0].may_stop = true;
  setJob(1, "j2", L"echo ok", SessionJobState::Completed, 0, 2000, 5000, L"ok", true);
  setJob(2, "j3", L"false", SessionJobState::Failed, 1, 3000, 6000, L"bad", true);
  setJob(3, "j4", L"long", SessionJobState::Canceled, 143, 4000, 7000, L"", false);

  std::vector<plugin::CuaSessionAppRow> apps(3);
  apps[0].app_id = "app1"; apps[0].display_name = "App"; apps[0].status = plugin::CuaSessionAppStatus::Running;
  apps[1].app_id = "app2"; apps[1].display_name = "App2"; apps[1].status = plugin::CuaSessionAppStatus::Done; apps[1].last_used_at_ms = 1700000000000LL;
  apps[2].app_id = "app3"; apps[2].display_name = "App3"; apps[2].status = plugin::CuaSessionAppStatus::Inactive;

  SessionActivityInputs in;
  in.session_id = "root";
  in.workspace_utf8 = "E:/ws";
  in.environment_cwd = "E:/ws/demo";
  in.subagents = &subs;
  in.all_sessions = &sessions;
  in.sidechat_enabled = true;
  in.team = &team;
  in.jobs = &jobs;
  in.cua_apps = &apps;

  const auto snap = buildSessionPanelSnapshot(in);
  CHECK(findSection(snap, "environment") != nullptr);
  CHECK(findSection(snap, "change-requests") == nullptr);  // 无 PR 不杜撰 section
  CHECK(findSection(snap, "shared-tasks") == nullptr);     // team.enabled=false 不显示
  CHECK(findSection(snap, "sidechat") != nullptr);
  CHECK(findSection(snap, "sidechats") == nullptr);
  CHECK(findSection(snap, "background-jobs") != nullptr);
  CHECK(findSection(snap, "jobs") == nullptr);
  CHECK(findSection(snap, "computer-use-apps") != nullptr);
  CHECK(findSection(snap, "cua") == nullptr);

  const auto* sub = findSection(snap, "subagents");
    CHECK(sub && sub->rows.size() == 4);
    if (sub) {
      CHECK(sub->rows[0].status == SessionActivityStatus::Running);
      CHECK(sub->rows[0].total_tokens == 1200 && sub->rows[0].clickable);
      // 已结束项按时间新→旧；无时间保持输入序。
      CHECK(sub->rows[1].id == "grandchild" && sub->rows[1].target_id == "grandchild");
      CHECK(sub->rows[1].status == SessionActivityStatus::Done && sub->rows[1].clickable);
      CHECK(sub->rows[2].status == SessionActivityStatus::Done && sub->rows[2].duration_ms == 83000);
      CHECK(sub->rows[3].status == SessionActivityStatus::Inactive);  // 子智能体无 failed 状态
      CHECK(sub->activity && sub->rows[0].detail == L"扫描");
    }
  CHECK(hasIslandPart(snap, "subagents"));
  CHECK(snap.island_parts[0].active_count == 1);  // 只计 running/attention

  const auto* side = findSection(snap, "sidechat");
  CHECK(side && side->rows.size() == 2);
  if (side) {
    CHECK(side->rows[0].status == SessionActivityStatus::Attention);
    CHECK(side->rows[0].status_text == L"待审批");
    CHECK(side->rows[1].status == SessionActivityStatus::Running);
  }
  CHECK(hasIslandPart(snap, "sidechat"));

  const auto* jb = findSection(snap, "background-jobs");
  CHECK(jb && jb->rows.size() == 4);
  if (jb) {
    // 活跃在前；已结束按 finished_at 新→旧：j4(canceled,7000) → j3(failed,6000) → j2(done,5000)
    CHECK(jb->rows[0].id == "j1" && jb->rows[0].status == SessionActivityStatus::Running && jb->rows[0].may_stop);
    CHECK(jb->rows[1].id == "j4" && jb->rows[1].status == SessionActivityStatus::Canceled && !jb->rows[1].may_stop);
    CHECK(jb->rows[2].id == "j3" && jb->rows[2].status == SessionActivityStatus::Failed);
    CHECK(jb->rows[3].id == "j2" && jb->rows[3].status == SessionActivityStatus::Done);
    CHECK(jb->rows[0].fold_weight == 1.0 && jb->rows[1].fold_weight == 0.0 && jb->rows[3].fold_weight == 0.0);
    CHECK(jb->rows[0].clickable && jb->rows[3].clickable && !jb->rows[1].clickable);
  }

  const auto* cua = findSection(snap, "computer-use-apps");
  CHECK(cua && cua->rows.size() == 3);
  if (cua) {
    CHECK(cua->rows[0].status == SessionActivityStatus::Running && cua->rows[0].status_text == L"操作中");
    CHECK(cua->rows[0].time.kind == ActivityTimeKind::Label && cua->rows[0].time.label == L"操作中");
    CHECK(cua->rows[1].status == SessionActivityStatus::Done && cua->rows[1].status_text == L"空闲");
    CHECK(cua->rows[1].time.kind == ActivityTimeKind::Timestamp && cua->rows[1].time.at_ms == 1700000000000LL);
    CHECK(cua->rows[2].status == SessionActivityStatus::Inactive && cua->rows[2].status_text == L"已结束");
    CHECK(cua->rows[2].time.kind == ActivityTimeKind::Label && cua->rows[2].time.label == L"已结束");
    for (const auto& r : cua->rows) CHECK(!r.clickable);
  }

  // 开启 team 后检查 canonical id、状态映射、失败合成 attention 与强制不上岛
  team.enabled = true;
  TeamTaskView pending; pending.id = "t1"; pending.subject = "待办"; pending.status = "pending"; pending.ready = false; pending.blocked_by = {"t0"};
  TeamTaskView running; running.id = "t2"; running.subject = "进行"; running.status = "in_progress"; running.owner_name = "worker";
  TeamTaskView done; done.id = "t3"; done.subject = "完成"; done.status = "completed";
  team.tasks = {pending, running, done};
  team.failure = "board failed";
  const auto snap2 = buildSessionPanelSnapshot(in);
  const auto* tasks = findSection(snap2, "shared-tasks");
  CHECK(tasks && tasks->rows.size() == 4);
  if (tasks) {
    // 统一排序后 active 为 attention → running → waiting，已结束在后。
    CHECK(tasks->rows[0].status == SessionActivityStatus::Attention && tasks->rows[0].id == "__team_failure__");
    CHECK(tasks->rows[1].status == SessionActivityStatus::Running && tasks->rows[1].detail == L"worker");
    CHECK(tasks->rows[2].status == SessionActivityStatus::Waiting && tasks->rows[2].blocked);
    CHECK(tasks->rows[3].status == SessionActivityStatus::Done);
  }
  CHECK(!hasIslandPart(snap2, "shared-tasks"));  // showOnIsland:false 即使有 running/attention 也不上岛
  for (const auto& p : snap2.island_parts) CHECK(p.section_id != "team" && p.section_id != "shared-tasks");
}

void testFoldBudget() {
  std::vector<SessionPanelBudgetItem> items;
  for (int i = 0; i < 4; ++i) { SessionPanelBudgetItem it; it.active = true; it.active_tier = 1; it.time_ms = 100 - i; items.push_back(it); }
  size_t shown = 0, hidden = 0;
  CHECK(!computeSectionFoldSplit(items, shown, hidden));  // 恰好 4 条不折
  SessionPanelBudgetItem one; one.active = true; one.active_tier = 2; items.push_back(one);  // 5 活跃只隐藏 1 条，仍不折
  CHECK(!computeSectionFoldSplit(items, shown, hidden));
  items.push_back(SessionPanelBudgetItem{});  // 第 6 条：隐藏 2 条，具备资格
  CHECK(computeSectionFoldSplit(items, shown, hidden) && shown == 4 && hidden == 2);

  SessionPanelBudgetSection jobs; jobs.id = "background-jobs";
  for (int i = 0; i < 5; ++i) { SessionPanelBudgetItem it; it.active = true; it.active_tier = 1; it.time_ms = 50 - i; it.weight = 1.0; jobs.items.push_back(it); }
  for (int i = 0; i < 2; ++i) { SessionPanelBudgetItem it; it.weight = 0.0; jobs.items.push_back(it); }  // 已结束 jobs 权重 0
  SessionPanelBudgetSection team; team.id = "shared-tasks";
  for (int i = 0; i < 4; ++i) { SessionPanelBudgetItem it; it.active = true; it.active_tier = 1; it.weight = 1.0; team.items.push_back(it); }
  auto collapsed = selectAutoCollapsedPanelSections({jobs, team}, 10);  // 总数 11 > 10；jobs 隐藏 3 条权重 1；team 隐藏 0 条无资格
  CHECK(collapsed.size() == 1 && collapsed.count("background-jobs") == 1 && collapsed.count("shared-tasks") == 0);

  SessionPanelBudgetSection a; a.id = "subagents";
  SessionPanelBudgetSection b; b.id = "sidechat";
  for (int i = 0; i < 6; ++i) { SessionPanelBudgetItem it; it.active = true; it.weight = 1.0; a.items.push_back(it); }   // hidden=2, weight=2
  for (int i = 0; i < 6; ++i) { SessionPanelBudgetItem it; it.active = true; it.weight = 1.0; b.items.push_back(it); }   // hidden=2, weight=2
  collapsed = selectAutoCollapsedPanelSections({a, b}, 10);  // 12 条；同权重先折靠下的 b，折后 10 条即停
  CHECK(collapsed.size() == 1 && collapsed.count("sidechat") == 1);
  collapsed = selectAutoCollapsedPanelSections({a, b}, 8);
  CHECK(collapsed.size() == 2 && collapsed.count("subagents") == 1 && collapsed.count("sidechat") == 1);
}

void testActivityTimingRules() {
  const int64_t now = 1'700'000'000'000LL;
  std::vector<SessionPanelRow> rows(7);
  auto set = [&](size_t i, const char* id, SessionActivityStatus st, ActivityTime t) {
    rows[i].id = id; rows[i].status = st; rows[i].time = std::move(t);
  };
  set(0, "att", SessionActivityStatus::Attention, {ActivityTimeKind::Timestamp, now - 10, {}});
  set(1, "run3", SessionActivityStatus::Running, {ActivityTimeKind::Timestamp, now - 3, {}});
  set(2, "run1", SessionActivityStatus::Running, {ActivityTimeKind::Timestamp, now - 1, {}});
  set(3, "wait", SessionActivityStatus::Waiting, {ActivityTimeKind::Timestamp, now - 4, {}});
  set(4, "done", SessionActivityStatus::Done, {ActivityTimeKind::Timestamp, now - 5, {}});
  set(5, "failed", SessionActivityStatus::Failed, {});
  set(6, "inactive", SessionActivityStatus::Inactive, {ActivityTimeKind::Label, 0, L"已结束"});
  sortActivityRows(rows);
  CHECK(rows[0].id == "att");
  CHECK(rows[1].id == "run1" && rows[2].id == "run3");
  CHECK(rows[3].id == "wait");
  CHECK(rows[4].id == "done" && rows[5].id == "failed" && rows[6].id == "inactive");

  auto timed = [&](SessionActivityStatus st, int64_t at) {
    SessionPanelRow r; r.status = st; r.time = {ActivityTimeKind::Timestamp, at, {}}; return r;
  };
  SessionPanelRow label; label.status = SessionActivityStatus::Inactive; label.time = {ActivityTimeKind::Label, 0, L"已结束"};
  CHECK(activityRowTime(timed(SessionActivityStatus::Running, now - 5000), now, false) == L"5秒");
  CHECK(activityRowTime(timed(SessionActivityStatus::Attention, now - 5000), now, false).empty());
  CHECK(activityRowTime(timed(SessionActivityStatus::Waiting, now - 5000), now, false).empty());
  CHECK(activityRowTime(timed(SessionActivityStatus::Done, now - 5 * 60000), now, false) == L"5分钟前");
  CHECK(activityRowTime(timed(SessionActivityStatus::Inactive, now - 5000), now, false).empty());
  CHECK(activityRowTime(label, now, false) == L"已结束");

  CHECK(formatActivityTokens(999) == L"999 tok");
  CHECK(formatActivityTokens(1200) == L"1.2K tok");
  CHECK(formatActivityTokens(12200) == L"12.2K tok");
  CHECK(formatActivityTokens(517000) == L"517K tok");
  CHECK(formatActivityTokens(1200000) == L"1.2M tok");

  auto ptr = [&](const SessionPanelRow& r) { return &r; };
  const auto running = timed(SessionActivityStatus::Running, now);
  const auto done = timed(SessionActivityStatus::Done, now);
  const auto attention = timed(SessionActivityStatus::Attention, now);
  const auto label_run = [] { SessionPanelRow r; r.status = SessionActivityStatus::Running; r.time = {ActivityTimeKind::Label, 0, L"操作中"}; return r; }();
  CHECK(activityClockIntervalMs({ptr(running)}) == 1000);
  CHECK(activityClockIntervalMs({ptr(done)}) == 30000);
  CHECK(activityClockIntervalMs({ptr(attention)}) == 0);
  CHECK(activityClockIntervalMs({ptr(label_run)}) == 0);
}

void testJobLifecycleAndTail() {
  using dsh::exec::BackgroundJobManager;
  using dsh::exec::JobLifecycle;
  auto& mgr = BackgroundJobManager::shared();
  auto [jid, handle] = mgr.createVirtualJob("panel-test", "demo", "demo job", "E:/ws");
  handle->appendStdout("0123456789abcdef");

  auto jobs = mgr.listJobs("panel-test");
  CHECK(jobs.size() == 1 && jobs[0].lifecycle == JobLifecycle::Running);
  CHECK(jobs[0].isRunning() && !jobs[0].isSettled());

  auto tail = mgr.peekOutputTail(jid, 8, "panel-test");
  CHECK(tail.ok() && tail.value().stdout_delta == "89abcdef" && tail.value().truncated);
  auto full = mgr.peekOutput(jid, "panel-test");
  CHECK(full.ok() && full.value().stdout_delta == "0123456789abcdef");  // 只读尾窗不消耗游标

  bool accepted = false;
  auto stopping = mgr.requestStopJob(jid, "panel-test", &accepted);
  CHECK(stopping.ok() && accepted && stopping.value().lifecycle == JobLifecycle::Stopping);
  CHECK(stopping.value().isRunning() && stopping.value().isStopping());
  bool accepted_again = true;
  auto still_stopping = mgr.requestStopJob(jid, "panel-test", &accepted_again);
  CHECK(still_stopping.ok() && !accepted_again && still_stopping.value().isStopping());

  handle->complete(-1, "Cancelled");
  jobs = mgr.listJobs("panel-test");
  CHECK(jobs.size() == 1 && jobs[0].lifecycle == JobLifecycle::Canceled && jobs[0].wasCanceled());
  CHECK(jobs[0].isSettled() && jobs[0].finished_at_ms > 0);
  auto settled_tail = mgr.peekOutputTail(jid, 8, "panel-test");
  CHECK(settled_tail.ok() && settled_tail.value().stdout_delta == "89abcdef");
  CHECK(!mgr.requestStopJob("missing-job", "panel-test").ok());
  mgr.shutdownAll();
}

void testStoppingJobMapping() {
  std::vector<SessionJobSummary> jobs(1);
  jobs[0].id = "stopping"; jobs[0].command = L"sleep"; jobs[0].state = SessionJobState::Stopping;
  jobs[0].started_at_ms = 1000; jobs[0].has_output = true;
  SessionActivityInputs in;
  in.session_id = "s"; in.jobs = &jobs;
  const auto snap = buildSessionPanelSnapshot(in);
  const auto* sec = findSection(snap, "background-jobs");
  CHECK(sec && sec->rows.size() == 1);
  if (sec) {
    const auto& row = sec->rows[0];
    CHECK(row.status == SessionActivityStatus::Running);
    CHECK(row.status_text == L"正在停止");
    CHECK(row.time.kind == ActivityTimeKind::Label && row.time.label == L"正在停止");
    CHECK(!row.may_stop && row.fold_weight == 1.0 && row.has_output);
    CHECK(row.status_text != L"运行中");
  }
  CHECK(hasIslandPart(snap, "background-jobs"));
}

void testMoveActivitySection() {
  const std::vector<std::string> base = {"environment", "background-jobs", "shared-tasks", "subagents", "sidechat"};
  auto order = base;
  CHECK(moveActivitySection(order, "background-jobs", "subagents", false));
  CHECK((order == std::vector<std::string>{"environment", "shared-tasks", "background-jobs", "subagents", "sidechat"}));
  order = base;
  CHECK(moveActivitySection(order, "background-jobs", "subagents", true));
  CHECK((order == std::vector<std::string>{"environment", "shared-tasks", "subagents", "background-jobs", "sidechat"}));
  order = base;
  CHECK(moveActivitySection(order, "sidechat", "environment", false));
  CHECK((order == std::vector<std::string>{"environment", "sidechat", "background-jobs", "shared-tasks", "subagents"}));
  order = base;
  CHECK(!moveActivitySection(order, "environment", "subagents", false));
  CHECK(!moveActivitySection(order, "subagents", "subagents", true));
  CHECK(order == base);
}

void testForgeChangeRequests() {
  std::vector<plugin::ForgePrSummaryItem> items(3);
  items[0].number = 7; items[0].title = "open one"; items[0].state = "OPEN"; items[0].head_branch = "feat-a"; items[0].url = "https://example/pr/7";
  items[1].number = 8; items[1].title = "merged one"; items[1].state = "MERGED"; items[1].url = "https://example/pr/8";
  items[2].number = 9; items[2].title = "open two"; items[2].state = "OPEN"; items[2].draft = true; items[2].url = "https://example/pr/9";
  SessionActivityInputs in;
  in.forge_pr_number = 7; in.forge_checks_rollup = "success"; in.forge_change_requests = &items;
  const auto snap = buildSessionPanelSnapshot(in);
  const auto* sec = findSection(snap, "change-requests");
  CHECK(sec && !sec->activity && sec->rows.size() == 2);
  if (sec) {
    CHECK(sec->rows[0].title == L"#7 open one" && sec->rows[0].extra_detail == L"success");
    CHECK(sec->rows[0].clickable && sec->rows[0].target_id == "https://example/pr/7");
    CHECK(sec->rows[1].title == L"#9 open two" && sec->rows[1].extra_detail.empty());
    CHECK(sec->rows[1].detail.find(L"草稿") != std::wstring::npos);
  }
  std::vector<plugin::ForgePrSummaryItem> closed(1);
  closed[0].number = 4; closed[0].state = "CLOSED";
  SessionActivityInputs none;
  none.forge_change_requests = &closed;
  CHECK(findSection(buildSessionPanelSnapshot(none), "change-requests") == nullptr);
}

void testSidechatPendingLabels() {
  struct Case { const char* kind; const wchar_t* zh; const wchar_t* en; };
  const Case cases[] = {{"approval", L"待审批", L"Awaiting approval"},
                        {"plan", L"计划待审", L"Plan review"},
                        {"question", L"待回答", L"Awaiting reply"}};
  for (const auto& c : cases) {
    SessionListRow s; s.id = "side"; s.origin = "side"; s.parent_session_id = "root"; s.pending_interaction = c.kind;
    std::vector<SessionListRow> rows{s};
    SessionActivityInputs in; in.session_id = "root"; in.all_sessions = &rows; in.sidechat_enabled = true;
    const auto zh = buildSessionPanelSnapshot(in);
    const auto* sec = findSection(zh, "sidechat");
    CHECK(sec && sec->rows.size() == 1 && sec->rows[0].status_text == c.zh);
    in.english = true;
    const auto english = buildSessionPanelSnapshot(in);
    const auto* en = findSection(english, "sidechat");
    CHECK(en && en->rows.size() == 1 && en->rows[0].status_text == c.en);
  }
}

void testEnvironmentHomeAbbreviation() {
  const char* home_env = std::getenv("USERPROFILE");
  if (!home_env || !*home_env) home_env = std::getenv("HOME");
  CHECK(home_env && *home_env);
  if (!home_env || !*home_env) return;
  const std::filesystem::path dir = std::filesystem::path(home_env) / "proj" / "demo";
  SessionActivityInputs in;
  in.environment_cwd = dir.string();
  const auto snap = buildSessionPanelSnapshot(in);
  const auto* env = findSection(snap, "environment");
  CHECK(env && env->rows.size() == 1);
  if (env && env->rows.size() == 1) {
    CHECK(env->rows[0].title == L"demo");
    CHECK(env->rows[0].detail == L"~\\proj\\" || env->rows[0].detail == L"~/proj/");
    CHECK(env->rows[0].target_id == in.environment_cwd);
    CHECK(env->rows[0].extra_detail.find(L"~") == 0u);
  }
}

void testEnvironmentPathBoundaries() {
  auto check = [&](const char* cwd, const std::wstring& title, const std::wstring& detail) {
    SessionActivityInputs in;
    in.environment_cwd = cwd;
    const auto snap = buildSessionPanelSnapshot(in);
    const auto* env = findSection(snap, "environment");
    CHECK(env && env->rows.size() == 1);
    if (env && env->rows.size() == 1) {
      CHECK(env->rows[0].title == title);
      CHECK(env->rows[0].detail == detail);
      CHECK(env->rows[0].target_id == cwd);
    }
  };
  check("C:\\ws\\demo\\", L"demo", L"C:\\ws\\");
  check("C:\\ws", L"ws", L"C:\\");
  check("C:\\", L"C:", L"");
  check("/", L"/", L"");
}

void testExternalSubagentInactive() {
  std::vector<SubagentSpawnRecord> subs(2);
  subs[0].child_session_id = "ext-local"; subs[0].running = true; subs[0].last_turn_completed = true;
  subs[0].external = true; subs[0].mode = "external"; subs[0].duration_ms = 5000; subs[0].total_tokens = 99;
  subs[1].child_session_id = "ext-mode"; subs[1].running = true; subs[1].mode = "external";
  SessionActivityInputs in;
  in.session_id = "root";
  in.subagents = &subs;
  const auto snap = buildSessionPanelSnapshot(in);
  const auto* sub = findSection(snap, "subagents");
  CHECK(sub && sub->rows.size() == 2);
  if (sub && sub->rows.size() == 2) {
    for (const auto& row : sub->rows) {
      CHECK(row.status == SessionActivityStatus::Inactive);
      CHECK(!row.clickable && row.duration_ms == 0 && row.total_tokens == 0);
    }
    CHECK(sub->active_count == 0);
  }
  CHECK(!hasIslandPart(snap, "subagents"));
  CHECK(snap.total_active == 0);
}

void testSubagentModeAndSettledTitles() {
  SubagentLineageView lin;
  CHECK(lin.mode == "unknown" && !lin.continuable);
  CHECK(formatSubagentSettledTitle("completed", false) == L"子智能体已完成任务");
  CHECK(formatSubagentSettledTitle("aborted", false) == L"子智能体任务已停止");
  CHECK(formatSubagentSettledTitle("error", true) == L"Subagent run failed");
  CHECK(formatSubagentSettledTitle("max-tokens", false) == L"子智能体已达 token 上限");
  CHECK(formatSubagentSettledTitle("refusal", true) == L"Subagent declined the task");
  CHECK(formatSubagentSettledTitle("", true) == L"Subtask status updated");
  CHECK(formatSubagentSettledTitle("future-reason", true) == L"Subagent run ended unexpectedly");
}

void testChatAutoEnableRule() {
  // 未显式选择、未记录预设、已开轮次、无请求头且非隐藏子会话时才自动启用；rewind 继承历史可作为导入候选
  CHECK(shouldAutoEnableChatOnProjection(false, true, true, false, ""));
  CHECK(shouldAutoEnableChatOnProjection(false, true, true, false, "rewind"));
  CHECK(!shouldAutoEnableChatOnProjection(false, true, true, false, "subagent"));
  CHECK(!shouldAutoEnableChatOnProjection(false, true, true, false, "side"));
  CHECK(!shouldAutoEnableChatOnProjection(false, false, true, false, ""));
  CHECK(!shouldAutoEnableChatOnProjection(false, true, false, false, ""));
  CHECK(!shouldAutoEnableChatOnProjection(false, true, true, true, ""));
  // 显式启用/关闭（chat_enabled 已有值）均不得被自动判定覆盖
  CHECK(!shouldAutoEnableChatOnProjection(true, true, true, false, ""));
}

}  // namespace

int main() {
  testCanonicalSectionsAndStatuses();
  testFoldBudget();
  testActivityTimingRules();
  testJobLifecycleAndTail();
  testStoppingJobMapping();
  testMoveActivitySection();
  testForgeChangeRequests();
  testSidechatPendingLabels();
  testEnvironmentHomeAbbreviation();
  testEnvironmentPathBoundaries();
  testExternalSubagentInactive();
  testSubagentModeAndSettledTitles();
  testChatAutoEnableRule();
  if (g_failures == 0) std::cout << "[PASS] Session panel rules tests passed!\n";
  return g_failures == 0 ? 0 : 1;
}
