#pragma once

#include "compat/config_store.h"
#include "compat/credentials.h"
#include "net/http_transport.h"
#include "proto/mcp_oauth.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::proto {

// 显式交互式 MCP OAuth 授权会话阶段状态机
enum class McpOAuthPhase : uint8_t {
  Starting = 0,
  WaitingBrowser = 1,
  Exchanging = 2,
  Committing = 3,
  Succeeded = 4,
  Cancelled = 5,
  Failed = 6,
};

std::string_view mcpOAuthPhaseName(McpOAuthPhase phase) noexcept;

using McpOAuthPhaseCallback = std::function<void(McpOAuthPhase phase,
                                                 const std::string& authorization_url,
                                                 const std::string& error)>;

struct McpOAuthSessionResult {
  McpOAuthPhase final_phase = McpOAuthPhase::Failed;
  std::string access_token;
  std::string authorization_url;
  std::string error;

  bool succeeded() const noexcept { return final_phase == McpOAuthPhase::Succeeded; }
  bool cancelled() const noexcept { return final_phase == McpOAuthPhase::Cancelled; }
};

// 显式交互式 MCP OAuth 2.1 + PKCE 授权会话：
// - 状态流转：Starting -> WaitingBrowser(authorization_url) -> Exchanging -> Committing -> Succeeded|Cancelled|Failed
// - 本类仅产出经安全校验的授权 URL 并经回调通知上层打开浏览器，自身零 shell/UI 依赖
// - 使用 LoopbackCallbackServer::waitForCallback + 友好中英文 HTML 回调页，校验 RFC 9207 iss
// - 进入 Committing 阶段后忽略 stop，保证 Grant 原子落盘不被半途截断
class McpOAuthSession {
public:
  McpOAuthSession(compat::McpServerConfig cfg,
                  std::shared_ptr<net::IHttpTransport> http,
                  std::shared_ptr<compat::CredentialStore> creds,
                  McpOAuthPhaseCallback on_phase_changed = nullptr);

  // 同步执行完整交互授权流程（建议在后台 I/O 线程调用，通过 stop 取消）；
  // 可选 can_commit 在进入 Committing 落盘前校验是否允许提交，返回 false 时放弃写盘并返回 Cancelled
  McpOAuthSessionResult run(std::stop_token stop = {},
                            std::string_view www_authenticate_hint = {},
                            int64_t authorization_timeout_ms = 300'000,
                            std::function<bool()> can_commit = {});

  McpOAuthPhase phase() const noexcept { return phase_.load(std::memory_order_acquire); }
  std::string authorizationUrl() const;
  std::string lastError() const;

private:
  void transition(McpOAuthPhase next_phase, std::string url = {}, std::string error = {});

  compat::McpServerConfig cfg_;
  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<compat::CredentialStore> creds_;
  McpOAuthPhaseCallback on_phase_changed_;

  std::atomic<McpOAuthPhase> phase_{McpOAuthPhase::Starting};
  mutable std::mutex state_mu_;
  std::string authorization_url_;
  std::string last_error_;
};

}  // namespace dsh::proto
