#include "llm/provider_login.h"

#include "account/loopback_callback.h"
#include "base/crypto.h"
#include "llm/provider_login_internal.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace dsh::llm {

// ---- GitHub Copilot（设备码 + copilot token 交换）----

constexpr const char* kCopilotClientId = "Iv1.b507a08c87ecfe98";
constexpr const char* kCopilotUserAgent = "GitHubCopilotChat/0.35.0";
constexpr const char* kCopilotApiVersion = "2026-06-01";

std::vector<std::pair<std::string, std::string>> copilotHeaders() {
  return {{"Accept", "application/json"},
          {"User-Agent", kCopilotUserAgent},
          {"Editor-Version", "vscode/1.107.0"},
          {"Editor-Plugin-Version", "copilot-chat/0.35.0"},
          {"Copilot-Integration-Id", "vscode-chat"}};
}

// 企业域名归一化：空 → github.com；接受 URL 或裸域名
std::optional<std::string> normalizeGitHubDomain(std::string_view raw) {
  std::string input(raw);
  while (!input.empty() && (input.front() == ' ' || input.front() == '\t')) input.erase(input.begin());
  while (!input.empty() && (input.back() == ' ' || input.back() == '\t' || input.back() == '\r' ||
                            input.back() == '\n')) {
    input.pop_back();
  }
  if (input.empty()) return std::string("github.com");
  std::string rest = input;
  const size_t scheme = rest.find("://");
  if (scheme != std::string::npos) rest = rest.substr(scheme + 3);
  const size_t slash = rest.find('/');
  if (slash != std::string::npos) rest.resize(slash);
  if (rest.empty()) return std::nullopt;
  for (char& c : rest) {
    if (c == ' ' || c == '\t' || c == '?' || c == '#') return std::nullopt;
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (rest.find('.') == std::string::npos) return std::nullopt;
  return rest;
}

// 从 copilot token 的 proxy-ep 取 API 主机；失败回退到企业/默认主机
std::string copilotBaseUrl(std::string_view token, std::string_view enterprise) {
  const size_t at = token.find("proxy-ep=");
  if (at != std::string_view::npos) {
    const size_t semi = token.find(';', at);
    const std::string host(token.substr(at + 9, semi == std::string_view::npos ? std::string_view::npos : semi - at - 9));
    std::string apiHost = host;
    if (apiHost.starts_with("proxy.")) apiHost = "api." + apiHost.substr(6);
    if (!apiHost.empty()) return "https://" + apiHost;
  }
  if (!enterprise.empty()) return "https://copilot-api." + std::string(enterprise);
  return "https://api.individual.githubcopilot.com";
}

Result<void> runGitHubCopilotLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  auto domain_ans = session.prompt(compat::AuthorizationPrompt{
      "text", "GitHub Enterprise URL/domain (blank for github.com)", "company.ghe.com", {}});
  if (!domain_ans) return domain_ans.error();
  const std::string raw_domain = domain_ans.value().value_or("");
  auto domain_opt = normalizeGitHubDomain(raw_domain);
  if (!domain_opt) return loginError("INVALID_DOMAIN", "Invalid GitHub Enterprise URL/domain");
  const std::string domain = *domain_opt;
  const bool is_github_com = domain == "github.com";
  std::stop_token stop = session.signal();

  // 1) 申请设备码
  auto dc = httpRequest(transport, "POST", "https://" + domain + "/login/device/code",
                        {{"Accept", "application/json"},
                         {"Content-Type", "application/x-www-form-urlencoded"},
                         {"User-Agent", kCopilotUserAgent}},
                        joinForm({{"client_id", kCopilotClientId}, {"scope", "read:user"}}), stop);
  if (!dc) return dc.error();
  if (dc.value().status < 200 || dc.value().status >= 300) {
    return loginError("DEVICE_CODE_REQUEST_FAILED",
                      "GitHub device code request failed with status " + std::to_string(dc.value().status));
  }
  auto dc_json = parseJson(dc.value().body);
  if (!dc_json) return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid device code response");
  const std::string device_code = jsonString(*dc_json, "device_code");
  const std::string user_code = jsonString(*dc_json, "user_code");
  const std::string verification_uri = jsonString(*dc_json, "verification_uri");
  const auto expires_in = jsonNumber(*dc_json, "expires_in");
  const auto interval = jsonNumber(*dc_json, "interval");
  if (device_code.empty() || user_code.empty() || verification_uri.rfind("https://", 0) != 0 || !expires_in) {
    return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid device code response fields");
  }
  session.notify(compat::AuthorizationNotice{
      "Enter this code on the verification page to finish signing in.", verification_uri, user_code});

  // 2) 轮询 GitHub access token
  const int64_t expires_at_ms = nowMs() + *expires_in * 1000;
  auto poll = [&]() -> DevicePollResult {
    auto tok = httpRequest(transport, "POST", "https://" + domain + "/login/oauth/access_token",
                           {{"Accept", "application/json"},
                            {"Content-Type", "application/x-www-form-urlencoded"},
                            {"User-Agent", kCopilotUserAgent}},
                           joinForm({{"client_id", kCopilotClientId},
                                     {"device_code", device_code},
                                     {"grant_type", "urn:ietf:params:oauth:grant-type:device_code"}}),
                           stop);
    if (!tok) return DevicePollResult{DevicePollResult::Kind::Failed, {}, tok.error().message};
    auto body = parseJson(tok.value().body);
    if (!body) return DevicePollResult{DevicePollResult::Kind::Failed, {}, "Invalid device token response"};
    const std::string access = jsonString(*body, "access_token");
    if (!access.empty()) return DevicePollResult{DevicePollResult::Kind::Complete, *body, {}};
    const std::string err = jsonString(*body, "error");
    if (err == "authorization_pending") return DevicePollResult{DevicePollResult::Kind::Pending, {}, {}};
    if (err == "slow_down") {
      return DevicePollResult{DevicePollResult::Kind::SlowDown, {}, {}, slowDownIntervalMs(*body)};
    }
    const std::string desc = jsonString(*body, "error_description");
    return DevicePollResult{DevicePollResult::Kind::Failed, {},
                            "Device flow failed: " + (err.empty() ? std::string("unknown error") : err) +
                                (desc.empty() ? "" : " (" + desc + ")")};
  };
  auto token_json = pollDeviceCode(poll, (interval.value_or(5) > 0 ? *interval : 5) * 1000, expires_at_ms, stop);
  if (!token_json) return token_json.error();
  const std::string github_token = jsonString(token_json.value(), "access_token");
  if (github_token.empty()) return loginError("INVALID_TOKEN_RESPONSE", "Missing GitHub access token");

  // 3) 用 GitHub access token 换 copilot token
  auto ch = copilotHeaders();
  auto ct = httpRequest(transport, "GET", "https://api." + domain + "/copilot_internal/v2/token", ch, "", stop);
  if (!ct) return ct.error();
  if (ct.value().status < 200 || ct.value().status >= 300) {
    return loginError("COPILOT_TOKEN_FAILED",
                      "Copilot token exchange failed with status " + std::to_string(ct.value().status));
  }
  auto ct_json = parseJson(ct.value().body);
  if (!ct_json) return loginError("INVALID_COPILOT_TOKEN", "Invalid Copilot token response");
  const std::string copilot_token = jsonString(*ct_json, "token");
  const auto copilot_expires = jsonNumber(*ct_json, "expires_at");
  if (copilot_token.empty() || !copilot_expires) {
    return loginError("INVALID_COPILOT_TOKEN", "Invalid Copilot token response fields");
  }

  nlohmann::json payload = {
      {"type", "oauth"},
      {"refresh", github_token},
      {"access", copilot_token},
      {"expires", *copilot_expires * 1000 - 5 * 60 * 1000},
  };
  if (!is_github_com) payload["enterpriseUrl"] = domain;

  // 4) 拉取账号模型清单（对齐 pi-ai fetchGitHubCopilotModels）
  const std::string base_url = copilotBaseUrl(copilot_token, is_github_com ? std::string{} : domain);
  auto mh = copilotHeaders();
  mh.push_back({"Authorization", "Bearer " + copilot_token});
  mh.push_back({"X-GitHub-Api-Version", kCopilotApiVersion});
  auto mr = httpRequest(transport, "GET", base_url + "/models", mh, "", stop);
  if (!mr) return mr.error();
  if (mr.value().status < 200 || mr.value().status >= 300) {
    return loginError("COPILOT_MODELS_FAILED",
                      "Copilot models request failed with status " + std::to_string(mr.value().status));
  }
  auto mj = parseJson(mr.value().body);
  if (!mj || !mj->contains("data") || !(*mj)["data"].is_array()) {
    return loginError("COPILOT_MODELS_FAILED", "Invalid Copilot models response");
  }
  const bool allow_policy_fallback = base_url == "https://api.individual.githubcopilot.com";
  std::vector<std::string> picker_ids, classifier_ids, policy_ids, enabled_ids;
  for (const auto& item : (*mj)["data"]) {
    if (!item.is_object()) continue;
    const std::string id = jsonString(item, "id");
    if (id.empty()) continue;
    const auto caps = item.value("capabilities", nlohmann::json::object());
    const auto supports = caps.is_object() ? caps.value("supports", nlohmann::json::object()) : nlohmann::json::object();
    if (supports.is_object() && supports.contains("tool_calls") && supports["tool_calls"].is_boolean() &&
        !supports["tool_calls"].get<bool>()) {
      continue;
    }
    const std::string type = caps.is_object() ? jsonString(caps, "type") : std::string{};
    const bool picker_enabled = item.contains("model_picker_enabled") && item["model_picker_enabled"].is_boolean() &&
                                item["model_picker_enabled"].get<bool>();
    const std::string policy_state = item.contains("policy") && item["policy"].is_object()
                                         ? jsonString(item["policy"], "state")
                                         : std::string{};
    if (type == "decisions" && policy_state != "disabled") classifier_ids.push_back(id);
    if (picker_enabled && policy_state != "disabled") picker_ids.push_back(id);
  }
  const bool use_policy_fallback = allow_policy_fallback && picker_ids.empty();
  for (const auto& item : (*mj)["data"]) {
    if (!item.is_object()) continue;
    const std::string id = jsonString(item, "id");
    if (id.empty()) continue;
    const auto caps = item.value("capabilities", nlohmann::json::object());
    const auto supports = caps.is_object() ? caps.value("supports", nlohmann::json::object()) : nlohmann::json::object();
    if (supports.is_object() && supports.contains("tool_calls") && supports["tool_calls"].is_boolean() &&
        !supports["tool_calls"].get<bool>()) {
      continue;
    }
    const bool picker_enabled = item.contains("model_picker_enabled") && item["model_picker_enabled"].is_boolean() &&
                                item["model_picker_enabled"].get<bool>();
    const std::string policy_state = item.contains("policy") && item["policy"].is_object()
                                         ? jsonString(item["policy"], "state")
                                         : std::string{};
    if (policy_state == "unconfigured" && (picker_enabled || use_policy_fallback)) policy_ids.push_back(id);
  }
  std::vector<std::string> available_ids;
  if (!picker_ids.empty() || !allow_policy_fallback) {
    available_ids = picker_ids;
  } else {
    for (const auto& item : (*mj)["data"]) {
      if (!item.is_object()) continue;
      const std::string policy_state = item.contains("policy") && item["policy"].is_object()
                                           ? jsonString(item["policy"], "state")
                                           : std::string{};
      if (policy_state == "enabled") available_ids.push_back(jsonString(item, "id"));
    }
  }
  if (!policy_ids.empty()) {
    session.notify(compat::AuthorizationNotice{"Enabling models...", std::nullopt, std::nullopt});
    for (const auto& id : policy_ids) {
      auto ph = copilotHeaders();
      ph.push_back({"Content-Type", "application/json"});
      ph.push_back({"Authorization", "Bearer " + copilot_token});
      ph.push_back({"openai-intent", "chat-policy"});
      ph.push_back({"x-interaction-type", "chat-policy"});
      auto pr = httpRequest(transport, "POST", base_url + "/models/" + id + "/policy", ph,
                            R"({"state":"enabled"})", stop);
      if (!pr) break;
      if (pr.value().status == 429) break;
      if (pr.value().status >= 200 && pr.value().status < 300) enabled_ids.push_back(id);
    }
  }
  for (const auto& id : enabled_ids) {
    if (std::find(available_ids.begin(), available_ids.end(), id) == available_ids.end()) {
      available_ids.push_back(id);
    }
  }
  payload["availableModelIds"] = available_ids;
  payload["availableClassifierModelIds"] = classifier_ids;
  return session.commit(payload);
}

// ---- OpenAI Codex（设备码 + 授权码交换）----

constexpr const char* kCodexDeviceRedirectUri = "https://auth.openai.com/deviceauth/callback";
constexpr int64_t kCodexDeviceTimeoutSeconds = 15 * 60;


struct CodexTokens {
  std::string access;
  std::string refresh;
  int64_t expires_at_ms = 0;
};

// 用授权码换 token（设备码流程的 redirect_uri 固定为设备回调地址）
Result<CodexTokens> exchangeCodexCode(const std::string& code, const std::string& verifier,
                                      const std::string& redirect_uri, net::IHttpTransport& transport,
                                      std::stop_token stop) {
  auto res = httpRequest(transport, "POST", std::string(kCodexAuthBase) + "/oauth/token",
                         {{"Content-Type", "application/x-www-form-urlencoded"}},
                         joinForm({{"grant_type", "authorization_code"},
                                   {"client_id", kCodexClientId},
                                   {"code", code},
                                   {"code_verifier", verifier},
                                   {"redirect_uri", redirect_uri}}),
                         stop);
  if (!res) return res.error();
  if (res.value().status < 200 || res.value().status >= 300) {
    return loginError("CODEX_TOKEN_EXCHANGE_FAILED",
                      "OpenAI Codex token exchange failed (" + std::to_string(res.value().status) + ")");
  }
  auto j = parseJson(res.value().body);
  if (!j) return loginError("INVALID_TOKEN_RESPONSE", "OpenAI Codex token response is not JSON");
  const std::string access = jsonString(*j, "access_token");
  const std::string refresh = jsonString(*j, "refresh_token");
  const auto expires_in = jsonNumber(*j, "expires_in");
  if (access.empty() || refresh.empty() || !expires_in) {
    return loginError("INVALID_TOKEN_RESPONSE", "OpenAI Codex token response missing fields");
  }
  return CodexTokens{access, refresh, nowMs() + *expires_in * 1000};
}

Result<void> commitCodexTokens(compat::AuthorizationSession& session, const CodexTokens& tokens) {
  const std::string account_id = codexAccountIdFromToken(tokens.access);
  if (account_id.empty()) {
    return loginError("CODEX_ACCOUNT_ID_MISSING", "Failed to extract accountId from token");
  }
  return session.commit(nlohmann::json{{"type", "oauth"},
                                       {"access", tokens.access},
                                       {"refresh", tokens.refresh},
                                       {"expires", tokens.expires_at_ms},
                                       {"accountId", account_id}});
}

Result<void> runCodexDeviceLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  // 1) 申请设备码
  auto ur = httpRequest(transport, "POST", std::string(kCodexAuthBase) + "/api/accounts/deviceauth/usercode",
                        {{"Content-Type", "application/json"}},
                        nlohmann::json{{"client_id", kCodexClientId}}.dump(), stop);
  if (!ur) return ur.error();
  if (ur.value().status == 404) {
    return loginError("CODEX_DEVICE_CODE_DISABLED",
                      "OpenAI Codex device code login is not enabled for this server");
  }
  if (ur.value().status < 200 || ur.value().status >= 300) {
    return loginError("DEVICE_CODE_REQUEST_FAILED",
                      "OpenAI Codex device code request failed with status " + std::to_string(ur.value().status));
  }
  auto uj = parseJson(ur.value().body);
  if (!uj) return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid OpenAI Codex device code response");
  const std::string device_auth_id = jsonString(*uj, "device_auth_id");
  const std::string user_code = jsonString(*uj, "user_code");
  const auto interval = jsonNumber(*uj, "interval");
  if (device_auth_id.empty() || user_code.empty() || !interval || *interval < 0) {
    return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid OpenAI Codex device code response");
  }
  session.notify(compat::AuthorizationNotice{
      "Enter this code on the verification page to finish signing in.",
      std::string(kCodexAuthBase) + "/codex/device", user_code});

  // 2) 轮询授权码（成功后同时返回 code_verifier）
  const int64_t expires_at_ms = nowMs() + kCodexDeviceTimeoutSeconds * 1000;
  auto poll = [&]() -> DevicePollResult {
    auto tr = httpRequest(transport, "POST", std::string(kCodexAuthBase) + "/api/accounts/deviceauth/token",
                          {{"Content-Type", "application/json"}},
                          nlohmann::json{{"device_auth_id", device_auth_id}, {"user_code", user_code}}.dump(),
                          stop);
    if (!tr) return DevicePollResult{DevicePollResult::Kind::Failed, {}, tr.error().message};
    if (tr.value().status == 200) {
      auto j = parseJson(tr.value().body);
      if (!j || jsonString(*j, "authorization_code").empty() || jsonString(*j, "code_verifier").empty()) {
        return DevicePollResult{DevicePollResult::Kind::Failed, {}, "Invalid device auth token response"};
      }
      return DevicePollResult{DevicePollResult::Kind::Complete, *j, {}};
    }
    if (tr.value().status == 403 || tr.value().status == 404) {
      return DevicePollResult{DevicePollResult::Kind::Pending, {}, {}};
    }
    std::string error_code;
    if (auto j = parseJson(tr.value().body)) {
      if (j->contains("error")) {
        if ((*j)["error"].is_string()) error_code = (*j)["error"].get<std::string>();
        else if ((*j)["error"].is_object()) error_code = jsonString((*j)["error"], "code");
      }
    }
    if (error_code == "deviceauth_authorization_pending") {
      return DevicePollResult{DevicePollResult::Kind::Pending, {}, {}};
    }
    if (error_code == "slow_down") return DevicePollResult{DevicePollResult::Kind::SlowDown, {}, {}};  // Codex 不带 interval
    return DevicePollResult{DevicePollResult::Kind::Failed, {},
                            "OpenAI Codex device auth failed with status " +
                                std::to_string(tr.value().status)};
  };
  auto code_json = pollDeviceCode(poll, *interval * 1000, expires_at_ms, stop);
  if (!code_json) return code_json.error();
  const std::string code = jsonString(code_json.value(), "authorization_code");
  const std::string verifier = jsonString(code_json.value(), "code_verifier");

  // 3) 换 token 并提交 grant
  auto tokens = exchangeCodexCode(code, verifier, kCodexDeviceRedirectUri, transport, stop);
  if (!tokens) return tokens.error();
  return commitCodexTokens(session, tokens.value());
}


// 浏览器 PKCE 登录：本地 1455 回调与「粘贴授权码/重定向 URL」同时进行，先到者胜
Result<void> runCodexBrowserLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  uint8_t verifier_bytes[32]{};
  uint8_t state_bytes[16]{};
  crypto::randomBytes(verifier_bytes);
  crypto::randomBytes(state_bytes);
  const std::string verifier = crypto::toBase64Url(verifier_bytes);
  const std::string state = hexEncodeLower(state_bytes);
  const std::string challenge = crypto::sha256Base64Url(verifier);
  const std::string redirect_uri = "http://localhost:1455/auth/callback";

  std::string auth_url = std::string(kCodexAuthBase) + "/oauth/authorize?response_type=code&client_id=" +
                         formUrlEncode(kCodexClientId) + "&redirect_uri=" + formUrlEncode(redirect_uri) +
                         "&scope=" + formUrlEncode("openid profile email offline_access") +
                         "&code_challenge=" + formUrlEncode(challenge) +
                         "&code_challenge_method=S256&state=" + formUrlEncode(state) +
                         "&id_token_add_organizations=true&codex_cli_simplified_flow=true&originator=pi";

  // 端口 1455 与 Codex CLI 共用：被占用时没有回调，只能粘贴授权码
  dsh::account::LoopbackCallbackServer callback;
  bool has_cb = false;
  if (auto started = callback.start("/auth/callback", 1455); started.ok() && callback.port() == 1455) {
    callback.setHostAlias("localhost");
    has_cb = true;
  } else {
    callback.close();
  }

  session.notify(compat::AuthorizationNotice{
      "A browser window should open. Complete login to finish.", auth_url, std::nullopt});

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
      auto res = callback.waitForCallback(state, 10 * 60 * 1000, cb_cancel.get_token());
      {
        std::lock_guard<std::mutex> lock(mu);
        cb_result = std::move(res);
        cb_done = true;
      }
      cv.notify_all();
    });
  }

  std::string code;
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
      // 整体撤销：回调与输入框两个等待都要撤下，否则后面的 join 会挂死
      prompt_cancel.request_stop();
      cb_cancel.request_stop();
    } else if (callback_won) {
      prompt_cancel.request_stop();  // 撤下落败的输入框，不取消整个尝试
    } else {
      cb_cancel.request_stop();
    }
    // 结果只在持有 mu 时读取（线程写结果同样持锁），避免 stop 分支与线程写竞态

    if (callback_won) {
      auto payload = std::move(cb_result);
      if (payload && payload->ok()) {
        if (!payload->value().error.empty()) {
          failure = loginError("CODEX_AUTHORIZATION_FAILED",
                               "OpenAI authorization failed: " +
                                   (payload->value().error_description.empty() ? payload->value().error
                                                                               : payload->value().error_description));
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
        if (!parsed.state.empty() && parsed.state != state) {
          failure = loginError("STATE_MISMATCH", "State mismatch");
        } else if (parsed.code.empty()) {
          failure = loginError("MISSING_AUTHORIZATION_CODE", "Missing authorization code");
        } else {
          code = parsed.code;
          got_code = true;
        }
      } else if (pr) {
        failure = pr->error();
      }
    }
  }

  if (prompt_thread.joinable()) prompt_thread.join();
  if (cb_thread.joinable()) cb_thread.join();
  // 浏览器页面回复结果（成功 / 失败），再关闭监听
  if (callback_won) {
    callback.respondHtml(got_code ? 200 : 400,
                         dsh::account::buildOAuthCallbackHtml(got_code));
  }
  callback.close();
  if (!got_code) return failure;

  auto tokens = exchangeCodexCode(code, verifier, redirect_uri, transport, stop);
  if (!tokens) return tokens.error();
  return commitCodexTokens(session, tokens.value());
}

Result<void> runOpenAICodexLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  auto choice = session.prompt(compat::AuthorizationPrompt{
      "select",
      "Select OpenAI Codex login method:",
      std::nullopt,
      {{"browser", "Browser login (default)", std::nullopt},
       {"device_code", "Device code login (headless)", std::nullopt}}});
  if (!choice) return choice.error();
  const std::string method = choice.value().value_or("");
  if (method == "device_code") return runCodexDeviceLogin(session, transport);
  if (method != "browser") return loginError("UNKNOWN_LOGIN_METHOD", "Unknown OpenAI Codex login method: " + method);
  return runCodexBrowserLogin(session, transport);
}

// ---- xAI（设备码）----

constexpr const char* kXaiScope = "openid profile email offline_access grok-cli:access api:access";
constexpr const char* kXaiDeviceCodeUrl = "https://auth.x.ai/oauth2/device/code";


Result<void> runXaiLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  auto dc = httpRequest(transport, "POST", kXaiDeviceCodeUrl,
                        {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                        joinForm({{"client_id", kXaiClientId}, {"scope", kXaiScope}, {"referrer", "pi"}}), stop);
  if (!dc) return dc.error();
  if (dc.value().status < 200 || dc.value().status >= 300) {
    return loginError("DEVICE_CODE_REQUEST_FAILED",
                      "xAI OAuth device authorization failed (HTTP " + std::to_string(dc.value().status) + ")");
  }
  auto dj = parseJson(dc.value().body);
  if (!dj) return loginError("INVALID_DEVICE_CODE_RESPONSE", "xAI OAuth returned invalid JSON");
  const std::string device_code = jsonString(*dj, "device_code");
  const std::string user_code = jsonString(*dj, "user_code");
  const std::string verification_uri = jsonString(*dj, "verification_uri");
  const std::string verification_uri_complete = jsonString(*dj, "verification_uri_complete");
  const auto expires_in = jsonNumber(*dj, "expires_in");
  const auto interval = jsonNumber(*dj, "interval");
  if (device_code.empty() || user_code.empty() || !isHttpsUrl(verification_uri) || !expires_in || *expires_in <= 0) {
    return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid xAI OAuth device code response");
  }
  if (!verification_uri_complete.empty() && !isHttpsUrl(verification_uri_complete)) {
    return loginError("INVALID_DEVICE_CODE_RESPONSE", "Untrusted verification URI in xAI OAuth response");
  }
  session.notify(compat::AuthorizationNotice{
      "Enter this code on the verification page to finish signing in.",
      verification_uri_complete.empty() ? verification_uri : verification_uri_complete, user_code});
  const int64_t expires_at_ms = nowMs() + *expires_in * 1000;
  auto poll = [&]() -> DevicePollResult {
    auto tr = httpRequest(transport, "POST", kXaiTokenUrl,
                          {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                          joinForm({{"grant_type", "urn:ietf:params:oauth:grant-type:device_code"},
                                    {"client_id", kXaiClientId},
                                    {"device_code", device_code}}),
                          stop);
    if (!tr) return DevicePollResult{DevicePollResult::Kind::Failed, {}, tr.error().message};
    auto j = parseJson(tr.value().body);
    if (tr.value().status >= 200 && tr.value().status < 300 && j) {
      const std::string access = jsonString(*j, "access_token");
      const std::string refresh = jsonString(*j, "refresh_token");
      const auto exp = jsonNumber(*j, "expires_in");
      if (!access.empty() && !refresh.empty() && exp && *exp > 0) {
        return DevicePollResult{DevicePollResult::Kind::Complete,
                                nlohmann::json{{"access", access},
                                               {"refresh", refresh},
                                               {"expires", nowMs() + *exp * 1000 - kXaiRefreshSkewMs}},
                                {}};
      }
    }
    const std::string err = j ? jsonString(*j, "error") : std::string{};
    if (err == "authorization_pending") return DevicePollResult{DevicePollResult::Kind::Pending, {}, {}};
    if (err == "slow_down") {
      return DevicePollResult{DevicePollResult::Kind::SlowDown, {}, {}, slowDownIntervalMs(*j)};
    }
    if (err == "access_denied" || err == "authorization_denied") {
      return DevicePollResult{DevicePollResult::Kind::Failed, {}, "xAI device authorization was denied"};
    }
    if (err == "expired_token") return DevicePollResult{DevicePollResult::Kind::Failed, {}, "xAI device code expired"};
    return DevicePollResult{DevicePollResult::Kind::Failed, {},
                            "xAI OAuth device token polling failed (HTTP " +
                                std::to_string(tr.value().status) + ")"};
  };
  auto tok = pollDeviceCode(poll, (interval.value_or(0) > 0 ? *interval : 5) * 1000, expires_at_ms, stop,
                            /*wait_before_first_poll=*/true);
  if (!tok) return tok.error();
  return session.commit(nlohmann::json{{"type", "oauth"},
                                       {"access", tok.value()["access"]},
                                       {"refresh", tok.value()["refresh"]},
                                       {"expires", tok.value()["expires"]}});
}

// ---- Kimi Code（设备码）----


Result<void> runKimiCodingLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  const std::string host = kimiOauthHost();
  auto dc = httpRequest(transport, "POST", host + "/api/oauth/device_authorization",
                        {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                        joinForm({{"client_id", kKimiClientId}}), stop);
  if (!dc) return dc.error();
  if (dc.value().status < 200 || dc.value().status >= 300) {
    return loginError("DEVICE_CODE_REQUEST_FAILED",
                      "Kimi Code device authorization failed with status " + std::to_string(dc.value().status));
  }
  auto dj = parseJson(dc.value().body);
  if (!dj) return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid Kimi Code device authorization response");
  const std::string device_code = jsonString(*dj, "device_code");
  const std::string user_code = jsonString(*dj, "user_code");
  const std::string verification_uri = jsonString(*dj, "verification_uri");
  const std::string verification_uri_complete = jsonString(*dj, "verification_uri_complete");
  if (device_code.empty() || user_code.empty() || !isHttpsUrl(verification_uri) ||
      !isHttpsUrl(verification_uri_complete)) {
    return loginError("INVALID_DEVICE_CODE_RESPONSE", "Invalid Kimi Code device authorization response");
  }
  const auto interval = jsonNumber(*dj, "interval");
  const auto expires_in = jsonNumber(*dj, "expires_in");
  session.notify(compat::AuthorizationNotice{
      "Enter this code on the verification page to finish signing in.", verification_uri_complete, user_code});
  const int64_t expires_at_ms = nowMs() + (expires_in.value_or(15 * 60) > 0 ? *expires_in : 15 * 60) * 1000;
  auto poll = [&]() -> DevicePollResult {
    auto tr = httpRequest(transport, "POST", host + "/api/oauth/token",
                          {{"Accept", "application/json"}, {"Content-Type", "application/x-www-form-urlencoded"}},
                          joinForm({{"client_id", kKimiClientId},
                                    {"device_code", device_code},
                                    {"grant_type", "urn:ietf:params:oauth:grant-type:device_code"}}),
                          stop);
    if (!tr) return DevicePollResult{DevicePollResult::Kind::Failed, {}, tr.error().message};
    if (tr.value().status >= 500) {
      return DevicePollResult{DevicePollResult::Kind::Failed, {},
                              "Kimi Code device token request failed with status " +
                                  std::to_string(tr.value().status)};
    }
    auto j = parseJson(tr.value().body);
    if (tr.value().status >= 200 && tr.value().status < 300 && j) {
      const std::string access = jsonString(*j, "access_token");
      const std::string refresh = jsonString(*j, "refresh_token");
      const auto exp = jsonNumber(*j, "expires_in");
      if (!access.empty() && !refresh.empty() && exp && *exp > 0) {
        return DevicePollResult{DevicePollResult::Kind::Complete,
                                nlohmann::json{{"access", access},
                                               {"refresh", refresh},
                                               {"expires", nowMs() + *exp * 1000}},
                                {}};
      }
    }
    const std::string err = j ? jsonString(*j, "error") : std::string{};
    if (err == "authorization_pending") return DevicePollResult{DevicePollResult::Kind::Pending, {}, {}};
    if (err == "slow_down") {
      return DevicePollResult{DevicePollResult::Kind::SlowDown, {}, {}, slowDownIntervalMs(*j)};
    }
    if (err == "expired_token") {
      return DevicePollResult{DevicePollResult::Kind::Failed, {},
                              "Kimi Code device authorization expired. Please restart login."};
    }
    if (err == "access_denied") {
      return DevicePollResult{DevicePollResult::Kind::Failed, {}, "Kimi Code login was denied."};
    }
    return DevicePollResult{DevicePollResult::Kind::Failed, {},
                            "Kimi Code device token request failed (status " +
                                std::to_string(tr.value().status) + ")"};
  };
  auto tok = pollDeviceCode(poll, (interval.value_or(0) > 0 ? *interval : 5) * 1000, expires_at_ms, stop,
                            /*wait_before_first_poll=*/true);
  if (!tok) return tok.error();
  return session.commit(nlohmann::json{{"type", "oauth"},
                                       {"access", tok.value()["access"]},
                                       {"refresh", tok.value()["refresh"]},
                                       {"expires", tok.value()["expires"]}});
}

// ---- OpenRouter（PKCE，临时端口 + 随机回调路径）----

constexpr const char* kOpenRouterAuthorizeUrl = "https://openrouter.ai/auth";
constexpr const char* kOpenRouterTokenUrl = "https://openrouter.ai/api/v1/auth/keys";

Result<void> runOpenRouterLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport) {
  std::stop_token stop = session.signal();
  uint8_t verifier_bytes[32]{};
  crypto::randomBytes(verifier_bytes);
  const std::string verifier = crypto::toBase64Url(verifier_bytes);
  const std::string challenge = crypto::sha256Base64Url(verifier);
  // OpenRouter 不带 state：随机回调路径本身防止杂散请求完成登录
  uint8_t path_bytes[16]{};
  crypto::randomBytes(path_bytes);
  const std::string callback_path = "/oauth/callback/" + hexEncodeLower(path_bytes);

  dsh::account::LoopbackCallbackServer callback;
  if (auto started = callback.start(callback_path, 0); !started) return started.error();
  const std::string redirect_uri = callback.redirectUri();
  const std::string authorize_url = std::string(kOpenRouterAuthorizeUrl) + "?callback_url=" +
                                    formUrlEncode(redirect_uri) + "&code_challenge=" + formUrlEncode(challenge) +
                                    "&code_challenge_method=S256";
  session.notify(compat::AuthorizationNotice{
      "Listening for OpenRouter OAuth callback on " + redirect_uri, std::nullopt, std::nullopt});
  session.notify(compat::AuthorizationNotice{
      "Complete sign-in in your browser. If the browser is on another machine, paste the final redirect URL here.",
      authorize_url, std::nullopt});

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
    prompt.message = "Complete sign-in in your browser, or paste the authorization code / redirect URL here:";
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
  std::thread cb_thread([&]() {
    auto res = callback.waitForCallback("", 5 * 60 * 1000, cb_cancel.get_token());
    {
      std::lock_guard<std::mutex> lock(mu);
      cb_result = std::move(res);
      cb_done = true;
    }
    cv.notify_all();
  });

  std::string code;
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
          failure = loginError("OPENROUTER_AUTHORIZATION_FAILED",
                               "OpenRouter authorization failed: " +
                                   (payload->value().error_description.empty() ? payload->value().error
                                                                               : payload->value().error_description));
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
        const std::string input = pr->value().value_or("");
        const ParsedAuthInput parsed = parseAuthorizationInput(input);
        std::string raw_code = parsed.code;
        if (raw_code.empty()) raw_code = input;
        if (raw_code.empty()) failure = loginError("MISSING_AUTHORIZATION_CODE", "Missing authorization code");
        else { code = raw_code; got_code = true; }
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

  session.notify(compat::AuthorizationNotice{
      "Exchanging authorization code for an API key...", std::nullopt, std::nullopt});
  auto ex = httpRequest(transport, "POST", kOpenRouterTokenUrl,
                        {{"accept", "application/json"}, {"content-type", "application/json"}},
                        nlohmann::json{{"code", code},
                                       {"code_verifier", verifier},
                                       {"code_challenge_method", "S256"}}
                            .dump(),
                        stop);
  if (!ex) return ex.error();
  if (ex.value().status < 200 || ex.value().status >= 300) {
    return loginError("OPENROUTER_KEY_EXCHANGE_FAILED",
                      "OpenRouter OAuth key exchange failed (HTTP " + std::to_string(ex.value().status) + ")");
  }
  auto ej = parseJson(ex.value().body);
  if (!ej) return loginError("INVALID_TOKEN_RESPONSE", "OpenRouter OAuth returned invalid JSON");
  const std::string key = jsonString(*ej, "key");
  if (key.empty()) return loginError("INVALID_TOKEN_RESPONSE", "OpenRouter OAuth response carries no key");
  return session.commit(nlohmann::json{{"type", "oauth"},
                                       {"access", key},
                                       {"refresh", ""},
                                       {"expires", 9007199254740991LL}});
}

}  // namespace dsh::llm
