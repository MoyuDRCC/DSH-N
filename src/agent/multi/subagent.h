#pragma once

#include "agent/agent_loop.h"
#include "agent/session_manager.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dsh::agent {

// Subagent 派生与 Fork 协调器（精确对齐 dsh delegationDepth / origin: "subagent" / session/end-seed { inherited: true }）
class SubagentCoordinator {
public:
  explicit SubagentCoordinator(std::shared_ptr<SessionManager> session_mgr, int max_depth = 4);

  // Spawn 全新独立子会话
  Result<std::shared_ptr<AgentLoop>> spawnChild(const compat::SessionHeader& parent_header,
                                                const AgentOptions& child_opts);

  // Fork 继承父会话前缀并追加 session/end-seed { inherited: true }（强制复用父模型配置以命中 KV Cache）
  Result<std::shared_ptr<AgentLoop>> forkChild(const compat::SessionHeader& parent_header,
                                               const std::vector<compat::SessionEvent>& parent_events,
                                               const AgentOptions& parent_opts);

private:
  std::shared_ptr<SessionManager> session_mgr_;
  int max_depth_ = 4;
};

// 本地轻量定时器：按设定间隔向目标会话投递提醒或定时任务（无活跃任务时零唤醒、0% CPU）
struct ScheduledTask {
  std::string id;
  std::string session_id;
  std::string prompt;
  int64_t interval_ms = 0;
  int max_runs = 1;
  int runs_done = 0;
  std::chrono::steady_clock::time_point next_fire;
};

class LocalScheduler {
public:
  using TriggerCallback = std::function<void(const ScheduledTask&)>;

  LocalScheduler() = default;
  ~LocalScheduler();

  void setCallback(TriggerCallback cb);
  std::string scheduleOnce(std::string session_id, std::string prompt, int64_t delay_ms);
  std::string scheduleRecurring(std::string session_id, std::string prompt, int64_t interval_ms, int max_runs = 0);
  void scheduleWithId(std::string id, std::string session_id, std::string prompt, int64_t interval_ms, int max_runs);
  bool cancel(std::string_view task_id);
  size_t activeCount() const;
  void stop();

private:
  void ensureThreadStartedLocked();
  void loop();

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<ScheduledTask> tasks_;
  TriggerCallback cb_;
  std::thread worker_;
  bool stopping_ = false;
  bool started_ = false;
};

}  // namespace dsh::agent
