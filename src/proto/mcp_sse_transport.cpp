#include "proto/mcp_client.h"
#include "proto/mcp_oauth.h"

#include "net/sse_parser.h"
#include "net/url.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace dsh::proto {

namespace {

bool hasHeaderCaseInsensitive(const std::vector<std::pair<std::string, std::string>>& headers,
                              std::string_view lower_key) {
  for (const auto& [k, _] : headers) {
    if (k.size() != lower_key.size()) continue;
    bool eq = true;
    for (size_t i = 0; i < k.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(k[i])) != static_cast<unsigned char>(lower_key[i])) {
        eq = false;
        break;
      }
    }
    if (eq) return true;
  }
  return false;
}

// 检测 HTTP 400 响应体是否表明 Streamable HTTP 会话失效（对齐原版 /session|not initialized/i）
bool bodyIndicatesSessionExpired(std::string_view body) noexcept {
  std::string lower;
  lower.reserve(std::min<size_t>(body.size(), 4096u));
  const size_t n = std::min<size_t>(body.size(), 4096u);
  for (size_t i = 0; i < n; ++i) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(body[i]))));
  }
  return lower.find("session") != std::string::npos ||
         lower.find("not initialized") != std::string::npos;
}

bool isStreamableSessionRejected(int status_code, std::string_view body) noexcept {
  if (status_code == 404) return true;
  return status_code == 400 && bodyIndicatesSessionExpired(body);
}

std::string resolveRelativeEndpointUrl(std::string_view base_url, std::string_view endpoint_data) {
  std::string ep(endpoint_data);
  while (!ep.empty() && (ep.front() == ' ' || ep.front() == '\t' || ep.front() == '\r' || ep.front() == '\n')) {
    ep.erase(ep.begin());
  }
  while (!ep.empty() && (ep.back() == ' ' || ep.back() == '\t' || ep.back() == '\r' || ep.back() == '\n')) {
    ep.pop_back();
  }
  auto parsed = net::parseHttpUrl(base_url);
  if (!parsed) return {};
  const bool is_ipv6_lit =
      parsed->host.find(':') != std::string::npos && !parsed->host.empty() && parsed->host.front() != '[';
  std::string origin = parsed.value().scheme + "://" +
                       (is_ipv6_lit ? ("[" + parsed.value().host + "]") : parsed.value().host);
  if ((parsed.value().scheme == "http" && parsed.value().port != 80) ||
      (parsed.value().scheme == "https" && parsed.value().port != 443)) {
    origin += ":" + std::to_string(parsed.value().port);
  }
  if (ep.starts_with("http://") || ep.starts_with("https://")) {
    auto ep_parsed = net::parseHttpUrl(ep);
    if (!ep_parsed) return {};
    // 严格同源校验，防止恶意 SSE endpoint 将 Authorization Bearer 令牌重定向至第三方域名
    if (ep_parsed->scheme != parsed->scheme || ep_parsed->host != parsed->host || ep_parsed->port != parsed->port) {
      return {};
    }
    return ep;
  }
  if (!ep.empty() && ep.front() == '/') return origin + ep;
  std::string base_dir = parsed->path_and_query;
  if (const size_t q = base_dir.find('?'); q != std::string::npos) base_dir.resize(q);
  if (const size_t slash = base_dir.rfind('/'); slash != std::string::npos) {
    base_dir.resize(slash + 1);
  } else {
    base_dir = "/";
  }
  return origin + base_dir + ep;
}

Error makeAuthRequiredError(McpAuthorizationReason reason, std::string_view detail = {}) {
  std::string msg = detail.empty()
                        ? ("MCP OAuth requires authorization: " +
                           std::string(mcpAuthorizationReasonName(reason)))
                        : std::string(detail);
  return Error::make(ErrorDomain::Mcp, "MCP_AUTHORIZATION_REQUIRED", std::move(msg));
}

// 双源取消桥接：合并调用方取消令牌与 McpClient::close() 内部关闭信号
struct LinkedStop {
  std::stop_source src;
  std::stop_callback<std::function<void()>> cb1;
  std::stop_callback<std::function<void()>> cb2;
  LinkedStop(std::stop_token a, std::stop_token b)
      : cb1(a, [this]() { src.request_stop(); }),
        cb2(b, [this]() { src.request_stop(); }) {}
  std::stop_token token() const noexcept { return src.get_token(); }
};

}  // namespace

// 旧版 HTTP+SSE 传输持久会话（后台 GET SSE 线程解析 endpoint / message / list_changed 通知与断线）
struct McpClient::LegacySseSession {
  struct PendingWaiter {
    bool done = false;
    bool failed = false;
    std::string error;
    nlohmann::json response;
  };

  ~LegacySseSession() {
    stop_src.request_stop();
    if (reader_thread.joinable()) {
      if (reader_thread.get_id() == std::this_thread::get_id()) reader_thread.detach();
      else reader_thread.join();
    }
  }

  std::stop_source stop_src;
  std::thread reader_thread;
  std::mutex mu;
  std::condition_variable cv;
  std::string post_endpoint;
  bool stream_closed = false;
  int http_status = 0;
  std::string www_authenticate;
  std::string close_error;
  std::unordered_map<int64_t, std::shared_ptr<PendingWaiter>> pending;
};

Result<void> McpClient::appendConfiguredHeaders(net::HttpRequest& req) const {
  for (const auto& [k, v] : cfg_.headers) {
    if (k.empty()) continue;
    auto resolved = resolveTemplateValue(v);
    if (!resolved) return resolved.error();
    req.headers.emplace_back(k, std::move(resolved.value()));
  }
  std::string bearer;
  {
    std::lock_guard<std::mutex> slk(session_mu_);
    bearer = oauth_bearer_token_;
  }
  if (!bearer.empty() && !hasHeaderCaseInsensitive(req.headers, "authorization")) {
    req.headers.emplace_back("Authorization", "Bearer " + bearer);
  }
  return Result<void>::success();
}

Result<std::string> McpClient::resolvePassiveOAuthToken(std::stop_token stop) {
  auto resolved_url = resolveTemplateValue(cfg_.url);
  if (!resolved_url) return resolved_url.error();
  compat::McpServerConfig oauth_cfg = cfg_;
  oauth_cfg.url = std::move(resolved_url.value());

  McpOAuthClient oauth(std::move(oauth_cfg), http_, creds_);
  auto passive = oauth.resolveAccessTokenPassive(stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP OAuth resolution cancelled");
  }
  if (!passive.ok()) {
    if (passive.reason.has_value()) {
      recordAuthFailure(*passive.reason);
      return makeAuthRequiredError(*passive.reason, passive.error);
    }
    return Error::make(ErrorDomain::Mcp, "MCP_OAUTH_FAILED",
                       passive.error.empty() ? "MCP OAuth token resolution failed" : passive.error);
  }
  {
    std::lock_guard<std::mutex> slk(session_mu_);
    oauth_bearer_token_ = passive.access_token;
  }
  clearAuthFailure();
  return passive.access_token;
}

void McpClient::closeSseSession() {
  std::shared_ptr<LegacySseSession> sess;
  {
    std::lock_guard<std::mutex> slk(session_mu_);
    sess = std::move(sse_);
  }
  if (!sess) return;
  sess->stop_src.request_stop();
  {
    std::lock_guard<std::mutex> lk(sess->mu);
    sess->stream_closed = true;
    for (auto& [_, w] : sess->pending) {
      w->done = true;
      w->failed = true;
      w->error = "MCP SSE session closed";
    }
    sess->pending.clear();
  }
  sess->cv.notify_all();
  if (sess->reader_thread.joinable()) {
    if (sess->reader_thread.get_id() == std::this_thread::get_id()) sess->reader_thread.detach();
    else sess->reader_thread.join();
  }
}

Result<void> McpClient::ensureSseConnected(std::stop_token stop) {
  LinkedStop linked_stop(stop, close_stop_src_.get_token());
  const std::stop_token eff_stop = linked_stop.token();

  std::stop_callback conn_stop_cb(eff_stop, [this]() {
    {
      std::scoped_lock slk(sse_connect_mu_);
    }
    sse_connect_cv_.notify_all();
  });
  {
    std::unique_lock conn_lk(sse_connect_mu_);
    sse_connect_cv_.wait(conn_lk, [this, &eff_stop]() {
      return !sse_connecting_ || closing_.load(std::memory_order_acquire) || eff_stop.stop_requested();
    });
    if (closing_.load(std::memory_order_acquire) || eff_stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP SSE connect cancelled");
    }
    sse_connecting_ = true;
  }
  struct SseConnectGuard {
    McpClient* self;
    ~SseConnectGuard() {
      std::scoped_lock slk(self->sse_connect_mu_);
      self->sse_connecting_ = false;
      self->sse_connect_cv_.notify_all();
    }
  } conn_guard{this};

  {
    std::shared_ptr<LegacySseSession> existing;
    {
      std::lock_guard<std::mutex> slk(session_mu_);
      existing = sse_;
    }
    if (existing) {
      std::lock_guard<std::mutex> lk(existing->mu);
      if (!existing->stream_closed && !existing->post_endpoint.empty()) {
        return Result<void>::success();
      }
    }
  }
  closeSseSession();
  if (!http_ || cfg_.url.empty()) {
    return Error::make(ErrorDomain::Mcp, "MCP_INVALID_URL", "MCP SSE URL is empty");
  }

  auto resolved_url_res = resolveTemplateValue(cfg_.url);
  if (!resolved_url_res) return resolved_url_res.error();
  const std::string base_url = std::move(resolved_url_res.value());

  std::string used_oauth_token;
  if (cfg_.auth_mode == "oauth") {
    auto tok = resolvePassiveOAuthToken(eff_stop);
    if (!tok) return tok.error();
    used_oauth_token = std::move(tok.value());
  }

  for (int attempt = 0; attempt < 2; ++attempt) {
    auto sess = std::make_shared<LegacySseSession>();
    auto http = http_;
    net::HttpRequest req;
    req.method = "GET";
    req.url = base_url;
    req.allow_redirects = (cfg_.auth_mode != "oauth");
    req.forbid_https_downgrade = true;
    req.idle_timeout_ms = 300'000;
    req.headers.emplace_back("Accept", "text/event-stream");
    req.headers.emplace_back("Cache-Control", "no-cache");
    if (auto hdr_res = appendConfiguredHeaders(req); !hdr_res) {
      return hdr_res.error();
    }

    std::weak_ptr<McpClient> weak_self = weak_from_this();
    const bool has_shared_owner = !weak_self.expired();
    McpClient* raw_self = this;

    sess->reader_thread = std::thread([sess, http, req = std::move(req), base_url,
                                       weak_self, has_shared_owner, raw_self]() {
      net::SseParser parser([&](const net::SseEvent& ev) {
        if (ev.event == "endpoint" && !ev.data.empty()) {
          std::string resolved = resolveRelativeEndpointUrl(base_url, ev.data);
          std::lock_guard<std::mutex> lk(sess->mu);
          if (resolved.empty()) {
            sess->close_error = "Rejected cross-origin or invalid MCP SSE endpoint";
            sess->stop_src.request_stop();
          } else {
            sess->post_endpoint = std::move(resolved);
          }
          sess->cv.notify_all();
          return;
        }
        if (ev.data.empty()) return;
        try {
          auto j = nlohmann::json::parse(ev.data);
          if (!j.is_object()) return;
          if (!j.contains("id") && j.contains("method") && j["method"].is_string()) {
            if (j["method"].get<std::string>() == "notifications/tools/list_changed") {
              if (has_shared_owner) {
                if (auto guard = weak_self.lock()) guard->notifyToolsListChanged();
              } else {
                raw_self->notifyToolsListChanged();
              }
            }
            return;
          }
          if (!j.contains("id")) return;
          int64_t rid = -1;
          if (j["id"].is_number_integer()) rid = j["id"].get<int64_t>();
          else if (j["id"].is_string()) rid = std::stoll(j["id"].get<std::string>());
          else return;
          std::lock_guard<std::mutex> lk(sess->mu);
          if (auto it = sess->pending.find(rid); it != sess->pending.end()) {
            it->second->response = std::move(j);
            it->second->done = true;
            sess->pending.erase(it);
            sess->cv.notify_all();
          }
        } catch (...) {
        }
      });

      auto res = http->sendStream(
          req,
          [&](std::string_view chunk) {
            parser.feed(chunk);
            return !sess->stop_src.stop_requested();
          },
          sess->stop_src.get_token());
      parser.finish();

      bool had_connected = false;
      std::string disconnect_reason;
      {
        std::lock_guard<std::mutex> lk(sess->mu);
        had_connected = !sess->post_endpoint.empty();
        sess->stream_closed = true;
        if (!res) {
          sess->close_error = res.error().message;
        } else if (res.value().status_code >= 400) {
          sess->http_status = res.value().status_code;
          sess->www_authenticate = res.value().headerValue("www-authenticate");
          if (sess->close_error.empty()) {
            sess->close_error = "MCP SSE returned HTTP " + std::to_string(res.value().status_code);
          }
        }
        disconnect_reason = sess->close_error.empty() ? "MCP SSE stream ended" : sess->close_error;
        for (auto& [_, w] : sess->pending) {
          w->done = true;
          w->failed = true;
          w->error = disconnect_reason;
        }
        sess->pending.clear();
      }
      sess->cv.notify_all();

      // 已建链 SSE 长连接意外中断时即时回调上层触发重连
      if (had_connected && !sess->stop_src.stop_requested()) {
        if (has_shared_owner) {
          if (auto guard = weak_self.lock()) {
            guard->initialized_.store(false, std::memory_order_release);
            guard->notifyTransportClosed(disconnect_reason);
          }
        } else {
          raw_self->initialized_.store(false, std::memory_order_release);
          raw_self->notifyTransportClosed(disconnect_reason);
        }
      }
    });

    const int64_t wait_budget_ms = effectiveBudgetMs(15'000);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_budget_ms);
    bool connect_cancelled = false;
    int http_status = 0;
    std::string www_auth;
    std::string connect_err;
    std::stop_callback sse_wait_stop_cb(eff_stop, [sess]() {
      {
        std::scoped_lock slk(sess->mu);
      }
      sess->cv.notify_all();
    });
    {
      std::unique_lock lk(sess->mu);
      while (sess->post_endpoint.empty() && !sess->stream_closed &&
             !eff_stop.stop_requested() && !closing_.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        sess->cv.wait_until(lk, deadline);
      }
      if (eff_stop.stop_requested() || closing_.load(std::memory_order_acquire)) {
        connect_cancelled = true;
      } else if (sess->post_endpoint.empty()) {
        http_status = sess->http_status;
        www_auth = sess->www_authenticate;
        connect_err = sess->close_error.empty()
                          ? "Timed out waiting for MCP SSE endpoint event"
                          : sess->close_error;
      }
    }

    if (connect_cancelled) {
      sess->stop_src.request_stop();
      if (sess->reader_thread.joinable()) sess->reader_thread.join();
      return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP SSE connect cancelled");
    }

    if (!connect_err.empty()) {
      sess->stop_src.request_stop();
      if (sess->reader_thread.joinable()) sess->reader_thread.join();

      // 非交互 OAuth 401/403 处理：仅尝试一次锁内被动刷新，绝不弹浏览器
      if (cfg_.auth_mode == "oauth") {
        if (http_status == 403 && McpOAuthClient::isInsufficientScopeChallenge(www_auth)) {
          recordAuthFailure(McpAuthorizationReason::Scope, www_auth);
          return makeAuthRequiredError(McpAuthorizationReason::Scope);
        }
        if (http_status == 401) {
          if (attempt == 0 && !used_oauth_token.empty()) {
            compat::McpServerConfig oauth_cfg = cfg_;
            oauth_cfg.url = base_url;
            McpOAuthClient oauth(std::move(oauth_cfg), http_, creds_);
            auto refreshed = oauth.refreshOnUnauthorizedPassive(used_oauth_token, www_auth, eff_stop);
            if (eff_stop.stop_requested() || closing_.load(std::memory_order_acquire)) {
              return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP SSE connect cancelled");
            }
            if (refreshed.ok()) {
              used_oauth_token = refreshed.access_token;
              {
                std::lock_guard<std::mutex> slk(session_mu_);
                oauth_bearer_token_ = refreshed.access_token;
              }
              continue;
            }
            const auto reason = refreshed.reason.value_or(McpAuthorizationReason::Rejected);
            recordAuthFailure(reason, www_auth);
            return makeAuthRequiredError(reason, refreshed.error);
          }
          recordAuthFailure(McpAuthorizationReason::Rejected, www_auth);
          return makeAuthRequiredError(McpAuthorizationReason::Rejected);
        }
      }
      if (http_status >= 400) {
        return Error::make(ErrorDomain::Mcp, "MCP_HTTP_" + std::to_string(http_status), connect_err);
      }
      return Error::make(ErrorDomain::Mcp, "MCP_SSE_CONNECT_FAILED", connect_err);
    }

    if (closing_.load(std::memory_order_acquire)) {
      sess->stop_src.request_stop();
      if (sess->reader_thread.joinable()) sess->reader_thread.join();
      return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP client closed during SSE connect");
    }

    clearAuthFailure();
    std::lock_guard<std::mutex> slk(session_mu_);
    sse_ = std::move(sess);
    return Result<void>::success();
  }
  recordAuthFailure(McpAuthorizationReason::Rejected);
  return makeAuthRequiredError(McpAuthorizationReason::Rejected);
}

Result<nlohmann::json> McpClient::sendSseJsonRpc(std::string_view method,
                                                 const nlohmann::json& params,
                                                 std::stop_token stop) {
  auto conn = ensureSseConnected(stop);
  if (!conn) return conn.error();

  std::shared_ptr<LegacySseSession> sess;
  std::string post_url;
  {
    std::lock_guard<std::mutex> slk(session_mu_);
    sess = sse_;
  }
  if (!sess) return Error::make(ErrorDomain::Mcp, "MCP_SSE_CLOSED", "MCP SSE session unavailable");
  {
    std::lock_guard<std::mutex> lk(sess->mu);
    post_url = sess->post_endpoint;
  }

  std::string used_oauth_token;
  if (cfg_.auth_mode == "oauth") {
    // 长连接存续期间令牌可能已过期，发送 POST 前先被动续期
    auto tok = resolvePassiveOAuthToken(stop);
    if (!tok) return tok.error();
    used_oauth_token = std::move(tok.value());
  }

  const int64_t req_id = next_id_.fetch_add(1, std::memory_order_relaxed);
  nlohmann::json payload = {
      {"jsonrpc", "2.0"},
      {"id", req_id},
      {"method", std::string(method)},
      {"params", params},
  };
  const std::string body_str = payload.dump();
  const int64_t call_timeout_ms = effectiveBudgetMs(toolCallTimeoutMs());

  std::shared_ptr<LegacySseSession::PendingWaiter> waiter;
  std::string post_body;
  bool post_succeeded = false;
  for (int attempt = 0; attempt < 2; ++attempt) {
    net::HttpRequest req;
    req.method = "POST";
    req.url = post_url;
    req.body = body_str;
    req.allow_redirects = false;
    req.forbid_https_downgrade = true;
    req.idle_timeout_ms = call_timeout_ms;
    req.total_timeout_ms = call_timeout_ms;
    req.headers.emplace_back("Content-Type", "application/json");
    req.headers.emplace_back("Accept", "application/json, text/event-stream");
    if (auto hdr_res = appendConfiguredHeaders(req); !hdr_res) {
      return hdr_res.error();
    }

    waiter = std::make_shared<LegacySseSession::PendingWaiter>();
    {
      std::lock_guard<std::mutex> lk(sess->mu);
      if (sess->stream_closed) {
        return Error::make(ErrorDomain::Mcp, "MCP_SSE_CLOSED",
                           sess->close_error.empty() ? "MCP SSE stream closed" : sess->close_error);
      }
      sess->pending[req_id] = waiter;
    }

    auto post_res = http_->sendBuffered(req, stop, 4u * 1024u * 1024u);
    if (!post_res) {
      std::lock_guard<std::mutex> lk(sess->mu);
      sess->pending.erase(req_id);
      return post_res.error();
    }
    const int status = post_res.value().first.status_code;
    if (status >= 200 && status < 300) {
      clearAuthFailure();
      post_body = std::move(post_res.value().second);
      post_succeeded = true;
      break;
    }

    {
      std::lock_guard<std::mutex> lk(sess->mu);
      sess->pending.erase(req_id);
    }
    if (cfg_.auth_mode == "oauth") {
      const std::string www_auth = post_res.value().first.headerValue("www-authenticate");
      if (status == 403 && McpOAuthClient::isInsufficientScopeChallenge(www_auth)) {
        recordAuthFailure(McpAuthorizationReason::Scope, www_auth);
        return makeAuthRequiredError(McpAuthorizationReason::Scope);
      }
      if (status == 401) {
        if (attempt == 0) {
          // 遇到 401 时执行单次锁内被动刷新并以干净的 pending[req_id] 重发 POST
          auto resolved_url_res = resolveTemplateValue(cfg_.url);
          if (!resolved_url_res) return resolved_url_res.error();
          compat::McpServerConfig oauth_cfg = cfg_;
          oauth_cfg.url = std::move(resolved_url_res.value());
          McpOAuthClient oauth(std::move(oauth_cfg), http_, creds_);
          auto refreshed = oauth.refreshOnUnauthorizedPassive(used_oauth_token, www_auth, stop);
          if (!refreshed.ok()) {
            const auto reason = refreshed.reason.value_or(McpAuthorizationReason::Rejected);
            recordAuthFailure(reason, www_auth);
            return makeAuthRequiredError(reason, refreshed.error);
          }
          used_oauth_token = refreshed.access_token;
          {
            std::lock_guard<std::mutex> slk(session_mu_);
            oauth_bearer_token_ = refreshed.access_token;
          }
          continue;
        }
        recordAuthFailure(McpAuthorizationReason::Rejected, www_auth);
        return makeAuthRequiredError(McpAuthorizationReason::Rejected);
      }
    }
    return Error::make(ErrorDomain::Mcp, "MCP_HTTP_" + std::to_string(status),
                       "MCP SSE POST failed with HTTP " + std::to_string(status));
  }
  if (!post_succeeded) {
    recordAuthFailure(McpAuthorizationReason::Rejected);
    return makeAuthRequiredError(McpAuthorizationReason::Rejected);
  }

  if (!post_body.empty()) {
    try {
      auto direct = nlohmann::json::parse(post_body);
      if (direct.is_object() && (direct.contains("result") || direct.contains("error"))) {
        std::lock_guard<std::mutex> lk(sess->mu);
        sess->pending.erase(req_id);
        if (direct.contains("error") && direct["error"].is_object()) {
          const auto& err = direct["error"];
          const std::string msg =
              (err.contains("message") && err["message"].is_string())
                  ? err["message"].get<std::string>()
                  : std::string{"Unknown MCP RPC error"};
          return Error::make(ErrorDomain::Mcp, "MCP_RPC_ERROR", msg);
        }
        return direct.contains("result") ? direct["result"] : nlohmann::json::object();
      }
    } catch (...) {
    }
  }

  std::stop_callback wait_stop_cb(stop, [sess]() {
    {
      std::scoped_lock slk(sess->mu);
    }
    sess->cv.notify_all();
  });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(call_timeout_ms);
  std::unique_lock lk(sess->mu);
  sess->cv.wait_until(lk, deadline, [&]() {
    return waiter->done || stop.stop_requested() || closing_.load(std::memory_order_acquire);
  });
  if (!waiter->done) {
    sess->pending.erase(req_id);
    if (stop.stop_requested() || closing_.load(std::memory_order_acquire)) {
      return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP SSE call cancelled");
    }
    return Error::make(ErrorDomain::Mcp, "MCP_TIMEOUT", "Timed out waiting for MCP SSE response");
  }
  if (waiter->failed) {
    return Error::make(ErrorDomain::Mcp, "MCP_SSE_ERROR", waiter->error);
  }
  const auto& resp = waiter->response;
  if (resp.contains("error") && resp["error"].is_object()) {
    const auto& err = resp["error"];
    const std::string msg =
        (err.contains("message") && err["message"].is_string())
            ? err["message"].get<std::string>()
            : std::string{"Unknown MCP RPC error"};
    return Error::make(ErrorDomain::Mcp, "MCP_RPC_ERROR", msg);
  }
  return resp.contains("result") ? resp["result"] : nlohmann::json::object();
}

void McpClient::sendSseNotification(std::string_view method,
                                    const nlohmann::json& params,
                                    std::stop_token stop) {
  std::string post_url;
  {
    std::lock_guard<std::mutex> slk(session_mu_);
    if (!sse_) return;
    std::lock_guard<std::mutex> lk(sse_->mu);
    post_url = sse_->post_endpoint;
  }
  if (post_url.empty() || !http_) return;
  nlohmann::json payload = {{"jsonrpc", "2.0"}, {"method", std::string(method)}};
  if (!params.is_null()) payload["params"] = params;
  net::HttpRequest req;
  req.method = "POST";
  req.url = post_url;
  req.body = payload.dump();
  req.allow_redirects = false;
  req.forbid_https_downgrade = true;
  const int64_t budget = effectiveBudgetMs(10'000);
  req.idle_timeout_ms = budget;
  req.total_timeout_ms = budget;
  req.headers.emplace_back("Content-Type", "application/json");
  if (!appendConfiguredHeaders(req)) return;
  (void)http_->sendBuffered(req, stop, 65536u);
}

Result<void> McpClient::reinitializeStreamableSession(const std::string& failed_session_id,
                                                      std::stop_token stop) {
  std::lock_guard<std::mutex> rlk(reinit_mu_);
  {
    std::lock_guard<std::mutex> slk(session_mu_);
    // 若并发请求已完成重建并换上了新 session_id，直接复用
    if (!session_header_.empty() && session_header_ != failed_session_id) {
      return Result<void>::success();
    }
    session_header_.clear();
    negotiated_protocol_version_.clear();
  }
  initialized_.store(false, std::memory_order_release);
  return initialize(stop);
}

Result<nlohmann::json> McpClient::sendHttpJsonRpc(std::string_view method,
                                                  const nlohmann::json& params,
                                                  std::stop_token stop,
                                                  bool allow_session_retry) {
  if (!http_ || cfg_.url.empty()) {
    return Error::make(ErrorDomain::Mcp, "MCP_INVALID_URL", "MCP HTTP endpoint URL is empty");
  }

  auto resolved_url_res = resolveTemplateValue(cfg_.url);
  if (!resolved_url_res) return resolved_url_res.error();
  const std::string target_url = std::move(resolved_url_res.value());

  std::string used_oauth_token;
  if (cfg_.auth_mode == "oauth") {
    auto tok = resolvePassiveOAuthToken(stop);
    if (!tok) return tok.error();
    used_oauth_token = std::move(tok.value());
  }

  const int64_t req_id = next_id_.fetch_add(1, std::memory_order_relaxed);
  nlohmann::json payload = {
      {"jsonrpc", "2.0"},
      {"id", req_id},
      {"method", std::string(method)},
      {"params", params},
  };
  const std::string body_str = payload.dump();

  std::string sent_session_id;
  auto sendOnce = [&]() -> Result<std::pair<net::HttpResponseMeta, std::string>> {
    const int64_t budget = effectiveBudgetMs(toolCallTimeoutMs());
    net::HttpRequest req;
    req.method = "POST";
    req.url = target_url;
    req.body = body_str;
    req.allow_redirects = false;
    req.forbid_https_downgrade = true;
    req.idle_timeout_ms = budget;
    req.total_timeout_ms = budget;
    req.headers.emplace_back("Content-Type", "application/json");
    req.headers.emplace_back("Accept", "application/json, text/event-stream");
    if (auto hdr_res = appendConfiguredHeaders(req); !hdr_res) {
      return hdr_res.error();
    }
    sent_session_id.clear();
    {
      std::lock_guard<std::mutex> slk(session_mu_);
      if (method != "initialize") {
        if (!negotiated_protocol_version_.empty()) {
          req.headers.emplace_back("MCP-Protocol-Version", negotiated_protocol_version_);
        }
        if (!session_header_.empty()) {
          sent_session_id = session_header_;
          req.headers.emplace_back("Mcp-Session-Id", session_header_);
        }
      }
    }
    return http_->sendBuffered(req, stop, 8u * 1024u * 1024u);
  };

  auto res = sendOnce();
  if (!res) return res.error();

  // 非交互 401/403 处理：OAuth 模式仅尝试一次锁内被动刷新并重发，绝不弹浏览器
  if (cfg_.auth_mode == "oauth" && res.value().first.status_code == 401) {
    const std::string www_auth = res.value().first.headerValue("www-authenticate");
    compat::McpServerConfig oauth_cfg = cfg_;
    oauth_cfg.url = target_url;
    McpOAuthClient oauth(std::move(oauth_cfg), http_, creds_);
    auto refreshed = oauth.refreshOnUnauthorizedPassive(used_oauth_token, www_auth, stop);
    if (!refreshed.ok()) {
      const auto reason = refreshed.reason.value_or(McpAuthorizationReason::Rejected);
      recordAuthFailure(reason, www_auth);
      return makeAuthRequiredError(reason, refreshed.error);
    }
    {
      std::lock_guard<std::mutex> slk(session_mu_);
      oauth_bearer_token_ = refreshed.access_token;
    }
    res = sendOnce();
    if (!res) return res.error();
  }

  const auto& meta = res.value().first;
  const std::string& body = res.value().second;

  if (cfg_.auth_mode == "oauth") {
    const std::string www_auth = meta.headerValue("www-authenticate");
    if (meta.status_code == 403 && McpOAuthClient::isInsufficientScopeChallenge(www_auth)) {
      recordAuthFailure(McpAuthorizationReason::Scope, www_auth);
      return makeAuthRequiredError(McpAuthorizationReason::Scope);
    }
    if (meta.status_code == 401) {
      recordAuthFailure(McpAuthorizationReason::Rejected, www_auth);
      return makeAuthRequiredError(McpAuthorizationReason::Rejected);
    }
  }

  // Streamable HTTP 会话过期无缝重建：404 或带 session/not initialized 的 400 自动重建会话并重试一次
  if (allow_session_retry && method != "initialize" && !sent_session_id.empty() &&
      isStreamableSessionRejected(meta.status_code, body)) {
    auto reinit = reinitializeStreamableSession(sent_session_id, stop);
    if (!reinit) return reinit.error();
    return sendHttpJsonRpc(method, params, stop, /*allow_session_retry=*/false);
  }

  if (meta.status_code < 200 || meta.status_code >= 300) {
    return Error::make(ErrorDomain::Mcp, "MCP_HTTP_" + std::to_string(meta.status_code),
                       "MCP server returned HTTP " + std::to_string(meta.status_code));
  }

  clearAuthFailure();
  if (std::string sid = meta.headerValue("mcp-session-id"); !sid.empty()) {
    std::lock_guard<std::mutex> slk(session_mu_);
    session_header_ = std::move(sid);
  }

  std::string json_text = body;
  bool saw_tools_list_changed = false;
  if (meta.headerValue("content-type").find("text/event-stream") != std::string::npos) {
    std::string matched_data;
    std::string fallback_data;
    net::SseParser sse([&](const net::SseEvent& ev) {
      if (ev.data.empty()) return;
      try {
        auto cand = nlohmann::json::parse(ev.data);
        if (cand.is_object()) {
          if (!cand.contains("id") && cand.contains("method") && cand["method"].is_string()) {
            if (cand["method"].get<std::string>() == "notifications/tools/list_changed") {
              saw_tools_list_changed = true;
            }
            return;
          }
          fallback_data = ev.data;
          if (cand.contains("id") && cand["id"] == req_id) {
            matched_data = ev.data;
          }
        }
      } catch (...) {
      }
    });
    sse.feed(body);
    sse.finish();
    json_text = !matched_data.empty() ? std::move(matched_data) : std::move(fallback_data);
  }
  if (saw_tools_list_changed) {
    notifyToolsListChanged();
  }

  nlohmann::json resp;
  try {
    resp = nlohmann::json::parse(json_text);
  } catch (const std::exception& e) {
    return Error::make(ErrorDomain::Mcp, "MCP_BAD_JSON",
                       std::string("Invalid MCP JSON-RPC response: ") + e.what());
  }

  if (resp.contains("error") && resp["error"].is_object()) {
    const auto& err = resp["error"];
    return Error::make(ErrorDomain::Mcp, "MCP_RPC_ERROR",
                       err.contains("message") && err["message"].is_string()
                           ? err["message"].get<std::string>()
                           : "Unknown MCP RPC error");
  }
  return resp.contains("result") ? resp["result"] : nlohmann::json::object();
}

}  // namespace dsh::proto
