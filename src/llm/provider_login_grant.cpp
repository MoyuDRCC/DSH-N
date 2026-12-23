#include "llm/provider_login.h"

#include "account/loopback_callback.h"
#include "base/crypto.h"
#include "llm/provider_login_internal.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dsh::llm {

// ---- Meta（设备码 + Model API key mint）----

constexpr const char* kMetaClientId = "1031625952748946";
constexpr const char* kMetaDeviceAuthUrl = "https://auth.meta.com/oidc/device/authorization/";
constexpr const char* kMetaDeviceTokenUrl = "https://auth.meta.com/oidc/device/token/";
constexpr const char* kMetaKeyMintUrl = "https://api.meta.ai/muse-code/key";
constexpr int64_t kMetaApiKeyLifetimeMs = 24 * 60 * 60 * 1000;

Result<std::string> mintMetaApiKey(const std::string& identity_token, net::IHttpTransport& transport,
                                   std::stop_token stop, int64_t timeout_ms = kRequestTimeoutMs) {
  auto res = httpRequest(transport, "POST", kMetaKeyMintUrl,
                         {{"Accept", "application/json"},
                          {"Authorization", "Bearer " + identity_token},
                          {"Content-Type", "application/json"},
                          {"x-api-version", "1.0.0"}},
                         "{}", stop, timeout_ms);
  if (!res) return res.error();
  auto j = parseJson(res.value().body);
  if (res.value().status == 401 || res.value().status == 403) {
    return loginError("META_SESSION_EXPIRED",
                      "Meta session expired (status " + std::to_string(res.value().status) +
                          "). Run \`/login meta\` to sign in again.");
  }
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("META_KEY_MINT_FAILED",
                      "Meta API key mint failed with status " + std::to_string(res.value().status));
  }
  const std::string api_key = j ? jsonString(*j, "api_key") : std::string{};
  if (api_key.empty()) return loginError("META_KEY_MINT_FAILED", "Meta did not issue an API key.");
  return api_key;
}

Result<void> runMetaLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  auto dc = httpRequest(transport, "POST", kMetaDeviceAuthUrl,
                        {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                        joinForm({{"client_id", kMetaClientId}}), stop);
  if (!dc) return dc.error();
  if (dc.value().status < 200 || dc.value().status >= 300) {
    return loginError("DEVICE_CODE_REQUEST_FAILED",
                      "Meta device authorization failed with status " + std::to_string(dc.value().status));
  }
  auto dj = parseJson(dc.value().body);
  if (!dj) return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid Meta device authorization response");
  const std::string device_code = jsonString(*dj, "device_code");
  const std::string user_code = jsonString(*dj, "user_code");
  const std::string verification_uri = jsonString(*dj, "verification_uri");
  const std::string verification_uri_complete = jsonString(*dj, "verification_uri_complete");
  const std::string chosen_uri = isHttpsUrl(verification_uri_complete) ? verification_uri_complete
                               : (isHttpsUrl(verification_uri) ? verification_uri : std::string{});
  if (device_code.empty() || user_code.empty() || chosen_uri.empty()) {
    return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid Meta device authorization response");
  }
  const auto interval = jsonNumber(*dj, "interval");
  const auto expires_in = jsonNumber(*dj, "expires_in");
  session.notify(compat::AuthorizationNotice{
      "Enter this code on the verification page to finish signing in.", chosen_uri, user_code});
  const int64_t expires_at_ms = nowMs() + (expires_in.value_or(0) > 0 ? *expires_in : 15 * 60) * 1000;
  auto poll = [&]() -> DevicePollResult {
    auto tr = httpRequest(transport, "POST", kMetaDeviceTokenUrl,
                          {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                          joinForm({{"grant_type", "urn:ietf:params:oauth:grant-type:device_code"},
                                    {"device_code", device_code},
                                    {"client_id", kMetaClientId}}),
                          stop);
    if (!tr) return DevicePollResult{DevicePollResult::Kind::Failed, {}, tr.error().message};
    auto j = parseJson(tr.value().body);
    if (tr.value().status >= 200 && tr.value().status < 300 && j) {
      const std::string access = jsonString(*j, "access_token");
      if (!access.empty()) return DevicePollResult{DevicePollResult::Kind::Complete, nlohmann::json{{"identity", access}}, {}};
    }
    const std::string err = j ? jsonString(*j, "error") : std::string{};
    if (err == "authorization_pending") return DevicePollResult{DevicePollResult::Kind::Pending, {}, {}};
    if (err == "slow_down") {
      return DevicePollResult{DevicePollResult::Kind::SlowDown, {}, {}, slowDownIntervalMs(*j)};
    }
    if (err == "access_denied") return DevicePollResult{DevicePollResult::Kind::Failed, {}, "Meta login was denied."};
    if (err == "expired_token") {
      return DevicePollResult{DevicePollResult::Kind::Failed, {},
                              "Meta device authorization expired. Please restart login."};
    }
    return DevicePollResult{DevicePollResult::Kind::Failed, {},
                            "Meta device token request failed with status " +
                                std::to_string(tr.value().status)};
  };
  auto tok = pollDeviceCode(poll, (interval.value_or(0) > 0 ? *interval : 5) * 1000, expires_at_ms, stop,
                            /*wait_before_first_poll=*/true);
  if (!tok) return tok.error();
  const std::string identity_token = tok.value()["identity"].get<std::string>();
  session.notify(compat::AuthorizationNotice{"Enabling Meta Model API access...", std::nullopt, std::nullopt});
  auto key = mintMetaApiKey(identity_token, transport, stop);
  if (!key) return key.error();
  return session.commit(nlohmann::json{{"type", "oauth"},
                                       {"refresh", identity_token},
                                       {"access", key.value()},
                                       {"expires", nowMs() + kMetaApiKeyLifetimeMs}});
}

// ---- Anthropic（Claude Pro/Max：浏览器 PKCE / copy_code）----

constexpr const char* kAnthropicClientId = "9d1c250a-e61b-44d9-88ed-5944d1962f5e";
constexpr const char* kAnthropicAuthorizeUrl = "https://claude.ai/oauth/authorize";
constexpr const char* kAnthropicTokenUrl = "https://platform.claude.com/v1/oauth/token";
constexpr const char* kAnthropicScopes =
    "org:create_api_key user:profile user:inference user:sessions:claude_code user:mcp_servers user:file_upload";
constexpr const char* kAnthropicCopyCodeRedirectUri = "https://platform.claude.com/oauth/code/callback";
constexpr uint16_t kAnthropicPreferredPort = 53692;

std::string buildAnthropicAuthorizeUrl(const std::string& challenge, const std::string& state,
                                       const std::string& redirect_uri) {
  return std::string(kAnthropicAuthorizeUrl) + "?code=true&client_id=" + formUrlEncode(kAnthropicClientId) +
         "&response_type=code&redirect_uri=" + formUrlEncode(redirect_uri) + "&scope=" +
         formUrlEncode(kAnthropicScopes) + "&code_challenge=" + formUrlEncode(challenge) +
         "&code_challenge_method=S256&state=" + formUrlEncode(state);
}

// 交换授权码：POST JSON {grant_type, client_id, code, state, redirect_uri, code_verifier}
Result<nlohmann::json> exchangeAnthropicCode(const std::string& code, const std::string& state,
                                            const std::string& verifier, const std::string& redirect_uri,
                                            net::IHttpTransport& transport, std::stop_token stop) {
  auto res = httpRequest(transport, "POST", kAnthropicTokenUrl,
                         {{"Content-Type", "application/json"}, {"Accept", "application/json"}},
                         nlohmann::json{{"grant_type", "authorization_code"},
                                        {"client_id", kAnthropicClientId},
                                        {"code", code},
                                        {"state", state},
                                        {"redirect_uri", redirect_uri},
                                        {"code_verifier", verifier}}
                             .dump(),
                         stop);
  if (!res) return res.error();
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("ANTHROPIC_TOKEN_EXCHANGE_FAILED",
                      "Anthropic token exchange failed. status=" + std::to_string(res.value().status));
  }
  auto j = parseJson(res.value().body);
  if (!j) return loginError("INVALID_TOKEN_RESPONSE", "Anthropic token exchange returned invalid JSON");
  const std::string access = jsonString(*j, "access_token");
  const std::string refresh = jsonString(*j, "refresh_token");
  const auto expires_in = jsonNumber(*j, "expires_in");
  if (access.empty() || refresh.empty() || !expires_in) {
    return loginError("INVALID_TOKEN_RESPONSE", "Anthropic token exchange response missing fields");
  }
  return nlohmann::json{{"type", "oauth"},
                        {"refresh", refresh},
                        {"access", access},
                        {"expires", nowMs() + *expires_in * 1000 - 5 * 60 * 1000}};
}

Result<void> runAnthropicCopyCodeLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  uint8_t verifier_bytes[32]{};
  crypto::randomBytes(verifier_bytes);
  const std::string verifier = crypto::toBase64Url(verifier_bytes);
  const std::string challenge = crypto::sha256Base64Url(verifier);
  session.notify(compat::AuthorizationNotice{
      "Complete login in your browser, then copy the code Anthropic shows and paste it here.",
      buildAnthropicAuthorizeUrl(challenge, verifier, kAnthropicCopyCodeRedirectUri), std::nullopt});
  compat::AuthorizationPrompt prompt;
  prompt.kind = "text";
  prompt.message = "Paste the code Anthropic shows after you sign in:";
  prompt.placeholder = "code#state";
  auto input = session.prompt(prompt);
  if (!input) return input.error();
  const ParsedAuthInput parsed = parseAuthorizationInput(input.value().value_or(""));
  if (!parsed.state.empty() && parsed.state != verifier) {
    return loginError("STATE_MISMATCH", "OAuth state mismatch");
  }
  if (parsed.code.empty()) return loginError("MISSING_AUTHORIZATION_CODE", "Missing authorization code");
  session.notify(compat::AuthorizationNotice{"Exchanging authorization code for tokens...", std::nullopt,
                                             std::nullopt});
  auto tokens = exchangeAnthropicCode(parsed.code, parsed.state.empty() ? verifier : parsed.state, verifier,
                                      kAnthropicCopyCodeRedirectUri, transport, stop);
  if (!tokens) return tokens.error();
  return session.commit(tokens.value());
}

Result<void> runAnthropicBrowserLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  uint8_t verifier_bytes[32]{};
  crypto::randomBytes(verifier_bytes);
  const std::string verifier = crypto::toBase64Url(verifier_bytes);
  const std::string challenge = crypto::sha256Base64Url(verifier);

  // 首选 53692（可被转发进容器/SSH），占用时退回临时端口；都没有回调则只可粘贴
  dsh::account::LoopbackCallbackServer callback;
  bool has_cb = false;
  {
    auto started = callback.start("/callback", kAnthropicPreferredPort);
    if (started.ok()) {
      has_cb = true;
    } else {
      callback.close();
      auto retry = callback.start("/callback", 0);
      has_cb = static_cast<bool>(retry);
    }
  }
  if (has_cb) callback.setHostAlias("localhost");
  // 上游 redirectHost=localhost：redirect_uri 用 localhost 主机名（回调服务器仍只监听 127.0.0.1）
  const std::string redirect_uri =
      has_cb ? ("http://localhost:" + std::to_string(callback.port()) + "/callback")
             : std::string("http://localhost:53692/callback");
  session.notify(compat::AuthorizationNotice{
      "Complete login in your browser. If the browser is on another machine, paste the final redirect URL here.",
      buildAnthropicAuthorizeUrl(challenge, verifier, redirect_uri), std::nullopt});

  std::mutex mu;
  std::condition_variable cv;
  bool prompt_done = false;
  bool cb_done = false;
  std::optional<Result<std::optional<std::string>>> prompt_result;
  std::optional<Result<dsh::account::OAuthCallbackPayload>> cb_result;
  std::stop_source prompt_cancel;
  std::stop_source cb_cancel;

  std::thread prompt_thread([&]() {
    compat::AuthorizationPrompt prompt;
    prompt.kind = "text";
    prompt.message = "Complete login in your browser, or paste the authorization code / redirect URL here:";
    prompt.placeholder = redirect_uri;
    prompt.signal = prompt_cancel.get_token();
    auto res = session.prompt(prompt);
    {
      std::lock_guard<std::mutex> lock(mu);
      prompt_result = std::move(res);
      prompt_done = true;
    }
    cv.notify_all();
  });
  std::thread cb_thread;
  if (has_cb) {
    cb_thread = std::thread([&]() {
      auto res = callback.waitForCallback(verifier, 10 * 60 * 1000, cb_cancel.get_token());
      {
        std::lock_guard<std::mutex> lock(mu);
        cb_result = std::move(res);
        cb_done = true;
      }
      cv.notify_all();
    });
  }

  std::string code;
  std::string state = verifier;
  Error failure = Error::make(ErrorDomain::Credential, "CANCELLED", "login cancelled");
  bool got_code = false;
  bool callback_won = false;
  {
    std::unique_lock<std::mutex> lock(mu);
    while (!prompt_done && !cb_done && !stop.stop_requested()) {
      cv.wait_for(lock, std::chrono::milliseconds(100));
    }
    callback_won = cb_done && !prompt_done;
    if (stop.stop_requested()) {
      prompt_cancel.request_stop();
      cb_cancel.request_stop();
    } else if (callback_won) {
      prompt_cancel.request_stop();
    } else {
      cb_cancel.request_stop();
    }

    if (callback_won) {
      auto payload = std::move(cb_result);
      if (payload && payload->ok()) {
        if (!payload->value().error.empty()) {
          failure = loginError("ANTHROPIC_AUTHORIZATION_FAILED",
                               "Anthropic authorization failed: " + payload->value().error);
        } else if (payload->value().code.empty()) {
          failure = loginError("MISSING_AUTHORIZATION_CODE", "Missing authorization code");
        } else {
          code = payload->value().code;
          got_code = true;
        }
      } else if (payload) {
        failure = payload->error();
      }
    } else {
      auto pr = std::move(prompt_result);
      if (pr && pr->ok()) {
        const ParsedAuthInput parsed = parseAuthorizationInput(pr->value().value_or(""));
        if (!parsed.state.empty() && parsed.state != verifier) {
          failure = loginError("STATE_MISMATCH", "OAuth state mismatch");
        } else if (parsed.code.empty()) {
          failure = loginError("MISSING_AUTHORIZATION_CODE", "Missing authorization code");
        } else {
          code = parsed.code;
          state = parsed.state.empty() ? verifier : parsed.state;
          got_code = true;
        }
      } else if (pr) {
        failure = pr->error();
      }
    }
  }
  if (prompt_thread.joinable()) prompt_thread.join();
  if (cb_thread.joinable()) cb_thread.join();
  if (callback_won) callback.respondHtml(got_code ? 200 : 400, dsh::account::buildOAuthCallbackHtml(got_code));
  callback.close();
  if (!got_code) return failure;

  session.notify(compat::AuthorizationNotice{"Exchanging authorization code for tokens...", std::nullopt,
                                             std::nullopt});
  auto tokens = exchangeAnthropicCode(code, state, verifier, redirect_uri, transport, stop);
  if (!tokens) return tokens.error();
  return session.commit(tokens.value());
}

Result<void> runAnthropicLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  auto choice = session.prompt(compat::AuthorizationPrompt{
      "select", "Select Anthropic login method:", std::nullopt,
      {{"browser", "Browser login (default)", std::nullopt},
       {"copy_code", "Copy code login (headless)", std::nullopt}}});
  if (!choice) return choice.error();
  const std::string method = choice.value().value_or("");
  if (method == "copy_code") return runAnthropicCopyCodeLogin(session, transport);
  if (method != "browser") return loginError("UNKNOWN_LOGIN_METHOD", "Unknown Anthropic login method: " + method);
  return runAnthropicBrowserLogin(session, transport);
}

// ---- 交互式 api-key 登录（pi-ai envApiKeyAuth.login：secret 提问 → {type:'api_key', key}）----
Result<void> runApiKeyLogin(compat::AuthorizationSession& session, const std::string& api_key_name) {
  auto res = session.prompt(compat::AuthorizationPrompt{"secret", "Enter " + api_key_name, std::nullopt, {}});
  if (!res) return res.error();
  const std::string key = res.value().value_or("");
  if (key.empty()) return loginError("INVALID_API_KEY", "API key must not be empty");
  // seam 的 commit 看到 kind: api-key 会写 kind: api-key + key 的记录（不是 grant 载荷）
  return session.commit(nlohmann::json{{"kind", "api-key"}, {"key", key}});
}

// ---- Cloudflare：api-key + account ID（AI Gateway 还要 gateway ID），记录带 env 映射（pi-ai cloudflare-auth.js）----
Result<void> runCloudflareApiKeyLogin(compat::AuthorizationSession& session, bool with_gateway) {
  auto key = session.prompt(compat::AuthorizationPrompt{"secret", "Enter Cloudflare API key", std::nullopt, {}});
  if (!key) return key.error();
  const std::string api_key = key.value().value_or("");
  if (api_key.empty()) return loginError("INVALID_API_KEY", "API key must not be empty");
  auto account = session.prompt(compat::AuthorizationPrompt{"text", "Enter Cloudflare account ID", std::nullopt, {}});
  if (!account) return account.error();
  if (account.value().value_or("").empty()) {
    return loginError("INVALID_API_KEY", "Cloudflare account ID must not be empty");
  }
  nlohmann::json env = nlohmann::json::object();
  env["CLOUDFLARE_ACCOUNT_ID"] = account.value().value_or("");
  if (with_gateway) {
    auto gateway =
        session.prompt(compat::AuthorizationPrompt{"text", "Enter Cloudflare AI Gateway ID", std::nullopt, {}});
    if (!gateway) return gateway.error();
    if (gateway.value().value_or("").empty()) {
      return loginError("INVALID_API_KEY", "Cloudflare AI Gateway ID must not be empty");
    }
    env["CLOUDFLARE_GATEWAY_ID"] = gateway.value().value_or("");
  }
  return session.commit(nlohmann::json{{"kind", "api-key"}, {"key", api_key}, {"env", std::move(env)}});
}

// ---- Amazon Bedrock：api-key 变体（select 三种方式；pi-ai providers/amazon-bedrock.js）----
Result<void> runBedrockLogin(compat::AuthorizationSession& session) {
  auto choice = session.prompt(compat::AuthorizationPrompt{
      "select", "Select Amazon Bedrock authentication method:", std::nullopt,
      {{"bearer-token", "Bearer token", std::nullopt},
       {"aws-profile", "AWS profile", std::nullopt},
       {"credential-chain", "Existing AWS credential chain", std::nullopt}}});
  if (!choice) return choice.error();
  const std::string method = choice.value().value_or("");
  if (method == "bearer-token") {
    auto token = session.prompt(
        compat::AuthorizationPrompt{"secret", "Enter Amazon Bedrock bearer token", std::nullopt, {}});
    if (!token) return token.error();
    const std::string value = token.value().value_or("");
    if (value.empty()) return loginError("INVALID_API_KEY", "Bearer token must not be empty");
    return session.commit(nlohmann::json{{"kind", "api-key"}, {"key", value}});
  }
  if (method != "aws-profile" && method != "credential-chain") {
    return loginError("UNKNOWN_LOGIN_METHOD", "Unknown Amazon Bedrock auth method: " + method);
  }
  session.notify(compat::AuthorizationNotice{
      "Amazon Bedrock supports AWS profiles, IAM credentials, and role-based credentials.",
      "https://docs.aws.amazon.com/sdkref/latest/guide/standardized-credentials.html", std::nullopt});
  if (method == "aws-profile") {
    auto profile = session.prompt(compat::AuthorizationPrompt{"text", "Enter AWS profile name", std::nullopt, {}});
    if (!profile) return profile.error();
    return session.commit(nlohmann::json{{"kind", "api-key"},
                                          {"env", {{"AWS_PROFILE", profile.value().value_or("")}}}});
  }
  auto cont = session.prompt(
      compat::AuthorizationPrompt{"text", "Configure AWS credentials, then press Enter to continue", std::nullopt, {}});
  if (!cont) return cont.error();
  return session.commit(nlohmann::json{{"kind", "api-key"}});
}

// ---- Google Vertex AI：api-key 变体（select 三种方式；pi-ai providers/google-vertex.js）----
Result<void> runVertexLogin(compat::AuthorizationSession& session) {
  auto choice = session.prompt(compat::AuthorizationPrompt{
      "select", "Select Google Vertex AI authentication method:", std::nullopt,
      {{"api-key", "Google Cloud API key", std::nullopt},
       {"adc", "Application Default Credentials", std::nullopt},
       {"service-account", "Service account credentials file", std::nullopt}}});
  if (!choice) return choice.error();
  const std::string method = choice.value().value_or("");
  if (method == "api-key") {
    auto key = session.prompt(
        compat::AuthorizationPrompt{"secret", "Enter Google Cloud API key", std::nullopt, {}});
    if (!key) return key.error();
    const std::string value = key.value().value_or("");
    if (value.empty()) return loginError("INVALID_API_KEY", "API key must not be empty");
    return session.commit(nlohmann::json{{"kind", "api-key"}, {"key", value}});
  }
  if (method != "adc" && method != "service-account") {
    return loginError("UNKNOWN_LOGIN_METHOD", "Unknown Google Vertex AI auth method: " + method);
  }
  session.notify(compat::AuthorizationNotice{
      method == "adc"
          ? "Run \`gcloud auth application-default login\`, then provide the project and location."
          : "Provide a service account credentials file, project, and location.",
      "https://cloud.google.com/docs/authentication/provide-credentials-adc", std::nullopt});
  auto project = session.prompt(
      compat::AuthorizationPrompt{"text", "Enter Google Cloud project ID", std::nullopt, {}});
  if (!project) return project.error();
  auto location = session.prompt(
      compat::AuthorizationPrompt{"text", "Enter Google Cloud location", std::nullopt, {}});
  if (!location) return location.error();
  nlohmann::json env = nlohmann::json::object();
  env["GOOGLE_CLOUD_PROJECT"] = project.value().value_or("");
  env["GOOGLE_CLOUD_LOCATION"] = location.value().value_or("");
  if (method == "service-account") {
    auto path = session.prompt(compat::AuthorizationPrompt{
        "text", "Enter service account credentials file path", std::nullopt, {}});
    if (!path) return path.error();
    env["GOOGLE_APPLICATION_CREDENTIALS"] = path.value().value_or("");
  }
  return session.commit(nlohmann::json{{"kind", "api-key"}, {"env", std::move(env)}});
}

// ---- Radius gateway OAuth（浏览器 PKCE / 设备码；pi-ai auth/oauth/radius.js）----

constexpr const char* kRadiusGateway = "https://radius.pi.dev";
constexpr const char* kRadiusClientId = "pi-gateway";
constexpr const char* kRadiusScope = "gateway offline_access";
constexpr const char* kRadiusRedirectUri = "http://127.0.0.1:1456/oauth/callback";
constexpr int64_t kRadiusExpirySkewMs = 60'000;

// 把 gateway 的 /v1/oauth/token 响应转成 grant；非 2xx 时带 oauth error 字段返回
struct RadiusTokenResult {
  bool ok = false;
  nlohmann::json grant;
  std::string oauth_error;
  std::string message;
};

RadiusTokenResult requestRadiusToken(net::IHttpTransport& transport, const std::string& form, std::stop_token stop) {
  RadiusTokenResult out;
  auto res = httpRequest(transport, "POST", std::string(kRadiusGateway) + "/v1/oauth/token",
                         {{"accept", "application/json"}, {"content-type", "application/x-www-form-urlencoded"}},
                         form, stop);
  if (!res) {
    out.message = res.error().message;
    return out;
  }
  auto j = parseJson(res.value().body);
  if (res.value().status < 200 || res.value().status >= 300) {
    if (j) out.oauth_error = jsonString(*j, "error");
    const std::string desc = j ? jsonString(*j, "error_description") : std::string{};
    out.message = "Radius OAuth token request failed: " +
                  (!out.oauth_error.empty() ? out.oauth_error + (desc.empty() ? "" : ": " + desc)
                                            : (desc.empty() ? std::to_string(res.value().status) : desc));
    return out;
  }
  if (!j) {
    out.message = "Radius OAuth token response is not JSON";
    return out;
  }
  const std::string access = jsonString(*j, "access_token");
  const std::string refresh = jsonString(*j, "refresh_token");
  const auto expires_in = jsonNumber(*j, "expires_in");
  if (access.empty() || refresh.empty() || !expires_in) {
    out.message = "Radius OAuth token response is missing fields";
    return out;
  }
  out.ok = true;
  out.grant = nlohmann::json{{"type", "oauth"},
                             {"access", access},
                             {"refresh", refresh},
                             {"expires", nowMs() + *expires_in * 1000 - kRadiusExpirySkewMs}};
  if (j->contains("scope") && (*j)["scope"].is_string()) out.grant["scope"] = (*j)["scope"];
  return out;
}

Result<void> runRadiusDeviceLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport,
                                  std::stop_token stop) {
  auto dc = httpRequest(transport, "POST", std::string(kRadiusGateway) + "/v1/oauth/device",
                        {{"accept", "application/json"}, {"content-type", "application/x-www-form-urlencoded"}},
                        joinForm({{"client_id", kRadiusClientId}, {"scope", kRadiusScope}}), stop);
  if (!dc) return dc.error();
  if (dc.value().status < 200 || dc.value().status >= 300) {
    return loginError("DEVICE_CODE_REQUEST_FAILED",
                      "Radius OAuth device authorization failed (HTTP " + std::to_string(dc.value().status) + ")");
  }
  auto dj = parseJson(dc.value().body);
  if (!dj) return loginError("INVALID_DEVICE_CODE_RESPONSE", "Radius OAuth device response is not JSON");
  const std::string device_code = jsonString(*dj, "device_code");
  const std::string user_code = jsonString(*dj, "user_code");
  const std::string verification_uri = jsonString(*dj, "verification_uri");
  const auto expires_in = jsonNumber(*dj, "expires_in");
  if (device_code.empty() || user_code.empty() ||
      !(verification_uri.starts_with("https://") || verification_uri.starts_with("http://")) || !expires_in) {
    return loginError("INVALID_DEVICE_CODE_RESPONSE", "Radius OAuth device response is missing required fields");
  }
  session.notify(compat::AuthorizationNotice{
      "Enter this code on the verification page to finish signing in.", verification_uri, user_code});
  const int64_t expires_at_ms = nowMs() + *expires_in * 1000;
  auto poll = [&]() -> DevicePollResult {
    auto tr = requestRadiusToken(transport,
                                 joinForm({{"grant_type", "urn:ietf:params:oauth:grant-type:device_code"},
                                           {"client_id", kRadiusClientId},
                                           {"device_code", device_code}}),
                                 stop);
    if (tr.ok) return DevicePollResult{DevicePollResult::Kind::Complete, tr.grant, {}};
    if (tr.oauth_error == "authorization_pending") return DevicePollResult{DevicePollResult::Kind::Pending, {}, {}};
    if (tr.oauth_error == "slow_down") return DevicePollResult{DevicePollResult::Kind::SlowDown, {}, {}};
    if (tr.oauth_error == "expired_token") {
      return DevicePollResult{DevicePollResult::Kind::Failed, {}, "Device authorization expired."};
    }
    if (tr.oauth_error == "access_denied") {
      return DevicePollResult{DevicePollResult::Kind::Failed, {}, "Device authorization was denied."};
    }
    return DevicePollResult{DevicePollResult::Kind::Failed, {}, tr.message};
  };
  auto interval = jsonNumber(*dj, "interval");
  auto tok = pollDeviceCode(poll, (interval.value_or(0) > 0 ? *interval : 5) * 1000, expires_at_ms, stop);
  if (!tok) return tok.error();
  return session.commit(tok.value());
}

Result<void> runRadiusBrowserLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  auto disc = httpRequest(transport, "GET", std::string(kRadiusGateway) + "/v1/oauth",
                          {{"accept", "application/json"}}, "", stop);
  if (!disc) return disc.error();
  if (disc.value().status < 200 || disc.value().status >= 300) {
    return loginError("RADIUS_DISCOVERY_FAILED",
                      "Could not load Radius OAuth config from the gateway: " +
                          std::to_string(disc.value().status));
  }
  auto dj = parseJson(disc.value().body);
  if (!dj) return loginError("RADIUS_DISCOVERY_FAILED", "Invalid Radius OAuth config from the gateway");
  const std::string endpoint = jsonString(*dj, "authorizationEndpoint");
  if (!(endpoint.starts_with("https://") || endpoint.starts_with("http://"))) {
    return loginError("RADIUS_DISCOVERY_FAILED", "Invalid Radius OAuth config from the gateway");
  }
  uint8_t verifier_bytes[32]{};
  crypto::randomBytes(verifier_bytes);
  const std::string verifier = crypto::toBase64Url(verifier_bytes);
  const std::string challenge = crypto::sha256Base64Url(verifier);
  const std::string state = crypto::randomUuidV4();
  // 上游用 new URL(endpoint) 后整体替换 search：endpoint 自带查询串也要去掉再拼
  std::string endpoint_base = endpoint.substr(0, endpoint.find_first_of("?#"));
  const std::string authorize_url = endpoint_base + "?response_type=code&client_id=" + formUrlEncode(kRadiusClientId) +
                                    "&redirect_uri=" + formUrlEncode(kRadiusRedirectUri) + "&scope=" +
                                    formUrlEncode(kRadiusScope) + "&code_challenge=" + formUrlEncode(challenge) +
                                    "&code_challenge_method=S256&handoff=url&state=" + formUrlEncode(state);

  dsh::account::LoopbackCallbackServer callback;
  auto started = callback.start("/oauth/callback", 1456);
  if (!started) return started.error();
  // redirect_uri 固定 1456：LoopbackCallbackServer 在端口占用时会静默退回临时端口，这里必须严格校验
  if (callback.port() != 1456) {
    callback.close();
    return loginError("RADIUS_CALLBACK_BIND_FAILED", "Could not bind Radius OAuth callback port 1456");
  }
  session.notify(compat::AuthorizationNotice{
      std::string("Listening for OAuth callback on ") + kRadiusRedirectUri, std::nullopt, std::nullopt});
  session.notify(compat::AuthorizationNotice{"Continue in your browser.", authorize_url, std::nullopt});

  auto cb = callback.waitForCallback(state, 10 * 60 * 1000, stop);
  if (!cb) {
    callback.close();
    return cb.error();
  }
  if (!cb.value().error.empty()) {
    const std::string detail = cb.value().error_description.empty() ? cb.value().error : cb.value().error_description;
    callback.respondHtml(400, dsh::account::buildOAuthCallbackHtml(false));
    callback.close();
    return loginError("RADIUS_AUTHORIZATION_FAILED", "Radius authorization failed: " + detail);
  }
  if (cb.value().code.empty()) {
    callback.respondHtml(400, dsh::account::buildOAuthCallbackHtml(false));
    callback.close();
    return loginError("MISSING_AUTHORIZATION_CODE", "Missing authorization code");
  }

  // 上游 complete(code) 在回调处理器内完成换票：交换成功才回成功页，失败 502（radius.js/callback-server.js）
  auto tok = requestRadiusToken(transport,
                                joinForm({{"grant_type", "authorization_code"},
                                          {"client_id", kRadiusClientId},
                                          {"redirect_uri", kRadiusRedirectUri},
                                          {"code", cb.value().code},
                                          {"code_verifier", verifier}}),
                                stop);
  callback.respondHtml(tok.ok ? 200 : 502, dsh::account::buildOAuthCallbackHtml(tok.ok));
  callback.close();
  if (!tok.ok) return loginError("RADIUS_TOKEN_EXCHANGE_FAILED", tok.message);
  return session.commit(tok.grant);
}

Result<void> runRadiusLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  auto choice = session.prompt(compat::AuthorizationPrompt{
      "select", "Sign in to Radius:", std::nullopt,
      {{"browser", "Sign in with browser (recommended)", std::nullopt},
       {"device-code", "Sign in with device code (when signing in from another device)", std::nullopt}}});
  if (!choice) return choice.error();
  const std::string method = choice.value().value_or("");
  if (method == "device-code") return runRadiusDeviceLogin(session, transport, session.signal());
  if (method == "browser") return runRadiusBrowserLogin(session, transport);
  return loginError("UNKNOWN_LOGIN_METHOD", "Unknown Radius sign-in method: " + method);
}

// 令牌提前量（对齐 pi-ai DEFAULT_OAUTH_MINIMUM_VALIDITY_MS）
constexpr int64_t kOAuthMinValidityMs = 5 * 60 * 1000;
// 刷新超时（对齐 pi-ai DEFAULT_OAUTH_REFRESH_TIMEOUT_MS）：刷新一旦开始就忽略外层的 stop
constexpr int64_t kOAuthRefreshTimeoutMs = 15'000;

Result<nlohmann::json> refreshGitHubCopilotGrant(const nlohmann::json& current,
                                                 net::IHttpTransport& transport, std::stop_token stop) {
  std::string domain = jsonString(current, "enterpriseUrl");
  if (domain.empty()) domain = "github.com";
  auto headers = copilotHeaders();
  headers.push_back({"Authorization", "Bearer " + jsonString(current, "refresh")});
  // 刷新一旦开始就忽略调用方取消（对齐 pi-ai resolve.js：可能已轮换 refresh_token，取消会丢唯一有效令牌）
  auto res = httpRequest(transport, "GET", "https://api." + domain + "/copilot_internal/v2/token",
                         std::move(headers), "", std::stop_token{}, kOAuthRefreshTimeoutMs);
  if (!res) return res.error();
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("OAUTH_REFRESH_FAILED",
                      "Copilot token refresh failed with status " + std::to_string(res.value().status));
  }
  auto j = parseJson(res.value().body);
  if (!j) return loginError("OAUTH_REFRESH_FAILED", "Invalid Copilot token response");
  const std::string token = jsonString(*j, "token");
  const auto expires_at = jsonNumber(*j, "expires_at");
  if (token.empty() || !expires_at) return loginError("OAUTH_REFRESH_FAILED", "Invalid Copilot token response fields");
  nlohmann::json next = current;
  next["access"] = token;
  next["expires"] = *expires_at * 1000 - kOAuthMinValidityMs;
  return next;
}

Result<nlohmann::json> refreshCodexGrant(const nlohmann::json& current, net::IHttpTransport& transport,
                                         std::stop_token stop) {
  auto res = httpRequest(transport, "POST", std::string(kCodexAuthBase) + "/oauth/token",
                         {{"Content-Type", "application/x-www-form-urlencoded"}},
                         joinForm({{"grant_type", "refresh_token"},
                                   {"refresh_token", jsonString(current, "refresh")},
                                   {"client_id", kCodexClientId}}),
                         std::stop_token{}, kOAuthRefreshTimeoutMs);
  if (!res) return res.error();
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("OAUTH_REFRESH_FAILED",
                      "OpenAI Codex token refresh failed (" + std::to_string(res.value().status) + ")");
  }
  auto j = parseJson(res.value().body);
  if (!j) return loginError("OAUTH_REFRESH_FAILED", "OpenAI Codex token refresh response is not JSON");
  const std::string access = jsonString(*j, "access_token");
  const std::string refresh = jsonString(*j, "refresh_token");
  const auto expires_in = jsonNumber(*j, "expires_in");
  if (access.empty() || refresh.empty() || !expires_in) {
    return loginError("OAUTH_REFRESH_FAILED", "OpenAI Codex token refresh response missing fields");
  }
  const std::string account_id = codexAccountIdFromToken(access);
  if (account_id.empty()) return loginError("CODEX_ACCOUNT_ID_MISSING", "Failed to extract accountId from token");
  return nlohmann::json{{"type", "oauth"},
                        {"access", access},
                        {"refresh", refresh},
                        {"expires", nowMs() + *expires_in * 1000},
                        {"accountId", account_id}};
}

Result<nlohmann::json> refreshXaiGrant(const nlohmann::json& current, net::IHttpTransport& transport,
                                              std::stop_token stop) {
  auto res = httpRequest(transport, "POST", kXaiTokenUrl,
                         {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                         joinForm({{"grant_type", "refresh_token"},
                                   {"client_id", kXaiClientId},
                                   {"refresh_token", jsonString(current, "refresh")}}),
                         std::stop_token{}, kOAuthRefreshTimeoutMs);
  if (!res) return res.error();
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("OAUTH_REFRESH_FAILED",
                      "xAI OAuth token refresh failed (HTTP " + std::to_string(res.value().status) + ")");
  }
  auto j = parseJson(res.value().body);
  if (!j) return loginError("OAUTH_REFRESH_FAILED", "xAI OAuth returned invalid JSON");
  const std::string access = jsonString(*j, "access_token");
  if (access.empty()) return loginError("OAUTH_REFRESH_FAILED", "xAI OAuth token refresh response missing fields");
  // xAI 在未轮换刷新令牌时可能不回 refresh_token：沿用旧值
  std::string refresh = jsonString(*j, "refresh_token");
  if (refresh.empty()) refresh = jsonString(current, "refresh");
  const auto exp = jsonNumber(*j, "expires_in");
  const int64_t expires_in = (exp && *exp > 0) ? *exp : 3600;
  nlohmann::json next = current;
  next["access"] = access;
  next["refresh"] = refresh;
  next["expires"] = nowMs() + expires_in * 1000 - kXaiRefreshSkewMs;
  return next;
}

Result<nlohmann::json> refreshKimiGrant(const nlohmann::json& current, net::IHttpTransport& transport,
                                        std::stop_token stop) {
  auto res = httpRequest(transport, "POST", kimiOauthHost() + "/api/oauth/token",
                         {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                         joinForm({{"client_id", kKimiClientId},
                                   {"grant_type", "refresh_token"},
                                   {"refresh_token", jsonString(current, "refresh")}}),
                         std::stop_token{}, kOAuthRefreshTimeoutMs);
  if (!res) return res.error();
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("OAUTH_REFRESH_FAILED",
                      "Kimi Code token refresh failed with status " + std::to_string(res.value().status));
  }
  auto j = parseJson(res.value().body);
  if (!j) return loginError("OAUTH_REFRESH_FAILED", "Kimi Code token refresh returned invalid JSON");
  const std::string access = jsonString(*j, "access_token");
  const std::string refresh = jsonString(*j, "refresh_token");
  const auto exp = jsonNumber(*j, "expires_in");
  if (access.empty() || refresh.empty() || !exp || *exp <= 0) {
    return loginError("OAUTH_REFRESH_FAILED", "Kimi Code token refresh response missing fields");
  }
  nlohmann::json next = current;
  next["access"] = access;
  next["refresh"] = refresh;
  next["expires"] = nowMs() + *exp * 1000;
  return next;
}

Result<nlohmann::json> refreshMetaGrant(const nlohmann::json& current, net::IHttpTransport& transport,
                                        std::stop_token stop) {
  auto key = mintMetaApiKey(jsonString(current, "refresh"), transport, std::stop_token{}, kOAuthRefreshTimeoutMs);
  if (!key) return key.error();
  nlohmann::json next = current;
  next["access"] = key.value();
  next["expires"] = nowMs() + kMetaApiKeyLifetimeMs;
  return next;
}

Result<nlohmann::json> refreshAnthropicGrant(const nlohmann::json& current, net::IHttpTransport& transport,
                                                  std::stop_token stop) {
  auto res = httpRequest(transport, "POST", kAnthropicTokenUrl,
                         {{"Content-Type", "application/json"}, {"Accept", "application/json"}},
                         nlohmann::json{{"grant_type", "refresh_token"},
                                        {"client_id", kAnthropicClientId},
                                        {"refresh_token", jsonString(current, "refresh")}}
                             .dump(),
                         std::stop_token{}, kOAuthRefreshTimeoutMs);
  if (!res) return res.error();
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("OAUTH_REFRESH_FAILED",
                      "Anthropic token refresh failed. status=" + std::to_string(res.value().status));
  }
  auto j = parseJson(res.value().body);
  if (!j) return loginError("OAUTH_REFRESH_FAILED", "Anthropic token refresh returned invalid JSON");
  const std::string access = jsonString(*j, "access_token");
  const std::string refresh = jsonString(*j, "refresh_token");
  const auto exp = jsonNumber(*j, "expires_in");
  if (access.empty() || refresh.empty() || !exp) {
    return loginError("OAUTH_REFRESH_FAILED", "Anthropic token refresh response missing fields");
  }
  nlohmann::json next = current;
  next["refresh"] = refresh;
  next["access"] = access;
  next["expires"] = nowMs() + *exp * 1000 - 5 * 60 * 1000;
  return next;
}

Result<nlohmann::json> refreshRadiusGrant(const nlohmann::json& current, net::IHttpTransport& transport,
                                              std::stop_token stop) {
  auto tok = requestRadiusToken(transport,
                                joinForm({{"grant_type", "refresh_token"},
                                          {"client_id", kRadiusClientId},
                                          {"refresh_token", jsonString(current, "refresh")}}),
                                std::stop_token{});
  if (!tok.ok) return loginError("OAUTH_REFRESH_FAILED", tok.message);
  return tok.grant;
}

Result<std::optional<std::string>> oauthGrantAccessToken(compat::CredentialStore& store,
                                                         std::string_view provider_id,
                                                         net::IHttpTransport* transport, std::stop_token stop) {
  const std::string key = "llm-pi-ai/" + std::string(provider_id);
  auto rec = store.readGrantJsonRecord(key);
  if (!rec) return rec.error();
  if (!rec.value().has_value() || !rec.value()->is_object()) return std::optional<std::string>{};
  {
    const auto& grant = *rec.value();
    if (jsonString(grant, "type") != "oauth") return std::optional<std::string>{};
    const std::string access = jsonString(grant, "access");
    if (access.empty()) return std::optional<std::string>{};
    const auto expires = jsonNumber(grant, "expires");
    if (transport == nullptr || !expires || *expires - nowMs() >= kOAuthMinValidityMs) {
      return std::optional<std::string>(access);
    }
  }
  const bool is_copilot = provider_id == "github-copilot";
  const bool is_codex = provider_id == "openai-codex";
  const bool is_xai = provider_id == "xai";
  const bool is_kimi = provider_id == "kimi-coding";
  const bool is_meta = provider_id == "meta";
  const bool is_anthropic = provider_id == "anthropic";
  const bool is_radius = provider_id == "radius";
  if (!is_copilot && !is_codex && !is_xai && !is_kimi && !is_meta && !is_anthropic && !is_radius) {
    return std::optional<std::string>(jsonString(*rec.value(), "access"));
  }
  // 过期：在记录锁内复核并刷新（对齐 pi-ai refreshStoredOAuthCredential：并发/多进程只刷新一次）
  auto modified = store.modifyGrantJsonRecord(
      key, [&](const std::optional<nlohmann::json>& current) -> Result<std::optional<nlohmann::json>> {
        if (!current.has_value() || !current->is_object()) return std::optional<nlohmann::json>{};
        if (jsonString(*current, "type") != "oauth") return std::optional<nlohmann::json>(*current);
        const auto cur_expires = jsonNumber(*current, "expires");
        if (cur_expires && *cur_expires - nowMs() >= kOAuthMinValidityMs) {
          return std::optional<nlohmann::json>(*current);  // 已被其他请求刷新
        }
        auto next = is_copilot ? refreshGitHubCopilotGrant(*current, *transport, stop)
                    : is_codex ? refreshCodexGrant(*current, *transport, stop)
                    : is_xai   ? refreshXaiGrant(*current, *transport, stop)
                    : is_kimi  ? refreshKimiGrant(*current, *transport, stop)
                    : is_meta  ? refreshMetaGrant(*current, *transport, stop)
                    : is_radius ? refreshRadiusGrant(*current, *transport, stop)
                               : refreshAnthropicGrant(*current, *transport, stop);
        if (!next) return next.error();
        return std::optional<nlohmann::json>(std::move(next.value()));
      });
  if (!modified) return modified.error();
  auto after = store.readGrantJsonRecord(key);
  if (!after) return after.error();
  if (!after.value().has_value()) return std::optional<std::string>{};
  const std::string access = jsonString(*after.value(), "access");
  if (access.empty()) return std::optional<std::string>{};
  return std::optional<std::string>(access);
}

void registerPiAiLoginFlows(compat::AuthorizationService& auth, net::IHttpTransport& transport) {
  // GitHub Copilot：oauth 登录（设备码）
  compat::AuthorizationService::Flow copilot;
  copilot.key = "llm-pi-ai/github-copilot";
  copilot.label = "GitHub Copilot";
  copilot.methods = {{"oauth", "GitHub Copilot"}, {"api-key", "GitHub Copilot token"}};
  copilot.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
    if (s.method() == "api-key") return runApiKeyLogin(s, "GitHub Copilot token");
    return runGitHubCopilotLogin(s, transport);
  };
  (void)auth.registerFlow(std::move(copilot));

  // OpenAI Codex：oauth 登录（浏览器 PKCE / 设备码）
  compat::AuthorizationService::Flow codex;
  codex.key = "llm-pi-ai/openai-codex";
  codex.label = "OpenAI Codex";
  codex.methods = {{"oauth", "OpenAI (ChatGPT Plus/Pro)"}};
  codex.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
    return runOpenAICodexLogin(s, transport);
  };
  (void)auth.registerFlow(std::move(codex));

  // xAI：oauth 登录（设备码）
  compat::AuthorizationService::Flow xai;
  xai.key = "llm-pi-ai/xai";
  xai.label = "xAI";
  xai.methods = {{"oauth", "Sign in with SuperGrok or X Premium"}, {"api-key", "xAI API key"}};
  xai.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
    if (s.method() == "api-key") return runApiKeyLogin(s, "xAI API key");
    return runXaiLogin(s, transport);
  };
  (void)auth.registerFlow(std::move(xai));

  // Kimi For Coding：oauth 登录（设备码）
  compat::AuthorizationService::Flow kimi;
  kimi.key = "llm-pi-ai/kimi-coding";
  kimi.label = "Kimi For Coding";
  kimi.methods = {{"oauth", "Sign in with Kimi Code"}, {"api-key", "Kimi API key"}};
  kimi.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
    if (s.method() == "api-key") return runApiKeyLogin(s, "Kimi API key");
    return runKimiCodingLogin(s, transport);
  };
  (void)auth.registerFlow(std::move(kimi));

  // OpenRouter：oauth 登录（PKCE 环回 + 粘贴授权码）
  compat::AuthorizationService::Flow openrouter;
  openrouter.key = "llm-pi-ai/openrouter";
  openrouter.label = "OpenRouter";
  openrouter.methods = {{"oauth", "Sign in with OpenRouter"}, {"api-key", "OpenRouter API key"}};
  openrouter.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
    if (s.method() == "api-key") return runApiKeyLogin(s, "OpenRouter API key");
    return runOpenRouterLogin(s, transport);
  };
  (void)auth.registerFlow(std::move(openrouter));

  // Meta：oauth 登录（设备码 + Model API key mint）
  compat::AuthorizationService::Flow meta;
  meta.key = "llm-pi-ai/meta";
  meta.label = "Meta";
  meta.methods = {{"oauth", "Sign in with Meta"}, {"api-key", "Meta Model API key"}};
  meta.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
    if (s.method() == "api-key") return runApiKeyLogin(s, "Meta Model API key");
    return runMetaLogin(s, transport);
  };
  (void)auth.registerFlow(std::move(meta));

  // Anthropic：oauth 登录（浏览器 PKCE / copy_code）
  compat::AuthorizationService::Flow anthropic;
  anthropic.key = "llm-pi-ai/anthropic";
  anthropic.label = "Anthropic API key";
  anthropic.methods = {{"oauth", "Anthropic (Claude Pro/Max)"}, {"api-key", "Anthropic API key"}};
  anthropic.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
    if (s.method() == "api-key") return runApiKeyLogin(s, "Anthropic API key");
    return runAnthropicLogin(s, transport);
  };
  (void)auth.registerFlow(std::move(anthropic));

  {
    compat::AuthorizationService::Flow workers;
    workers.key = "llm-pi-ai/cloudflare-workers-ai";
    workers.label = "Cloudflare Workers AI";
    workers.methods = {{"api-key", "Cloudflare API key"}};
    workers.run = [](compat::AuthorizationSession& s) -> Result<void> { return runCloudflareApiKeyLogin(s, false); };
    (void)auth.registerFlow(std::move(workers));
    compat::AuthorizationService::Flow gateway;
    gateway.key = "llm-pi-ai/cloudflare-ai-gateway";
    gateway.label = "Cloudflare AI Gateway";
    gateway.methods = {{"api-key", "Cloudflare API key"}};
    gateway.run = [](compat::AuthorizationSession& s) -> Result<void> { return runCloudflareApiKeyLogin(s, true); };
    (void)auth.registerFlow(std::move(gateway));
  }

  {
    compat::AuthorizationService::Flow bedrock;
    bedrock.key = "llm-pi-ai/amazon-bedrock";
    bedrock.label = "Amazon Bedrock";
    bedrock.methods = {{"api-key", "AWS credentials or bearer token"}};
    bedrock.run = [](compat::AuthorizationSession& s) -> Result<void> { return runBedrockLogin(s); };
    (void)auth.registerFlow(std::move(bedrock));
    compat::AuthorizationService::Flow vertex;
    vertex.key = "llm-pi-ai/google-vertex";
    vertex.label = "Google Vertex AI";
    vertex.methods = {{"api-key", "Google Cloud credentials"}};
    vertex.run = [](compat::AuthorizationSession& s) -> Result<void> { return runVertexLogin(s); };
    (void)auth.registerFlow(std::move(vertex));
  }

  {
    compat::AuthorizationService::Flow radius;
    radius.key = "llm-pi-ai/radius";
    radius.label = "Radius";
    radius.methods = {{"oauth", "Radius"}, {"api-key", "Radius API key"}};
    radius.run = [&transport](compat::AuthorizationSession& s) -> Result<void> {
      if (s.method() == "api-key") return runApiKeyLogin(s, "Radius API key");
      return runRadiusLogin(s, transport);
    };
    (void)auth.registerFlow(std::move(radius));
  }

  // 其余 provider：只有 api-key 交互式登录（pi-ai envApiKeyAuth 的 login）。
  // 名称取自 pi-ai provider 定义的 apiKey.name（提问文案是 "Enter <name>"）。
  struct ApiKeyProvider { const char* id; const char* name; const char* api_key_name; };
  static constexpr ApiKeyProvider kApiKeyProviders[] = {
    {"ant-ling", "Ant Ling", "Ant Ling API key"}, {"azure", "Azure", "Azure OpenAI API key"},
    {"baseten", "Baseten", "Baseten API key"}, {"cerebras", "Cerebras", "Cerebras API key"},
    {"deepseek", "DeepSeek", "DeepSeek API key"}, {"fireworks", "Fireworks", "Fireworks API key"},
    {"google", "Google", "Gemini API key"}, {"groq", "Groq", "Groq API key"},
    {"huggingface", "Hugging Face", "Hugging Face token"}, {"minimax", "MiniMax", "MiniMax API key"},
    {"minimax-cn", "MiniMax CN", "MiniMax CN API key"}, {"mistral", "Mistral", "Mistral API key"},
    {"moonshotai", "Moonshot AI", "Moonshot AI API key"}, {"moonshotai-cn", "Moonshot AI CN", "Moonshot AI API key"},
    {"nvidia", "NVIDIA", "NVIDIA API key"}, {"openai", "OpenAI", "OpenAI API key"},
    {"opencode", "OpenCode Zen", "OpenCode API key"}, {"opencode-go", "OpenCode Go", "OpenCode API key"},
    {"qwen-token-plan", "Qwen Token Plan Team", "Qwen Token Plan Team API key"},
    {"qwen-token-plan-cn", "Qwen Token Plan Team CN", "Qwen Token Plan Team CN API key"},
    {"qwen-token-plan-individual", "Qwen Token Plan Individual", "Qwen Token Plan Individual API key"},
    {"qwen-token-plan-individual-cn", "Qwen Token Plan Individual CN", "Qwen Token Plan Individual CN API key"},
    {"together", "Together", "Together API key"},
    {"typesafe", "TypeSafe", "TypeSafe API key"},
    {"vercel-ai-gateway", "Vercel AI Gateway", "Vercel AI Gateway API key"},
    {"xiaomi", "Xiaomi", "Xiaomi API key"},
    {"xiaomi-token-plan-ams", "Xiaomi Token Plan AMS", "Xiaomi Token Plan AMS API key"},
    {"xiaomi-token-plan-cn", "Xiaomi Token Plan CN", "Xiaomi Token Plan CN API key"},
    {"xiaomi-token-plan-sgp", "Xiaomi Token Plan SGP", "Xiaomi Token Plan SGP API key"},
    {"zai", "Z.AI", "Z.AI API key"}, {"zai-coding-cn", "Z.AI Coding CN", "Z.AI Coding CN API key"},
  };
  for (const auto& p : kApiKeyProviders) {
    compat::AuthorizationService::Flow f;
    f.key = std::string("llm-pi-ai/") + p.id;
    f.label = p.name;
    f.methods = {{"api-key", p.api_key_name}};
    const std::string api_key_name = p.api_key_name;
    f.run = [api_key_name](compat::AuthorizationSession& s) -> Result<void> { return runApiKeyLogin(s, api_key_name); };
    (void)auth.registerFlow(std::move(f));
  }
}

}  // namespace dsh::llm
