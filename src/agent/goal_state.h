#pragma once

#include "compat/session_types.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

inline constexpr int kDefaultMaxGoalRounds = 256;
inline constexpr int kMinBlockedConsecutiveRounds = 3;
inline constexpr std::string_view kGoalCriteriaEventType = "plugin:dsh-native/goal-criteria";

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
  int max_rounds = kDefaultMaxGoalRounds;
  int revision = 1;
  std::string progress_note;
  std::string blocked_code;
  std::string blocked_message;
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

// 构造严格对齐原版 @deepseek-ai/dsh-goal (fold.ts) 的 goal/change 快照事件载荷（严守键白名单，绝不写入 criteria）
nlohmann::json buildGoalChangeSnapshotData(std::string_view operation,
                                           const GoalRecord& goal,
                                           int64_t now_ms);

// 构造严格对齐原版 @deepseek-ai/dsh-goal (fold.ts) 的 goal/change clear 墓碑载荷
nlohmann::json buildGoalClearData(const GoalRecord& cleared_goal, int64_t now_ms);

// 构造 DSH-N 伴随插件事件载荷（由调用方按 type=kGoalCriteriaEventType, ignorable=true 同批写入）
nlohmann::json buildGoalCriteriaEventData(const GoalRecord& goal, int64_t now_ms);

// 从不可变会话事件流回放当前最新的 Goal 状态（叠加折叠 goal/change 与伴随 goal-criteria 插件事件）
std::optional<GoalRecord> reconstructActiveGoal(const std::vector<compat::SessionEvent>& events);

// 构造 GoalRoundDriver 自动续航推进提示词（对齐原版 <goal_round> 标签）
std::string buildGoalContinuationPrompt(const GoalRecord& goal);

// 构造自主 Goal 终态（complete/blocked）结语引导提示（对齐原版 <goal_complete>/<goal_blocked> 标签）
std::string buildGoalWrapupReminder(const GoalRecord& goal);

}  // namespace dsh::agent
