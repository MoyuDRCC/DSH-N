#include "proto/mcp_oauth_session.h"

#include "account/loopback_callback.h"
#include "base/crypto.h"
#include "compat/credential_template.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>

namespace dsh::proto {

namespace {

// RAII 敏感字符串擦除守卫，离开作用域即清除 PKCE verifier / state / 授权码
struct ScopedSecretWipe {
  std::string* target = nullptr;
  ~ScopedSecretWipe() {
    if (target && !target->empty()) {
      crypto::secureWipeMemory(target->data(), target->size());
      target->clear();
    }
  }
};

// 擦除 token 响应 JSON 内所有字符串（access_token / refresh_token / id_token），避免令牌留在堆上
void wipeJsonSecrets(nlohmann::json& j) {
  if (j.is_string()) {
    auto& s = j.get_ref<std::string&>();
    if (!s.empty()) crypto::secureWipeMemory(s.data(), s.size());
    s.clear();
  } else if (j.is_object()) {
    for (auto& item : j.items()) wipeJsonSecrets(item.value());
  } else if (j.is_array()) {
    for (auto& v : j) wipeJsonSecrets(v);
  }
}

struct JsonSecretWipe {
  nlohmann::json* target = nullptr;
  ~JsonSecretWipe() {
    if (target) wipeJsonSecrets(*target);
  }
};

// RAII HTTP 请求敏感凭据擦除守卫，确保换码结束后立即清除 tok_req.body 与 Basic Authorization 头
struct ScopedRequestWipe {
  net::HttpRequest* req = nullptr;
  ~ScopedRequestWipe() {
    if (!req) return;
    if (!req->body.empty()) {
      crypto::secureWipeMemory(req->body.data(), req->body.size());
      req->body.clear();
    }
    for (auto& [k, v] : req->headers) {
      if (!v.empty() && (k == "Authorization" || k == "authorization")) {
        crypto::secureWipeMemory(v.data(), v.size());
        v.clear();
      }
    }
  }
};

// 解析单个字符串中的凭据模板（若无 CredentialStore 仅在存在模板引用时返回缺失错误）
Result<std::string> resolveConfigTemplate(std::string_view raw,
                                          const std::shared_ptr<compat::CredentialStore>& creds) {
  if (creds) {
    return compat::resolveCredentialTemplates(raw, *creds);
  }
  const auto refs = compat::extractCredentialRefsFromString(raw);
  if (!refs.empty()) {
    return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL", refs.front());
  }
  return std::string(raw);
}

}  // namespace

std::string_view mcpOAuthPhaseName(McpOAuthPhase phase) noexcept {
  switch (phase) {
    case McpOAuthPhase::Starting:       return "starting";
    case McpOAuthPhase::WaitingBrowser: return "waiting-browser";
    case McpOAuthPhase::Exchanging:     return "exchanging";
    case McpOAuthPhase::Committing:     return "committing";
    case McpOAuthPhase::Succeeded:      return "succeeded";
    case McpOAuthPhase::Cancelled:      return "cancelled";
    case McpOAuthPhase::Failed:         return "failed";
  }
  return "failed";
}

McpOAuthSession::McpOAuthSession(compat::McpServerConfig cfg,
                                 std::shared_ptr<net::IHttpTransport> http,
                                 std::shared_ptr<compat::CredentialStore> creds,
                                 McpOAuthPhaseCallback on_phase_changed)
    : cfg_(std::move(cfg)),
      http_(std::move(http)),
      creds_(std::move(creds)),
      on_phase_changed_(std::move(on_phase_changed)) {}

std::string McpOAuthSession::authorizationUrl() const {
  std::lock_guard<std::mutex> lk(state_mu_);
  return authorization_url_;
}

std::string McpOAuthSession::lastError() const {
  std::lock_guard<std::mutex> lk(state_mu_);
  return last_error_;
}

void McpOAuthSession::transition(McpOAuthPhase next_phase, std::string url, std::string error) {
  std::string cb_url;
  std::string cb_err;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    authorization_url_ = (next_phase == McpOAuthPhase::WaitingBrowser) ? url : std::string{};
    last_error_ = (next_phase == McpOAuthPhase::Failed) ? error : std::string{};
    cb_url = authorization_url_;
    cb_err = last_error_;
  }
  phase_.store(next_phase, std::memory_order_release);
  if (on_phase_changed_) {
    on_phase_changed_(next_phase, cb_url, cb_err);
  }
}

McpOAuthSessionResult McpOAuthSession::run(std::stop_token stop,
                                           std::string_view www_authenticate_hint,
                                           int64_t authorization_timeout_ms,
                                           std::function<bool()> can_commit) {
  McpOAuthSessionResult result;
  auto finishFail = [&](std::string msg) -> McpOAuthSessionResult {
    transition(McpOAuthPhase::Failed, {}, msg);
    result.final_phase = McpOAuthPhase::Failed;
    result.error = std::move(msg);
    return result;
  };
  auto finishCancel = [&]() -> McpOAuthSessionResult {
    transition(McpOAuthPhase::Cancelled);
    result.final_phase = McpOAuthPhase::Cancelled;
    return result;
  };

  transition(McpOAuthPhase::Starting);
  if (stop.stop_requested()) return finishCancel();
  if (!http_) return finishFail("HTTP transport unavailable");
  if (!creds_) return finishFail("Credential store unavailable");

  // 展开配置 URL 与自定义请求头中的凭据模板
  compat::McpServerConfig resolved_cfg = cfg_;
  {
    auto url_res = resolveConfigTemplate(cfg_.url, creds_);
    if (!url_res) return finishFail("Missing credential: " + url_res.error().message);
    resolved_cfg.url = std::move(url_res.value());
    resolved_cfg.headers.clear();
    for (const auto& [k, v] : cfg_.headers) {
      auto hv = resolveConfigTemplate(v, creds_);
      if (!hv) return finishFail("Missing credential: " + hv.error().message);
      resolved_cfg.headers.emplace_back(k, std::move(hv.value()));
    }
  }
  if (!McpOAuthClient::isAllowedOAuthUrl(resolved_cfg.url)) {
    return finishFail("MCP OAuth requires HTTPS except for loopback HTTP");
  }

  McpOAuthClient oauth(resolved_cfg, http_, creds_);

  // 若调用方未提供 WWW-Authenticate 挑战头，主动轻探一次端点以收集 resource_metadata 与 scope
  std::string www_auth(www_authenticate_hint);
  if (www_auth.empty()) {
    net::HttpRequest probe_req;
    probe_req.method = "GET";
    probe_req.url = resolved_cfg.url;
    probe_req.allow_redirects = false;
    probe_req.forbid_https_downgrade = true;
    probe_req.block_cloud_metadata = true;
    probe_req.idle_timeout_ms = 10'000;
    probe_req.total_timeout_ms = 12'000;
    probe_req.headers.emplace_back("Accept", "application/json, text/event-stream");
    for (const auto& [k, v] : resolved_cfg.headers) {
      if (!k.empty()) probe_req.headers.emplace_back(k, v);
    }
    auto probe_res = http_->sendBuffered(probe_req, stop, 64u * 1024u);
    if (stop.stop_requested()) return finishCancel();
    if (probe_res) {
      www_auth = probe_res.value().first.headerValue("www-authenticate");
    }
  }

  auto meta_res = oauth.discoverMetadata(www_auth, stop);
  if (stop.stop_requested()) return finishCancel();
  if (!meta_res) return finishFail(meta_res.error().message);
  const auto& meta = meta_res.value();

  const std::string grant_hash = crypto::sha256Hex(oauth.grantKey());
  const std::string callback_path = "/mcp/oauth/callback/" + grant_hash.substr(0, 32);
  // 由 grantKey 派生固定回环端口：redirect_uri 跨会话稳定 → client_key 稳定 → 复用已注册的动态客户端
  // （rc.4 用固定 Web origin 作 redirectUri，DSH-N 用固定回环端口达到同样效果；端口占用时 start 会退回临时端口）
  const uint16_t preferred_port =
      static_cast<uint16_t>(43000 + (std::stoul(grant_hash.substr(32, 4), nullptr, 16) % 20000));

  // 支持复用缓存动态客户端遇到 invalid_client 时自动注销并重新动态注册一次
  for (int reg_attempt = 0; reg_attempt < 2; ++reg_attempt) {
    if (reg_attempt > 0) {
      transition(McpOAuthPhase::Starting);
      if (stop.stop_requested()) return finishCancel();
    }

    account::LoopbackCallbackServer cb;
    if (auto st = cb.start(callback_path, preferred_port); !st) {
      return finishFail(st.error().message);
    }
    const std::string redirect_uri = cb.redirectUri();

    auto client_res = oauth.ensureClientInfo(meta, redirect_uri, stop, /*force_reregister=*/reg_attempt > 0);
    if (stop.stop_requested()) {
      cb.close();
      return finishCancel();
    }
    if (!client_res) {
      cb.close();
      return finishFail(client_res.error().message);
    }
    McpOAuthClientInfo client_info = std::move(client_res.value());
    struct ClientInfoWiper {
      McpOAuthClientInfo* info;
      ~ClientInfoWiper() { info->wipeSecrets(); }
    } wipe_client_info{&client_info};

    // 生成密码学安全的 PKCE S256 verifier + challenge 与防 CSRF state
    std::array<uint8_t, 32> raw_verifier{};
    std::array<uint8_t, 32> raw_state{};
    if (!crypto::randomBytes(raw_verifier) || !crypto::randomBytes(raw_state)) {
      cb.close();
      return finishFail("Failed to generate cryptographic random bytes");
    }
    std::string verifier = crypto::toBase64Url(raw_verifier);
    std::string state = crypto::toBase64Url(raw_state);
    crypto::secureWipeMemory(raw_verifier.data(), raw_verifier.size());
    crypto::secureWipeMemory(raw_state.data(), raw_state.size());
    ScopedSecretWipe wipe_verifier{&verifier};
    ScopedSecretWipe wipe_state{&state};
    const std::string challenge = crypto::sha256Base64Url(verifier);

    std::string scope_str = McpOAuthClient::joinConfiguredScopes(resolved_cfg.oauth_scopes);
    if (scope_str.empty()) scope_str = meta.challenge_scope;

    std::string auth_url = meta.authorization_endpoint;
    auth_url += (auth_url.find('?') == std::string::npos) ? "?" : "&";
    auth_url += "response_type=code&client_id=" + McpOAuthClient::urlEncode(client_info.client_id) +
                "&redirect_uri=" + McpOAuthClient::urlEncode(redirect_uri) +
                "&code_challenge=" + McpOAuthClient::urlEncode(challenge) +
                "&code_challenge_method=S256" +
                "&state=" + McpOAuthClient::urlEncode(state);
    if (!meta.resource_uri.empty()) {
      auth_url += "&resource=" + McpOAuthClient::urlEncode(meta.resource_uri);
    }
    if (!scope_str.empty()) {
      auth_url += "&scope=" + McpOAuthClient::urlEncode(scope_str);
    }

    // 强校验授权页面 URL 仅限 HTTPS 或回环 HTTP
    if (!McpOAuthClient::isAllowedOAuthUrl(auth_url)) {
      cb.close();
      return finishFail("Refused unsafe OAuth authorization URL");
    }

    result.authorization_url = auth_url;
    transition(McpOAuthPhase::WaitingBrowser, auth_url);

    // 将 RFC 9207 iss 校验前置至 waitForCallback 内部，防止单次伪造回调中止会话
    const int64_t wait_ms = std::clamp<int64_t>(authorization_timeout_ms, 5'000, 900'000);
    auto cb_res = cb.waitForCallback(
        state, wait_ms, stop, meta.issuer, meta.authorization_response_iss_parameter_supported);
    if (!cb_res) {
      cb.markExpired();
      (void)cb.rejectLateCallbackWithGone(0);
      cb.close();
      if (stop.stop_requested() || cb_res.error().domain == ErrorDomain::Cancelled) {
        return finishCancel();
      }
      return finishFail(cb_res.error().message);
    }

    auto payload = std::move(cb_res.value());
    ScopedSecretWipe wipe_code{&payload.code};

    const bool can_reregister = (reg_attempt == 0 && client_info.dynamically_registered &&
                                 client_info.reused_from_cache && !meta.registration_endpoint.empty());

    if (payload.isError()) {
      cb.respondHtml(200, account::buildOAuthCallbackHtml(false));
      (void)cb.rejectLateCallbackWithGone(0);
      cb.close();
      if (payload.error == "access_denied") {
        return finishCancel();
      }
      if (payload.error == "invalid_client") {
        if (!client_info.pending_persist) {
          (void)oauth.invalidateDynamicClient(client_info.client_key);
        }
        if (can_reregister) continue;
        return finishFail("MCP OAuth client registration was rejected (invalid_client)");
      }
      return finishFail("MCP OAuth authorization was rejected");
    }

    cb.respondHtml(200, account::buildOAuthCallbackHtml(true));
    (void)cb.rejectLateCallbackWithGone(0);
    cb.close();

    if (stop.stop_requested()) return finishCancel();
    transition(McpOAuthPhase::Exchanging);

    std::string form = "grant_type=authorization_code&code=" + McpOAuthClient::urlEncode(payload.code) +
                       "&redirect_uri=" + McpOAuthClient::urlEncode(redirect_uri) +
                       "&code_verifier=" + McpOAuthClient::urlEncode(verifier);
    if (!meta.resource_uri.empty()) {
      form += "&resource=" + McpOAuthClient::urlEncode(meta.resource_uri);
    }
    ScopedSecretWipe wipe_form{&form};

    net::HttpRequest tok_req;
    tok_req.method = "POST";
    tok_req.url = meta.token_endpoint;
    tok_req.allow_redirects = false;
    tok_req.forbid_https_downgrade = true;
    tok_req.block_cloud_metadata = true;
    tok_req.idle_timeout_ms = 20'000;
    tok_req.total_timeout_ms = 25'000;
    tok_req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
    tok_req.headers.emplace_back("Accept", "application/json");
    McpOAuthClient::applyTokenEndpointClientAuth(client_info, tok_req, form);
    tok_req.body = std::move(form);
    ScopedRequestWipe wipe_tok_req{&tok_req};

    auto tok_res = http_->sendBuffered(tok_req, stop, 256u * 1024u);
    if (stop.stop_requested()) return finishCancel();
    if (!tok_res) return finishFail("OAuth authorization_code exchange request failed");

    const int tok_status = tok_res.value().first.status_code;
    std::string& tok_body = tok_res.value().second;
    ScopedSecretWipe wipe_tok_body{&tok_body};
    if (tok_status < 200 || tok_status >= 300) {
      if (McpOAuthClient::parseOAuthErrorCode(tok_body) == "invalid_client") {
        if (!client_info.pending_persist) {
          (void)oauth.invalidateDynamicClient(client_info.client_key);
        }
        if (can_reregister) continue;
        return finishFail("MCP OAuth client registration was rejected (invalid_client)");
      }
      return finishFail("OAuth authorization_code exchange failed with HTTP " + std::to_string(tok_status));
    }

    nlohmann::json token_json;
    JsonSecretWipe wipe_token_json{&token_json};
    try {
      token_json = nlohmann::json::parse(tok_body);
    } catch (...) {
      return finishFail("OAuth token endpoint returned invalid JSON");
    }
    if (!token_json.is_object() || !token_json.contains("access_token") ||
        !token_json["access_token"].is_string() || token_json["access_token"].get<std::string>().empty()) {
      return finishFail("OAuth token response missing access_token");
    }
    const std::string access_token = token_json["access_token"].get<std::string>();

    if (stop.stop_requested() || (can_commit && !can_commit())) return finishCancel();

    // 进入 Committing 后忽略 stop，并通过 can_commit 守卫避免与并发登出/退休竞态写回新令牌
    transition(McpOAuthPhase::Committing);
    if (can_commit && !can_commit()) return finishCancel();

    // 延迟至提交阶段再落盘动态客户端记录（先于 Grant），防止取消授权遗留孤儿客户端记录
    if (client_info.pending_persist) {
      auto persist_res = oauth.persistDynamicClientInfo(client_info);
      if (!persist_res) {
        return finishFail("Failed to persist MCP OAuth client registration: " +
                          persist_res.error().message);
      }
      client_info.pending_persist = false;
    }
    if (can_commit && !can_commit()) {
      if (client_info.dynamically_registered && !client_info.reused_from_cache) {
        (void)oauth.invalidateDynamicClient(client_info.client_key);
      }
      return finishCancel();
    }
    auto commit_res =
        oauth.commitGrant(meta, client_info.client_id, client_info.client_key, token_json, can_commit);
    if (!commit_res) {
      if (commit_res.error().domain == ErrorDomain::Cancelled) {
        if (client_info.dynamically_registered && !client_info.reused_from_cache) {
          (void)oauth.invalidateDynamicClient(client_info.client_key);
        }
        return finishCancel();
      }
      return finishFail("Failed to commit MCP OAuth grant: " + commit_res.error().message);
    }

    transition(McpOAuthPhase::Succeeded);
    result.final_phase = McpOAuthPhase::Succeeded;
    result.access_token = access_token;
    return result;
  }

  return finishFail("MCP OAuth client registration was rejected (invalid_client)");
}

}  // namespace dsh::proto
