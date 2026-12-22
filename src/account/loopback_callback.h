#pragma once

#include "base/result.h"

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::account {

// 生成友好中英文 OAuth 回调结果 HTML 页面（严格转义文案，适配无脚本 CSP）
std::string buildOAuthCallbackHtml(bool success,
                                   std::string_view detail_zh = {},
                                   std::string_view detail_en = {});

// OAuth 2.0 环回回调解析载荷（code 与 error 互斥，可选携带 RFC 9207 iss）
struct OAuthCallbackPayload {
  std::string code;
  std::string error;
  std::string error_description;
  std::optional<std::string> iss;

  bool isError() const noexcept { return !error.empty(); }
};

// 单次 OAuth PKCE 本地环回 HTTP 回调监听器（严格绑定 127.0.0.1 随机临时端口）
// 对齐原版 packages/account/deepseek-account 与 packages/mcp/mcp-client：
// - 仅接受 Host == 127.0.0.1:<port> 且匹配回调路径的 GET 单次有效请求
// - 严格校验重复查询参数、code/error 互斥与恒定时间 state，对已消费或超时回调返回 HTTP 410
// - 保持客户端连接直至上层完成响应（302 Location / 友好中英文 HTML / 204 No Content）
class LoopbackCallbackServer {
public:
  LoopbackCallbackServer();
  ~LoopbackCallbackServer();

  LoopbackCallbackServer(const LoopbackCallbackServer&) = delete;
  LoopbackCallbackServer& operator=(const LoopbackCallbackServer&) = delete;

  // 绑定 127.0.0.1:preferred_port（0=随机临时端口，占用时回退临时端口）并开始监听（默认回调路径 /oauth/callback）
  Result<void> start(std::string_view callback_path = "/oauth/callback", uint16_t preferred_port = 0);

  uint16_t port() const noexcept { return port_; }
  std::string origin() const;
  std::string redirectUri() const;
  bool isConsumed() const noexcept { return consumed_; }
  bool isExpired() const noexcept { return expired_; }

  // 标记回调会话已过期或中止（后续到达的回调请求将回复 HTTP 410 Gone）
  void markExpired() noexcept { expired_ = true; }

  // 额外接受 <alias>:<port> 形式的 Host 头（浏览器访问 http://localhost:<port> 时使用）
  void setHostAlias(std::string_view alias) { host_alias_ = std::string(alias); }

  // 阻塞等待浏览器回调返回有效 code（超时或 stop 触发立即中止，兼容既有 DeepSeek 登录）
  Result<std::string> waitForCode(std::string_view expected_state,
                                  int64_t timeout_ms,
                                  std::stop_token stop);

  // 阻塞等待浏览器 OAuth 回调（支持 code/error 互斥与 RFC 9207 iss 前置校验；过期或重放返回 410 Gone）
  Result<OAuthCallbackPayload> waitForCallback(std::string_view expected_state,
                                               int64_t timeout_ms,
                                               std::stop_token stop,
                                               std::string_view expected_issuer = {},
                                               bool iss_supported = false);

  // 处理监听队列中滞后/重放的回调连接并回复 HTTP 410 Gone（非目标路径 404，畸形请求 400）
  // max_wait_ms == 0 仅执行非阻塞排空；> 0 最多等待首个到达连接后排空其余连接
  bool rejectLateCallbackWithGone(int64_t max_wait_ms = 0) noexcept;

  // 向挂起的浏览器回调连接发送 302 Found 跳转至平台成功页并关闭连接
  void respondRedirect(std::string_view location_url) noexcept;

  // 向挂起的浏览器回调连接发送 204 No Content 并关闭连接
  void respondNoContent() noexcept;

  // 向挂起的浏览器回调连接发送带安全响应头的 UTF-8 HTML 页面并关闭连接
  void respondHtml(int status_code, std::string_view html) noexcept;

  // 关闭监听套接字与挂起客户端连接
  void close() noexcept;

  // URL 查询参数提取辅助（公开供单测与上层校验）
  struct ParsedCallbackRequest {
    std::string method;
    std::string host;
    std::string pathname;
    std::string code;
    std::string state;
    std::string error;
    std::string error_description;
    std::string iss;
    int code_count = 0;
    int state_count = 0;
    int error_count = 0;
    int error_description_count = 0;
    int iss_count = 0;

    bool hasDuplicateOAuthParams() const noexcept {
      return state_count > 1 || code_count > 1 || error_count > 1 ||
             error_description_count > 1 || iss_count > 1;
    }
  };
  static std::optional<ParsedCallbackRequest> parseHttpCallbackRequest(std::string_view raw_http);

private:
  Result<OAuthCallbackPayload> waitForCallbackImpl(std::string_view expected_state,
                                                   int64_t timeout_ms,
                                                   std::stop_token stop,
                                                   bool allow_oauth_error,
                                                   std::string_view expected_issuer,
                                                   bool iss_supported);

  uintptr_t listen_sock_;
  uintptr_t pending_client_sock_;
  uint16_t port_ = 0;
  std::string callback_path_ = "/oauth/callback";
  std::string last_expected_state_;
  std::string host_alias_;  // 额外允许的 Host 主机名（如 localhost，与 127.0.0.1 等价）
  bool consumed_ = false;
  bool expired_ = false;
#if defined(_WIN32)
  bool wsa_initialized_ = false;
#endif
};

}  // namespace dsh::account
