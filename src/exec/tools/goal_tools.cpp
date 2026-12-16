#include "exec/tools/tool_registrars.h"

#include "agent/goal_state.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec::detail {

namespace {

constexpr const char* kGoalGuidance =
    "Use create_goal only during a direct top-level human request for multi-round autonomous objectives "
    "(it may infer goal intent in any language; do not use it for single-turn work or inside autonomous goal rounds). "
    "Use get_goal to read the latest goal_id and revision required by update_goal. "
    "update_goal actions edit, pause, and resume require a direct human turn; complete and blocked are also allowed "
    "during autonomous goal continuation rounds. After session resume or fork, an active goal is disarmed: when the user "
    "asks to continue, use update_goal action resume to rearm it. "
    "Mark complete only when the objective and acceptance criteria are genuinely achieved and verified. "
    "Mark blocked only after the same concrete blocking condition persists for at least 3 consecutive autonomous goal rounds, "
    "and explain that condition in blocked_reason; difficulty, uncertainty, or remaining work is not blocked.";

nlohmann::json goalRecordOutputSchema() {
  using J = nlohmann::json;
  J crit_item = {
      {"type", "object"},
      {"additionalProperties", false},
      {"properties", {{"id", {{"type", "string"}}}, {"description", {{"type", "string"}}}, {"met", {{"type", "boolean"}}}}},
      {"required", J::array({"id", "description", "met"})},
  };
  J blocked_obj = {
      {"type", "object"},
      {"additionalProperties", false},
      {"properties", {{"code", {{"type", "string"}}}, {"message", {{"type", "string"}}}}},
      {"required", J::array({"code", "message"})},
  };
  return {
      {"type", "object"},
      {"additionalProperties", false},
      {"properties", {
          {"id", {{"type", "string"}}},
          {"objective", {{"type", "string"}}},
          {"status", {{"type", "string"}, {"enum", J::array({"active", "completed", "paused", "blocked", "cancelled"})}}},
          {"criteria", {{"type", "array"}, {"items", std::move(crit_item)}}},
          {"roundsUsed", {{"type", "integer"}}},
          {"maxRounds", {{"type", "integer"}}},
          {"revision", {{"type", "integer"}}},
          {"progressNote", {{"type", "string"}}},
          {"blockedReason", std::move(blocked_obj)},
      }},
      {"required", J::array({"id", "objective", "status", "criteria", "roundsUsed", "maxRounds", "revision", "progressNote"})},
  };
}

std::string trimGoalText(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

std::string safeJsonString(const nlohmann::json& obj, const char* key, std::string_view fallback = {}) {
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return std::string(fallback);
  return obj[key].get<std::string>();
}

bool safeJsonStrictInt(const nlohmann::json& obj, const char* key, int& out) {
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_number_integer()) return false;
  const int64_t v = obj[key].get<int64_t>();
  if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return false;
  out = static_cast<int>(v);
  return true;
}

std::vector<agent::GoalCriterion> parseGoalCriteriaArg(const nlohmann::json& arr) {
  std::vector<agent::GoalCriterion> out;
  if (!arr.is_array()) return out;
  int idx = 1;
  for (const auto& item : arr) {
    if (item.is_string()) {
      const std::string desc = trimGoalText(item.get_ref<const std::string&>());
      if (!desc.empty()) out.push_back({"c" + std::to_string(idx++), desc, false});
    } else if (item.is_object()) {
      const std::string desc = trimGoalText(item.value("description", item.value("text", std::string{})));
      if (!desc.empty()) {
        out.push_back({item.value("id", "c" + std::to_string(idx++)), desc, item.value("met", false)});
      }
    }
  }
  return out;
}

compat::SessionEvent makeGoalCriteriaEvent(const agent::GoalRecord& goal, int64_t ts_ms) {
  compat::SessionEvent ev;
  ev.type = std::string(agent::kGoalCriteriaEventType);
  ev.time_ms = ts_ms;
  ev.data = agent::buildGoalCriteriaEventData(goal, ts_ms);
  ev.ignorable = true;
  return ev;
}

bool isUnfinishedGoal(const std::optional<agent::GoalRecord>& g) noexcept {
  return g.has_value() && g->status != "completed" && g->status != "complete" && g->status != "cancelled";
}

// 直接从活跃 AgentLoop 或会话日志重建当前 Goal 状态（无额外全局缓存表）
std::optional<agent::GoalRecord> readCurrentSessionGoal(
    std::string_view session_id,
    const std::shared_ptr<agent::SessionManager>& smgr) {
  if (!smgr || session_id.empty()) return std::nullopt;
  if (auto loop = smgr->findLiveSession(session_id)) {
    return loop->withEventsRead([](const auto& evs) { return agent::reconstructActiveGoal(evs); });
  }
  return agent::reconstructActiveGoal(smgr->readKnownSessionEvents(session_id));
}

bool applyMetCriteriaIds(agent::GoalRecord& goal, const std::vector<std::string>& met_ids) {
  bool changed = false;
  for (const auto& cid : met_ids) {
    for (auto& c : goal.criteria) {
      if (c.id == cid && !c.met) {
        c.met = true;
        changed = true;
      }
    }
  }
  return changed;
}

// 规范 update_goal 参数集合（严格遵循单一原版 Schema）
struct UpdateGoalInput {
  std::string goal_id;
  int revision = 0;
  std::string action;
  std::optional<std::string> objective;
  std::optional<int> max_goal_rounds;
  std::optional<std::vector<agent::GoalCriterion>> criteria;
  std::vector<std::string> met_criteria_ids;
  std::optional<std::string> progress_note;
  std::string blocked_reason;
};

// 解析并校验 update_goal 入参及轮次权限门禁；失败返回非空错误描述
std::string parseAndAuthorizeUpdateGoal(const nlohmann::json& args,
                                        const agent::ToolExecutionContext& ctx,
                                        const std::shared_ptr<agent::SessionManager>& smgr,
                                        UpdateGoalInput& out) {
  out.goal_id = trimGoalText(safeJsonString(args, "goal_id"));
  if (out.goal_id.empty() || !safeJsonStrictInt(args, "revision", out.revision) || out.revision < 1) {
    auto cur_hint = readCurrentSessionGoal(ctx.session_id, smgr);
    std::string hint = cur_hint ? (" Current goal_id=`" + cur_hint->id + "`, revision=" + std::to_string(cur_hint->revision) + ".")
                                : " Call `get_goal` first to inspect current state.";
    return "GOAL_CAS_REQUIRED: `goal_id` (non-empty string) and `revision` (positive integer) are required." + hint;
  }

  if (!args.contains("action") || !args["action"].is_string()) {
    return "'action' is required and must be one of: edit, pause, resume, complete, blocked.";
  }
  out.action = args["action"].get<std::string>();
  if (out.action != "edit" && out.action != "pause" && out.action != "resume" &&
      out.action != "complete" && out.action != "blocked") {
    return "Invalid action '" + out.action + "'. Must be one of: edit, pause, resume, complete, blocked.";
  }

  if (args.contains("objective")) {
    if (!args["objective"].is_string()) return "'objective' must be a string.";
    std::string obj = trimGoalText(args["objective"].get_ref<const std::string&>());
    if (obj.empty()) return "'objective' cannot be empty.";
    out.objective = std::move(obj);
  }
  if (args.contains("max_goal_rounds")) {
    int mr = 0;
    if (!safeJsonStrictInt(args, "max_goal_rounds", mr) || mr < 1) {
      return "'max_goal_rounds' must be a positive integer (>= 1).";
    }
    out.max_goal_rounds = mr;
  }
  if (args.contains("criteria")) {
    if (!args["criteria"].is_array()) return "'criteria' must be an array.";
    out.criteria = parseGoalCriteriaArg(args["criteria"]);
  }
  if (args.contains("met_criteria_ids")) {
    if (!args["met_criteria_ids"].is_array()) return "'met_criteria_ids' must be an array of strings.";
    for (const auto& cid : args["met_criteria_ids"]) {
      if (cid.is_string()) out.met_criteria_ids.push_back(cid.get<std::string>());
    }
  }
  if (args.contains("progress_note")) {
    if (!args["progress_note"].is_string()) return "'progress_note' must be a string.";
    out.progress_note = args["progress_note"].get<std::string>();
  }
  if (args.contains("blocked_reason")) {
    if (!args["blocked_reason"].is_string()) return "'blocked_reason' must be a string.";
    out.blocked_reason = trimGoalText(args["blocked_reason"].get_ref<const std::string&>());
  }

  // 权威门禁：edit/pause/resume 仅允许直接人类轮次；自主续航轮次上报 blocked 需满足至少 3 轮阈值
  if ((out.action == "edit" || out.action == "pause" || out.action == "resume") && !ctx.is_direct_human_turn) {
    return "GOAL_TOOL_FORBIDDEN: action `" + out.action +
           "` is only allowed during a direct human turn, not during autonomous goal continuation rounds.";
  }
  if (out.action == "blocked") {
    if (out.blocked_reason.empty()) {
      return "GOAL_TOOL_INVALID_UPDATE: `blocked_reason` must be a non-empty explanation when action is `blocked`.";
    }
    if (!ctx.is_direct_human_turn && ctx.consecutive_goal_rounds < agent::kMinBlockedConsecutiveRounds) {
      return "GOAL_TOOL_BLOCK_THRESHOLD: Cannot mark goal blocked after only " +
             std::to_string(ctx.consecutive_goal_rounds) + " consecutive goal round(s); at least " +
             std::to_string(agent::kMinBlockedConsecutiveRounds) +
             " consecutive goal rounds are required. Continue advancing the objective or try alternative approaches instead of stopping early.";
    }
  }
  return {};
}

// 在锁内对当前 Goal 执行 CAS 校验、状态机跃迁并构造待落盘事件批次
std::vector<compat::SessionEvent> buildGoalUpdateBatch(const std::optional<agent::GoalRecord>& cur,
                                                       const UpdateGoalInput& input,
                                                       std::string& err_msg,
                                                       std::optional<agent::GoalRecord>& updated) {
  if (!cur.has_value()) {
    err_msg = "No active goal found in this session; call `create_goal` first.";
    return {};
  }
  if (cur->id != input.goal_id || cur->revision != input.revision) {
    err_msg = "GOAL_REVISION_CONFLICT: provided goal_id=`" + input.goal_id +
              "`, revision=" + std::to_string(input.revision) +
              " does not match current goal_id=`" + cur->id +
              "`, revision=" + std::to_string(cur->revision) +
              ". Call `get_goal` to inspect latest state.";
    return {};
  }

  const std::string& act = input.action;
  if (act == "pause" && cur->status != "active") {
    err_msg = "GOAL_INVALID_TRANSITION: Cannot pause goal from status `" + cur->status + "` (must be `active`).";
    return {};
  }
  if (act == "resume") {
    if (cur->status != "active" && cur->status != "paused" && cur->status != "blocked") {
      err_msg = "GOAL_INVALID_TRANSITION: Cannot resume goal from status `" + cur->status + "`.";
      return {};
    }
    if (cur->rounds_used >= cur->max_rounds) {
      err_msg = "GOAL_ROUND_LIMIT: Goal has exhausted its round budget (" +
                std::to_string(cur->rounds_used) + "/" + std::to_string(cur->max_rounds) +
                "). Increase `max_goal_rounds` via action `edit` before resuming.";
      return {};
    }
  }
  if (act == "complete" && (cur->status == "completed" || cur->status == "complete")) {
    err_msg = "GOAL_INVALID_TRANSITION: Goal is already completed.";
    return {};
  }
  if (act == "blocked" && cur->status != "active") {
    err_msg = "GOAL_INVALID_TRANSITION: Cannot mark goal blocked from status `" + cur->status + "` (must be `active`).";
    return {};
  }
  if (act == "edit" && !input.objective.has_value() && !input.max_goal_rounds.has_value() &&
      !input.criteria.has_value() && input.met_criteria_ids.empty() && !input.progress_note.has_value()) {
    err_msg = "GOAL_EMPTY_EDIT: action `edit` requires at least one field to update "
              "(`objective`, `max_goal_rounds`, `criteria`, `met_criteria_ids`, or `progress_note`).";
    return {};
  }

  agent::GoalRecord next = *cur;
  const int64_t ts_ms = std::max(next.updated_at_ms, nowEpochMs());
  ++next.revision;
  next.updated_at_ms = ts_ms;
  if (next.created_at_ms <= 0) next.created_at_ms = ts_ms;

  bool criteria_changed = false;
  if (act == "edit") {
    // edit 仅修改目标元数据与验收清单，不触碰 blocked_code / blocked_message 以保持 blocked 态不变式
    if (input.objective.has_value()) next.objective = *input.objective;
    if (input.max_goal_rounds.has_value()) next.max_rounds = *input.max_goal_rounds;
    if (input.criteria.has_value()) {
      next.criteria = *input.criteria;
      criteria_changed = true;
    }
    if (applyMetCriteriaIds(next, input.met_criteria_ids)) criteria_changed = true;
    if (input.progress_note.has_value()) next.progress_note = *input.progress_note;
  } else if (act == "pause") {
    next.status = "paused";
  } else if (act == "resume") {
    next.status = "active";
    next.blocked_code.clear();
    next.blocked_message.clear();
  } else if (act == "complete") {
    next.status = "completed";
    next.blocked_code.clear();
    next.blocked_message.clear();
    if (input.progress_note.has_value()) next.progress_note = *input.progress_note;
    for (auto& c : next.criteria) {
      if (!c.met) {
        c.met = true;
        criteria_changed = true;
      }
    }
  } else if (act == "blocked") {
    next.status = "blocked";
    next.blocked_code = "model-reported";
    next.blocked_message = input.blocked_reason;
    if (input.progress_note.has_value()) next.progress_note = *input.progress_note;
    if (applyMetCriteriaIds(next, input.met_criteria_ids)) criteria_changed = true;
  }

  std::vector<compat::SessionEvent> batch;
  const std::string op = (act == "blocked") ? "block" : act;
  batch.push_back({"goal/change", 0, ts_ms, agent::buildGoalChangeSnapshotData(op, next, ts_ms)});
  if (criteria_changed) batch.push_back(makeGoalCriteriaEvent(next, ts_ms));
  updated = std::move(next);
  return batch;
}

class GetGoalTool final : public agent::ITool {
public:
  explicit GetGoalTool(std::shared_ptr<agent::SessionManager> smgr) : smgr_(std::move(smgr)) {}
  llm::ToolSchema schema() const override {
    return {"get_goal", "Inspect the current autonomous goal and acceptance criteria for this session.",
            {{"type", "object"}, {"properties", nlohmann::json::object()}}};
  }
  nlohmann::json outputSchema() const override {
    return {{"type", "object"}, {"additionalProperties", false},
            {"properties", {{"goal", {{"oneOf", nlohmann::json::array({nlohmann::json{{"type", "null"}}, goalRecordOutputSchema()})}}}}},
            {"required", nlohmann::json::array({"goal"})}};
  }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.delegation_depth == 0; }
  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    auto g = readCurrentSessionGoal(ctx.session_id, smgr_.lock());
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
  explicit CreateGoalTool(std::shared_ptr<agent::SessionManager> smgr) : smgr_(std::move(smgr)) {}
  llm::ToolSchema schema() const override {
    return {"create_goal",
            "Create a persisted autonomous goal with optional acceptance criteria (automatically driven across rounds until completed). "
            "Allowed only during a direct top-level human turn.",
            {{"type", "object"},
             {"properties", {
                 {"objective", {{"type", "string"}, {"description", "Clear end-state objective."}}},
                 {"max_goal_rounds", {{"type", "integer"}, {"description", "Optional positive integer limit on automatic continuation rounds (default 256)."}}},
                 {"criteria", {{"type", "array"}, {"description", "Optional acceptance criteria list (strings or {id, description, met} objects)."}, {"items", {{"type", "string"}}}}},
             }},
             {"required", nlohmann::json::array({"objective"})}}};
  }
  nlohmann::json outputSchema() const override {
    return {{"type", "object"}, {"additionalProperties", false},
            {"properties", {{"goal", goalRecordOutputSchema()}}},
            {"required", nlohmann::json::array({"goal"})}};
  }
  std::string promptGuidance() const override { return kGoalGuidance; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.delegation_depth == 0; }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    // 权威校验：仅顶级直接人类轮次允许创建或替换目标，禁止子代理与自主续航轮次篡改目标
    if (ctx.delegation_depth > 0) return {"GOAL_TOOL_FORBIDDEN: Delegated subagents cannot create session goals.", true};
    if (!ctx.is_direct_human_turn) {
      return {"GOAL_TOOL_FORBIDDEN: `create_goal` is only allowed during a direct human turn, not during autonomous goal continuation rounds.", true};
    }
    if (!args.contains("objective") || !args["objective"].is_string()) return {"'objective' must be a non-empty string.", true};
    const std::string objective = trimGoalText(args["objective"].get_ref<const std::string&>());
    if (objective.empty()) return {"'objective' cannot be empty.", true};

    int max_rounds = agent::kDefaultMaxGoalRounds;
    if (args.contains("max_goal_rounds") && (!safeJsonStrictInt(args, "max_goal_rounds", max_rounds) || max_rounds < 1)) {
      return {"'max_goal_rounds' must be a positive integer (>= 1).", true};
    }
    std::vector<agent::GoalCriterion> criteria;
    if (args.contains("criteria")) {
      if (!args["criteria"].is_array()) return {"'criteria' must be an array.", true};
      criteria = parseGoalCriteriaArg(args["criteria"]);
    }

    auto sm = smgr_.lock();
    auto loop = sm ? sm->findLiveSession(ctx.session_id) : nullptr;
    std::optional<agent::GoalRecord> created;
    auto buildRecord = [&](const std::optional<agent::GoalRecord>& prev, int64_t ts_ms) {
      agent::GoalRecord g;
      do { g.id = "goal-" + crypto::randomUuidV4().substr(0, 8); } while (prev.has_value() && prev->id == g.id);
      g.objective = objective;
      g.status = "active";
      g.criteria = criteria;
      g.max_rounds = max_rounds;
      g.revision = 1;
      g.created_at_ms = g.updated_at_ms = ts_ms;
      return g;
    };

    if (loop) {
      auto mut = loop->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
        const int64_t ts_ms = cur.has_value() ? std::max(nowEpochMs(), cur->updated_at_ms) : nowEpochMs();
        std::vector<compat::SessionEvent> batch;
        // 存在未完成旧目标时先写入 clear 墓碑再创建新目标，保证重放状态机严格合法
        if (isUnfinishedGoal(cur)) {
          agent::GoalRecord clearing = *cur;
          ++clearing.revision;
          batch.push_back({"goal/change", 0, ts_ms, agent::buildGoalClearData(clearing, ts_ms)});
        }
        agent::GoalRecord g = buildRecord(cur, ts_ms);
        batch.push_back({"goal/change", 0, ts_ms, agent::buildGoalChangeSnapshotData("create", g, ts_ms)});
        if (!g.criteria.empty()) batch.push_back(makeGoalCriteriaEvent(g, ts_ms));
        created = std::move(g);
        return batch;
      });
      if (!mut) return {"Failed to persist goal: " + mut.error().message, true};
    } else {
      const int64_t ts_ms = nowEpochMs();
      auto prev = readCurrentSessionGoal(ctx.session_id, sm);
      if (isUnfinishedGoal(prev) && ctx.emit_session_event) {
        agent::GoalRecord clearing = *prev;
        ++clearing.revision;
        ctx.emit_session_event("goal/change", agent::buildGoalClearData(clearing, ts_ms));
      }
      created = buildRecord(prev, ts_ms);
      if (ctx.emit_session_event) {
        ctx.emit_session_event("goal/change", agent::buildGoalChangeSnapshotData("create", *created, ts_ms));
        if (!created->criteria.empty()) {
          ctx.emit_session_event(agent::kGoalCriteriaEventType, agent::buildGoalCriteriaEventData(*created, ts_ms));
        }
      }
    }

    const nlohmann::json gj = created->toJson();
    agent::ToolResult tr{
        "Created active goal `" + created->id + "` (revision=" + std::to_string(created->revision) +
            ", criteria=" + std::to_string(created->criteria.size()) +
            ", max_goal_rounds=" + std::to_string(created->max_rounds) + ").",
        false, gj};
    if (ctx.for_program) tr.program_value = nlohmann::json{{"goal", gj}};
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
};

class UpdateGoalTool final : public agent::ITool {
public:
  explicit UpdateGoalTool(std::shared_ptr<agent::SessionManager> smgr) : smgr_(std::move(smgr)) {}
  llm::ToolSchema schema() const override {
    return {"update_goal",
            "Update the current session goal with mandatory goal_id and revision CAS check.",
            {{"type", "object"},
             {"properties", {
                 {"goal_id", {{"type", "string"}, {"description", "Exact goal id returned by get_goal."}}},
                 {"revision", {{"type", "integer"}, {"description", "Exact positive revision returned by get_goal for CAS."}}},
                 {"action", {{"type", "string"}, {"enum", nlohmann::json::array({"edit", "pause", "resume", "complete", "blocked"})},
                             {"description", "edit, pause, and resume require a direct top-level human turn. complete and blocked are also allowed during autonomous goal rounds; autonomous blocked requires at least 3 consecutive goal rounds."}}},
                 {"objective", {{"type", "string"}, {"description", "Replacement objective; valid only with action edit."}}},
                 {"max_goal_rounds", {{"type", "integer"}, {"description", "Replacement positive round limit (>= 1); valid only with action edit."}}},
                 {"blocked_reason", {{"type", "string"}, {"description", "Required with action blocked: concrete condition blocking further progress."}}},
                 {"met_criteria_ids", {{"type", "array"}, {"description", "Optional criterion ids to mark as met."}, {"items", {{"type", "string"}}}}},
                 {"criteria", {{"type", "array"}, {"description", "Replacement acceptance criteria list; valid only with action edit."}, {"items", {{"type", "string"}}}}},
                 {"progress_note", {{"type", "string"}, {"description", "Optional brief progress summary."}}},
             }},
             {"required", nlohmann::json::array({"goal_id", "revision", "action"})}}};
  }
  nlohmann::json outputSchema() const override {
    return {{"type", "object"}, {"additionalProperties", false},
            {"properties", {{"goal", goalRecordOutputSchema()}}},
            {"required", nlohmann::json::array({"goal"})}};
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.delegation_depth == 0; }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (ctx.delegation_depth > 0) return {"GOAL_TOOL_FORBIDDEN: Delegated subagents cannot update session goals.", true};

    auto sm = smgr_.lock();
    UpdateGoalInput input;
    if (const std::string err = parseAndAuthorizeUpdateGoal(args, ctx, sm, input); !err.empty()) {
      return {err, true};
    }

    std::string err_msg;
    std::optional<agent::GoalRecord> updated;
    auto applyMutation = [&](const std::optional<agent::GoalRecord>& cur) {
      return buildGoalUpdateBatch(cur, input, err_msg, updated);
    };

    if (auto loop = sm ? sm->findLiveSession(ctx.session_id) : nullptr) {
      auto mut = loop->mutateGoalEventBatch(applyMutation);
      if (!mut) return {"Failed to persist goal update: " + mut.error().message, true};
    } else {
      auto batch = applyMutation(readCurrentSessionGoal(ctx.session_id, sm));
      if (err_msg.empty() && ctx.emit_session_event) {
        for (const auto& ev : batch) ctx.emit_session_event(ev.type, ev.data);
      }
    }

    if (!err_msg.empty() || !updated.has_value()) {
      return {err_msg.empty() ? "Goal update aborted." : err_msg, true};
    }

    const nlohmann::json gj = updated->toJson();
    agent::ToolResult tr{
        "Updated goal `" + updated->id + "` (status=" + updated->status +
            ", revision=" + std::to_string(updated->revision) + ").",
        false, gj};
    if (ctx.for_program) tr.program_value = nlohmann::json{{"goal", gj}};

    // 自主续航轮次达到终态（complete/blocked）时注入收尾提醒，引导模型面向用户总结且不再调用工具
    if (!ctx.is_direct_human_turn && (input.action == "complete" || input.action == "blocked")) {
      llm::Message wrapup;
      wrapup.role = llm::Message::Role::User;
      wrapup.source = {{"kind", "tool-goal"}, {"form", "notice"},
                       {"summary", utf::truncateUtf8Safe(input.action + ": " + updated->objective, 120, "...")}};
      wrapup.content.push_back({llm::ContentBlock::Type::Text, agent::buildGoalWrapupReminder(*updated)});
      tr.deferred_messages.push_back(std::move(wrapup));
    }
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
};

}  // namespace

void registerGoalTools(agent::ToolRegistry& registry, const BuiltinToolDeps& deps) {
  registry.registerTool(std::make_shared<GetGoalTool>(deps.session_manager));
  registry.registerTool(std::make_shared<CreateGoalTool>(deps.session_manager));
  registry.registerTool(std::make_shared<UpdateGoalTool>(deps.session_manager));
}

}  // namespace dsh::exec::detail
