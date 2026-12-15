#include "ui/model/session_activity_hub.h"

#include "base/utf.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>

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
      if (a != b) { match = false; break; }
#else
      if (s[i] != home[i]) { match = false; break; }
#endif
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

  // 1) 环境分栏（固定第一位，order = 0）
  {
    SessionPanelSection sec;
    sec.id = "environment";
    sec.order = 0;
    sec.label = en ? L"Environment" : L"环境";
    const std::string& effective_dir = !in.environment_cwd.empty() ? in.environment_cwd : in.workspace_utf8;
    if (!effective_dir.empty()) {
      std::filesystem::path fp(utf::utf8ToWide(effective_dir));
      std::wstring leaf = fp.filename().wstring();
      if (leaf.empty()) leaf = abbreviateHomePathWide(effective_dir);
      SessionPanelRow row;
      row.id = "project";
      row.target_id = effective_dir;
      row.title = leaf;
      // 环境行保持单行紧凑，完整路径放 extra_detail 供右键/更多菜单复制完整路径
      row.extra_detail = utf::utf8ToWide(effective_dir);
      if (!in.environment_id.empty()) {
        row.trailing = utf::utf8ToWide(in.environment_id);
      }
      row.clickable = !effective_dir.starts_with("ssh://");
      sec.rows.push_back(std::move(row));
    }
    if (!in.forge_branch.empty()) {
      SessionPanelRow br;
      br.id = "branch";
      br.title = utf::utf8ToWide(in.forge_branch);
      br.detail = en ? L"Active Git branch" : L"当前 Git 分支";
      sec.rows.push_back(std::move(br));
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 2) 变更请求分栏（Forge，order = 100）
  if (in.forge_pr_number > 0) {
    SessionPanelSection sec;
    sec.id = "forge";
    sec.order = 100;
    sec.label = en ? L"Change requests" : L"变更请求";
    SessionPanelRow row;
    row.id = "pr-" + std::to_string(in.forge_pr_number);
    row.title = L"#" + std::to_wstring(in.forge_pr_number) + L" " + utf::utf8ToWide(in.forge_pr_title);
    row.detail = utf::utf8ToWide(in.forge_checks_rollup);
    row.status = (in.forge_checks_rollup == "pending")
                     ? SessionActivityStatus::Running
                     : (in.forge_checks_rollup == "failure" ? SessionActivityStatus::Failed : SessionActivityStatus::Done);
    row.clickable = true;
    sec.rows.push_back(std::move(row));
    out.sections.push_back(std::move(sec));
  }

  // 3) 子智能体分栏（order = 200）
  if (in.subagents != nullptr && !in.subagents->empty()) {
    SessionPanelSection sec;
    sec.id = "subagents";
    sec.order = 200;
    sec.label = en ? L"Subagents" : L"子智能体";
    for (const auto& sa : *in.subagents) {
      SessionPanelRow row;
      row.id = sa.child_session_id.empty() ? sa.call_id : sa.child_session_id;
      row.target_id = sa.child_session_id;
      row.title = !sa.role_title.empty() ? sa.role_title
                                         : (!sa.name.empty() ? sa.name : (en ? L"Subagent" : L"子智能体"));
      row.detail = sa.prompt_preview;
      row.status = sa.running ? SessionActivityStatus::Running
                              : (sa.failed ? SessionActivityStatus::Failed : SessionActivityStatus::Done);
      row.clickable = !sa.child_session_id.empty();
      if (isActivityInProgress(row.status)) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    if (sec.active_count > 0) {
      out.island_parts.push_back({sec.id, sec.label, sec.active_count, false});
      out.total_active += sec.active_count;
    }
    out.sections.push_back(std::move(sec));
  }

  // 4) 侧栏对话分栏（order = 220，仅在启用 sidechat 实验插件时列出当前主会话衍生的 origin=="side" 子对话）
  if (in.sidechat_enabled && in.all_sessions != nullptr && !in.session_id.empty()) {
    SessionPanelSection sec;
    sec.id = "sidechats";
    sec.order = 220;
    sec.label = en ? L"Side conversations" : L"侧边对话";
    for (const auto& s : *in.all_sessions) {
      // 未发过消息的空白侧边对话不展示在会话面板中（对齐原版 client-ui-sidechat）
      if (s.archived || s.blank || s.origin != "side" || s.parent_session_id != in.session_id) continue;
      SessionPanelRow row;
      row.id = s.id;
      row.target_id = s.id;
      row.title = s.title.empty() ? (en ? L"Side conversation" : L"侧边对话") : s.title;
      // 等待用户交互优先于运行中，驱动会话面板琥珀色警示点与会话岛提醒
      if (!s.pending_interaction.empty()) {
        row.status = SessionActivityStatus::Queued;
        ++sec.active_count;
      } else if (s.running_bg) {
        row.status = SessionActivityStatus::Running;
        ++sec.active_count;
      } else {
        row.status = SessionActivityStatus::Inactive;
      }
      row.clickable = true;
      sec.rows.push_back(std::move(row));
    }
    if (sec.active_count > 0) {
      out.island_parts.push_back({sec.id, sec.label, sec.active_count, false});
      out.total_active += sec.active_count;
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 5) 共享任务分栏（order = 250，按 in_progress -> pending -> completed 排序并统计分项计数）
  if (in.team != nullptr && !in.team->tasks.empty()) {
    SessionPanelSection sec;
    sec.id = "team";
    sec.order = 250;
    sec.label = en ? L"Shared tasks" : L"共享任务";
    int n_done = 0, n_active = 0, n_pending = 0;
    for (const auto& tk : in.team->tasks) {
      if (tk.status == "deleted") continue;
      SessionPanelRow row;
      row.id = tk.id;
      row.title = utf::utf8ToWide(tk.subject);
      if (tk.owner_name.has_value() && !tk.owner_name->empty()) {
        row.detail = utf::utf8ToWide(*tk.owner_name);
      }
      row.extra_detail = utf::utf8ToWide(tk.description);
      row.blocked = (!tk.blocked_by.empty() && !tk.ready && tk.status == "pending");
      if (tk.status == "in_progress") {
        row.status = SessionActivityStatus::Running;
        ++n_active;
      } else if (tk.status == "completed") {
        row.status = SessionActivityStatus::Done;
        ++n_done;
      } else if (tk.status == "failed") {
        row.status = SessionActivityStatus::Failed;
      } else {
        row.status = SessionActivityStatus::Queued;
        ++n_pending;
      }
      if (isActivityInProgress(row.status)) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    auto rankStatus = [](SessionActivityStatus st) -> int {
      if (st == SessionActivityStatus::Running || st == SessionActivityStatus::Stopping) return 0;
      if (st == SessionActivityStatus::Queued) return 1;
      if (st == SessionActivityStatus::Failed) return 2;
      return 3;
    };
    std::stable_sort(sec.rows.begin(), sec.rows.end(), [&](const SessionPanelRow& a, const SessionPanelRow& b) {
      return rankStatus(a.status) < rankStatus(b.status);
    });
    std::wstring summary;
    auto pushPart = [&](int n, const wchar_t* zh, const wchar_t* en_s) {
      if (n <= 0) return;
      if (!summary.empty()) summary += L" · ";
      summary += std::to_wstring(n) + (en ? en_s : zh);
    };
    pushPart(n_done, L" 完成", L" completed");
    pushPart(n_active, L" 进行中", L" active");
    pushPart(n_pending, L" 待办", L" pending");
    sec.count_summary = std::move(summary);
    if (sec.active_count > 0) {
      out.island_parts.push_back({sec.id, sec.label, sec.active_count, false});
      out.total_active += sec.active_count;
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 6) 后台任务分栏（order = 300，运行中置顶，保留起止时间与输出预览）
  if (in.jobs != nullptr && !in.jobs->empty()) {
    SessionPanelSection sec;
    sec.id = "jobs";
    sec.order = 300;
    sec.label = en ? L"Background jobs" : L"后台任务";
    for (const auto& jb : *in.jobs) {
      SessionPanelRow row;
      row.id = jb.id;
      row.target_id = jb.id;
      row.title = !jb.command.empty() ? jb.command : utf::utf8ToWide(jb.id);
      row.extra_detail = jb.output_preview;
      row.started_at_ms = jb.started_at_ms;
      row.finished_at_ms = jb.finished_at_ms;
      row.status = jb.running ? SessionActivityStatus::Running
                              : (jb.exit_code == 0 ? SessionActivityStatus::Done : SessionActivityStatus::Failed);
      row.clickable = true;
      if (isActivityInProgress(row.status)) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    std::stable_sort(sec.rows.begin(), sec.rows.end(), [](const SessionPanelRow& a, const SessionPanelRow& b) {
      const bool ra = isActivityInProgress(a.status);
      const bool rb = isActivityInProgress(b.status);
      if (ra != rb) return ra;
      return a.started_at_ms > b.started_at_ms;
    });
    if (sec.active_count > 0) {
      out.island_parts.push_back({sec.id, sec.label, sec.active_count, false});
      out.total_active += sec.active_count;
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 7) Computer Use 实时操控桌面应用分栏（order = 400，对齐原版 cua/app-activity.ts）
  if (in.cua_apps != nullptr && !in.cua_apps->empty()) {
    SessionPanelSection sec;
    sec.id = "cua";
    sec.order = 400;
    sec.label = en ? L"Computer use" : L"自动电脑操作";
    for (const auto& app : *in.cua_apps) {
      SessionPanelRow row;
      row.id = app.app_id;
      row.target_id = app.app_id;
      row.title = utf::utf8ToWide(app.display_name.empty() ? app.app_id : app.display_name);
      row.extra_detail = utf::utf8ToWide(app.exe_path);
      row.icon_png_path = app.icon_png_path;
      row.last_used_at_ms = app.last_used_at_ms;
      if (app.status == plugin::CuaSessionAppStatus::Running) {
        row.status = SessionActivityStatus::Running;
        row.trailing = en ? L"Active" : L"操作中";
        ++sec.active_count;
      } else if (app.status == plugin::CuaSessionAppStatus::Done) {
        row.status = SessionActivityStatus::Done;
        row.trailing = en ? L"Idle" : L"空闲";
      } else {
        row.status = SessionActivityStatus::Inactive;
        row.trailing = en ? L"Finished" : L"已结束";
      }
      row.clickable = true;
      sec.rows.push_back(std::move(row));
    }
    if (sec.active_count > 0) {
      out.island_parts.push_back({sec.id, sec.label, sec.active_count, false});
      out.total_active += sec.active_count;
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  return out;
}

}  // namespace dsh::ui
