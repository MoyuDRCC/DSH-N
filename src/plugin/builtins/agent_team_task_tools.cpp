#include "plugin/builtins/subagent_mount.h"

#include "agent/multi/async_agents.h"
#include "agent/multi/subagent.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <mutex>
#include <sstream>
#include "plugin/builtins/agent_team_tools_internal.h"

namespace dsh::plugin::agent_team_detail {

namespace {

// ---- 按会话动态门控的共享团队任务板工具组（@deepseek-ai/dsh-tool-agent-team） ----

class TeamTaskCreateTool final : public agent::ITool {
public:
  explicit TeamTaskCreateTool(std::shared_ptr<agent::TeamService> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_create",
        "Create one unowned pending task on the shared Team task board.",
        {{"type", "object"},
         {"properties", {
             {"subject", {{"type", "string"}, {"description", "Concise task title."}}},
             {"description", {{"type", "string"}, {"description", "Complete task details and acceptance criteria."}}},
             {"blocked_by", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Task ids that must complete first."}}},
             {"write_scopes", {{"type", "array"}, {"items", {{"type", "string"}}},
                               {"description", "Advisory file or directory prefixes relative to the workspace root; no absolute paths or '..' segments. Omit or pass [] if no workspace files will be modified."}}},
         }},
         {"required", nlohmann::json::array({"subject", "description"})}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", "创建共享任务",
            utf::truncateUtf8Safe(args.value("subject", std::string{}), 80, "…"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};
    if (!args.contains("subject") || !args["subject"].is_string() ||
        !args.contains("description") || !args["description"].is_string()) {
      return {"TEAM_INVALID_ARGUMENT: 'subject' and 'description' strings are required", true};
    }

    agent::CreateTeamTaskRequest req;
    req.subject = args["subject"].get<std::string>();
    req.description = args["description"].get<std::string>();
    if (args.contains("blocked_by")) {
      if (!args["blocked_by"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' must be an array", true};
      for (const auto& d : args["blocked_by"]) {
        if (!d.is_string()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' items must be strings", true};
        req.blocked_by.push_back(d.get<std::string>());
      }
    }
    if (args.contains("write_scopes")) {
      if (!args["write_scopes"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' must be an array", true};
      for (const auto& s : args["write_scopes"]) {
        if (!s.is_string()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' items must be strings", true};
        req.write_scopes.push_back(s.get<std::string>());
      }
    }

    auto res = svc_->createTask(ctx.session_id, req, ctx.stop);
    if (!res) return {res.error().code + ": " + res.error().message, true};

    nlohmann::json val = agent::teamTaskViewToModelJson(res.value());
    agent::ToolResult out;
    out.output = val.dump();
    out.meta = val;
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
};

class TeamTaskListTool final : public agent::ITool {
public:
  TeamTaskListTool(std::shared_ptr<agent::TeamService> svc,
                   std::shared_ptr<agent::AsyncAgentRegistry> reg)
      : svc_(std::move(svc)), reg_(std::move(reg)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_list",
        "List shared tasks, including readiness, owner, revision, blockers, and write-scope warnings.",
        {{"type", "object"},
         {"properties", {
             {"status", {{"type", "string"}, {"enum", nlohmann::json::array({"pending", "in_progress", "completed"})},
                         {"description", "Optional exact status filter."}}},
             {"owner", {{"type", "string"}, {"description", "Optional owner agent name filter; cannot be combined with unowned."}}},
             {"unowned", {{"type", "boolean"}, {"description", "Filter tasks by whether they have no owner; cannot be combined with owner."}}},
             {"ready", {{"type", "boolean"}, {"description", "Optional readiness filter."}}},
             {"cursor", {{"type", "integer"}, {"description", "Zero-based result offset. Defaults to 0."}}},
             {"limit", {{"type", "integer"}, {"description", "Number of rows, 1 through 100. Defaults to 50."}}},
         }}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    std::string sub;
    if (args.contains("status") && args["status"].is_string()) sub = args["status"].get<std::string>();
    return {"generic", "查看共享任务板", std::move(sub), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};

    int64_t cursor = 0;
    int64_t limit = 50;
    if (args.contains("cursor")) {
      if (!args["cursor"].is_number_integer()) return {"INVALID_ARGS: cursor must be a non-negative safe integer", true};
      cursor = args["cursor"].get<int64_t>();
      if (cursor < 0) return {"INVALID_ARGS: cursor must be a non-negative safe integer", true};
    }
    if (args.contains("limit")) {
      if (!args["limit"].is_number_integer()) return {"INVALID_ARGS: limit must be an integer from 1 through 100", true};
      limit = args["limit"].get<int64_t>();
      if (limit < 1 || limit > 100) return {"INVALID_ARGS: limit must be an integer from 1 through 100", true};
    }

    const bool has_owner = args.contains("owner") && !args["owner"].is_null();
    const bool has_unowned = args.contains("unowned") && !args["unowned"].is_null();
    if (has_owner && has_unowned) {
      return {"INVALID_ARGS: owner and unowned filters cannot be combined", true};
    }

    std::optional<std::string> resolved_owner_id;
    std::optional<std::string> raw_owner_filter;
    if (has_owner) {
      if (!args["owner"].is_string()) return {"INVALID_ARGS: owner must be a string", true};
      const std::string owner_arg = args["owner"].get<std::string>();
      raw_owner_filter = owner_arg;
      auto root = svc_->resolveLiveRoot(ctx.session_id);
      if (!root) return {"UNAUTHORIZED: Caller has no active Team root session", true};
      if (owner_arg == "lead" || owner_arg == root->sessionId()) {
        resolved_owner_id = root->sessionId();
      } else if (reg_) {
        if (auto m = reg_->resolveMemberInTree(root->sessionId(), owner_arg)) {
          resolved_owner_id = m.value().first;
        } else if (owner_arg.find('/') != std::string::npos) {
          return {"AGENT_NAME_NOT_FOUND: Unknown agent path '" + owner_arg + "'", true};
        } else {
          resolved_owner_id = owner_arg;
        }
      } else {
        resolved_owner_id = owner_arg;
      }
    }

    auto listed = svc_->listTasks(ctx.session_id);
    if (!listed) return {listed.error().code + ": " + listed.error().message, true};

    const bool filter_status = args.contains("status") && args["status"].is_string();
    const std::string want_status = filter_status ? args["status"].get<std::string>() : std::string{};
    const bool want_unowned = has_unowned && args["unowned"].is_boolean() ? args["unowned"].get<bool>() : false;
    const bool filter_ready = args.contains("ready") && args["ready"].is_boolean();
    const bool want_ready = filter_ready ? args["ready"].get<bool>() : false;

    std::vector<agent::TeamTaskView> filtered;
    for (const auto& t : listed.value()) {
      if (filter_status && t.status != want_status) continue;
      if (resolved_owner_id.has_value()) {
        const bool id_match = t.owner_id.has_value() && (*t.owner_id == *resolved_owner_id);
        const bool name_match = raw_owner_filter.has_value() && t.owner_name.has_value() &&
                                (*t.owner_name == *raw_owner_filter);
        if (!id_match && !name_match) continue;
      }
      if (has_unowned && (t.owner_id.has_value() == want_unowned)) continue;
      if (filter_ready && t.ready != want_ready) continue;
      filtered.push_back(t);
    }

    const size_t start = std::min<size_t>(static_cast<size_t>(cursor), filtered.size());
    const size_t end = std::min<size_t>(start + static_cast<size_t>(limit), filtered.size());

    nlohmann::json arr = nlohmann::json::array();
    for (size_t i = start; i < end; ++i) {
      arr.push_back(agent::teamTaskViewToModelJson(filtered[i]));
    }
    nlohmann::json val = {{"tasks", std::move(arr)}};
    if (end < filtered.size()) {
      val["nextCursor"] = end;
    }

    agent::ToolResult out;
    out.output = val.dump();
    out.meta = {{"count", filtered.size()}};
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
  std::shared_ptr<agent::AsyncAgentRegistry> reg_;
};

class TeamTaskGetTool final : public agent::ITool {
public:
  explicit TeamTaskGetTool(std::shared_ptr<agent::TeamService> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_get",
        "Read the complete latest value of one shared task before changing or executing it.",
        {{"type", "object"},
         {"properties", {
             {"task_id", {{"type", "string"}, {"description", "Shared task id."}}},
         }},
         {"required", nlohmann::json::array({"task_id"})}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", "读取共享任务", args.value("task_id", std::string{}), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};
    const std::string tid = args.value("task_id", std::string{});
    if (tid.empty()) return {"TEAM_INVALID_ARGUMENT: 'task_id' is required", true};

    auto res = svc_->getTask(ctx.session_id, tid);
    if (!res) return {res.error().code + ": " + res.error().message, true};

    nlohmann::json val = agent::teamTaskViewToModelJson(res.value());
    agent::ToolResult out;
    out.output = val.dump();
    out.meta = val;
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
};

class TeamTaskUpdateTool final : public agent::ITool {
public:
  explicit TeamTaskUpdateTool(std::shared_ptr<agent::TeamService> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_update",
        "Compare-and-set a shared task action using the latest revision from team_task_get or team_task_list.",
        {{"type", "object"},
         {"properties", {
             {"task_id", {{"type", "string"}, {"description", "Shared task id."}}},
             {"expected_revision", {{"type", "integer"}, {"description", "Current task revision used as the CAS precondition."}}},
             {"action", {{"type", "string"},
                         {"enum", nlohmann::json::array({"claim", "release", "edit", "set_dependencies", "complete", "reopen", "reassign", "delete"})},
                         {"description", "Task transition to apply."}}},
             {"subject", {{"type", "string"}, {"description", "Replacement title for edit."}}},
             {"description", {{"type", "string"}, {"description", "Replacement details for edit."}}},
             {"blocked_by", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Complete blocker list for set_dependencies."}}},
             {"write_scopes", {{"type", "array"}, {"items", {{"type", "string"}}},
                               {"description", "Replacement workspace-relative write scopes for edit. Omit to keep current scopes; [] clears them."}}},
             {"owner", {{"type", "string"}, {"description", "Agent name of the root ('lead') or any continuable descendant for root-only reassign; omit to unassign."}}},
         }},
         {"required", nlohmann::json::array({"task_id", "expected_revision", "action"})}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string act = args.value("action", std::string{"update"});
    const std::string tid = args.value("task_id", std::string{});
    std::string title = "更新共享任务";
    if (act == "claim") title = "认领共享任务";
    else if (act == "complete") title = "完成共享任务";
    else if (act == "reassign") title = "分配共享任务";
    else if (act == "release") title = "释放共享任务";
    else if (act == "reopen") title = "重开共享任务";
    else if (act == "delete") title = "删除共享任务";
    return {"generic", std::move(title), tid, {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};
    if (!args.contains("task_id") || !args["task_id"].is_string() ||
        !args.contains("expected_revision") || !args["expected_revision"].is_number_integer() ||
        !args.contains("action") || !args["action"].is_string()) {
      return {"TEAM_INVALID_ARGUMENT: 'task_id', integer 'expected_revision', and 'action' are required", true};
    }

    const int64_t exp_rev = args["expected_revision"].get<int64_t>();
    if (exp_rev < 1) {
      return {"TEAM_INVALID_ARGUMENT: 'expected_revision' must be a positive integer", true};
    }

    agent::UpdateTeamTaskRequest req;
    req.task_id = args["task_id"].get<std::string>();
    req.expected_revision = static_cast<uint64_t>(exp_rev);
    req.action = args["action"].get<std::string>();

    if (args.contains("subject") && !args["subject"].is_null()) {
      if (!args["subject"].is_string()) return {"TEAM_INVALID_ARGUMENT: 'subject' must be a string", true};
      req.subject = args["subject"].get<std::string>();
    }
    if (args.contains("description") && !args["description"].is_null()) {
      if (!args["description"].is_string()) return {"TEAM_INVALID_ARGUMENT: 'description' must be a string", true};
      req.description = args["description"].get<std::string>();
    }
    if (args.contains("owner") && !args["owner"].is_null()) {
      if (!args["owner"].is_string()) return {"TEAM_INVALID_ARGUMENT: 'owner' must be a string", true};
      req.owner = args["owner"].get<std::string>();
    }
    if (args.contains("blocked_by") && !args["blocked_by"].is_null()) {
      if (!args["blocked_by"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' must be an array", true};
      std::vector<std::string> deps;
      for (const auto& d : args["blocked_by"]) {
        if (!d.is_string()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' items must be strings", true};
        deps.push_back(d.get<std::string>());
      }
      req.blocked_by = std::move(deps);
    }
    if (args.contains("write_scopes") && !args["write_scopes"].is_null()) {
      if (!args["write_scopes"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' must be an array", true};
      std::vector<std::string> scopes;
      for (const auto& s : args["write_scopes"]) {
        if (!s.is_string()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' items must be strings", true};
        scopes.push_back(s.get<std::string>());
      }
      req.write_scopes = std::move(scopes);
    }

    auto res = svc_->updateTask(ctx.session_id, req, ctx.stop);
    if (!res) return {res.error().code + ": " + res.error().message, true};

    nlohmann::json val = agent::teamTaskViewToModelJson(res.value());
    agent::ToolResult out;
    out.output = val.dump();
    out.meta = val;
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
};


}  // namespace

void registerAgentTeamTaskTools(PluginContext& ctx,
                                std::shared_ptr<agent::TeamService> svc,
                                std::shared_ptr<agent::AsyncAgentRegistry> reg) {
  ctx.registerTool(std::make_shared<TeamTaskCreateTool>(svc));
  ctx.registerTool(std::make_shared<TeamTaskListTool>(svc, reg));
  ctx.registerTool(std::make_shared<TeamTaskGetTool>(svc));
  ctx.registerTool(std::make_shared<TeamTaskUpdateTool>(svc));
}

}  // namespace dsh::plugin::agent_team_detail
