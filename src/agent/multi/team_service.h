#pragma once

#include "agent/team_state.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::agent {

class AgentLoop;
class AsyncAgentRegistry;
class SessionManager;

// 在线根会话团队协调与持久化任务板服务
class TeamService {
public:
  TeamService(std::shared_ptr<SessionManager> session_mgr,
              std::shared_ptr<AsyncAgentRegistry> async_reg,
              size_t max_tasks = 256,
              bool default_enabled = false);

  size_t maxTasks() const noexcept { return max_tasks_; }
  bool defaultEnabled() const noexcept { return default_enabled_.load(std::memory_order_acquire); }
  void setMaxTasks(size_t max_tasks) noexcept;
  void setDefaultEnabled(bool enabled) noexcept { default_enabled_.store(enabled, std::memory_order_release); }

  std::shared_ptr<AgentLoop> resolveLiveRoot(std::string_view caller_session_id) const;
  bool isEnabled(std::string_view caller_session_id) const;
  Result<void> setEnabled(std::string_view root_session_id, bool enabled);
  Result<void> initNewRootIfDefaultEnabled(const std::shared_ptr<AgentLoop>& root_loop);
  Result<TeamProjection> projectionFor(std::string_view caller_session_id) const;

  Result<TeamTaskView> createTask(std::string_view caller_session_id,
                                  const CreateTeamTaskRequest& req,
                                  std::stop_token stop = {});
  Result<TeamTaskView> getTask(std::string_view caller_session_id,
                               std::string_view task_id) const;
  Result<std::vector<TeamTaskView>> listTasks(std::string_view caller_session_id) const;
  Result<TeamTaskView> updateTask(std::string_view caller_session_id,
                                  const UpdateTeamTaskRequest& req,
                                  std::stop_token stop = {});

private:
  Result<std::vector<std::string>> validateDependencies(const TeamState& state,
                                                        const std::vector<std::string>& deps,
                                                        std::string_view self_id = {}) const;
  Result<std::vector<std::string>> normalizeScopesDedup(const std::vector<std::string>& scopes) const;
  Result<std::pair<std::string, std::optional<std::string>>> resolveAssignee(
      const std::string& root_id,
      std::string_view owner_spec) const;

  std::weak_ptr<SessionManager> smgr_;
  std::shared_ptr<AsyncAgentRegistry> async_reg_;
  size_t max_tasks_ = 256;
  std::atomic<bool> default_enabled_{false};
  mutable std::mutex tx_mu_;
};

}  // namespace dsh::agent
