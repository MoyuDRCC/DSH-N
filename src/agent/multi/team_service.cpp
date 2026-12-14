#include "agent/multi/team_service.h"

#include "agent/agent_loop.h"
#include "agent/multi/async_agents.h"
#include "agent/session_manager.h"

#include <algorithm>
#include <unordered_set>

namespace dsh::agent {

TeamService::TeamService(std::shared_ptr<SessionManager> session_mgr,
                         std::shared_ptr<AsyncAgentRegistry> async_reg,
                         size_t max_tasks,
                         bool default_enabled)
    : smgr_(std::move(session_mgr)),
      async_reg_(std::move(async_reg)),
      max_tasks_(std::max<size_t>(1, max_tasks)),
      default_enabled_(default_enabled) {}

void TeamService::setMaxTasks(size_t max_tasks) noexcept {
  max_tasks_ = std::max<size_t>(1, max_tasks);
}

// 沿 parent_session 追溯当前在线的团队根会话；根会话离线则返回 nullptr
std::shared_ptr<AgentLoop> TeamService::resolveLiveRoot(std::string_view caller_session_id) const {
  auto smgr = smgr_.lock();
  if (!smgr || caller_session_id.empty()) return nullptr;
  const std::string root_id = smgr->resolveRootSessionId(caller_session_id);
  return root_id.empty() ? nullptr : smgr->findLiveSession(root_id);
}

bool TeamService::isEnabled(std::string_view caller_session_id) const {
  auto root = resolveLiveRoot(caller_session_id);
  if (!root) return false;
  const auto st = replayTeamState(root->sessionId(), root->eventsSnapshot());
  return st.enabled.value_or(false);
}

Result<void> TeamService::setEnabled(std::string_view root_session_id, bool enabled) {
  std::scoped_lock lk(tx_mu_);
  auto smgr = smgr_.lock();
  if (!smgr) {
    return Error::make(ErrorDomain::Internal, "TEAM_UNAVAILABLE", "SessionManager unavailable");
  }
  auto target = smgr->findLiveSession(root_session_id);
  if (!target) {
    return Error::make(ErrorDomain::Tool, "TEAM_ROOT_OFFLINE", "Root session is not attached");
  }
  const auto& hdr = target->sessionHeader();
  if (hdr.origin.has_value() && *hdr.origin == "subagent") {
    return Error::make(ErrorDomain::Tool, "TEAM_LEAD_REQUIRED", "change Team mode from the root Session");
  }

  const auto st = replayTeamState(target->sessionId(), target->eventsSnapshot());
  if (st.enabled.value_or(false) == enabled && st.enabled.has_value()) {
    return Result<void>::success();
  }
  return target->appendTeamEvent("team/mode", nlohmann::json{{"enabled", enabled}});
}

Result<void> TeamService::initNewRootIfDefaultEnabled(const std::shared_ptr<AgentLoop>& root_loop) {
  if (!default_enabled_ || !root_loop) return Result<void>::success();
  const auto& hdr = root_loop->sessionHeader();
  if (hdr.origin.has_value() && *hdr.origin == "subagent") return Result<void>::success();

  std::scoped_lock lk(tx_mu_);
  const auto st = replayTeamState(root_loop->sessionId(), root_loop->eventsSnapshot());
  if (st.enabled.has_value()) return Result<void>::success();
  return root_loop->appendTeamEvent("team/mode", nlohmann::json{{"enabled", true}});
}

Result<TeamProjection> TeamService::projectionFor(std::string_view caller_session_id) const {
  auto root = resolveLiveRoot(caller_session_id);
  if (!root) {
    return Error::make(ErrorDomain::Tool, "UNAUTHORIZED", "Caller has no active Team root session");
  }
  const auto st = replayTeamState(root->sessionId(), root->eventsSnapshot());
  return buildTeamProjection(st);
}

Result<std::vector<std::string>> TeamService::validateDependencies(
    const TeamState& state,
    const std::vector<std::string>& deps,
    std::string_view self_id) const {
  std::unordered_set<std::string> seen;
  std::vector<std::string> out;
  out.reserve(deps.size());
  for (const auto& id : deps) {
    if (!self_id.empty() && id == self_id) {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_DEPENDENCY_CYCLE",
                         "a team task cannot block itself");
    }
    if (!seen.insert(id).second) {
      return Error::make(ErrorDomain::Tool, "TEAM_INVALID_ARGUMENT",
                         "duplicate blocker \"" + id + "\"");
    }
    auto it = std::find_if(state.tasks.begin(), state.tasks.end(),
                           [&](const TeamTaskSnapshot& t) { return t.id == id; });
    if (it == state.tasks.end() || it->status == "deleted") {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_NOT_FOUND",
                         "blocker task \"" + id + "\" not found");
    }
    out.push_back(id);
  }
  return out;
}

Result<std::vector<std::string>> TeamService::normalizeScopesDedup(
    const std::vector<std::string>& scopes) const {
  std::unordered_set<std::string> seen;
  std::vector<std::string> out;
  for (const auto& raw : scopes) {
    auto norm = normalizeTeamWriteScope(raw);
    if (!norm) return norm.error();
    if (seen.insert(norm.value()).second) {
      out.push_back(std::move(norm.value()));
    }
  }
  return out;
}

Result<std::pair<std::string, std::optional<std::string>>> TeamService::resolveAssignee(
    const std::string& root_id,
    std::string_view owner_spec) const {
  if (owner_spec == "lead" || owner_spec == root_id) {
    return std::make_pair(root_id, std::optional<std::string>{"lead"});
  }
  if (!async_reg_) {
    return Error::make(ErrorDomain::Tool, "TEAM_MEMBER_NOT_FOUND",
                       "agent \"" + std::string(owner_spec) + "\" is not a continuable descendant of this task board's root");
  }
  auto resolved = async_reg_->resolveMemberInTree(root_id, owner_spec);
  if (!resolved) return resolved.error();
  std::optional<std::string> opt_name;
  if (!resolved.value().second.empty() && resolved.value().second != resolved.value().first) {
    opt_name = resolved.value().second;
  }
  return std::make_pair(resolved.value().first, std::move(opt_name));
}

Result<TeamTaskView> TeamService::createTask(std::string_view caller_session_id,
                                             const CreateTeamTaskRequest& req,
                                             std::stop_token stop) {
  std::scoped_lock lk(tx_mu_);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Operation aborted");
  }
  auto root = resolveLiveRoot(caller_session_id);
  if (!root) {
    return Error::make(ErrorDomain::Tool, "UNAUTHORIZED", "Caller has no active Team root session");
  }

  auto state = replayTeamState(root->sessionId(), root->eventsSnapshot());
  if (state.failure.has_value()) {
    return Error::make(ErrorDomain::Tool, "TEAM_STATE_CORRUPT", *state.failure);
  }
  if (!state.enabled.value_or(false)) {
    return Error::make(ErrorDomain::Tool, "TEAM_DISABLED",
                       "enable Agent Teams for this Session before using the task board");
  }

  size_t active_count = 0;
  for (const auto& t : state.tasks) {
    if (t.status != "deleted") ++active_count;
  }
  if (active_count >= max_tasks_) {
    return Error::make(ErrorDomain::Tool, "TEAM_TASK_LIMIT",
                       "Team task limit " + std::to_string(max_tasks_) + " reached");
  }

  const std::string id = "task-" + std::to_string(state.next_task_number);
  const bool id_collision = std::any_of(state.tasks.begin(), state.tasks.end(),
                                        [&](const TeamTaskSnapshot& t) { return t.id == id; });
  if (id_collision) {
    return Error::make(ErrorDomain::Tool, "TEAM_TASK_LIMIT", "Team task id space exhausted");
  }

  auto subj = validateTeamRequiredText(req.subject, "subject", 200);
  if (!subj) return subj.error();
  auto desc = validateTeamRequiredText(req.description, "description", 16384);
  if (!desc) return desc.error();
  auto deps = validateDependencies(state, req.blocked_by);
  if (!deps) return deps.error();
  auto scopes = normalizeScopesDedup(req.write_scopes);
  if (!scopes) return scopes.error();

  TeamTaskSnapshot task;
  task.id = id;
  task.revision = 1;
  task.subject = std::move(subj.value());
  task.description = std::move(desc.value());
  task.status = "pending";
  task.blocked_by = std::move(deps.value());
  task.write_scopes = std::move(scopes.value());

  auto graph_ok = assertTeamTaskGraph(state.tasks, task);
  if (!graph_ok) return graph_ok.error();

  nlohmann::json ev_data = {
      {"version", 2},
      {"teamId", root->sessionId()},
      {"task", teamTaskSnapshotToJson(task)},
  };
  auto persisted = root->appendTeamEvent("team/task", std::move(ev_data));
  if (!persisted) {
    return Error::make(ErrorDomain::Io, "TEAM_TASK_PERSISTENCE_UNCONFIRMED",
                       "Failed to persist " + task.id + " rev 1: " + persisted.error().message);
  }
  state.tasks.push_back(task);
  return projectTeamTaskView(state.tasks, task);
}

Result<TeamTaskView> TeamService::getTask(std::string_view caller_session_id,
                                          std::string_view task_id) const {
  std::scoped_lock lk(tx_mu_);
  auto root = resolveLiveRoot(caller_session_id);
  if (!root) {
    return Error::make(ErrorDomain::Tool, "UNAUTHORIZED", "Caller has no active Team root session");
  }
  auto state = replayTeamState(root->sessionId(), root->eventsSnapshot());
  if (state.failure.has_value()) {
    return Error::make(ErrorDomain::Tool, "TEAM_STATE_CORRUPT", *state.failure);
  }
  if (!state.enabled.value_or(false)) {
    return Error::make(ErrorDomain::Tool, "TEAM_DISABLED",
                       "enable Agent Teams for this Session before using the task board");
  }
  auto it = std::find_if(state.tasks.begin(), state.tasks.end(),
                         [&](const TeamTaskSnapshot& t) { return t.id == task_id; });
  if (it == state.tasks.end()) {
    return Error::make(ErrorDomain::Tool, "TEAM_TASK_NOT_FOUND",
                       "team task \"" + std::string(task_id) + "\" not found");
  }
  return projectTeamTaskView(state.tasks, *it);
}

Result<std::vector<TeamTaskView>> TeamService::listTasks(std::string_view caller_session_id) const {
  std::scoped_lock lk(tx_mu_);
  auto root = resolveLiveRoot(caller_session_id);
  if (!root) {
    return Error::make(ErrorDomain::Tool, "UNAUTHORIZED", "Caller has no active Team root session");
  }
  auto state = replayTeamState(root->sessionId(), root->eventsSnapshot());
  if (state.failure.has_value()) {
    return Error::make(ErrorDomain::Tool, "TEAM_STATE_CORRUPT", *state.failure);
  }
  if (!state.enabled.value_or(false)) {
    return Error::make(ErrorDomain::Tool, "TEAM_DISABLED",
                       "enable Agent Teams for this Session before using the task board");
  }
  std::vector<TeamTaskView> out;
  for (const auto& t : state.tasks) {
    if (t.status == "deleted") continue;
    out.push_back(projectTeamTaskView(state.tasks, t));
  }
  return out;
}

Result<TeamTaskView> TeamService::updateTask(std::string_view caller_session_id,
                                             const UpdateTeamTaskRequest& req,
                                             std::stop_token stop) {
  std::scoped_lock lk(tx_mu_);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Operation aborted");
  }
  auto root = resolveLiveRoot(caller_session_id);
  if (!root) {
    return Error::make(ErrorDomain::Tool, "UNAUTHORIZED", "Caller has no active Team root session");
  }
  const std::string root_id = root->sessionId();
  const std::string caller_id(caller_session_id);

  auto state = replayTeamState(root_id, root->eventsSnapshot());
  if (state.failure.has_value()) {
    return Error::make(ErrorDomain::Tool, "TEAM_STATE_CORRUPT", *state.failure);
  }
  if (!state.enabled.value_or(false)) {
    return Error::make(ErrorDomain::Tool, "TEAM_DISABLED",
                       "enable Agent Teams for this Session before using the task board");
  }

  auto it = std::find_if(state.tasks.begin(), state.tasks.end(),
                         [&](const TeamTaskSnapshot& t) { return t.id == req.task_id; });
  if (it == state.tasks.end()) {
    return Error::make(ErrorDomain::Tool, "TEAM_TASK_NOT_FOUND",
                       "team task \"" + req.task_id + "\" not found");
  }
  const TeamTaskSnapshot& current = *it;

  if (current.revision != req.expected_revision) {
    return Error::make(ErrorDomain::Tool, "TEAM_TASK_STALE_REVISION",
                       "stale team task \"" + current.id + "\" revision " +
                           std::to_string(req.expected_revision) + "; current revision is " +
                           std::to_string(current.revision));
  }
  if (current.status == "deleted") {
    return Error::make(ErrorDomain::Tool, "TEAM_TASK_DELETED",
                       "team task \"" + current.id + "\" is deleted");
  }

  const bool is_lead = (caller_id == root_id);
  const bool is_owner = current.owner_id.has_value() && (*current.owner_id == caller_id);
  auto requireOwnerOrLead = [&]() -> Result<void> {
    if (!is_lead && !is_owner) {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_UNAUTHORIZED",
                         "task mutation requires its owner or Team Lead");
    }
    return Result<void>::success();
  };

  TeamTaskSnapshot next = current;

  if (req.action == "claim") {
    if (current.owner_id.has_value() && *current.owner_id != caller_id) {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_ALREADY_CLAIMED",
                         "team task \"" + current.id + "\" is owned by another member");
    }
    if (current.status != "pending") {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_BLOCKED",
                         "team task \"" + current.id + "\" is " + current.status + "; claim requires pending");
    }
    if (!isTeamTaskReady(state.tasks, current)) {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_BLOCKED",
                         "team task \"" + current.id + "\" has unfinished dependencies; complete them before claiming");
    }
    next.status = "in_progress";
    next.owner_id = caller_id;
    next.owner_name.reset();
    if (is_lead) {
      next.owner_name = "lead";
    } else if (async_reg_) {
      const std::string self_name = async_reg_->memberNameOf(root_id, caller_id);
      if (!self_name.empty() && self_name != caller_id) {
        next.owner_name = self_name;
      }
    }
  } else if (req.action == "release") {
    if (auto auth = requireOwnerOrLead(); !auth) return auth.error();
    if (current.status != "in_progress") {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_INVALID_TRANSITION",
                         "only an in-progress task can be released");
    }
    next.status = "pending";
    next.owner_id.reset();
    next.owner_name.reset();
  } else if (req.action == "edit") {
    if (auto auth = requireOwnerOrLead(); !auth) return auth.error();
    if (!req.subject.has_value() && !req.description.has_value() && !req.write_scopes.has_value()) {
      return Error::make(ErrorDomain::Tool, "TEAM_INVALID_ARGUMENT",
                         "task edit requires subject, description, or write_scopes");
    }
    if (req.subject.has_value()) {
      auto subj = validateTeamRequiredText(*req.subject, "subject", 200);
      if (!subj) return subj.error();
      next.subject = std::move(subj.value());
    }
    if (req.description.has_value()) {
      auto desc = validateTeamRequiredText(*req.description, "description", 16384);
      if (!desc) return desc.error();
      next.description = std::move(desc.value());
    }
    if (req.write_scopes.has_value()) {
      auto scopes = normalizeScopesDedup(*req.write_scopes);
      if (!scopes) return scopes.error();
      next.write_scopes = std::move(scopes.value());
    }
  } else if (req.action == "set_dependencies") {
    if (auto auth = requireOwnerOrLead(); !auth) return auth.error();
    if (!req.blocked_by.has_value()) {
      return Error::make(ErrorDomain::Tool, "TEAM_INVALID_ARGUMENT",
                         "set_dependencies requires blocked_by");
    }
    auto deps = validateDependencies(state, *req.blocked_by, current.id);
    if (!deps) return deps.error();
    next.blocked_by = std::move(deps.value());
  } else if (req.action == "complete") {
    if (auto auth = requireOwnerOrLead(); !auth) return auth.error();
    if (current.status != "in_progress") {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_INVALID_TRANSITION",
                         "only an in-progress task can complete");
    }
    next.status = "completed";
  } else if (req.action == "reopen") {
    if (auto auth = requireOwnerOrLead(); !auth) return auth.error();
    if (current.status != "completed") {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_INVALID_TRANSITION",
                         "only a completed task can reopen");
    }
    next.status = "pending";
    next.owner_id.reset();
    next.owner_name.reset();
  } else if (req.action == "reassign") {
    if (!is_lead) {
      return Error::make(ErrorDomain::Tool, "TEAM_LEAD_REQUIRED",
                         "only the Team Lead can reassign tasks");
    }
    if (current.status != "pending" && current.status != "in_progress") {
      return Error::make(ErrorDomain::Tool, "TEAM_TASK_INVALID_TRANSITION",
                         "only a pending or in-progress task can be reassigned");
    }
    if (!req.owner.has_value() || req.owner->empty()) {
      next.status = "pending";
      next.owner_id.reset();
      next.owner_name.reset();
    } else {
      if (!isTeamTaskReady(state.tasks, current)) {
        return Error::make(ErrorDomain::Tool, "TEAM_TASK_BLOCKED",
                           "team task \"" + current.id + "\" is blocked");
      }
      auto assignee = resolveAssignee(root_id, *req.owner);
      if (!assignee) return assignee.error();
      next.status = "in_progress";
      next.owner_id = std::move(assignee.value().first);
      next.owner_name = std::move(assignee.value().second);
    }
  } else if (req.action == "delete") {
    if (auto auth = requireOwnerOrLead(); !auth) return auth.error();
    for (const auto& other : state.tasks) {
      if (other.status != "deleted" && other.id != current.id &&
          std::find(other.blocked_by.begin(), other.blocked_by.end(), current.id) != other.blocked_by.end()) {
        return Error::make(ErrorDomain::Tool, "TEAM_TASK_HAS_DEPENDENTS",
                           "team task \"" + current.id + "\" still blocks \"" + other.id + "\"");
      }
    }
    next.status = "deleted";
  } else {
    return Error::make(ErrorDomain::Tool, "TEAM_INVALID_ARGUMENT",
                       "unsupported task action " + req.action);
  }

  next.revision = current.revision + 1;
  auto graph_ok = assertTeamTaskGraph(state.tasks, next);
  if (!graph_ok) return graph_ok.error();
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Operation aborted");
  }

  nlohmann::json ev_data = {
      {"version", 2},
      {"teamId", root_id},
      {"task", teamTaskSnapshotToJson(next)},
  };
  auto persisted = root->appendTeamEvent("team/task", std::move(ev_data));
  if (!persisted) {
    return Error::make(ErrorDomain::Io, "TEAM_TASK_PERSISTENCE_UNCONFIRMED",
                       "Failed to persist " + next.id + " rev " + std::to_string(next.revision) +
                           ": " + persisted.error().message);
  }
  *it = next;
  return projectTeamTaskView(state.tasks, next);
}

}  // namespace dsh::agent
