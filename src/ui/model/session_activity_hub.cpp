#include "ui/model/session_activity_hub.h"
#include "ui/model/activity_rules.h"

#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <tuple>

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

// 活动文案统一走控制器注入的 tr(zh,en)，非中英语种不再回退英文。
std::wstring trLabel(const SessionActivityInputs& in, const wchar_t* zh, const wchar_t* en) {
  if (in.tr) return in.tr(zh, en);
  return std::wstring(in.english ? en : zh);
}

std::wstring trWithValue(const SessionActivityInputs& in, const wchar_t* zh, const wchar_t* en,
                         std::wstring_view token, const std::wstring& value) {
  std::wstring out = trLabel(in, zh, en);
  const std::wstring tok(token);
  const size_t pos = out.find(tok);
  if (pos != std::wstring::npos) out.replace(pos, tok.size(), value);
  return out;
}

// 后台任务悬停/行标题的类型兜底：与上游 job.hover.title.* 文案一致。
std::wstring jobTitleForKind(const std::string& kind, const SessionActivityInputs& in) {
  if (kind == "bash") return trLabel(in, L"Bash 任务", L"Bash job");
  if (kind == "pwsh") return trLabel(in, L"PowerShell 任务", L"PowerShell job");
  const std::wstring k = utf::utf8ToWide(kind.empty() ? "other" : kind);
  return trWithValue(in, L"{kind} 任务", L"{kind} job", L"{kind}", k);
}

std::string trimAscii(std::string_view s) {
  size_t begin = 0;
  size_t end = s.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(s[begin]))) ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
  return std::string(s.substr(begin, end - begin));
}

std::wstring subagentModeLabel(const std::string& mode, const SessionActivityInputs& in) {
  if (mode == "external") return trLabel(in, L"外部任务", L"External task");
  if (mode == "one-shot") return trLabel(in, L"一次性", L"one-shot");
  if (mode == "continuable") return trLabel(in, L"可继续", L"continuable");
  return trLabel(in, L"模式未知", L"unknown mode");
}

// 子智能体行标题与祖先块标签：与上游 describeCatalogEntry/ancestorLabel 口径一致。
// entryName 仅对可继续/外部任务取 name，其余模式使用 session id。
std::wstring subagentEntryName(const SubagentSpawnRecord& sa) {
  if ((sa.mode == "continuable" || sa.mode == "external") && !sa.name.empty()) return sa.name;
  return utf::utf8ToWide(sa.child_session_id);
}

std::wstring subagentPrimaryLabel(const SubagentSpawnRecord& sa) {
  if (!sa.role_title.empty()) return sa.role_title;
  return subagentEntryName(sa);
}

std::wstring subagentAncestorLabel(const SubagentSpawnRecord& sa) {
  if (sa.mode == "continuable" && !sa.name.empty()) return sa.name;
  return subagentPrimaryLabel(sa);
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

  // 1) 环境（静态，固定第一；不参与活动排序/折叠预算）
  {
    SessionPanelSection sec;
    sec.id = "environment";
    sec.order = 0;
    sec.label = trLabel(in, L"环境", L"Environment");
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
    // 主目录取会话当前工作目录；其余目录来自工作区保存的环境资源，保持原顺序。
    const std::string effective_dir = !in.environment_cwd.empty() ? in.environment_cwd : in.workspace_utf8;
    std::vector<SessionEnvironmentFolder> fallback_dirs;
    const std::vector<SessionEnvironmentFolder>* folders = in.environment_dirs;
    if ((folders == nullptr || folders->empty()) && !effective_dir.empty()) {
      fallback_dirs.push_back(SessionEnvironmentFolder{effective_dir, true, true});
      folders = &fallback_dirs;
    }
    auto shown_folder = [](const std::string& path) {
      const std::wstring shown = abbreviateHomePathWide(path);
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
      return std::tuple<std::wstring, std::wstring, std::wstring>{leaf, parent, shown};
    };
    if (folders != nullptr && !folders->empty()) {
      const size_t extra_count = folders->size() - 1;
      int extra_unavailable = 0;
      for (size_t i = 1; i < folders->size(); ++i) {
        if (!(*folders)[i].available) ++extra_unavailable;
      }
      for (size_t i = 0; i < folders->size(); ++i) {
        const auto& folder = (*folders)[i];
        if (folder.path.empty()) continue;
        auto [leaf, parent, shown] = shown_folder(folder.path);
        SessionPanelRow row;
        const bool is_main = (i == 0);
        row.id = is_main ? "project" : ("project-dir-" + std::to_string(i));
        row.target_id = folder.path;
        row.title = leaf;
        // 有额外目录时主目录行用 +N 徽标替代父目录，点击展开子行。
        row.detail = (is_main && extra_count > 0) ? std::wstring{} : parent;
        row.extra_detail = shown;
        row.status = SessionActivityStatus::Inactive;
        row.clickable = false;  // 目录行是目录上下文菜单入口，不是 Goto 行
        row.environment_folder = true;
        row.environment_main = is_main;
        row.environment_unavailable = !folder.available;
        if (is_main) {
          row.environment_extra_count = static_cast<int>(extra_count);
          row.environment_extra_unavailable = extra_unavailable;
        }
        sec.rows.push_back(std::move(row));
      }
    }
    if (!sec.rows.empty()) out.sections.push_back(std::move(sec));
  }

  // 2) 变更请求（保留 PR 摘要行，使用官方 id 且不混入活动行）
  const bool has_forge_list = in.forge_change_requests && !in.forge_change_requests->empty();
  const bool has_cards = in.change_requests && !in.change_requests->empty();
  const bool has_signin = in.forge_signin != nullptr && !in.forge_signin->host.empty();
  if (has_forge_list || in.forge_pr_number > 0 || has_cards || has_signin) {
    SessionPanelSection sec;
    sec.id = "change-requests";
    sec.order = 100;
    sec.label = trLabel(in, L"变更请求", L"Change requests");
    sec.activity = false;
    if (has_cards) sec.change_requests = *in.change_requests;
    if (has_signin) {
      sec.has_forge_signin = true;
      sec.forge_signin = *in.forge_signin;
    }
    if (has_forge_list) {
      for (const auto& fr : *in.forge_change_requests) {
        if (fr.state != "OPEN") continue;  // GitHub open_prs 也含 MERGED/CLOSED，只展示真正开放项
        SessionPanelRow row;
        row.id = "pr-" + std::to_string(fr.number);
        row.title = L"#" + std::to_wstring(fr.number) + L" " + utf::utf8ToWide(fr.title);
        row.detail = utf::utf8ToWide(fr.head_branch);
        if (fr.draft) row.detail = trLabel(in, L"草稿", L"Draft") + (row.detail.empty() ? L"" : L" · " + row.detail);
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
    if (!sec.rows.empty() || !sec.change_requests.empty() || sec.has_forge_signin) out.sections.push_back(std::move(sec));
  }

  // 3) 子智能体：只消费完整 catalog 记录；后代已由 controller 按会话事件目录前序展开，不再用 all_sessions 猜。
  if (in.subagents != nullptr && !in.subagents->empty()) {
    SessionPanelSection sec;
    sec.id = "subagents";
    sec.order = 200;
    sec.label = trLabel(in, L"子智能体", L"Subagents");
    std::unordered_set<std::string> seen;
    std::unordered_map<std::string, const SubagentSpawnRecord*> by_child;
    for (const auto& sa : *in.subagents) {
      if (!sa.child_session_id.empty()) by_child.emplace(sa.child_session_id, &sa);
    }
    for (const auto& sa : *in.subagents) {
      const std::string row_id = sa.child_session_id.empty() ? sa.call_id : sa.child_session_id;
      if (row_id.empty() || !seen.insert(row_id).second) continue;
      SessionPanelRow row;
      row.id = row_id;
      row.target_id = sa.child_session_id;
      row.title = subagentPrimaryLabel(sa);
      // 悬停补充行：名称（存在主标题时的 agent 名称）与嵌套后代的祖先路径。
      std::wstring hover_lines;
      if (!sa.role_title.empty()) {
        hover_lines = trWithValue(in, L"名称：{name}", L"Name: {name}", L"{name}", subagentEntryName(sa));
      }
      std::vector<std::wstring> ancestor_labels;
      {
        std::unordered_set<std::string> walked;
        std::string parent = sa.parent_session_id;
        while (!parent.empty() && parent != in.session_id && walked.insert(parent).second) {
          const auto pit = by_child.find(parent);
          if (pit == by_child.end()) break;
          ancestor_labels.push_back(subagentAncestorLabel(*pit->second));
          parent = pit->second->parent_session_id;
        }
        std::reverse(ancestor_labels.begin(), ancestor_labels.end());
      }
      if (!ancestor_labels.empty()) {
        std::wstring path;
        for (const auto& label : ancestor_labels) {
          if (!path.empty()) path += L" / ";
          path += label;
        }
        if (!hover_lines.empty()) hover_lines += L'\n';
        hover_lines += trWithValue(in, L"来自：{path}", L"From: {path}", L"{path}", path);
      }
      row.hover_detail = std::move(hover_lines);
      const bool external = sa.external || sa.mode == "external";
      row.external = external;
      row.status = external ? SessionActivityStatus::Inactive
                            : (sa.running ? SessionActivityStatus::Running
                                          : (sa.last_turn_completed ? SessionActivityStatus::Done : SessionActivityStatus::Inactive));
      // 状态行 = 活动状态 · 模式；外部任务没有活动状态，只显示模式。
      std::wstring activity_label;
      if (!external) {
        if (row.status == SessionActivityStatus::Running) activity_label = trLabel(in, L"正在运行", L"running");
        else if (row.status == SessionActivityStatus::Done) activity_label = trLabel(in, L"已完成", L"completed");
        else activity_label = trLabel(in, L"当前未运行", L"not running");
      }
      const std::wstring mode_label = subagentModeLabel(sa.mode, in);
      row.status_text = activity_label.empty() ? mode_label : activity_label + L" · " + mode_label;
      row.duration_ms = external ? 0 : sa.duration_ms;
      row.total_tokens = external ? 0 : sa.total_tokens;
      row.has_duration = !external;
      row.has_tokens = !external;
      int64_t at = 0;
      if (row.status == SessionActivityStatus::Running) at = sa.active_since_ms > 0 ? sa.active_since_ms : sa.started_at_ms;
      else if (row.status == SessionActivityStatus::Done) at = sa.ended_at_ms > 0 ? sa.ended_at_ms : sa.started_at_ms;
      // inactive 行也保留时间戳用于排序：优先最近一轮结束时间，其次 catalog 创建时间。
      else at = sa.ended_at_ms > 0 ? sa.ended_at_ms : sa.started_at_ms;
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
    sec.label = trLabel(in, L"侧边对话", L"Side conversations");
    for (const auto& s : *in.all_sessions) {
      if (s.archived || s.blank || s.origin != "side" || s.parent_session_id != in.session_id) continue;
      SessionPanelRow row;
      row.id = s.id;
      row.target_id = s.id;
      row.title = s.title.empty() ? trLabel(in, L"侧边对话", L"Side conversation") : s.title;
      // pending_interaction 总类仍是 Attention；悬停状态使用通用「需要处理」，不再覆盖为细分文案。
      if (!s.pending_interaction.empty()) {
        row.status = SessionActivityStatus::Attention;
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
    sec.label = trLabel(in, L"共享任务", L"Shared tasks");
    for (const auto& tk : in.team->tasks) {
      if (tk.status == "deleted") continue;
      SessionPanelRow row;
      row.id = tk.id;
      row.title = utf::utf8ToWide(tk.subject);
      if (tk.owner_name.has_value() && !tk.owner_name->empty()) {
        row.detail = utf::utf8ToWide(*tk.owner_name);
      } else if (tk.owner_id.has_value() && !tk.owner_id->empty()) {
        row.detail = utf::utf8ToWide(*tk.owner_id);
      } else {
        row.detail = trLabel(in, L"未分配", L"Unowned");
      }
      row.extra_detail = utf::utf8ToWide(tk.description);
      row.blocked = (tk.status == "pending" && !tk.ready);
      if (tk.status == "in_progress") row.status = SessionActivityStatus::Running;
      else if (tk.status == "completed") row.status = SessionActivityStatus::Done;
      else row.status = SessionActivityStatus::Waiting;  // pending 与 blocked 都是 waiting
      // 悬停状态文案与上游 TeamBoard 一致；blocked 是 pending 且未就绪的专用文案。
      if (row.blocked) row.status_text = trLabel(in, L"被依赖阻塞", L"Blocked by dependencies");
      else if (tk.status == "in_progress") row.status_text = trLabel(in, L"进行中", L"In progress");
      else if (tk.status == "completed") row.status_text = trLabel(in, L"已完成", L"Completed");
      else row.status_text = trLabel(in, L"待处理", L"Pending");
      row.expandable = true;
      if (row.status == SessionActivityStatus::Running) ++sec.active_count;
      sec.rows.push_back(std::move(row));
    }
    if (in.team->failure.has_value() && !in.team->failure->empty()) {
      SessionPanelRow fail;
      fail.id = "__team_failure__";
      // 失败合成行使用本地化前缀，detail 不再重复同一 message，且不提供展开。
      fail.title = trWithValue(in, L"任务记录无效：{message}", L"Invalid persisted task record: {message}", L"{message}", utf::utf8ToWide(*in.team->failure));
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
    sec.label = trLabel(in, L"后台任务", L"Background jobs");
    for (const auto& jb : *in.jobs) {
      SessionPanelRow row;
      row.id = jb.id;
      row.target_id = jb.id;
      const std::wstring description_w = utf::utf8ToWide(trimAscii(jb.description));
      // 行标题优先 description，次选完整 command；悬停标题在 description 缺省时用本地化类型名。
      row.title = !description_w.empty() ? description_w
                                         : (!jb.command.empty() ? jb.command : utf::utf8ToWide(jb.id));
      row.hover_title = !description_w.empty() ? description_w : jobTitleForKind(jb.kind, in);
      row.command = jb.command;
      row.exit_code = jb.exit_code;
      row.extra_detail = jb.output_preview;
      switch (jb.state) {
        case SessionJobState::Running:
          row.status = SessionActivityStatus::Running;
          row.status_text = trLabel(in, L"运行中", L"Running");
          break;
        case SessionJobState::Stopping:
          row.status = SessionActivityStatus::Running;
          row.status_text = trLabel(in, L"正在停止", L"Stopping");
          break;
        case SessionJobState::Completed:
          // 非零退出码的上游 completed 映射为 failed（与 activityStatusOf 一致）。
          row.status = jb.exit_code != 0 ? SessionActivityStatus::Failed : SessionActivityStatus::Done;
          row.status_text = row.status == SessionActivityStatus::Failed
                                ? trLabel(in, L"已失败", L"Failed")
                                : trLabel(in, L"已完成", L"Completed");
          break;
        case SessionJobState::Failed:
          row.status = SessionActivityStatus::Failed;
          row.status_text = trLabel(in, L"已失败", L"Failed");
          break;
        case SessionJobState::Canceled:
          row.status = SessionActivityStatus::Canceled;
          row.status_text = trLabel(in, L"已取消", L"cancelled");
          break;
      }
      // 状态文案优先级对齐上游 stateLabelOf：实时进度 → 终态原因 → 非零退出码 → 状态词。
      if (!jb.progress.empty()) {
        row.status_text = utf::utf8ToWide(jb.progress);
      } else if (!jb.detail.empty()) {
        row.status_text = utf::utf8ToWide(jb.detail);
      } else if (jb.state == SessionJobState::Completed && jb.exit_code != 0) {
        row.status_text = trWithValue(in, L"退出码 {code}", L"exit {code}", L"{code}",
                                     std::to_wstring(jb.exit_code));
      }
      row.may_stop = jb.may_stop && jb.state == SessionJobState::Running;
      row.has_output = jb.state == SessionJobState::Running || jb.state == SessionJobState::Stopping ||
                       jb.has_output || !jb.output_preview.empty();
      row.fold_weight = (jb.state == SessionJobState::Running || jb.state == SessionJobState::Stopping) ? 1.0 : 0.0;
      // 已结束任务都记录耗时（(finishedAt ?? startedAt) - startedAt，允许 0），供悬停卡展示。
      if (jb.state != SessionJobState::Running && jb.state != SessionJobState::Stopping && jb.started_at_ms > 0) {
        const int64_t finished = jb.finished_at_ms > 0 ? jb.finished_at_ms : jb.started_at_ms;
        row.duration_ms = std::max<int64_t>(0, finished - jb.started_at_ms);
        row.has_duration = true;
      }
      row.clickable = row.has_output;
      const bool live = jb.state == SessionJobState::Running || jb.state == SessionJobState::Stopping;
      const int64_t at = live ? jb.started_at_ms : (jb.finished_at_ms > 0 ? jb.finished_at_ms : jb.started_at_ms);
      if (at > 0) {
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
    sec.label = trLabel(in, L"自动电脑操作", L"Computer use");
    for (const auto& app : *in.cua_apps) {
      SessionPanelRow row;
      row.id = app.app_id;
      row.target_id = app.app_id;
      row.title = utf::utf8ToWide(trimAscii(app.display_name));
      row.icon_png_path = app.icon_png_path;
      if (app.status == plugin::CuaSessionAppStatus::Running) {
        row.status = SessionActivityStatus::Running;
        row.status_text = trLabel(in, L"操作中", L"Active");
        row.time = {ActivityTimeKind::Label, 0, row.status_text};
        ++sec.active_count;
      } else if (app.status == plugin::CuaSessionAppStatus::Done) {
        row.status = SessionActivityStatus::Done;
        row.status_text = trLabel(in, L"空闲", L"Idle");
        row.time = {ActivityTimeKind::Timestamp, app.last_used_at_ms, {}};
      } else {
        row.status = SessionActivityStatus::Inactive;
        row.status_text = trLabel(in, L"已结束", L"Finished");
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
