#pragma once

#include "agent/agent_hooks.h"
#include "agent/session_manager.h"
#include "base/event_bus.h"
#include "compat/attachments.h"
#include "compat/session_store.h"
#include "llm/provider.h"
#include "proto/mcp_client.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::proto::rpc {

struct AcpServerDeps {
  std::filesystem::path dsh_home;
  std::shared_ptr<compat::SessionStore> session_store;
  std::shared_ptr<compat::AttachmentStore> attachment_store;
  std::shared_ptr<llm::ProviderRegistry> providers;
  std::shared_ptr<agent::ToolRegistry> tools;
  std::shared_ptr<agent::SessionManager> session_mgr;
  std::shared_ptr<net::IHttpTransport> http;
  std::shared_ptr<EventBus> bus;
  std::string default_provider;
  std::string default_model;
  std::string default_reasoning_effort;
  int64_t auto_compact_tokens = 0;
  compat::CompactionBasicConfig compaction_basic;
  bool compaction_basic_valid = true;
  std::string compaction_basic_error;
  bool disable_progress_updates = false;
  size_t session_list_page_size = 100;
};

// Agent Client Protocol (ACP v1) 自动化协议服务端（--profile acp）：
// 完整生命周期方法、session/update 增量流与反向权限审批
class AcpServer {
public:
  AcpServer(AcpServerDeps deps, JsonRpcPeer& peer);
  ~AcpServer();

  AcpServer(const AcpServer&) = delete;
  AcpServer& operator=(const AcpServer&) = delete;

  nlohmann::json handleRequest(std::string_view method,
                               const nlohmann::json& params,
                               std::stop_token stop);
  void handleNotification(std::string_view method, const nlohmann::json& params);

  void shutdown();

private:
  struct AcpSessionRecord {
    std::string session_id;
    std::string cwd;
    std::shared_ptr<agent::AgentLoop> loop;
    llm::ModelSelection selection;
    std::vector<std::shared_ptr<McpClient>> mcp_clients;
    std::vector<std::string> registered_mcp_tool_names;
    std::mutex prompt_mu_;
    bool prompt_in_flight = false;
    std::atomic<bool> explicit_cancel_requested{false};
    nlohmann::json last_turn_end_reason = nullptr;
  };

  nlohmann::json handleInitialize(const nlohmann::json& params);
  nlohmann::json handleAuthenticate(const nlohmann::json& params);
  nlohmann::json handleSessionNew(const nlohmann::json& params);
  nlohmann::json handleSessionResume(const nlohmann::json& params);
  nlohmann::json handleSessionList(const nlohmann::json& params);
  nlohmann::json handleSessionSetConfigOption(const nlohmann::json& params);
  nlohmann::json handleSessionClose(const nlohmann::json& params);
  nlohmann::json handleSessionPrompt(const nlohmann::json& params, std::stop_token stop);
  void handleSessionCancel(const nlohmann::json& params);

  void validateWorkspaceParams(const nlohmann::json& params) const;
  void mountSessionMcpServers(const std::shared_ptr<AcpSessionRecord>& rec,
                              const nlohmann::json& mcp_servers);
  void bindAcpApprovalCallback(const std::shared_ptr<AcpSessionRecord>& rec);
  void teardownSessionRecord(const std::shared_ptr<AcpSessionRecord>& rec, std::string_view reason);

  AcpServerDeps deps_;
  JsonRpcPeer& peer_;

  class SessionMcpToolMultiplexer;

  mutable std::mutex mu_;
  bool closed_ = false;
  bool image_prompt_enabled_ = false;
  std::unordered_map<std::string, std::shared_ptr<AcpSessionRecord>> sessions_;
  std::unordered_map<std::string, std::shared_ptr<SessionMcpToolMultiplexer>> mcp_routers_;
  std::unordered_set<std::string> activating_;
  struct BusAliveGuard {
    std::mutex mu;
    bool alive = true;
  };

  std::stop_source lifetime_stop_;
  std::shared_ptr<BusAliveGuard> bus_guard_ = std::make_shared<BusAliveGuard>();
  std::vector<Subscription> bus_subs_;
};

}  // namespace dsh::proto::rpc
