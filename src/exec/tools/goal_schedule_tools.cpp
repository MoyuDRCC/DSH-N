#include "exec/tools/tool_registrars.h"

#include "agent/goal_state.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace dsh::exec::detail {

namespace {

constexpr const char* kManagementAuthGuidance =
    "Only create or modify scheduled tasks at the user's explicit request; "
    "prior explicit user authorization for the running scheduled task remains valid.";

constexpr const char* kTitleHelp =
    "Task name of at most 120 characters in the user's language: action plus object. "
    "Omit timing, status, ids, and bracketed suffixes.";

constexpr const char* kRRuleHelp =
    "Supported RFC 5545 subset: one DTSTART line, a newline, and one RRULE line. "
    "DTSTART ends in Z for UTC or carries TZID with an IANA time zone; "
    "a fixed offset such as UTC+5 is Etc/GMT-5, with the sign reversed. "
    "DTSTART must name an existing local time. A TZID rule keeps local clock time across daylight-saving changes; "
    "generated nonexistent local times are skipped, and repeated ones occur once, at the earlier instant. "
    "DTSTART may be in the past; delivery starts with the first occurrence after creation. "
    "A one-time delivery is RRULE:FREQ=DAILY;COUNT=1. "
    "No SECONDLY; BYSECOND takes one value. COUNT is at most 1000; use UNTIL for longer rules. "
    "MINUTELY and HOURLY accept no BY parts, so select clock times with DAILY or WEEKLY plus BYHOUR and BYMINUTE. "
    "BYMONTHDAY and ordinal BYDAY require MONTHLY or YEARLY; BYYEARDAY and BYWEEKNO require YEARLY. "
    "Ordinal BYDAY cannot combine with BYWEEKNO. Each FREQ period allows at most 10080 candidates before BYSETPOS, "
    "which accepts at most 31 values. UNTIL is a UTC instant ending in Z. "
    "Example: \"DTSTART;TZID=Asia/Singapore:20260901T080000\\nRRULE:FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1\"";

std::string buildTargetHelp(int new_session_interval_sec) {
  std::string spacing;
  if (new_session_interval_sec > 60) {
    if (new_session_interval_sec % 60 == 0) {
      spacing = ", at most once every " + std::to_string(new_session_interval_sec / 60) + " minutes";
    } else {
      spacing = ", at most once every " + std::to_string(new_session_interval_sec) + " seconds";
    }
  }
  return "this_session delivers to this session; "
         "new_once delivers to the same new session every time, opened at the first delivery; "
         "new opens a different new session for every delivery" +
         spacing +
         ". New sessions use this session's working directory and preset. "
         "With this_session or new_once, a delivery waits until the previous one finishes, and only the latest occurrence "
         "that passed meanwhile is delivered. "
         "Use this_session for reminders and for follow-ups to this conversation; use new_once or new for independent work, "
         "such as a recurring report, and whenever the user asks for a new conversation.";
}

constexpr const char* kGoalGuidance =
    "Use create_goal for multi-round autonomous objectives, update_goal to track met criteria and phase transitions, "
    "and get_goal to inspect the latest revision before optimistic updates. Mark completed only when the objective "
    "is actually achieved.";

nlohmann::json goalRecordOutputSchema() {
  return {
      {"type", "object"},
      {"additionalProperties", false},
      {"properties", {
          {"id", {{"type", "string"}}},
          {"objective", {{"type", "string"}}},
          {"status", {{"type", "string"},
                      {"enum", nlohmann::json::array({"active", "completed", "paused", "blocked", "cancelled"})}}},
          {"criteria", {{"type", "array"},
                        {"items", {{"type", "object"},
                                   {"additionalProperties", false},
                                   {"properties", {
                                       {"id", {{"type", "string"}}},
                                       {"description", {{"type", "string"}}},
                                       {"met", {{"type", "boolean"}}},
                                   }},
                                   {"required", nlohmann::json::array({"id", "description", "met"})}}}}},
          {"roundsUsed", {{"type", "integer"}}},
          {"maxRounds", {{"type", "integer"}}},
          {"revision", {{"type", "integer"}}},
          {"progressNote", {{"type", "string"}}},
      }},
      {"required", nlohmann::json::array({"id", "objective", "status", "criteria", "roundsUsed", "maxRounds", "revision", "progressNote"})},
  };
}

nlohmann::json scheduleItemOutputSchema() {
  return {
      {"type", "object"},
      {"properties", {
          {"id", {{"type", "string"}}},
          {"title", {{"type", "string"}}},
          {"prompt", {{"type", "string"}}},
          {"status", {{"type", "string"}, {"enum", nlohmann::json::array({"active", "paused", "ended"})}}},
          {"scheduledAt", {{"type", "string"}}},
          {"scheduledAtLocal", {{"type", "string"}}},
      }},
      {"required", nlohmann::json::array({"id", "title", "prompt", "status"})},
  };
}

// 会话内 Goal 实时镜像缓存（保证同一步内连续 create_goal -> update_goal 立即可见，同时由会话日志持久化兜底）
class LiveGoalMirror {
public:
  static LiveGoalMirror& shared() {
    static LiveGoalMirror inst;
    return inst;
  }

  std::optional<agent::GoalRecord> get(std::string_view session_id,
                                       const std::shared_ptr<agent::SessionManager>& smgr) {
    if (smgr) {
      if (auto loop = smgr->findLiveSession(session_id)) {
        auto replayed = loop->withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
          return agent::reconstructActiveGoal(evs);
        });
        if (replayed) {
          std::scoped_lock lk(mu_);
          cache_[std::string(session_id)] = *replayed;
          return replayed;
        }
      }
    }
    std::scoped_lock lk(mu_);
    auto it = cache_.find(std::string(session_id));
    if (it != cache_.end()) return it->second;
    return std::nullopt;
  }

  void put(std::string_view session_id, const agent::GoalRecord& g) {
    if (session_id.empty()) return;
    std::scoped_lock lk(mu_);
    cache_[std::string(session_id)] = g;
  }

private:
  std::mutex mu_;
  std::unordered_map<std::string, agent::GoalRecord> cache_;
};

agent::ScheduleTargetSpec resolveToolTargetChoice(std::string_view target_str,
                                                  const agent::ToolExecutionContext& ctx) {
  agent::ScheduleTargetSpec spec;
  if (target_str == "new") {
    spec.kind = "new";
    if (ctx.world) spec.create_cwd = ctx.world->workspaceRoot();
    if (!ctx.preset.empty()) spec.create_preset = ctx.preset;
  } else if (target_str == "new_once") {
    spec.kind = "new_once";
    if (ctx.world) spec.create_cwd = ctx.world->workspaceRoot();
    if (!ctx.preset.empty()) spec.create_preset = ctx.preset;
  } else {
    spec.kind = "session";
    spec.session_id = ctx.session_id;
  }
  return spec;
}

// 提取时间规则字段并严格校验 JSON 类型，避免错误类型被静默忽略
Result<std::optional<nlohmann::json>> extractTimingSpecFromArgs(const nlohmann::json& args) {
  if (args.contains("timing")) {
    if (!args["timing"].is_object()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "timing must be an object.");
    }
    return std::optional<nlohmann::json>(args["timing"]);
  }
  if (args.contains("rrule")) {
    if (!args["rrule"].is_string()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "rrule must be a string.");
    }
    return std::optional<nlohmann::json>(nlohmann::json{{"kind", "rrule"}, {"rrule", args["rrule"].get<std::string>()}});
  }
  if (args.contains("cron")) {
    if (!args["cron"].is_object()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "cron must be an object.");
    }
    return std::optional<nlohmann::json>(nlohmann::json{{"kind", "cron"}, {"cron", args["cron"]}});
  }
  if (args.contains("daily")) {
    if (!args["daily"].is_object()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "daily must be an object.");
    }
    return std::optional<nlohmann::json>(nlohmann::json{{"kind", "daily"}, {"daily", args["daily"]}});
  }
  if (args.contains("weekly")) {
    if (!args["weekly"].is_object()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "weekly must be an object.");
    }
    return std::optional<nlohmann::json>(nlohmann::json{{"kind", "weekly"}, {"weekly", args["weekly"]}});
  }
  if (args.contains("at")) {
    return std::optional<nlohmann::json>(nlohmann::json{{"kind", "at"}, {"at", args["at"]}});
  }
  if (args.contains("every_seconds")) {
    if (!args["every_seconds"].is_number_integer()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "every_seconds must be an integer.");
    }
    return std::optional<nlohmann::json>(
        nlohmann::json{{"kind", "every"}, {"every_seconds", args["every_seconds"].get<int64_t>()}});
  }
  if (args.contains("after_seconds")) {
    if (!args["after_seconds"].is_number_integer()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "after_seconds must be an integer.");
    }
    return std::optional<nlohmann::json>(
        nlohmann::json{{"kind", "after"}, {"after_seconds", args["after_seconds"].get<int64_t>()}});
  }
  if (args.contains("interval_seconds")) {
    if (!args["interval_seconds"].is_number_integer()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "interval_seconds must be an integer.");
    }
    if (args.contains("recurring") && !args["recurring"].is_boolean()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "recurring must be a boolean.");
    }
    const int64_t sec = args["interval_seconds"].get<int64_t>();
    const bool recur = args.contains("recurring") ? args["recurring"].get<bool>() : false;
    return std::optional<nlohmann::json>(
        recur ? nlohmann::json{{"kind", "every"}, {"every_seconds", std::max<int64_t>(60, sec)}}
              : nlohmann::json{{"kind", "after"}, {"after_seconds", sec}});
  }
  return std::optional<nlohmann::json>(std::nullopt);
}

// 类型安全的 JSON 字段提取（防止 LLM 传错类型引发未捕获 type_error 或整数溢出）
std::string safeJsonString(const nlohmann::json& obj, const char* key, std::string_view fallback = {}) {
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return std::string(fallback);
  return obj[key].get<std::string>();
}

bool safeJsonStrictInt(const nlohmann::json& obj, const char* key, int& out) {
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_number_integer()) return false;
  const int64_t v = obj[key].get<int64_t>();
  if (v < static_cast<int64_t>(std::numeric_limits<int>::min()) ||
      v > static_cast<int64_t>(std::numeric_limits<int>::max())) {
    return false;
  }
  out = static_cast<int>(v);
  return true;
}

agent::ToolResult makeScheduleErrorResult(std::string_view code, std::string_view message) {
  nlohmann::json err = {{"code", std::string(code)}, {"message", std::string(message)}};
  return {err.dump(), true, err};
}

// ---- 定时调度工具组 (schedule_create / schedule_list / schedule_view / schedule_edit) ----

class ScheduleCreateTool final : public agent::ITool {
public:
  explicit ScheduleCreateTool(std::shared_ptr<agent::ScheduleService> svc) : svc_(std::move(svc)) {}
  llm::ToolSchema schema() const override {
    const int new_sec = svc_ ? svc_->deliveryLimits().new_session_interval_sec : 60;
    return {
        "schedule_create",
        "Create a scheduled task. At each occurrence of rrule, prompt is delivered to the target session "
        "as a scheduled message from the user. The result includes the task id and the next occurrence as scheduledAt in UTC "
        "and scheduledAtLocal in the zone of rrule. "
        "After downtime, only the latest missed occurrence is delivered. Delivery can repeat after a crash.",
        {{"type", "object"},
         {"properties", {
             {"title", {{"type", "string"}, {"description", kTitleHelp}}},
             {"prompt", {{"type", "string"}, {"description", "Instruction delivered at each occurrence."}}},
             {"rrule", {{"type", "string"}, {"description", kRRuleHelp}}},
             {"target", {{"type", "string"},
                         {"enum", nlohmann::json::array({"this_session", "new_once", "new"})},
                         {"description", buildTargetHelp(new_sec)}}},
         }},
         {"required", nlohmann::json::array({"title", "prompt", "rrule", "target"})}},
    };
  }
  nlohmann::json outputSchema() const override { return scheduleItemOutputSchema(); }
  bool isMutating() const noexcept override { return true; }
  std::string promptGuidance() const override { return kManagementAuthGuidance; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return svc_ != nullptr && act.delegation_depth == 0;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return makeScheduleErrorResult("internal_error", "ScheduleService unavailable");
    if (ctx.delegation_depth > 0) {
      return makeScheduleErrorResult("subagent_session", "A delegated subagent cannot use scheduled tasks.");
    }
    const std::string prompt = safeJsonString(args, "prompt");
    const std::string title = safeJsonString(args, "title");
    if (args.contains("title") && !args["title"].is_string()) {
      return makeScheduleErrorResult("invalid_title", "title must be a string.");
    }
    if (args.contains("prompt") && !args["prompt"].is_string()) {
      return makeScheduleErrorResult("invalid_prompt", "prompt must be a string.");
    }
    auto tspec_res = extractTimingSpecFromArgs(args);
    if (!tspec_res) {
      return makeScheduleErrorResult(tspec_res.error().code, tspec_res.error().message);
    }
    if (!tspec_res.value().has_value()) {
      return makeScheduleErrorResult("invalid_rule",
                                     "Provide `rrule` or `timing` selector when creating a schedule.");
    }
    if (!args.contains("target") || !args["target"].is_string()) {
      return makeScheduleErrorResult("invalid_rule", "target must be `this_session`, `new_once`, or `new`.");
    }
    const std::string target_choice = args["target"].get<std::string>();
    if (target_choice != "this_session" && target_choice != "new_once" && target_choice != "new") {
      return makeScheduleErrorResult("invalid_rule", "target must be `this_session`, `new_once`, or `new`.");
    }

    auto res = svc_->createTyped(
        title, prompt, *tspec_res.value(), resolveToolTargetChoice(target_choice, ctx), ctx.session_id);
    if (!res) {
      return makeScheduleErrorResult(res.error().code, res.error().message);
    }
    const nlohmann::json mv = res.value().toModelViewJson();
    agent::ToolResult tr{mv.dump(), false, mv};
    if (ctx.for_program) tr.program_value = mv;
    return tr;
  }

private:
  std::shared_ptr<agent::ScheduleService> svc_;
};

class ScheduleListTool final : public agent::ITool {
public:
  explicit ScheduleListTool(std::shared_ptr<agent::ScheduleService> svc) : svc_(std::move(svc)) {}
  llm::ToolSchema schema() const override {
    return {
        "schedule_list",
        "List scheduled tasks across the host. Active tasks come first, ordered by scheduledAt.",
        {{"type", "object"},
         {"properties", {
             {"active", {{"type", "boolean"},
                         {"description", "true for active tasks only; false for paused/ended only; omit for all."}}},
             {"limit", {{"type", "integer"}, {"description", "Page size from 1 to 500 (default 100)."}}},
             {"offset", {{"type", "integer"}, {"description", "Number of tasks to skip (default 0)."}}},
         }}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"items", {{"type", "array"}, {"items", scheduleItemOutputSchema()}}},
            {"shown", {{"type", "integer"}}},
            {"total", {{"type", "integer"}}},
            {"limit", {{"type", "integer"}}},
            {"offset", {{"type", "integer"}}},
        }},
        {"required", nlohmann::json::array({"items", "shown", "total", "limit", "offset"})},
    };
  }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return svc_ != nullptr && act.delegation_depth == 0;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return makeScheduleErrorResult("internal_error", "ScheduleService unavailable");
    if (ctx.delegation_depth > 0) {
      return makeScheduleErrorResult("subagent_session", "A delegated subagent cannot use scheduled tasks.");
    }
    std::optional<bool> active_opt;
    if (args.contains("active")) {
      if (!args["active"].is_boolean()) {
        return makeScheduleErrorResult("invalid_rule", "active must be a boolean.");
      }
      active_opt = args["active"].get<bool>();
    }
    int limit = 100;
    if (args.contains("limit")) {
      if (!safeJsonStrictInt(args, "limit", limit) || limit < 1 || limit > 500) {
        return makeScheduleErrorResult("invalid_rule", "limit must be an integer 1..500.");
      }
    }
    int offset = 0;
    if (args.contains("offset")) {
      if (!safeJsonStrictInt(args, "offset", offset) || offset < 0) {
        return makeScheduleErrorResult("invalid_rule", "offset must be a non-negative integer.");
      }
    }

    const auto all = svc_->list(active_opt);
    nlohmann::json items = nlohmann::json::array();
    const size_t start = std::min<size_t>(static_cast<size_t>(offset), all.size());
    const size_t end = std::min<size_t>(start + static_cast<size_t>(limit), all.size());
    for (size_t i = start; i < end; ++i) {
      items.push_back(all[i].toModelViewJson());
    }
    nlohmann::json page = {
        {"items", std::move(items)},
        {"shown", static_cast<int>(end - start)},
        {"total", static_cast<int>(all.size())},
        {"limit", limit},
        {"offset", offset},
    };
    agent::ToolResult tr{page.dump(), false, page};
    if (ctx.for_program) tr.program_value = std::move(page);
    return tr;
  }

private:
  std::shared_ptr<agent::ScheduleService> svc_;
};

class ScheduleViewTool final : public agent::ITool {
public:
  explicit ScheduleViewTool(std::shared_ptr<agent::ScheduleService> svc) : svc_(std::move(svc)) {}
  llm::ToolSchema schema() const override {
    return {
        "schedule_view",
        "View one scheduled task by id.",
        {{"type", "object"},
         {"properties", {{"id", {{"type", "string"}, {"description", "Task id."}}}}},
         {"required", nlohmann::json::array({"id"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    nlohmann::json not_found = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"id", {{"type", "string"}}}, {"code", {{"const", "schedule_not_found"}}}}},
        {"required", nlohmann::json::array({"id", "code"})},
    };
    return {{"oneOf", nlohmann::json::array({scheduleItemOutputSchema(), std::move(not_found)})}};
  }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return svc_ != nullptr && act.delegation_depth == 0;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return makeScheduleErrorResult("internal_error", "ScheduleService unavailable");
    if (ctx.delegation_depth > 0) {
      return makeScheduleErrorResult("subagent_session", "A delegated subagent cannot use scheduled tasks.");
    }
    const std::string id = safeJsonString(args, "id");
    auto v = svc_->view(id);
    if (!v) {
      nlohmann::json nf = {{"id", id}, {"code", "schedule_not_found"}};
      agent::ToolResult tr{nf.dump(), false, nf};
      if (ctx.for_program) tr.program_value = std::move(nf);
      return tr;
    }
    const nlohmann::json mv = v->toModelViewJson();
    agent::ToolResult tr{mv.dump(), false, mv};
    if (ctx.for_program) tr.program_value = mv;
    return tr;
  }

private:
  std::shared_ptr<agent::ScheduleService> svc_;
};

class ScheduleEditTool final : public agent::ITool {
public:
  explicit ScheduleEditTool(std::shared_ptr<agent::ScheduleService> svc) : svc_(std::move(svc)) {}
  llm::ToolSchema schema() const override {
    return {
        "schedule_edit",
        "Update, pause, resume, or delete one scheduled task by id.",
        {{"type", "object"},
         {"properties", {
             {"id", {{"type", "string"}, {"description", "Task id."}}},
             {"action", {{"type", "string"},
                         {"enum", nlohmann::json::array({"update", "delete"})},
                         {"description", "`update` applies provided fields; `delete` removes the task."}}},
             {"title", {{"type", "string"}, {"description", kTitleHelp}}},
             {"prompt", {{"type", "string"}, {"description", "New instruction delivered at each occurrence."}}},
             {"rrule", {{"type", "string"}, {"description", "New recurrence in the schedule_create rrule format."}}},
             {"target", {{"type", "string"}, {"enum", nlohmann::json::array({"this_session", "new_once", "new"})}}},
             {"active", {{"type", "boolean"}, {"description", "false pauses the task; true resumes only if its timing has a future occurrence."}}},
             {"expectedUpdatedAt", {{"type", "string"},
                                    {"description", "updatedAt from the latest result that returned this task; if changed, returns schedule_conflict."}}},
         }},
         {"required", nlohmann::json::array({"id", "action"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    nlohmann::json deleted_arm = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"id", {{"type", "string"}}}, {"deleted", {{"const", true}}}}},
        {"required", nlohmann::json::array({"id", "deleted"})},
    };
    nlohmann::json code_arm = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"id", {{"type", "string"}}}, {"code", {{"type", "string"}}}}},
        {"required", nlohmann::json::array({"id", "code"})},
    };
    return {{"oneOf", nlohmann::json::array({scheduleItemOutputSchema(), std::move(deleted_arm), std::move(code_arm)})}};
  }
  bool isMutating() const noexcept override { return true; }
  std::string promptGuidance() const override { return kManagementAuthGuidance; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return svc_ != nullptr && act.delegation_depth == 0;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return makeScheduleErrorResult("internal_error", "ScheduleService unavailable");
    if (ctx.delegation_depth > 0) {
      return makeScheduleErrorResult("subagent_session", "A delegated subagent cannot use scheduled tasks.");
    }
    const std::string id = safeJsonString(args, "id");
    const std::string action = safeJsonString(args, "action");
    if (id.empty()) return makeScheduleErrorResult("invalid_selector", "id must be a non-empty string.");

    agent::ScheduleService::EditPatch patch;
    if (args.contains("expectedUpdatedAt")) {
      if (!args["expectedUpdatedAt"].is_string()) {
        return makeScheduleErrorResult("invalid_selector", "expectedUpdatedAt must be a string.");
      }
      patch.expected_updated_at = args["expectedUpdatedAt"].get<std::string>();
    }

    if (action == "delete") {
      static constexpr const char* kForbiddenDeleteKeys[] = {
          "title", "prompt", "rrule", "timing", "target", "active", "paused",
          "at", "cron", "daily", "weekly", "every_seconds", "after_seconds",
          "interval_seconds", "recurring",
      };
      for (const char* k : kForbiddenDeleteKeys) {
        if (args.contains(k)) {
          return makeScheduleErrorResult("invalid_selector",
                                         "delete accepts only id, action, and expectedUpdatedAt.");
        }
      }
      patch.remove = true;
    } else if (action == "update") {
      bool has_field = false;
      if (args.contains("title")) {
        if (!args["title"].is_string()) return makeScheduleErrorResult("invalid_title", "title must be a string.");
        patch.title = args["title"].get<std::string>();
        has_field = true;
      }
      if (args.contains("prompt")) {
        if (!args["prompt"].is_string()) return makeScheduleErrorResult("invalid_prompt", "prompt must be a string.");
        patch.prompt = args["prompt"].get<std::string>();
        has_field = true;
      }
      auto tspec_res = extractTimingSpecFromArgs(args);
      if (!tspec_res) {
        return makeScheduleErrorResult(tspec_res.error().code, tspec_res.error().message);
      }
      if (tspec_res.value().has_value()) {
        patch.timing_spec = std::move(*tspec_res.value());
        has_field = true;
      }
      if (args.contains("target")) {
        const std::string tc = safeJsonString(args, "target");
        if (tc != "this_session" && tc != "new_once" && tc != "new") {
          return makeScheduleErrorResult("invalid_rule", "target must be `this_session`, `new_once`, or `new`.");
        }
        patch.target = resolveToolTargetChoice(tc, ctx);
        has_field = true;
      }
      if (args.contains("active")) {
        if (!args["active"].is_boolean()) return makeScheduleErrorResult("invalid_selector", "active must be a boolean.");
        patch.paused = !args["active"].get<bool>();
        has_field = true;
      } else if (args.contains("paused")) {
        if (!args["paused"].is_boolean()) return makeScheduleErrorResult("invalid_selector", "paused must be a boolean.");
        patch.paused = args["paused"].get<bool>();
        has_field = true;
      }
      if (!has_field) {
        return makeScheduleErrorResult(
            "invalid_selector",
            "update requires at least one of title, prompt, rrule, timing, target, or active.");
      }
    } else {
      return makeScheduleErrorResult("invalid_selector", "action must be `update` or `delete`.");
    }

    auto res = svc_->edit(id, patch, ctx.session_id);
    if (!res) {
      if (res.error().code == "schedule_not_found" || res.error().code == "schedule_conflict") {
        nlohmann::json non_mut = {{"id", id}, {"code", res.error().code}};
        agent::ToolResult tr{non_mut.dump(), false, non_mut};
        if (ctx.for_program) tr.program_value = std::move(non_mut);
        return tr;
      }
      return makeScheduleErrorResult(res.error().code, res.error().message);
    }
    if (!res.value().has_value()) {
      nlohmann::json del = {{"id", id}, {"deleted", true}};
      agent::ToolResult tr{del.dump(), false, del};
      if (ctx.for_program) tr.program_value = std::move(del);
      return tr;
    }
    const nlohmann::json mv = res.value()->toModelViewJson();
    agent::ToolResult tr{mv.dump(), false, mv};
    if (ctx.for_program) tr.program_value = mv;
    return tr;
  }

private:
  std::shared_ptr<agent::ScheduleService> svc_;
};

// ---- 自主目标工具组 (get_goal / create_goal / update_goal) ----

class GetGoalTool final : public agent::ITool {
public:
  explicit GetGoalTool(std::shared_ptr<agent::SessionManager> smgr) : smgr_(std::move(smgr)) {}
  llm::ToolSchema schema() const override {
    return {
        "get_goal",
        "Inspect the current autonomous goal and acceptance criteria for this session.",
        {{"type", "object"}, {"properties", nlohmann::json::object()}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"goal", {{"oneOf", nlohmann::json::array({nlohmann::json{{"type", "null"}}, goalRecordOutputSchema()})}}},
        }},
        {"required", nlohmann::json::array({"goal"})},
    };
  }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth == 0;
  }
  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    auto g = LiveGoalMirror::shared().get(ctx.session_id, smgr_.lock());
    if (!g) {
      agent::ToolResult tr{"(no active goal in this session)", false};
      if (ctx.for_program) tr.program_value = nlohmann::json{{"goal", nullptr}};
      return tr;
    }
    const nlohmann::json gj = g->toJson();
    agent::ToolResult tr{gj.dump(2), false, gj};
    if (ctx.for_program) tr.program_value = nlohmann::json{{"goal", gj}};
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
};

class CreateGoalTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    return {
        "create_goal",
        "Create a multi-round autonomous goal with explicit acceptance criteria (automatically driven across turns until completed).",
        {{"type", "object"},
         {"properties", {
             {"objective", {{"type", "string"}, {"description", "Clear end-state objective."}}},
             {"criteria", {{"type", "array"}, {"items", {{"type", "string"}}}}},
             {"max_rounds", {{"type", "integer"}, {"description", "Max autonomous continuation rounds (default 12)."}}},
         }},
         {"required", nlohmann::json::array({"objective"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"goal", goalRecordOutputSchema()}}},
        {"required", nlohmann::json::array({"goal"})},
    };
  }
  std::string promptGuidance() const override { return kGoalGuidance; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth == 0;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const int64_t ts_ms = nowEpochMs();
    if (auto prev = LiveGoalMirror::shared().get(ctx.session_id, nullptr);
        prev.has_value() && prev->status != "completed" && prev->status != "complete" &&
        prev->status != "cancelled" && ctx.emit_session_event) {
      agent::GoalRecord clearing = *prev;
      ++clearing.revision;
      ctx.emit_session_event("goal/change", agent::buildGoalClearData(clearing, ts_ms));
    }
    agent::GoalRecord g;
    g.id = "goal-" + crypto::randomUuidV4().substr(0, 8);
    g.objective = args.value("objective", std::string{});
    while (!g.objective.empty() && (g.objective.front() == ' ' || g.objective.front() == '\t' || g.objective.front() == '\r' || g.objective.front() == '\n')) {
      g.objective.erase(g.objective.begin());
    }
    while (!g.objective.empty() && (g.objective.back() == ' ' || g.objective.back() == '\t' || g.objective.back() == '\r' || g.objective.back() == '\n')) {
      g.objective.pop_back();
    }
    if (g.objective.empty()) return {"'objective' cannot be empty", true};
    g.status = "active";
    g.max_rounds = std::clamp(args.value("max_rounds", 12), 1, 50);
    g.revision = 1;
    g.rounds_used = 0;
    g.created_at_ms = ts_ms;
    g.updated_at_ms = ts_ms;
    if (args.contains("criteria") && args["criteria"].is_array()) {
      int idx = 1;
      for (const auto& item : args["criteria"]) {
        if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
          g.criteria.push_back({"c" + std::to_string(idx++), item.get<std::string>(), false});
        } else if (item.is_object()) {
          g.criteria.push_back({
              item.value("id", "c" + std::to_string(idx++)),
              item.value("description", item.value("text", std::string{})),
              item.value("met", false),
          });
        }
      }
    }
    LiveGoalMirror::shared().put(ctx.session_id, g);
    const nlohmann::json gj = g.toJson();
    if (ctx.emit_session_event) {
      ctx.emit_session_event("goal/change", agent::buildGoalChangeSnapshotData("create", g, ts_ms));
    }
    agent::ToolResult tr{
        "Created active goal `" + g.id + "` with " + std::to_string(g.criteria.size()) +
            " criterion/criteria (max_rounds=" + std::to_string(g.max_rounds) + ").",
        false, gj};
    if (ctx.for_program) tr.program_value = nlohmann::json{{"goal", gj}};
    return tr;
  }
};

class UpdateGoalTool final : public agent::ITool {
public:
  explicit UpdateGoalTool(std::shared_ptr<agent::SessionManager> smgr) : smgr_(std::move(smgr)) {}
  llm::ToolSchema schema() const override {
    return {
        "update_goal",
        "Mark goal acceptance criteria as met, record progress notes, or mark the goal completed/paused (supports optional optimistic CAS via expected_revision).",
        {{"type", "object"},
         {"properties", {
             {"status", {{"type", "string"}, {"enum", nlohmann::json::array({"active", "completed", "paused", "cancelled"})}}},
             {"met_criteria_ids", {{"type", "array"}, {"items", {{"type", "string"}}}}},
             {"progress_note", {{"type", "string"}}},
             {"expected_revision", {{"type", "integer"}, {"description", "Optional optimistic CAS revision check."}}},
         }}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {{"goal", goalRecordOutputSchema()}}},
        {"required", nlohmann::json::array({"goal"})},
    };
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth == 0;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto existing = LiveGoalMirror::shared().get(ctx.session_id, smgr_.lock());
    if (!existing) return {"No active goal found in this session; call `create_goal` first.", true};
    auto g = *existing;
    if (args.contains("expected_revision") && args["expected_revision"].is_number_integer()) {
      const int exp_rev = args["expected_revision"].get<int>();
      if (exp_rev != g.revision) {
        return {"GOAL_REVISION_CONFLICT: expected_revision=" + std::to_string(exp_rev) +
                    " does not match current revision=" + std::to_string(g.revision) +
                    ". Call `get_goal` to inspect latest state.",
                true};
      }
    }
    const std::string prev_status = g.status;
    const int64_t ts_ms = std::max(g.updated_at_ms, nowEpochMs());
    ++g.revision;
    g.updated_at_ms = ts_ms;
    if (g.created_at_ms <= 0) g.created_at_ms = ts_ms;
    if (args.contains("met_criteria_ids") && args["met_criteria_ids"].is_array()) {
      for (const auto& cid : args["met_criteria_ids"]) {
        if (!cid.is_string()) continue;
        for (auto& c : g.criteria) {
          if (c.id == cid.get_ref<const std::string&>()) c.met = true;
        }
      }
    }
    if (args.contains("progress_note") && args["progress_note"].is_string()) {
      g.progress_note = args["progress_note"].get<std::string>();
    }
    if (args.contains("status") && args["status"].is_string()) {
      g.status = args["status"].get<std::string>();
      if (g.status == "completed") {
        for (auto& c : g.criteria) c.met = true;
      }
    }
    LiveGoalMirror::shared().put(ctx.session_id, g);
    const nlohmann::json gj = g.toJson();
    if (ctx.emit_session_event) {
      if (g.status == "cancelled") {
        ctx.emit_session_event("goal/change", agent::buildGoalClearData(g, ts_ms));
      } else {
        std::string op = "edit";
        if (g.status == "completed" && prev_status != "completed") op = "complete";
        else if (g.status == "paused" && prev_status == "active") op = "pause";
        else if (g.status == "active" && (prev_status == "paused" || prev_status == "blocked")) op = "resume";
        else if (g.status == "blocked" && prev_status == "active") op = "block";
        ctx.emit_session_event("goal/change", agent::buildGoalChangeSnapshotData(op, g, ts_ms));
      }
    }
    agent::ToolResult tr{
        "Updated goal `" + g.id + "` (status=" + g.status + ", revision=" + std::to_string(g.revision) + ").",
        false, gj};
    if (ctx.for_program) tr.program_value = nlohmann::json{{"goal", gj}};
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
};

}  // namespace

void registerGoalAndScheduleTools(agent::ToolRegistry& registry, const BuiltinToolDeps& deps) {
  if (deps.schedule_service) {
    registry.registerTool(std::make_shared<ScheduleCreateTool>(deps.schedule_service));
    registry.registerTool(std::make_shared<ScheduleListTool>(deps.schedule_service));
    registry.registerTool(std::make_shared<ScheduleViewTool>(deps.schedule_service));
    registry.registerTool(std::make_shared<ScheduleEditTool>(deps.schedule_service));
  }
  registry.registerTool(std::make_shared<GetGoalTool>(deps.session_manager));
  registry.registerTool(std::make_shared<CreateGoalTool>());
  registry.registerTool(std::make_shared<UpdateGoalTool>(deps.session_manager));
}

}  // namespace dsh::exec::detail
