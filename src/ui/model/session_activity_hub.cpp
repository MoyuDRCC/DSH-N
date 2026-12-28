#include "ui/model/session_activity_hub.h"
#include "ui/model/activity_rules.h"

#include "base/utf.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace dsh::ui {

namespace {

std::string resolveUserHomeUtf8() {
#if defined(_WIN32)
  if (const char* p = std::getenv("USERPROFILE"); p && *p) return std::string(p);
#else
  if (const char* p = std::getenv("HOME"); p && *p) return std::string(p);
#endif
  return {};
}

void appendIslandPart(SessionPanelSnapshot& out, const SessionPanelSection& sec) {
  // 只有 Running / Attention 上岛；shared-tasks 等通过不进入此处实现 showOnIsland:false
  if (sec.active_count <= 0) return;
  out.island_parts.push_back({sec.id, sec.label, sec.active_count, sec.uncounted});
  out.total_active += sec.active_count;
}

}  // namespace

std::wstring abbreviateHomePathWide(std::string_view path_utf8) {
  std::string s(path_utf8);
  const std::string home = resolveUserHomeUtf8();
  if (!home.empty() && s.size() >= home.size()) {
    bool match = true;
    for (size_t i = 0; i < home.size(); ++i) {
#if defined(_WIN32)
      const char a = (s[i] == '/') ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
      const char b = (home[i] == '/') ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(home[i])));
#else
      const char a = s[i];
      const char b = home[i];
#endif
      if (a != b) { match = false; break; }
    }
    if (match && (s.size() == home.size() || s[home.size()] == '\\' || s[home.size()] == '/')) {
      s = "~" + s.substr(home.size());
    }
  }
  return utf::utf8ToWide(s);
}

SessionPanelSnapshot buildSessionPanelSnapshot(const SessionActivityInputs& in) {
  SessionPanelSnapshot out;
  const bool en = in.english;

  // 1) 环境（静态，固定第一；不参与活动排序/折叠预算）
  {
    SessionPanelSection sec;
    sec.id = "environment";
    sec.order = 0;
    sec.label = en ? L"Environment" : L"环境";
    sec.activity = false;
    if (!in.workspace_id.empty() && !in.workspace_name.empty()) {
      SessionPanelRow row;
      row.id = "workspace-environment";
      row.title = in.workspace_name;
      row.workspace_id = in.workspace_id;
      row.may_edit_workspace = true;
      row.status = SessionActivityStatus::Inactive;
      row.clickable = false;
      sec.rows.push_back(std::move(row));
    }
    const std::string& effective_dir = !in.environment_cwd.empty() ? in.environment_cwd : in.workspace_utf8;
    if (!effective_dir.empty()) {
      // 先按 home 缩写，再从缩写后的路径切名称/父目录；原始绝对路径只留给菜单动作。
      const std::wstring shown = abbreviateHomePathWide(effective_dir);
      std::wstring trimmed = shown;
      while (!trimmed.empty() && (trimmed.back() == L'\\' || trimmed.back() == L'/')) trimmed.pop_back();
      std::wstring leaf = shown;
      std::wstring parent;
      if (!trimmed.empty()) {
        const size_t slash = trimmed.find_last_of(L"\\/");
        if (slash == std::wstring::npos) {
          leaf = trimmed;
        } else {
          parent = trimmed.substr(0, slash + 1);  // 目录前缀保留原分隔符，与 pathPartsOf 一致
          leaf = trimmed.substr(slash + 1);
        }
      }
      SessionPanelRow row;
      row.id = "project";
      row.target_id = effective_dir;
      row.title = leaf;
      row.detail = parent;
      row.extra_detail = shown;  // 悬停卡使用缩写路径
      row.status = SessionActivityStatus::Inactive;
      row.clickable = false;  // 项目行是目录上下文菜单入口，不是 Goto 行
      sec.rows.push_back(std::move(row));
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 2) 变更请求（保留 PR 摘要行，使用官方 id 且不混入活动行）
  const bool has_forge_list = in.forge_change_requests && !in.forge_change_requests->empty();
  if (has_forge_list || in.forge_pr_number > 0) {
    SessionPanelSection sec;
    sec.id = "change-requests";
    sec.order = 100;
    sec.label = en ? L"Change requests" : L"变更请求";
    sec.activity = false;
    if (has_forge_list) {
      for (const auto& fr : *in.forge_change_requests) {
        if (fr.state != "OPEN") continue;  // GitHub open_prs 也含 MERGED/CLOSED，只展示真正开放项
        SessionPanelRow row;
        row.id = "pr-" + std::to_string(fr.number);
        row.title = L"#" + std::to_wstring(fr.number) + L" " + utf::utf8ToWide(fr.title);
        row.detail = utf::utf8ToWide(fr.head_branch);
        if (fr.draft) row.detail = (en ? L"Draft" : L"草稿") + (row.detail.empty() ? L"" : L" · " + row.detail);
        if (fr.number == in.forge_pr_number && !in.forge_checks_rollup.empty()) {
          row.extra_detail = utf::utf8ToWide(in.forge_checks_rollup);
        }
        row.target_id = fr.url;
        row.status = SessionActivityStatus::Inactive;
        row.clickable = !fr.url.empty();
        sec.rows.push_back(std::move(row));
      }
    } else {
      // 没有完整列表输入时保留旧的单 PR 摘要，避免已有调用方丢数据。
      SessionPanelRow row;
      row.id = "pr-" + std::to_string(in.forge_pr_number);
      row.title = L"#" + std::to_wstring(in.forge_pr_number) + L" " + utf::utf8ToWide(in.forge_pr_title);
      row.extra_detail = utf::utf8ToWide(in.forge_checks_rollup);
      row.status = SessionActivityStatus::Inactive;
      row.clickable = true;
      sec.rows.push_back(std::move(row));
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 3) 子智能体：只消费完整 catalog 记录；后代已由 controller 按会话事件目录前序展开，不再用 all_sessions 猜。
  if (in.subagents != nullptr && !in.subagents->empty()) {
    SessionPanelSection sec;
    sec.id = "subagents";
    sec.order = 200;
    sec.label = en ? L"Subagents" : L"子智能体";
    std::unordered_set<std::string> seen;
    for (const auto& sa : *in.subagents) {
      const std::string row_id = sa.child_session_id.empty() ? sa.call_id : sa.child_session_id;
      if (row_id.empty() || !seen.insert(row_id).second) continue;
      SessionPanelRow row;
      row.id = row_id;
      row.target_id = sa.child_session_id;
      row.title = !sa.role_title.empty() ? sa.role_title
                                         : (!sa.name.empty() ? sa.name : (en ? L"Subagent" : L"子智能体"));
      row.detail = sa.prompt_preview;
      row.extra_detail = sa.result_summary;
      const bool external = sa.external || sa.mode == "external";
      row.status = external ? SessionActivityStatus::Inactive
                            : (sa.running ? SessionActivityStatus::Running
                                          : (sa.last_turn_completed ? SessionActivityStatus::Done : SessionActivityStatus::Inactive));
      row.duration_ms = external ? 0 : sa.duration_ms;
      row.total_tokens = external ? 0 : sa.total_tokens;
      int64_t at = 0;
      if (row.status == SessionActivityStatus::Running) at = sa.active_since_ms > 0 ? sa.active_since_ms : sa.started_at_ms;
      else if (row.status == SessionActivityStatus::Done) at = sa.ended_at_ms;
      if (at > 0) row.time = {ActivityTimeKind::Timestamp, at, {}};
      row.clickable = !sa.child_session_id.empty() && !external;
      if (isActivityIslandCounted(row.status)) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    sortActivityRows(sec.rows);
    appendIslandPart(out, sec);
    out.sections.push_back(std::move(sec));
  }

  // 4) 侧栏对话（官方 id=sidechat）
  if (in.sidechat_enabled && in.all_sessions != nullptr && !in.session_id.empty()) {
    SessionPanelSection sec;
    sec.id = "sidechat";
    sec.order = 220;
    sec.label = en ? L"Side conversations" : L"侧边对话";
    for (const auto& s : *in.all_sessions) {
      if (s.archived || s.blank || s.origin != "side" || s.parent_session_id != in.session_id) continue;
      SessionPanelRow row;
      row.id = s.id;
      row.target_id = s.id;
      row.title = s.title.empty() ? (en ? L"Side conversation" : L"侧边对话") : s.title;
      // pending_interaction 全局已分三值；总类仍是 Attention，文案单独区分审批/计划审核/提问。
      if (!s.pending_interaction.empty()) {
        row.status = SessionActivityStatus::Attention;
        if (s.pending_interaction == "approval") row.status_text = en ? L"Awaiting approval" : L"待审批";
        else if (s.pending_interaction == "plan") row.status_text = en ? L"Plan review" : L"计划待审";
        else if (s.pending_interaction == "question") row.status_text = en ? L"Awaiting reply" : L"待回答";
      } else if (s.running_bg) {
        row.status = SessionActivityStatus::Running;
      } else {
        row.status = SessionActivityStatus::Done;
      }
      row.time = {ActivityTimeKind::Timestamp, s.modified_ms, {}};
      row.clickable = true;
      if (isActivityIslandCounted(row.status)) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    sortActivityRows(sec.rows);
    appendIslandPart(out, sec);
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 5) 共享任务（官方 id=shared-tasks；showOnIsland=false，不进入 island_parts）
  if (in.team != nullptr && in.team->enabled) {
    SessionPanelSection sec;
    sec.id = "shared-tasks";
    sec.order = 250;
    sec.label = en ? L"Shared tasks" : L"共享任务";
    for (const auto& tk : in.team->tasks) {
      if (tk.status == "deleted") continue;
      SessionPanelRow row;
      row.id = tk.id;
      row.title = utf::utf8ToWide(tk.subject);
      if (tk.owner_name.has_value() && !tk.owner_name->empty()) {
        row.detail = utf::utf8ToWide(*tk.owner_name);
      } else if (tk.owner_id.has_value() && !tk.owner_id->empty()) {
        row.detail = utf::utf8ToWide(*tk.owner_id);
      }
      row.extra_detail = utf::utf8ToWide(tk.description);
      row.blocked = (!tk.blocked_by.empty() && !tk.ready && tk.status == "pending");
      if (tk.status == "in_progress") row.status = SessionActivityStatus::Running;
      else if (tk.status == "completed") row.status = SessionActivityStatus::Done;
      else row.status = SessionActivityStatus::Waiting;  // pending 与 blocked 都是 waiting
      if (row.status == SessionActivityStatus::Running) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    if (in.team->failure.has_value() && !in.team->failure->empty()) {
      SessionPanelRow fail;
      fail.id = "__team_failure__";
      fail.title = utf::utf8ToWide(*in.team->failure);
      fail.detail = utf::utf8ToWide(*in.team->failure);
      fail.status = SessionActivityStatus::Attention;
      sec.rows.push_back(std::move(fail));
    }
    sortActivityRows(sec.rows);
    // 明确不调用 appendIslandPart：shared-tasks 的 showOnIsland:false
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 6) 后台任务（官方 id=background-jobs）
  if (in.jobs != nullptr && !in.jobs->empty()) {
    SessionPanelSection sec;
    sec.id = "background-jobs";
    sec.order = 300;
    sec.label = en ? L"Background jobs" : L"后台任务";
    for (const auto& jb : *in.jobs) {
      SessionPanelRow row;
      row.id = jb.id;
      row.target_id = jb.id;
      row.title = !jb.command.empty() ? jb.command : utf::utf8ToWide(jb.id);
      row.extra_detail = jb.output_preview;
      switch (jb.state) {
        case SessionJobState::Running: row.status = SessionActivityStatus::Running; break;
        case SessionJobState::Stopping:
          row.status = SessionActivityStatus::Running;
          row.status_text = en ? L"Stopping" : L"正在停止";
          break;
        case SessionJobState::Completed: row.status = SessionActivityStatus::Done; break;
        case SessionJobState::Failed: row.status = SessionActivityStatus::Failed; break;
        case SessionJobState::Canceled: row.status = SessionActivityStatus::Canceled; break;
      }
      row.may_stop = jb.may_stop && jb.state == SessionJobState::Running;
      row.has_output = jb.state == SessionJobState::Running || jb.state == SessionJobState::Stopping ||
                       jb.has_output || !jb.output_preview.empty();
      row.fold_weight = (jb.state == SessionJobState::Running || jb.state == SessionJobState::Stopping) ? 1.0 : 0.0;
      row.clickable = row.has_output;
      const int64_t at = jb.state == SessionJobState::Running ? jb.started_at_ms
                                    : (jb.finished_at_ms > 0 ? jb.finished_at_ms : jb.started_at_ms);
      if (jb.state == SessionJobState::Stopping) {
        row.time = {ActivityTimeKind::Label, 0, row.status_text};
      } else if (at > 0) {
        row.time = {ActivityTimeKind::Timestamp, at, {}};
      }
      if (isActivityIslandCounted(row.status)) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    sortActivityRows(sec.rows);
    appendIslandPart(out, sec);
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 7) 自动电脑操作（官方 id=computer-use-apps）
  if (in.cua_apps != nullptr && !in.cua_apps->empty()) {
    SessionPanelSection sec;
    sec.id = "computer-use-apps";
    sec.order = 400;
    sec.label = en ? L"Computer use" : L"自动电脑操作";
    for (const auto& app : *in.cua_apps) {
      SessionPanelRow row;
      row.id = app.app_id;
      row.target_id = app.app_id;
      row.title = utf::utf8ToWide(app.display_name.empty() ? app.app_id : app.display_name);
      row.extra_detail = utf::utf8ToWide(app.exe_path);
      row.icon_png_path = app.icon_png_path;
      if (app.status == plugin::CuaSessionAppStatus::Running) {
        row.status = SessionActivityStatus::Running;
        row.status_text = en ? L"Active" : L"操作中";
        row.time = {ActivityTimeKind::Label, 0, row.status_text};
        ++sec.active_count;
      } else if (app.status == plugin::CuaSessionAppStatus::Done) {
        row.status = SessionActivityStatus::Done;
        row.status_text = en ? L"Idle" : L"空闲";
        row.time = {ActivityTimeKind::Timestamp, app.last_used_at_ms, {}};
      } else {
        row.status = SessionActivityStatus::Inactive;
        row.status_text = en ? L"Finished" : L"已结束";
        row.time = {ActivityTimeKind::Label, 0, row.status_text};
      }
      row.clickable = false;  // CUA 行没有 Goto / Expand / Stop
      sec.rows.push_back(std::move(row));
    }
    sortActivityRows(sec.rows);
    appendIslandPart(out, sec);
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  return out;
}

}  // namespace dsh::ui
