#pragma once

#include "agent/tool.h"
#include "base/result.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "net/http_transport.h"
#include "proto/mcp_oauth.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::proto {

struct McpToolDef {
  std::string name;
  std::string description;
  nlohmann::json input_schema = nlohmann::json::object();
  nlohmann::json output_schema;  // MCP 可选 outputSchema（对应 structuredContent 契约）
  bool read_only_hint = false;
};

struct McpToolListPage {
  std::vector<McpToolDef> tools;
  std::string next_cursor;
};

struct McpResourceDef {
  std::string uri;
  std::string name;
  std::string mime_type;
};

struct McpResourceTemplateDef {
  std::string uri_template;
  std::string name;
  std::string description;
  std::string mime_type;
};

struct McpPromptArgDef {
  std::string name;
  std::string description;
  bool required = false;
};

struct McpPromptDef {
  std::string name;
  std::string description;
  std::vector<McpPromptArgDef> arguments;
};

struct McpImageContent {
  std::string mime_type;
  std::vector<uint8_t> bytes;
};

struct McpCallResult {
  std::string text;
  std::vector<McpImageContent> images;
  nlohmann::json raw_content = nlohmann::json::array();
  nlohmann::json structured_content;
  bool is_error = false;
};

// JSON-RPC 2.0 MCP 客户端：
// - 支持 Streamable HTTP、旧版 HTTP+SSE 与跨平台常驻读线程 Stdio 传输
// - 支持 env / headers 中的 ${credential:REF} 模板展开（缺失返 MISSING_CREDENTIAL）
// - 全路径默认非交互 401（绝不被动弹浏览器），暴露结构化 McpAuthorizationReason
// - 支持 Streamable HTTP 404/400 会话重建重试、服务端工具变更通知与意外断线回调
class McpClient : public std::enable_shared_from_this<McpClient> {
public:
  using ToolsChangedCallback = std::function<void()>;
  using TransportClosedCallback = std::function<void(std::string_view reason)>;

  McpClient(compat::McpServerConfig cfg,
            std::shared_ptr<net::IHttpTransport> http = nullptr,
            std::shared_ptr<compat::CredentialStore> creds = nullptr);
  ~McpClient();

  McpClient(const McpClient&) = delete;
  McpClient& operator=(const McpClient&) = delete;

  // 构造规范化的 MCP 工具名 mcp__<server>__<tool>（对齐原版 tools.ts：字符替换或超 64 字符时拼接 12 位 SHA-256）
  static std::string formatQualifiedToolName(std::string_view server_name, std::string_view tool_name);

  const compat::McpServerConfig& config() const noexcept { return cfg_; }
  const std::string& serverName() const noexcept { return cfg_.name; }
  const std::string& transport() const noexcept { return cfg_.transport; }
  const std::string& serverInstructions() const noexcept { return instructions_; }
  int64_t toolCallTimeoutMs() const noexcept;
  bool initialized() const noexcept { return initialized_.load(std::memory_order_acquire); }
  bool serverAdvertisedNoTools() const noexcept {
    return server_advertised_no_tools_.load(std::memory_order_acquire);
  }

  // 注册服务端推送 notifications/tools/list_changed 与传输层意外断线回调
  void setOnToolsListChanged(ToolsChangedCallback cb);
  void setOnTransportClosed(TransportClosedCallback cb);

  // 读取最近一次 OAuth 鉴权失败的结构化原因与 WWW-Authenticate 响应头
  std::optional<McpAuthorizationReason> lastAuthReason() const;
  std::string lastWwwAuthenticate() const;

  // 设定/清除整次操作总截止时间（供隔离探活共享 10s 预算使用）
  void setOperationDeadline(std::chrono::steady_clock::time_point deadline);
  void clearOperationDeadline();

  Result<void> initialize(std::stop_token stop = {});
  Result<McpToolListPage> listToolsPage(std::string_view cursor = {}, std::stop_token stop = {});
  Result<std::vector<McpToolDef>> listTools(std::stop_token stop = {});
  Result<McpCallResult> callToolRich(std::string_view tool_name,
                                     const nlohmann::json& arguments,
                                     std::stop_token stop = {});
  Result<std::string> callTool(std::string_view tool_name,
                               const nlohmann::json& arguments,
                               std::stop_token stop = {});
  Result<std::vector<McpResourceDef>> listResources(std::stop_token stop = {});
  Result<std::vector<McpResourceTemplateDef>> listResourceTemplates(std::stop_token stop = {});
  Result<std::string> readResource(std::string_view uri, std::stop_token stop = {});
  Result<std::vector<McpPromptDef>> listPrompts(std::stop_token stop = {});
  Result<std::string> getPrompt(std::string_view prompt_name,
                                const nlohmann::json& arguments,
                                std::stop_token stop = {});

  // 显式关闭底层 stdio 子进程、SSE 长连接或 Streamable HTTP 会话（HTTP DELETE 1.5s 短超时且支持跳过/取消）
  void close(bool skip_http_delete = false, std::stop_token stop = {});

  // 将已发现的 MCP 工具注册进 ToolRegistry（命名空间 mcp__<server>__<tool>）
  Result<size_t> mountToolsInto(agent::ToolRegistry& registry, std::stop_token stop = {});

private:
  struct StdioSession;
  struct LegacySseSession;

  Result<std::string> resolveTemplateValue(std::string_view raw) const;
  int64_t effectiveBudgetMs(int64_t default_ms) const;
  bool isOperationDeadlineExpired() const;
  void recordAuthFailure(McpAuthorizationReason reason, std::string_view www_auth = {});
  void clearAuthFailure();
  void notifyToolsListChanged();
  void notifyTransportClosed(std::string_view reason);

  // Stdio 传输（mcp_stdio_transport.cpp）
  Result<void> ensureStdioStarted();
  void closeStdioSession();
  Result<nlohmann::json> sendStdioJsonRpc(std::string_view method,
                                          const nlohmann::json& params,
                                          std::stop_token stop);
  Result<void> sendStdioNotification(std::string_view method, const nlohmann::json& params);

  // HTTP / SSE 传输（mcp_sse_transport.cpp）
  Result<void> appendConfiguredHeaders(net::HttpRequest& req) const;
  Result<std::string> resolvePassiveOAuthToken(std::stop_token stop);
  Result<void> ensureSseConnected(std::stop_token stop);
  void closeSseSession();
  Result<nlohmann::json> sendSseJsonRpc(std::string_view method,
                                        const nlohmann::json& params,
                                        std::stop_token stop);
  void sendSseNotification(std::string_view method, const nlohmann::json& params, std::stop_token stop);
  Result<nlohmann::json> sendHttpJsonRpc(std::string_view method,
                                         const nlohmann::json& params,
                                         std::stop_token stop,
                                         bool allow_session_retry = true);
  Result<void> reinitializeStreamableSession(const std::string& failed_session_id,
                                             std::stop_token stop);

  Result<nlohmann::json> sendJsonRpc(std::string_view method,
                                     const nlohmann::json& params,
                                     std::stop_token stop);

  compat::McpServerConfig cfg_;
  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<compat::CredentialStore> creds_;

  mutable std::mutex session_mu_;
  std::string session_header_;
  std::string negotiated_protocol_version_;
  std::string oauth_bearer_token_;
  std::optional<McpAuthorizationReason> last_auth_reason_;
  std::string last_www_authenticate_;
  std::optional<std::chrono::steady_clock::time_point> operation_deadline_;
  std::string instructions_;

  std::atomic<int64_t> next_id_{1};
  std::atomic<bool> initialized_{false};
  std::atomic<bool> server_advertised_no_tools_{false};
  std::atomic<bool> closing_{false};
  std::stop_source close_stop_src_;

  std::mutex callback_mu_;
  ToolsChangedCallback on_tools_changed_;
  TransportClosedCallback on_transport_closed_;

  std::mutex stdio_start_mu_;
  std::shared_ptr<StdioSession> stdio_;

  std::mutex sse_connect_mu_;
  std::condition_variable sse_connect_cv_;
  bool sse_connecting_ = false;
  std::shared_ptr<LegacySseSession> sse_;

  std::mutex reinit_mu_;
};

}  // namespace dsh::proto
