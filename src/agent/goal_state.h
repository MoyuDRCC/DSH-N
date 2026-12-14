#pragma once

#include "compat/session_types.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace dsh::agent {

struct GoalCriterion {
  std::string id;
  std::string description;
  bool met = false;
};

struct GoalRecord {
  std::string id;
  std::string objective;
  std::string status = "active";  // "active" | "completed" | "paused" | "blocked" | "cancelled"
  std::vector<GoalCriterion> criteria;
  int rounds_used = 0;
  int max_rounds = 12;
  int revision = 1;
  std::string progress_note;
  std::string blocked_code;
  int64_t created_at_ms = 0;
  int64_t updated_at_ms = 0;

  bool hasUnmetCriteria() const noexcept {
    if (criteria.empty()) return status == "active";
    for (const auto& c : criteria) {
      if (!c.met) return true;
    }
    return false;
  }

  nlohmann::json toJson() const;
  static GoalRecord fromJson(const nlohmann::json& j);
};

// 构造严格对齐原版 @deepseek-ai/dsh-goal (fold.ts) 的 goal/change 快照事件载荷
nlohmann::json buildGoalChangeSnapshotData(std::string_view operation,
                                           const GoalRecord& goal,
                                           int64_t now_ms);

// 构造严格对齐原版 @deepseek-ai/dsh-goal (fold.ts) 的 goal/change clear 墓碑载荷
nlohmann::json buildGoalClearData(const GoalRecord& cleared_goal, int64_t now_ms);

// 从不可变会话事件流回放当前最新的 Goal 状态（兼容冷加载无损恢复）
std::optional<GoalRecord> reconstructActiveGoal(const std::vector<compat::SessionEvent>& events);

// 构造 GoalRoundDriver 自动续航推进提示词
std::string buildGoalContinuationPrompt(const GoalRecord& goal);

}  // namespace dsh::agent
