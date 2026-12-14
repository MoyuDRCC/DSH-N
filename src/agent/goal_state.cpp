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

}  // namespace

nlohmann::json GoalRecord::toJson() const {
  nlohmann::json crit = nlohmann::json::array();
  for (const auto& c : criteria) {
    crit.push_back({{"id", c.id}, {"description", c.description}, {"met", c.met}});
  }
  return {
      {"id", id},
      {"objective", objective},
      {"status", status},
      {"criteria", std::move(crit)},
      {"roundsUsed", rounds_used},
      {"maxRounds", max_rounds},
      {"revision", revision},
      {"progressNote", progress_note},
  };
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
    const std::string msg = trimSpaces(goal.progress_note);
    snap["blockedReason"] = {
        {"code", code},
        {"message", msg.empty() ? "Goal is blocked." : msg},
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
  g.max_rounds = std::max(1, j.value("maxRounds", j.value("maxGoalRounds", 12)));
  g.revision = std::max(1, j.value("revision", 1));
  g.progress_note = j.value("progressNote", std::string{});
  if (j.contains("blockedReason") && j["blockedReason"].is_object()) {
    g.blocked_code = j["blockedReason"].value("code", std::string{});
    if (g.progress_note.empty()) {
      g.progress_note = j["blockedReason"].value("message", std::string{});
    }
  }
  if (j.contains("criteria") && j["criteria"].is_array()) {
    int idx = 1;
    for (const auto& item : j["criteria"]) {
      if (item.is_object()) {
        GoalCriterion c;
        c.id = item.value("id", "c" + std::to_string(idx));
        c.description = item.value("description", item.value("text", std::string{}));
        c.met = item.value("met", false);
        if (!c.description.empty()) g.criteria.push_back(std::move(c));
      } else if (item.is_string()) {
        g.criteria.push_back({"c" + std::to_string(idx), item.get<std::string>(), false});
      }
      ++idx;
    }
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
      if (parsed.objective.empty() || parsed.status == "cancelled" || parsed.status == "cleared") {
        current.reset();
      } else {
        current = std::move(parsed);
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
  ss << "<system-reminder>\n"
     << "[Goal Round Driver — Round " << goal.rounds_used << "/" << goal.max_rounds << "]\n"
     << "Active Objective: " << goal.objective << "\n";
  if (!goal.criteria.empty()) {
    ss << "Acceptance Criteria:\n";
    for (const auto& c : goal.criteria) {
      ss << "  - [" << (c.met ? "x" : " ") << "] (" << c.id << ") " << c.description << "\n";
    }
  }
  if (!goal.progress_note.empty()) {
    ss << "Latest Progress Note: " << goal.progress_note << "\n";
  }
  ss << "Continue working toward unmet criteria. Verify your work thoroughly; once every criterion is genuinely satisfied, call `update_goal` with `status: \"completed\"` to finish.\n"
     << "</system-reminder>";
  return ss.str();
}

}  // namespace dsh::agent
