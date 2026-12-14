#pragma once

#include "base/result.h"
#include "compat/session_types.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

// 持久化共享任务快照（对齐 TeamTaskSnapshot v2）
struct TeamTaskSnapshot {
  std::string id;
  uint64_t revision = 1;
  std::string subject;
  std::string description;
  std::string status = "pending";  // "pending" | "in_progress" | "completed" | "deleted"
  std::optional<std::string> owner_id;
  std::optional<std::string> owner_name;
  std::vector<std::string> blocked_by;
  std::vector<std::string> write_scopes;
};

// 面向工具与客户端的派生任务视图（含依赖就绪性与写范围重叠告警）
struct TeamTaskView {
  std::string id;
  uint64_t revision = 1;
  std::string subject;
  std::string description;
  std::string status = "pending";
  std::vector<std::string> blocked_by;
  std::vector<std::string> write_scopes;
  std::optional<std::string> owner_id;
  std::optional<std::string> owner_name;
  bool ready = false;
  std::vector<std::string> write_scope_warnings;
};

// 根会话投影视图（供客户端 UI 与状态检查消费）
struct TeamProjection {
  bool enabled = false;
  std::vector<TeamTaskView> tasks;
  std::optional<std::string> failure;
};

// 从会话事件流增量回放的团队状态（TeamService 与 SessionViewProjector 共用单源实现）
struct TeamState {
  std::string team_id;
  std::optional<bool> enabled;
  std::vector<TeamTaskSnapshot> tasks;
  uint64_t next_task_number = 1;
  std::optional<std::string> failure;
};

struct CreateTeamTaskRequest {
  std::string subject;
  std::string description;
  std::vector<std::string> blocked_by;
  std::vector<std::string> write_scopes;
};

struct UpdateTeamTaskRequest {
  std::string task_id;
  uint64_t expected_revision = 0;
  std::string action;  // claim | release | edit | set_dependencies | complete | reopen | reassign | delete
  std::optional<std::string> subject;
  std::optional<std::string> description;
  std::optional<std::vector<std::string>> blocked_by;
  std::optional<std::vector<std::string>> write_scopes;
  std::optional<std::string> owner;  // 成员名称路径、"lead" 或 SessionId；空串表示取消分配
};

// ---- 纯函数规范化、DAG 校验、视图派生与事件回放 ----

Result<std::string> validateTeamRequiredText(std::string_view raw,
                                             std::string_view field_name,
                                             size_t max_chars);
Result<std::string> normalizeTeamWriteScope(std::string_view raw);
Result<void> assertTeamTaskGraph(const std::vector<TeamTaskSnapshot>& current,
                                 const TeamTaskSnapshot& candidate);

bool isTeamTaskReady(const std::vector<TeamTaskSnapshot>& tasks, const TeamTaskSnapshot& task);
TeamTaskView projectTeamTaskView(const std::vector<TeamTaskSnapshot>& tasks,
                                 const TeamTaskSnapshot& task);
TeamProjection buildTeamProjection(const TeamState& state);

nlohmann::json teamTaskSnapshotToJson(const TeamTaskSnapshot& task);
Result<TeamTaskSnapshot> parseTeamTaskSnapshot(const nlohmann::json& j);
nlohmann::json teamTaskViewToModelJson(const TeamTaskView& view);

void applyTeamSessionEvent(TeamState& state, const compat::SessionEvent& ev);
TeamState replayTeamState(std::string_view root_session_id,
                          const std::vector<compat::SessionEvent>& events);

std::string_view teamCollaborationPolicyPrompt() noexcept;
std::string_view teamCollaborationRetirementPrompt() noexcept;

}  // namespace dsh::agent
