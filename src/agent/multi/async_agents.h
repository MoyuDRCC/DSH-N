#pragma once

#include "agent/session_manager.h"
#include "agent/subagent_events.h"
#include "base/result.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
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

#include <nlohmann/json.hpp>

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
  std::string mode = "continuable";  // continuable | one-shot | external | unknown
  std::string diagnostic;            // corrupt | unsupported | unavailable（非空时为诊断行）
  std::string provider;              // external provider id（codex / claude-code），本地子代理为空
};

// 统一 external provider 运行请求/结果：外部产品由插件提供 runner，注册表只负责生命周期与投递
struct ExternalSubagentRunRequest {
  std::string prompt;
  std::string description;
  std::string provider;
  std::string model;
  std::string session_id;
  std::string call_id;
  std::string workspace_root;
  std::filesystem::path dsh_home;
};

struct ExternalSubagentRunResult {
  bool ok = false;
  std::string output;
  std::string stop_reason;  // completed | aborted | max-tokens | refusal | error
  std::string diagnostic;
  nlohmann::json meta;
};

using ExternalSubagentRunner =
    std::function<ExternalSubagentRunResult(const ExternalSubagentRunRequest&, std::stop_token)>;

struct ExternalSubagentProvider {
  uint64_t token = 0;  // 注册表本次注册的 token，用于启动前确认 provider 未被替换
  std::string id;
  std::string display_name;
  std::string description;
  bool continuable = false;
  ExternalSubagentRunner run;
};

// 插件提供的 external one-shot provider 注册表（同一进程内统一 subagent 工具与后端插件共享）
class ExternalSubagentProviderRegistry {
public:
  static ExternalSubagentProviderRegistry& instance() {
    static ExternalSubagentProviderRegistry registry;
    return registry;
  }

  uint64_t registerProvider(ExternalSubagentProvider provider) {
    std::scoped_lock lk(mu_);
    const uint64_t token = ++next_token_;
    if (!provider.id.empty()) {
      // 先取 key 再 move provider；赋值右侧先求值会把 provider.id move 空，导致注册到空 key。
      const std::string id = provider.id;
      provider.token = token;
      entries_[id] = Entry{token, std::move(provider)};
    }
    return token;
  }

  bool unregisterProvider(std::string_view id, uint64_t token) {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(id));
    if (it == entries_.end() || it->second.token != token) return false;
    entries_.erase(it);
    return true;
  }

  std::optional<ExternalSubagentProvider> find(std::string_view id) const {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(id));
    if (it == entries_.end()) return std::nullopt;
    return it->second.provider;
  }

  std::vector<ExternalSubagentProvider> list() const {
    std::scoped_lock lk(mu_);
    std::vector<ExternalSubagentProvider> out;
    out.reserve(entries_.size());
    for (const auto& [_, entry] : entries_) out.push_back(entry.provider);
    return out;
  }

  // 启动 gate：在注册表锁内完成“再次核对 token + 创建线程”这一提交动作，
  // 使插件的注销/重载无法插入二者之间；commit 抛出的异常会原样传给调用方处理。
  template <typename Commit>
  bool runStartGate(std::string_view id, uint64_t expected_token, Commit&& commit) const {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(std::string(id));
    if (it == entries_.end() || it->second.token != expected_token || !it->second.provider.run) {
      return false;
    }
    commit();
    return true;
  }

private:
  struct Entry {
    uint64_t token = 0;
    ExternalSubagentProvider provider;
  };
  mutable std::mutex mu_;
  uint64_t next_token_ = 0;
  std::unordered_map<std::string, Entry> entries_;
};

// 异步常驻子代理注册、持久化后代树按需水合、命名路径寻址与多轮生命周期协调器
class AsyncAgentRegistry {
public:
  explicit AsyncAgentRegistry(std::weak_ptr<SessionManager> session_mgr = {});
  ~AsyncAgentRegistry();

  void bindSessionManager(std::weak_ptr<SessionManager> session_mgr);
  void setMaxActive(size_t max_active) noexcept { max_active_.store(max_active, std::memory_order_relaxed); }
  void shutdownAll();
  // 统一子代理插件是否已挂载（旧 CLI 产品工具据此隐藏，避免模型同时看到重复入口）
  static bool unifiedRuntimeActive();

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

  // 启动统一 external provider one-shot 运行：不建本地子会话，父日志写 external 目录项，结果经 subagent-settled 通知
  Result<ManagedAgentView> startExternal(std::string parent_session_id,
                                                std::string root_session_id,
                                                std::string role,
                                                std::string preferred_name,
                                                std::string provider,
                                                std::string prompt,
                                                std::string model,
                                                std::weak_ptr<AgentLoop> parent_loop,
                                                std::string workspace_root,
                                                std::filesystem::path dsh_home,
                                                std::string call_id,
                                                std::string release_reserved_root_id);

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

  // 立即把消息投递给同一会话树内的子代理（运行中按下一步插话，空闲时唤醒新轮次），返回持久化入队后的 messageId；
  // 消息正文与来源统一为上游 agent-message 形式，冷态子代理先按持久化会话恢复再投递。
  Result<std::string> sendMessage(std::string_view agent_id,
                                  std::string message,
                                  std::weak_ptr<AgentLoop> sender_loop,
                                  std::stop_token stop,
                                  size_t max_active = 0);

  // 记录后台子智能体本轮已通过 send_message 主动向父会话汇报，结算时跳过重复推送完整正文
  void markSentToParent(std::string_view child_session_id, std::string_view call_id = {});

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
    int64_t omit_mark_seq = 0;
    std::string run_id;
    std::stop_source run_stop_src;
    std::thread::id runner_tid{};
    bool failed = false;
    bool external = false;
    std::string external_provider;
    std::string mode = "continuable";
    std::string diagnostic;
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
  std::string launchWorkerLocked(const std::shared_ptr<AgentSlot>& slot,
                                 std::weak_ptr<AgentLoop> parent_loop,
                                 std::string prompt,
                                 bool emit_spawn_end,
                                 std::string sender_name,
                                 std::string sender_session_id,
                                 bool agent_message,
                                 InboxTarget target,
                                 bool include_delivery_guidance = false);

  bool isSiblingNameTakenLocked(std::string_view parent_session_id, std::string_view name) const;
  void releaseReservedMemberNameLocked(std::string_view parent_session_id, std::string_view name);
  size_t countRunningInTreeLocked(std::string_view root_session_id) const;
  int countDirectRunningChildrenLocked(std::string_view parent_session_id) const;
  void releaseActiveSlotLocked(std::string_view root_session_id);
  // 生命周期通知按 seq 顺序串行投递：入队与分配 seq 同在 mu_ 内，避免 postUi 乱序丢事件。
  struct PendingLifecycleEvent {
    SubagentLifecycleNotice notice;
    std::shared_ptr<EventBus> bus;
  };
  void drainLifecycleEvents();
  std::deque<PendingLifecycleEvent> lifecycle_outbox_;
  bool draining_lifecycle_ = false;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::weak_ptr<SessionManager> smgr_;
  std::atomic<size_t> max_active_{0};
  uint64_t lifecycle_seq_ = 0;  // 由 mu_ 保护的子代理生命周期事件序号
  mutable uint64_t next_seq_ = 1;
  bool shutting_down_ = false;
  mutable std::unordered_map<std::string, std::shared_ptr<AgentSlot>> slots_;
  std::unordered_map<std::string, size_t> reserved_active_;
  std::unordered_map<std::string, std::unordered_set<std::string>> reserved_names_;
};

}  // namespace dsh::agent
