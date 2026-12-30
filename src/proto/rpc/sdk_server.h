#pragma once

#include "agent/agent_hooks.h"
#include "agent/session_manager.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"
#include "compat/attachments.h"
#include "compat/session_store.h"
#include "llm/provider.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::exec {
class WorldRegistry;
}  // namespace dsh::exec

namespace dsh::proto::rpc {

struct SdkServerDeps {
  std::filesystem::path dsh_home;
  std::shared_ptr<compat::SessionStore> session_store;
  std::shared_ptr<compat::AttachmentStore> attachment_store;
  std::shared_ptr<llm::ProviderRegistry> providers;
  std::shared_ptr<agent::SessionManager> session_mgr;
  std::shared_ptr<agent::SlashCommandRegistry> slash_commands;
  std::shared_ptr<exec::WorldRegistry> worlds;
  std::shared_ptr<EventBus> bus;
  ThreadPool* turn_pool = nullptr;
  std::string default_provider;
  std::string default_model;
  std::string default_reasoning_effort;
  int64_t auto_compact_tokens = 0;
  compat::CompactionBasicConfig compaction_basic;
  bool compaction_basic_valid = true;
  std::string compaction_basic_error;
  bool disable_progress_updates = false;
  bool max_tokens_as_success = false;
};

// DeepSeek Harness SDK 协议服务端（--profile sdk）：
// 完整斜杠请求、点号通知与反向审批/问答桥接
class HarnessSdkServer {
public:
  HarnessSdkServer(SdkServerDeps deps, JsonRpcPeer& peer);
  ~HarnessSdkServer();

  HarnessSdkServer(const HarnessSdkServer&) = delete;
  HarnessSdkServer& operator=(const HarnessSdkServer&) = delete;

  nlohmann::json handleRequest(std::string_view method,
                               const nlohmann::json& params,
                               std::stop_token stop);

  void shutdown();

private:
  struct OwnedSessionRecord {
    std::string session_id;
    std::shared_ptr<agent::AgentLoop> loop;
    std::string effective_cwd;
    std::string origin_cwd;
    uint64_t stream_sub_id = 0;
    bool turn_scheduled = false;
    std::vector<std::string> pending_query_cmd_ids;
    std::optional<std::string> unrecovered_error;
    uint64_t error_at_seq = 0;
  };

  class SdkQuestionGate;

  nlohmann::json handleInitialize(const nlohmann::json& params);
  nlohmann::json handleSessionPrompt(const nlohmann::json& params, std::stop_token stop);
  nlohmann::json handleSessionQuery(const nlohmann::json& params, std::stop_token stop);
  nlohmann::json handleSessionResume(const nlohmann::json& params);
  nlohmann::json handleSessionResumeQueue(const nlohmann::json& params);
  nlohmann::json handleSessionWait(const nlohmann::json& params, std::stop_token stop);
  nlohmann::json handleWorkingDirGet(const nlohmann::json& params);
  nlohmann::json handleWorkingDirSet(const nlohmann::json& params);
  nlohmann::json handleShutdown();

  std::shared_ptr<OwnedSessionRecord> getOrCreateSession(const std::string& session_id);
  std::shared_ptr<OwnedSessionRecord> openOrResumeSession(
      const std::string& session_id,
      bool must_exist,
      std::optional<std::string> permission_mode = std::nullopt);
  void bindSessionCallbacks(const std::shared_ptr<OwnedSessionRecord>& rec);
  void scheduleTurnExecution(const std::shared_ptr<OwnedSessionRecord>& rec);
  bool ownsOrDescendsFromOwned(std::string_view session_id) const;
  bool hasActiveDescendantWork(std::string_view root_session_id) const;

  void parsePromptContentBlocks(const nlohmann::json& blocks_json,
                                std::string& out_text,
                                std::vector<llm::ContentBlock>& out_extra_blocks) const;
  std::optional<std::string> resolvePromptTimeZone(const nlohmann::json& params) const;
  void notifySessionStatus(std::string_view session_id, std::string_view status_str);

  SdkServerDeps deps_;
  JsonRpcPeer& peer_;
  std::unique_ptr<SdkQuestionGate> question_gate_;

  mutable std::mutex state_mu_;
  std::condition_variable wait_cv_;
  bool initialized_ = false;
  bool shutting_down_ = false;
  bool approval_requests_ = false;
  bool user_questions_enabled_ = false;
  std::string cwd_;
  std::string provider_;
  std::string model_;
  std::string reasoning_effort_;
  std::optional<int> max_tokens_;

  std::unordered_map<std::string, std::shared_ptr<OwnedSessionRecord>> sessions_;
  std::unordered_set<std::string> known_subagent_ids_;
  std::unordered_map<std::string, std::string> last_reported_status_;
  size_t active_bg_tasks_ = 0;
  std::unordered_multiset<std::thread::id> bg_threads_;

  struct BusAliveGuard {
    std::mutex mu;
    bool alive = true;
  };

  std::stop_source lifetime_stop_;
  std::shared_ptr<BusAliveGuard> bus_guard_ = std::make_shared<BusAliveGuard>();
  std::vector<Subscription> bus_subs_;
};

}  // namespace dsh::proto::rpc
