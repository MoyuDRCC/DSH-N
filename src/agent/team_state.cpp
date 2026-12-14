#include "agent/team_state.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <functional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace dsh::agent {

namespace {

constexpr int64_t kMaxSafeInt = 9007199254740991LL;

std::string trimAsciiWhitespace(std::string_view s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

size_t countUtf8Codepoints(std::string_view s) noexcept {
  size_t count = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0u) != 0x80u) ++count;
  }
  return count;
}

bool scopesOverlapNormalized(std::string_view left, std::string_view right) noexcept {
  if (left == right) return true;
  if (left.size() > right.size() && left.starts_with(right) && left[right.size()] == '/') return true;
  if (right.size() > left.size() && right.starts_with(left) && right[left.size()] == '/') return true;
  return false;
}

// 解析数字型任务 ID "task-<n>"，校验后缀在安全正整数范围内
bool parseNumericTaskSuffix(std::string_view id, uint64_t& out_num) noexcept {
  if (!id.starts_with("task-") || id.size() <= 5) return false;
  std::string_view suffix = id.substr(5);
  for (unsigned char c : suffix) {
    if (!std::isdigit(c)) return false;
  }
  uint64_t val = 0;
  auto [ptr, ec] = std::from_chars(suffix.data(), suffix.data() + suffix.size(), val);
  if (ec != std::errc{} || ptr != suffix.data() + suffix.size()) return false;
  out_num = val;
  return true;
}

bool isValidTaskIdString(std::string_view id) noexcept {
  if (id.empty()) return false;
  if (id.starts_with("task-") && id.size() > 5) {
    bool all_digits = true;
    for (unsigned char c : id.substr(5)) {
      if (!std::isdigit(c)) {
        all_digits = false;
        break;
      }
    }
    if (all_digits) {
      uint64_t n = 0;
      return parseNumericTaskSuffix(id, n) && n <= static_cast<uint64_t>(kMaxSafeInt);
    }
  }
  return true;
}

bool isValidTaskStatus(std::string_view s) noexcept {
  return s == "pending" || s == "in_progress" || s == "completed" || s == "deleted";
}

}  // namespace

std::string_view teamCollaborationPolicyPrompt() noexcept {
  return "Agent Teams is available in this session.\n\n"
         "The Team Lead and all teammates share the same working directory and filesystem. "
         "Edits are immediately visible to every member. Split write work into disjoint scopes, "
         "record expected write scopes on shared tasks, and use task dependencies when work must be ordered. "
         "Write-scope overlap is advisory, not a lock.\n\n"
         "Use the names returned by spawn_subagent, fork_subagent, or list_agents as owner when assigning or "
         "filtering shared tasks. The root (`lead`) can reassign tasks to itself or any continuable descendant; "
         "other agents claim ready tasks themselves. Shared-task workflow is team_task_list, team_task_get, "
         "team_task_update (action='claim') with the current revision, perform the work, then complete. "
         "Task readiness never starts an owner. The root agent must wait for required teammates before giving the final answer.\n\n"
         "Task changes do not end wait_agent calls, add inbox messages, or start idle agents. "
         "Use send_message when another agent needs to act on a task.";
}

std::string_view teamCollaborationRetirementPrompt() noexcept {
  return "The shared task board is no longer available. Its instructions no longer apply.";
}

Result<std::string> validateTeamRequiredText(std::string_view raw,
                                             std::string_view field_name,
                                             size_t max_chars) {
  std::string trimmed = trimAsciiWhitespace(raw);
  if (trimmed.empty()) {
    return Error::make(ErrorDomain::Tool, "TEAM_INVALID_ARGUMENT",
                       std::string(field_name) + " must be non-empty");
  }
  if (countUtf8Codepoints(trimmed) > max_chars) {
    return Error::make(ErrorDomain::Tool, "TEAM_INVALID_ARGUMENT",
                       std::string(field_name) + " exceeds " + std::to_string(max_chars) + " characters");
  }
  return trimmed;
}

Result<std::string> normalizeTeamWriteScope(std::string_view raw) {
  std::string norm(raw);
  for (char& c : norm) {
    if (c == '\\') c = '/';
  }
  if (norm.starts_with("./")) norm.erase(0, 2);
  while (!norm.empty() && norm.back() == '/') norm.pop_back();

  const bool has_drive = norm.size() >= 2 &&
                         std::isalpha(static_cast<unsigned char>(norm[0])) &&
                         norm[1] == ':';
  if (norm.empty() || norm.front() == '/' || has_drive) {
    return Error::make(ErrorDomain::Tool, "TEAM_INVALID_WRITE_SCOPE",
                       "invalid workspace-relative write scope \"" + std::string(raw) + "\"");
  }

  size_t pos = 0;
  while (pos <= norm.size()) {
    const size_t slash = norm.find('/', pos);
    const std::string_view seg = (slash == std::string::npos)
                                     ? std::string_view(norm).substr(pos)
                                     : std::string_view(norm).substr(pos, slash - pos);
    if (seg.empty() || seg == "." || seg == "..") {
      return Error::make(ErrorDomain::Tool, "TEAM_INVALID_WRITE_SCOPE",
                         "invalid workspace-relative write scope \"" + std::string(raw) + "\"");
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return norm;
}

// 校验候选快照加入后的完整活动任务依赖图（拒绝悬空引用、重复依赖、自阻塞与有向环）
Result<void> assertTeamTaskGraph(const std::vector<TeamTaskSnapshot>& current,
                                 const TeamTaskSnapshot& candidate) {
  std::unordered_map<std::string, const TeamTaskSnapshot*> map;
  map.reserve(current.size() + 1);
  for (const auto& t : current) map[t.id] = &t;
  map[candidate.id] = &candidate;

  for (const auto& [id, task] : map) {
    if (task->status == "deleted") continue;
    std::unordered_set<std::string> seen;
    for (const auto& dep_id : task->blocked_by) {
      if (dep_id == id) {
        return Error::make(ErrorDomain::Tool, "TEAM_TASK_DEPENDENCY_CYCLE",
                           "team task \"" + id + "\" cannot block itself");
      }
      if (!seen.insert(dep_id).second) {
        return Error::make(ErrorDomain::Tool, "TEAM_INVALID_ARGUMENT",
                           "team task \"" + id + "\" repeats blocker \"" + dep_id + "\"");
      }
      auto bit = map.find(dep_id);
      if (bit == map.end() || bit->second->status == "deleted") {
        return Error::make(ErrorDomain::Tool, "TEAM_TASK_NOT_FOUND",
                           "blocker task \"" + dep_id + "\" for \"" + id + "\" is missing or deleted");
      }
    }
  }

  std::unordered_set<std::string> visiting;
  std::unordered_set<std::string> visited;
  std::function<Result<void>(const std::string&)> dfs = [&](const std::string& id) -> Result<void> {
    if (visiting.contains(id)) {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_DEPENDENCY_CYCLE",
                         "task dependency cycle includes \"" + id + "\"");
    }
    if (visited.contains(id)) return Result<void>::success();
    auto it = map.find(id);
    if (it == map.end() || it->second->status == "deleted") return Result<void>::success();

    visiting.insert(id);
    for (const auto& dep_id : it->second->blocked_by) {
      auto r = dfs(dep_id);
      if (!r) return r.error();
    }
    visiting.erase(id);
    visited.insert(id);
    return Result<void>::success();
  };

  for (const auto& [id, _] : map) {
    auto r = dfs(id);
    if (!r) return r.error();
  }
  return Result<void>::success();
}

bool isTeamTaskReady(const std::vector<TeamTaskSnapshot>& tasks, const TeamTaskSnapshot& task) {
  for (const auto& dep_id : task.blocked_by) {
    auto it = std::find_if(tasks.begin(), tasks.end(),
                           [&](const TeamTaskSnapshot& c) { return c.id == dep_id; });
    if (it == tasks.end() || it->status != "completed") return false;
  }
  return true;
}

TeamTaskView projectTeamTaskView(const std::vector<TeamTaskSnapshot>& tasks,
                                 const TeamTaskSnapshot& task) {
  std::vector<std::string> warnings;
  if (task.status == "pending" || task.status == "in_progress") {
    std::set<std::string> warn_dedup;
    for (const auto& other : tasks) {
      if (other.id == task.id || other.status != "in_progress") continue;
      bool overlaps = false;
      for (const auto& l : task.write_scopes) {
        for (const auto& r : other.write_scopes) {
          if (scopesOverlapNormalized(l, r)) {
            overlaps = true;
            break;
          }
        }
        if (overlaps) break;
      }
      if (overlaps) {
        std::string msg = "write scopes overlap with " + other.id;
        if (warn_dedup.insert(msg).second) warnings.push_back(std::move(msg));
      }
    }
  }

  TeamTaskView v;
  v.id = task.id;
  v.revision = task.revision;
  v.subject = task.subject;
  v.description = task.description;
  v.status = task.status;
  v.blocked_by = task.blocked_by;
  v.write_scopes = task.write_scopes;
  v.owner_id = task.owner_id;
  v.owner_name = task.owner_name;
  v.ready = (task.status == "pending") && isTeamTaskReady(tasks, task);
  v.write_scope_warnings = std::move(warnings);
  return v;
}

TeamProjection buildTeamProjection(const TeamState& state) {
  TeamProjection proj;
  proj.enabled = state.enabled.value_or(false);
  proj.failure = state.failure;
  for (const auto& t : state.tasks) {
    if (t.status == "deleted") continue;
    proj.tasks.push_back(projectTeamTaskView(state.tasks, t));
  }
  return proj;
}

nlohmann::json teamTaskSnapshotToJson(const TeamTaskSnapshot& task) {
  nlohmann::json j = {
      {"id", task.id},
      {"revision", task.revision},
      {"subject", task.subject},
      {"description", task.description},
      {"status", task.status},
      {"blockedBy", task.blocked_by},
      {"writeScopes", task.write_scopes},
  };
  if (task.owner_id.has_value() && !task.owner_id->empty()) {
    j["ownerId"] = *task.owner_id;
    if (task.owner_name.has_value() && !task.owner_name->empty()) {
      j["ownerName"] = *task.owner_name;
    }
  }
  return j;
}

Result<TeamTaskSnapshot> parseTeamTaskSnapshot(const nlohmann::json& j) {
  if (!j.is_object()) {
    return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "persisted Agent Teams team/task payload is invalid");
  }
  for (const auto& [k, _] : j.items()) {
    if (k != "id" && k != "revision" && k != "subject" && k != "description" &&
        k != "status" && k != "ownerId" && k != "ownerName" &&
        k != "blockedBy" && k != "writeScopes") {
      return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT",
                         "unexpected field \"" + k + "\" in persisted team/task snapshot");
    }
  }
  if (!j.contains("id") || !j["id"].is_string() ||
      !j.contains("revision") || !j["revision"].is_number_integer() ||
      !j.contains("subject") || !j["subject"].is_string() ||
      !j.contains("description") || !j["description"].is_string() ||
      !j.contains("status") || !j["status"].is_string() ||
      !j.contains("blockedBy") || !j["blockedBy"].is_array() ||
      !j.contains("writeScopes") || !j["writeScopes"].is_array()) {
    return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "persisted Agent Teams team/task payload is invalid");
  }

  TeamTaskSnapshot out;
  out.id = j["id"].get<std::string>();
  const int64_t rev = j["revision"].get<int64_t>();
  if (!isValidTaskIdString(out.id) || rev < 1 || rev > kMaxSafeInt) {
    return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "invalid persisted task id or revision");
  }
  out.revision = static_cast<uint64_t>(rev);
  out.subject = j["subject"].get<std::string>();
  out.description = j["description"].get<std::string>();
  out.status = j["status"].get<std::string>();
  if (!isValidTaskStatus(out.status)) {
    return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "invalid persisted task status");
  }

  if (j.contains("ownerId")) {
    if (!j["ownerId"].is_string() || j["ownerId"].get_ref<const std::string&>().empty()) {
      return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "invalid persisted task ownerId");
    }
    out.owner_id = j["ownerId"].get<std::string>();
  }
  if (j.contains("ownerName")) {
    if (!j["ownerName"].is_string() || j["ownerName"].get_ref<const std::string&>().empty() || !out.owner_id.has_value()) {
      return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "task ownerName requires non-empty ownerId");
    }
    out.owner_name = j["ownerName"].get<std::string>();
  }

  for (const auto& b : j["blockedBy"]) {
    if (!b.is_string() || !isValidTaskIdString(b.get_ref<const std::string&>())) {
      return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "invalid blocker id in persisted task");
    }
    out.blocked_by.push_back(b.get<std::string>());
  }
  for (const auto& s : j["writeScopes"]) {
    if (!s.is_string()) {
      return Error::make(ErrorDomain::Format, "TEAM_STATE_CORRUPT", "invalid writeScope in persisted task");
    }
    out.write_scopes.push_back(s.get<std::string>());
  }
  return out;
}

nlohmann::json teamTaskViewToModelJson(const TeamTaskView& view) {
  nlohmann::json j = {
      {"id", view.id},
      {"revision", view.revision},
      {"subject", view.subject},
      {"description", view.description},
      {"status", view.status},
      {"blockedBy", view.blocked_by},
      {"writeScopes", view.write_scopes},
      {"ready", view.ready},
      {"writeScopeWarnings", view.write_scope_warnings},
  };
  if (view.owner_id.has_value() && !view.owner_id->empty()) {
    j["owner"] = (view.owner_name.has_value() && !view.owner_name->empty())
                     ? *view.owner_name
                     : *view.owner_id;
  }
  return j;
}

void applyTeamSessionEvent(TeamState& state, const compat::SessionEvent& ev) {
  // 普通会话分叉继承前缀结束标记：丢弃继承自父会话的旧模式与异常状态
  if (ev.type == "session/end-seed" && ev.data.is_object() && ev.data.value("inherited", false)) {
    state.enabled.reset();
    state.failure.reset();
    if (state.team_id.empty()) {
      state.tasks.clear();
      state.next_task_number = 1;
    }
    return;
  }

  if (ev.type == "team/mode") {
    if (!ev.data.is_object() || ev.data.size() != 1 ||
        !ev.data.contains("enabled") || !ev.data["enabled"].is_boolean()) {
      if (!state.failure.has_value()) {
        state.failure = "persisted Agent Teams team/mode payload is invalid";
      }
      return;
    }
    state.enabled = ev.data["enabled"].get<bool>();
    return;
  }

  if (state.failure.has_value() || ev.type != "team/task") return;

  if (!ev.data.is_object() ||
      !ev.data.contains("version") || !ev.data["version"].is_number_integer() ||
      !ev.data.contains("teamId") || !ev.data["teamId"].is_string()) {
    state.failure = "persisted Agent Teams team/task payload is invalid";
    return;
  }

  const std::string ev_team_id = ev.data["teamId"].get<std::string>();
  if (ev_team_id.empty()) {
    state.failure = "persisted Agent Teams team/task payload is invalid";
    return;
  }
  if (!state.team_id.empty() && ev_team_id != state.team_id) return;

  const int64_t ver = ev.data["version"].get<int64_t>();
  if (ver != 2 || ev.data.size() != 3 || !ev.data.contains("task")) {
    state.failure = "unsupported Agent Teams event version " + std::to_string(ver);
    return;
  }

  auto parsed = parseTeamTaskSnapshot(ev.data["task"]);
  if (!parsed) {
    state.failure = parsed.error().message;
    return;
  }
  const TeamTaskSnapshot& task = parsed.value();

  auto it = std::find_if(state.tasks.begin(), state.tasks.end(),
                         [&](const TeamTaskSnapshot& c) { return c.id == task.id; });
  if (it == state.tasks.end() && task.revision != 1) {
    state.failure = "team task \"" + task.id + "\" must begin at revision 1";
    return;
  }
  if (it != state.tasks.end() && task.revision != it->revision + 1) {
    state.failure = "team task \"" + task.id + "\" revision is not contiguous";
    return;
  }

  auto graph_ok = assertTeamTaskGraph(state.tasks, task);
  if (!graph_ok) {
    state.failure = graph_ok.error().message;
    return;
  }

  uint64_t num = 0;
  if (parseNumericTaskSuffix(task.id, num)) {
    const uint64_t next_candidate =
        (num >= static_cast<uint64_t>(kMaxSafeInt)) ? num : (num + 1);
    state.next_task_number = std::max(state.next_task_number, next_candidate);
  }

  if (it == state.tasks.end()) {
    state.tasks.push_back(task);
  } else {
    *it = task;
  }
  if (!state.enabled.has_value()) {
    state.enabled = true;
  }
}

TeamState replayTeamState(std::string_view root_session_id,
                          const std::vector<compat::SessionEvent>& events) {
  TeamState st;
  st.team_id = std::string(root_session_id);
  for (const auto& ev : events) {
    applyTeamSessionEvent(st, ev);
  }
  return st;
}

}  // namespace dsh::agent
