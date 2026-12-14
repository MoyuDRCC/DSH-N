#pragma once

#include "agent/session_manager.h"
#include "base/result.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::agent {

struct ManagedAgentView {
  std::string agent_id;
  std::string name;
  std::string full_path;
  std::string child_session_id;
  std::string parent_session_id;
  std::string role;
  bool forked = false;
  bool running = false;
  bool failed = false;
  int completed_turns = 0;
  std::string last_reply;
  std::string last_error;
};

// 异步常驻子代理注册、持久化后代树按需水合、命名路径寻址与多轮生命周期协调器
class AsyncAgentRegistry {
public:
  explicit AsyncAgentRegistry(std::weak_ptr<SessionManager> session_mgr = {});
  ~AsyncAgentRegistry();

  void bindSessionManager(std::weak_ptr<SessionManager> session_mgr);
  void setMaxActive(size_t max_active) noexcept { max_active_.store(max_active, std::memory_order_relaxed); }
  void shutdownAll();

  // 检查同一父会话下是否已存在同名子代理（含并发创建期间的预占名）
  bool hasSiblingName(std::string_view parent_session_id, std::string_view name) const;

  // 在同一父会话下原子分配并预占唯一子代理名称（preferred_name 为空时生成 agent-1, agent-2, ...）
  Result<std::string> reserveUniqueMemberName(std::string_view parent_session_id,
                                              std::string_view preferred_name = {});
  void releaseReservedMemberName(std::string_view parent_session_id, std::string_view name);

  // 统计同一根会话树下当前活跃（后台运行中 + 预占/前台执行中）的子智能体数量
  size_t countActiveInTree(std::string_view root_session_id) const;

  // 原子预占一个活跃子智能体并发名额（前台结束或后台接管后释放，消除并发竞态）
  bool tryAcquireActiveSlot(std::string_view root_session_id, size_t max_active);
  void releaseActiveSlot(std::string_view root_session_id);

  // 启动后台子代理（立即返回 agent_id，后台工作线程驱动并在完成时写入 subagent/end 并唤醒父会话）
  std::string startBackground(std::string parent_session_id,
                              std::string role,
                              bool forked,
                              std::shared_ptr<AgentLoop> child_loop,
                              std::weak_ptr<AgentLoop> parent_loop,
                              std::string initial_prompt,
                              std::string preferred_name = {},
                              std::string spawn_call_id = {},
                              std::string release_reserved_root_id = {});

  // 登记已执行完毕的同步子代理，使其支持后续 send_message 多轮追问与团队任务分配
  std::string registerCompleted(std::string parent_session_id,
                                std::string role,
                                bool forked,
                                std::shared_ptr<AgentLoop> child_loop,
                                std::string final_reply,
                                std::string preferred_name = {});

  std::vector<ManagedAgentView> listForParent(std::string_view parent_session_id) const;
  std::vector<ManagedAgentView> listTreeForRoot(std::string_view root_session_id) const;

  // 查询成员在指定根会话树下的完整名称（根为 "lead"，后代为斜杠分隔路径如 "reviewer" 或 "reviewer/checker"）
  std::string memberNameOf(std::string_view root_session_id, std::string_view session_id) const;

  // 在指定根会话的后代树内按名称路径、agent_id 或 child_session_id 解析成员，返回 {session_id, full_path}
  Result<std::pair<std::string, std::string>> resolveMemberInTree(std::string_view root_session_id,
                                                                  std::string_view token) const;

  // 等待一个或多个子代理完成当前轮次（支持传入 agent_id、name 或 child_session_id）
  Result<std::vector<ManagedAgentView>> waitAgents(const std::vector<std::string>& agent_ids,
                                                   bool wait_any,
                                                   int64_t timeout_ms,
                                                   std::stop_token stop);

  // 向已有子代理继续发送后续指令（唤醒空闲子代理时遵守 max_active 并发上限）
  Result<ManagedAgentView> sendMessage(std::string_view agent_id,
                                       std::string message,
                                       bool run_in_background,
                                       std::weak_ptr<AgentLoop> parent_loop,
                                       std::stop_token stop,
                                       size_t max_active = 0);

  // 记录后台子智能体本轮已通过 send_message 主动向父会话汇报，结算时跳过重复推送完整正文
  void markSentToParent(std::string_view child_session_id);

  Result<ManagedAgentView> interruptAgent(std::string_view agent_id);

private:
  struct AgentSlot {
    std::string agent_id;
    std::string name;
    std::string child_session_id;
    std::string spawn_call_id;
    std::string parent_session_id;
    std::string role;
    bool forked = false;
    std::shared_ptr<AgentLoop> loop;
    bool running = false;
    bool cancel_pending = false;
    bool omit_closing_text = false;
    std::stop_source run_stop_src;
    std::thread::id runner_tid{};
    bool failed = false;
    int completed_turns = 0;
    std::string last_reply;
    std::string last_error;
    std::thread worker;
  };

  void hydrateSubagentTreeFromLogs(std::string_view root_or_parent_id) const;
  static std::string extractLastAssistantReply(const std::shared_ptr<AgentLoop>& loop);
  std::string computeFullPathLocked(std::string_view root_session_id, const AgentSlot& slot) const;
  ManagedAgentView toViewLocked(const AgentSlot& s, std::string_view root_session_id = {}) const;
  std::shared_ptr<AgentSlot> findSlotFlexibleLocked(std::string_view token) const;
  void launchWorkerLocked(const std::shared_ptr<AgentSlot>& slot,
                          std::weak_ptr<AgentLoop> parent_loop,
                          std::string prompt,
                          bool emit_spawn_end);

  bool isSiblingNameTakenLocked(std::string_view parent_session_id, std::string_view name) const;
  void releaseReservedMemberNameLocked(std::string_view parent_session_id, std::string_view name);
  size_t countRunningInTreeLocked(std::string_view root_session_id) const;
  void releaseActiveSlotLocked(std::string_view root_session_id);

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::weak_ptr<SessionManager> smgr_;
  std::atomic<size_t> max_active_{0};
  mutable uint64_t next_seq_ = 1;
  bool shutting_down_ = false;
  mutable std::unordered_map<std::string, std::shared_ptr<AgentSlot>> slots_;
  std::unordered_map<std::string, size_t> reserved_active_;
  std::unordered_map<std::string, std::unordered_set<std::string>> reserved_names_;
};

}  // namespace dsh::agent
