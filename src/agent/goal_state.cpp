#include "agent/goal_state.h"

#include <algorithm>
#include <sstream>

namespace dsh::agent {

namespace {

std::string trimSpaces(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

bool isLowerKebabCode(std::string_view code) noexcept {
  if (code.empty() || code.front() < 'a' || code.front() > 'z' || code.back() == '-') return false;
  bool prev_dash = false;
  for (char c : code) {
    if (c == '-') {
      if (prev_dash) return false;
      prev_dash = true;
    } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      prev_dash = false;
    } else {
      return false;
    }
  }
  return true;
}

std::string canonicalGoalPhase(std::string_view status) {
  if (status == "completed" || status == "complete") return "complete";
  if (status == "paused") return "paused";
  if (status == "blocked") return "blocked";
  return "active";
}

// 解析验收清单数组（兼容字符串简写与结构化 {id, description, met} 对象）
std::vector<GoalCriterion> parseGoalCriteriaArray(const nlohmann::json& arr) {
  std::vector<GoalCriterion> out;
  if (!arr.is_array()) return out;
  int idx = 1;
  for (const auto& item : arr) {
    if (item.is_object()) {
      GoalCriterion c;
      c.id = item.value("id", "c" + std::to_string(idx));
      c.description = trimSpaces(item.value("description", item.value("text", std::string{})));
      c.met = item.value("met", false);
      if (!c.description.empty()) out.push_back(std::move(c));
    } else if (item.is_string()) {
      const std::string desc = trimSpaces(item.get_ref<const std::string&>());
      if (!desc.empty()) out.push_back({"c" + std::to_string(idx), desc, false});
    }
    ++idx;
  }
  return out;
}

}  // namespace

nlohmann::json GoalRecord::toJson() const {
  nlohmann::json crit = nlohmann::json::array();
  for (const auto& c : criteria) {
    crit.push_back({{"id", c.id}, {"description", c.description}, {"met", c.met}});
  }
  nlohmann::json j = {
      {"id", id},
      {"objective", objective},
      {"status", status},
      {"criteria", std::move(crit)},
      {"roundsUsed", rounds_used},
      {"maxRounds", max_rounds},
      {"revision", revision},
      {"progressNote", progress_note},
  };
  if (status == "blocked") {
    const std::string code = isLowerKebabCode(blocked_code) ? blocked_code : std::string("goal-blocked");
    const std::string msg = trimSpaces(blocked_message);
    j["blockedReason"] = {
        {"code", code},
        {"message", msg.empty() ? "Goal blocked" : msg},
    };
  }
  return j;
}

nlohmann::json buildGoalChangeSnapshotData(std::string_view operation,
                                           const GoalRecord& goal,
                                           int64_t now_ms) {
  const std::string norm_obj = trimSpaces(goal.objective);
  const std::string phase = canonicalGoalPhase(goal.status);
  const int64_t created_at = (goal.created_at_ms > 0) ? goal.created_at_ms : std::max<int64_t>(0, now_ms);
  const int64_t updated_at = std::max({created_at, goal.updated_at_ms, std::max<int64_t>(0, now_ms)});
  nlohmann::json snap = {
      {"id", goal.id},
      {"revision", std::max(1, goal.revision)},
      {"objective", norm_obj.empty() ? "goal" : norm_obj},
      {"phase", phase},
      {"maxGoalRounds", std::max(1, goal.max_rounds)},
  };
  if (phase == "blocked") {
    const std::string code = isLowerKebabCode(goal.blocked_code) ? goal.blocked_code : std::string("goal-blocked");
    const std::string msg = trimSpaces(goal.blocked_message);
    snap["blockedReason"] = {
        {"code", code},
        {"message", msg.empty() ? "Goal blocked" : msg},
    };
  }
  return {
      {"kind", "goal/change"},
      {"version", 1},
      {"operation", std::string(operation)},
      {"goal", std::move(snap)},
      {"roundsStarted", std::max(0, goal.rounds_used)},
      {"createdAt", created_at},
      {"updatedAt", updated_at},
  };
}

nlohmann::json buildGoalClearData(const GoalRecord& cleared_goal, int64_t now_ms) {
  const int64_t cleared_at = std::max({cleared_goal.updated_at_ms, cleared_goal.created_at_ms, std::max<int64_t>(0, now_ms)});
  return {
      {"kind", "goal/change"},
      {"version", 1},
      {"operation", "clear"},
      {"cleared", {{"id", cleared_goal.id}, {"revision", std::max(1, cleared_goal.revision)}}},
      {"clearedAt", cleared_at},
  };
}

nlohmann::json buildGoalCriteriaEventData(const GoalRecord& goal, int64_t now_ms) {
  const int64_t updated_at = std::max({goal.updated_at_ms, goal.created_at_ms, std::max<int64_t>(0, now_ms)});
  nlohmann::json crit = nlohmann::json::array();
  for (const auto& c : goal.criteria) {
    crit.push_back({{"id", c.id}, {"description", c.description}, {"met", c.met}});
  }
  return {
      {"goalId", goal.id},
      {"revision", std::max(1, goal.revision)},
      {"updatedAt", updated_at},
      {"criteria", std::move(crit)},
  };
}

GoalRecord GoalRecord::fromJson(const nlohmann::json& j) {
  GoalRecord g;
  if (!j.is_object()) return g;
  g.id = j.value("id", std::string{});
  g.objective = j.value("objective", std::string{});
  // 兼容原版 goal/change 的 phase/roundsStarted/maxGoalRounds 与 DSH-N 扁平字段
  if (j.contains("phase") && j["phase"].is_string()) {
    const std::string ph = j["phase"].get<std::string>();
    g.status = (ph == "complete") ? "completed" : ph;
  } else {
    g.status = j.value("status", std::string{"active"});
  }
  g.rounds_used = j.value("roundsUsed", j.value("roundsStarted", 0));
  g.max_rounds = std::max(1, j.value("maxRounds", j.value("maxGoalRounds", kDefaultMaxGoalRounds)));
  g.revision = std::max(1, j.value("revision", 1));
  g.progress_note = j.value("progressNote", std::string{});
  if (j.contains("blockedReason") && j["blockedReason"].is_object()) {
    g.blocked_code = j["blockedReason"].value("code", std::string{});
    g.blocked_message = j["blockedReason"].value("message", std::string{});
  }
  if (j.contains("criteria") && j["criteria"].is_array()) {
    g.criteria = parseGoalCriteriaArray(j["criteria"]);
  }
  return g;
}

std::optional<GoalRecord> reconstructActiveGoal(const std::vector<compat::SessionEvent>& events) {
  std::optional<GoalRecord> current;
  for (const auto& ev : events) {
    if ((ev.type == "goal/update" || ev.type == "goal/change") && ev.data.is_object()) {
      if (ev.data.value("operation", std::string{}) == "clear") {
        current.reset();
        continue;
      }
      const nlohmann::json& payload =
          (ev.data.contains("goal") && ev.data["goal"].is_object()) ? ev.data["goal"] : ev.data;
      GoalRecord parsed = GoalRecord::fromJson(payload);
      if (ev.data.contains("roundsStarted") && ev.data["roundsStarted"].is_number_integer()) {
        parsed.rounds_used = ev.data["roundsStarted"].get<int>();
      }
      if (ev.data.contains("createdAt") && ev.data["createdAt"].is_number_integer()) {
        parsed.created_at_ms = ev.data["createdAt"].get<int64_t>();
      } else if (current.has_value() && current->id == parsed.id && current->created_at_ms > 0) {
        parsed.created_at_ms = current->created_at_ms;
      } else {
        parsed.created_at_ms = ev.time_ms;
      }
      if (ev.data.contains("updatedAt") && ev.data["updatedAt"].is_number_integer()) {
        parsed.updated_at_ms = ev.data["updatedAt"].get<int64_t>();
      } else {
        parsed.updated_at_ms = ev.time_ms;
      }
      // 标准 goal/change 不携带 criteria 与 progressNote；同一 goal 的后续变更需继承已有字段
      if (current.has_value() && current->id == parsed.id) {
        if (!payload.contains("criteria")) {
          parsed.criteria = std::move(current->criteria);
        }
        if (!payload.contains("progressNote")) {
          parsed.progress_note = std::move(current->progress_note);
        }
        if (parsed.status == "blocked" && !payload.contains("blockedReason")) {
          parsed.blocked_code = std::move(current->blocked_code);
          parsed.blocked_message = std::move(current->blocked_message);
        }
      }
      if (parsed.objective.empty() || parsed.status == "cancelled" || parsed.status == "cleared") {
        current.reset();
      } else {
        current = std::move(parsed);
      }
    } else if (ev.type == kGoalCriteriaEventType && current.has_value() && ev.data.is_object()) {
      // 叠加折叠伴随插件事件中的验收清单（仅当 goalId 匹配当前目标时生效）
      if (ev.data.value("goalId", std::string{}) == current->id &&
          ev.data.contains("criteria") && ev.data["criteria"].is_array()) {
        current->criteria = parseGoalCriteriaArray(ev.data["criteria"]);
      }
    } else if (ev.type == "user/message" && current.has_value() && ev.data.is_object() &&
               ev.data.contains("source") && ev.data["source"].is_object() &&
               ev.data["source"].value("kind", std::string{}) == "goal") {
      // 对齐原版 fold.ts：goal 续航轮次由已落盘的 user/message(source.kind=="goal") 推进 roundsStarted
      const auto& src = ev.data["source"];
      if (src.value("goalId", std::string{}) == current->id &&
          src.contains("round") && src["round"].is_number_integer()) {
        current->rounds_used = std::max(current->rounds_used, src["round"].get<int>());
      }
    }
  }
  return current;
}

std::string buildGoalContinuationPrompt(const GoalRecord& goal) {
  std::ostringstream ss;
  ss << "<goal_round>\n"
     << "Objective: " << nlohmann::json(goal.objective).dump() << "\n"
     << "Round: " << goal.rounds_used << "/" << goal.max_rounds << "\n";
  bool has_unmet = false;
  for (const auto& c : goal.criteria) {
    if (!c.met) {
      has_unmet = true;
      break;
    }
  }
  if (has_unmet) {
    ss << "Unmet criteria:\n";
    for (const auto& c : goal.criteria) {
      if (!c.met) {
        ss << "- [ ] (" << c.id << ") " << c.description << "\n";
      }
    }
  }
  ss << "\n"
     << "Continue working toward the objective in this same session. Treat the current workspace, "
     << "tool results, and durable session state as authoritative; inspect them instead of assuming "
     << "earlier narration is still current. Make concrete progress and verify the result. Before "
     << "claiming completion, gather evidence that the whole objective is achieved, read the current "
     << "goal with `get_goal`, and mark it complete via `update_goal`. If work remains, leave the goal "
     << "active for the next round. Follow the configured goal-tool policy before reporting a blocker.\n"
     << "</goal_round>";
  return ss.str();
}

std::string buildGoalWrapupReminder(const GoalRecord& goal) {
  constexpr std::string_view kGrounding =
      "Report only what earlier rounds and tool results in this session actually establish; "
      "when a detail is not in the session, say so instead of inventing it. ";
  std::ostringstream ss;
  if (goal.status == "completed" || goal.status == "complete") {
    ss << "<goal_complete>\n"
       << "Objective: " << nlohmann::json(goal.objective).dump() << "\n"
       << "The goal is marked complete and this autonomous run is ending. Write the closing "
       << "message to the user now: state the outcome, summarize what was done and how it was "
       << "verified, and point to the concrete results (files, commits, or other artifacts). "
       << kGrounding
       << "Note anything the user should review or do next. Address the user directly. Do not "
       << "call any more tools in this run; further work waits for the user's next instruction.\n"
       << "</goal_complete>";
  } else {
    const std::string reason = trimSpaces(goal.blocked_message);
    ss << "<goal_blocked>\n"
       << "Objective: " << nlohmann::json(goal.objective).dump() << "\n"
       << "Blocked: " << nlohmann::json(reason.empty() ? "Goal blocked" : reason).dump() << "\n"
       << "The goal is marked blocked and this autonomous run is ending. Write the closing "
       << "message to the user now: state what has been completed so far, describe the concrete "
       << "blocking condition and what you tried, and say exactly what you need from the user to "
       << "continue. "
       << kGrounding
       << "Address the user directly. Do not call any more tools in this run; further work "
       << "waits for the user's next instruction.\n"
       << "</goal_blocked>";
  }
  return ss.str();
}

}  // namespace dsh::agent
