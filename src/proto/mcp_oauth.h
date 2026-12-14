#pragma once

#include "base/result.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "net/http_transport.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::proto {

// MCP OAuth 被动连接需要显式授权的结构化原因（对齐原版 McpAuthorizationReason）
enum class McpAuthorizationReason : uint8_t {
  Missing = 0,   // 未保存授权 Grant
  Expired = 1,   // 令牌已过期且无 refresh_token
  Binding = 2,   // serverUrl / clientId / scopes / issuer 绑定不匹配或记录损坏
  Rejected = 3,  // 远端或授权服务器拒绝当前令牌/刷新（401 / invalid_grant / invalid_client）
  Scope = 4,     // 远端要求更高 scope（403 insufficient_scope）
};

std::string_view mcpAuthorizationReasonName(McpAuthorizationReason reason) noexcept;

// 持久化或动态注册的 OAuth 客户端信息（完整保留 client_secret 与令牌端点认证方式）
struct McpOAuthClientInfo {
  std::string client_id;
  std::string client_secret;
  std::string token_endpoint_auth_method = "none";  // "none" | "client_secret_basic" | "client_secret_post"
  std::string client_key;
  std::string issuer;
  std::vector<std::string> redirect_uris;
  int64_t client_secret_expires_at = 0;
  bool dynamically_registered = false;
  bool reused_from_cache = false;
  bool pending_persist = false;

  void wipeSecrets() noexcept {
    if (!client_secret.empty()) {
      secureWipeMemory(client_secret.data(), client_secret.size());
      client_secret.clear();
    }
  }
};

// RFC 9728 / RFC 8414 发现的授权服务器元数据
struct McpOAuthMetadata {
  std::string issuer;
  std::string authorization_endpoint;
  std::string token_endpoint;
  std::string registration_endpoint;
  std::string resource_uri;
  std::string challenge_scope;
  bool authorization_response_iss_parameter_supported = false;
};

// 被动取令牌与锁内刷新的结构化结果（绝不触发交互浏览器授权）
struct McpOAuthPassiveResult {
  std::string access_token;
  std::string grant_id;
  std::optional<McpAuthorizationReason> reason;
  std::string error;

  bool ok() const noexcept { return !access_token.empty() && !reason.has_value(); }
};

// 本地 OAuth Grant 静态巡检快照（零网络请求）
struct McpOAuthGrantInspection {
  bool has_grant = false;
  bool usable = false;
  bool expired = false;
  bool has_refresh_token = false;
  std::optional<McpAuthorizationReason> reason;
  std::string grant_key;
  std::string issuer;
  int64_t expires_at_ms = 0;
};

// MCP OAuth 2.1 + PKCE 凭据与协议客户端：
// - 被动路径严禁弹浏览器，过期时通过 CredentialStore::modifyGrantJsonRecord 单锁 double-check 刷新
// - 支持 RFC 9728 §3.1 路径优先发现、RFC 8414 元数据发现、动态注册客户端记录复用与仅删 Grant 登出
class McpOAuthClient {
public:
  McpOAuthClient(compat::McpServerConfig cfg,
                 std::shared_ptr<net::IHttpTransport> http,
                 std::shared_ptr<compat::CredentialStore> creds = nullptr);

  // 计算默认或自定义的 Grant 记录键名（mcp-client/<id>）
  std::string grantKey() const;
  static std::string grantKeyFor(const compat::McpServerConfig& cfg);

  // 仅校验本地 Grant 记录状态（不触发网络刷新与浏览器）
  McpOAuthGrantInspection inspectGrantStatus() const;
  static McpOAuthGrantInspection inspectGrantStatus(const compat::McpServerConfig& cfg,
                                                    const compat::CredentialStore& creds);

  // 仅删除 Grant 记录，保留动态注册客户端记录，且绝不向远端发送 revoke
  Result<void> clearGrantOnly();
  static Result<void> clearGrantOnly(const std::shared_ptr<compat::CredentialStore>& creds,
                                     std::string_view key);

  // 被动解析可用访问令牌（绝不弹浏览器）：
  // 校验 serverUrl / clientId / scopes / issuer 绑定，过期有 refresh 时在单次 30s 锁内 double-check 刷新
  McpOAuthPassiveResult resolveAccessTokenPassive(std::stop_token stop = {});

  // 收到 401 时针对已拒令牌执行一次锁内被动刷新（若其他进程已刷新则直接复用新令牌）
  McpOAuthPassiveResult refreshOnUnauthorizedPassive(std::string_view rejected_access_token,
                                                     std::string_view www_authenticate = {},
                                                     std::stop_token stop = {});

  // 便捷读取可用访问令牌（内部委托 resolveAccessTokenPassive，不可用时返回空串）
  std::string loadCachedAccessToken(std::stop_token stop = {});

  // RFC 9728 §3.1 路径优先发现 + RFC 8414 授权服务器发现
  Result<McpOAuthMetadata> discoverMetadata(std::string_view www_authenticate, std::stop_token stop);

  // 计算伴随客户端记录键名（mcp-client/<id>-client-<sha256>），使用完整 redirect_uri 隔离不同临时回环端口
  std::string computeClientKey(std::string_view server_url,
                               std::string_view issuer,
                               std::string_view redirect_uri) const;

  // 复用已有客户端记录（校验 redirect_uri 匹配与未过期）或执行 RFC 7591 动态注册（延迟至授权提交阶段落盘）
  Result<McpOAuthClientInfo> ensureClientInfo(const McpOAuthMetadata& meta,
                                              const std::string& redirect_uri,
                                              std::stop_token stop,
                                              bool force_reregister = false);

  // 将待落盘的动态注册或配置客户端记录原子写入凭据库（供 McpOAuthSession 在 Committing 阶段写入 Grant 前调用）
  Result<void> persistDynamicClientInfo(const McpOAuthClientInfo& info);

  // 清理失效的动态客户端缓存（严格保留用户手填的 oauth_client_id）
  Result<void> invalidateDynamicClient(std::string_view client_key);

  // 原子落盘新授权 Grant 记录（供 McpOAuthSession 在 Committing 阶段调用；可选 can_commit 在文件锁内二次核验）
  Result<void> commitGrant(const McpOAuthMetadata& meta,
                           const std::string& client_id,
                           const std::string& client_key,
                           const nlohmann::json& token_response,
                           const std::function<bool()>& can_commit = {});

  // 公共 OAuth 安全与协议辅助函数
  // 按 token_endpoint_auth_method 为换码/刷新请求附加客户端认证（Basic 头或表单字段）
  static void applyTokenEndpointClientAuth(const McpOAuthClientInfo& client,
                                           net::HttpRequest& req,
                                           std::string& form_body);
  static bool isAllowedOAuthUrl(std::string_view raw_url);
  static std::string normalizeServerUrl(std::string_view raw_url);
  static std::string extractWwwAuthenticateParam(std::string_view header, std::string_view key);
  static bool isInsufficientScopeChallenge(std::string_view www_authenticate);
  static std::string urlEncode(std::string_view s);
  static std::string joinConfiguredScopes(const std::vector<std::string>& scopes);
  static int64_t safeExpiresInSeconds(const nlohmann::json& j);
  static std::string parseOAuthErrorCode(std::string_view response_body);

private:
  McpOAuthPassiveResult refreshLocked(std::string_view expected_grant_id,
                                      std::string_view stale_access_token,
                                      std::string_view discovered_token_endpoint,
                                      bool force_refresh,
                                      std::stop_token stop);

  compat::McpServerConfig cfg_;
  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<compat::CredentialStore> creds_;
};

}  // namespace dsh::proto
