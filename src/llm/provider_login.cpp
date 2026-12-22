#include "llm/provider_login.h"

#include "account/loopback_callback.h"
#include "base/crypto.h"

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

namespace {

constexpr int64_t kRequestTimeoutMs = 30'000;

std::string formUrlEncode(std::string_view s) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3);
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

std::string joinForm(const std::vector<std::pair<std::string, std::string>>& fields) {
  std::string out;
  for (const auto& [k, v] : fields) {
    if (!out.empty()) out.push_back('&');
    out += formUrlEncode(k);
    out.push_back('=');
    out += formUrlEncode(v);
  }
  return out;
}

std::optional<nlohmann::json> parseJson(std::string_view body) {
  auto j = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) return std::nullopt;
  return j;
}

std::string jsonString(const nlohmann::json& j, const char* key) {
  auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return {};
  return it->get<std::string>();
}

std::optional<int64_t> jsonNumber(const nlohmann::json& j, const char* key) {
  auto it = j.find(key);
  if (it == j.end()) return std::nullopt;
  if (it->is_number()) return it->get<int64_t>();
  if (it->is_string()) {
    try {
      size_t idx = 0;
      const std::string s = it->get<std::string>();
      const int64_t v = std::stoll(s, &idx);
      if (idx == s.size()) return v;
    } catch (...) {
    }
  }
  return std::nullopt;
}

struct HttpResponse {
  int status = 0;
  std::string body;
};

Result<HttpResponse> httpRequest(net::IHttpTransport& transport, const std::string& method,
                                 const std::string& url,
                                 std::vector<std::pair<std::string, std::string>> headers,
                                 const std::string& body, std::stop_token stop,
                                 int64_t timeout_ms = kRequestTimeoutMs) {
  net::HttpRequest req;
  req.method = method;
  req.url = url;
  req.headers = std::move(headers);
  req.body = body;
  req.connect_timeout_ms = timeout_ms;
  req.idle_timeout_ms = timeout_ms;
  req.total_timeout_ms = timeout_ms;
  req.allow_redirects = false;
  auto res = transport.sendBuffered(req, stop, 1024u * 1024u);
  if (!res) return res.error();
  return HttpResponse{res.value().first.status_code, std::move(res.value().second)};
}

// 可中断的等待：每 50ms 检查 stop_token
bool sleepInterruptible(int64_t ms, std::stop_token stop) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(ms, 0));
  while (std::chrono::steady_clock::now() < deadline) {
    if (stop.stop_requested()) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return !stop.stop_requested();
}

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

Error loginError(const char* code, std::string message) {
  return Error::make(ErrorDomain::Credential, code, std::move(message));
}

// 轮询设备码直到成功 / 超时 / 失败。pollOnce 返回：
//   complete + value ；pending ；slow_down ；error(code, message)
struct DevicePollResult {
  enum class Kind { Complete, Pending, SlowDown, Failed } kind = Kind::Pending;
  nlohmann::json value;
  std::string message;
  // slow_down 时服务端给的新最小间隔（毫秒，0 = 未给，按 RFC 8628 加 5 秒）
  int64_t interval_ms = 0;
};

// 从 slow_down 响应里取服务端 interval（秒 → 毫秒）
int64_t slowDownIntervalMs(const nlohmann::json& j) {
  const auto secs = jsonNumber(j, "interval");
  return (secs && *secs > 0) ? *secs * 1000 : 0;
}

// 通用设备码轮询（RFC 8628）：interval 最小 1s，slow_down 时加 5s
template <typename PollFn>
Result<nlohmann::json> pollDeviceCode(PollFn&& pollOnce, int64_t interval_ms, int64_t expires_at_ms,
                                      std::stop_token stop, bool wait_before_first_poll = false) {
  int64_t wait_ms = std::max<int64_t>(1000, interval_ms);
  bool saw_slow_down = false;
  if (wait_before_first_poll) {
    const int64_t remaining = expires_at_ms - nowMs();
    if (remaining > 0 && !sleepInterruptible(std::min(wait_ms, remaining), stop)) {
      return loginError("CANCELLED", "login cancelled");
    }
  }
  while (true) {
    if (stop.stop_requested()) return loginError("CANCELLED", "login cancelled");
    auto result = pollOnce();
    if (result.kind == DevicePollResult::Kind::Complete) return result.value;
    if (result.kind == DevicePollResult::Kind::Failed) {
      return loginError("LOGIN_FAILED", result.message);
    }
    if (result.kind == DevicePollResult::Kind::SlowDown) {
      saw_slow_down = true;
      // 服务端给了新间隔就用它（GitHub）；否则按 RFC 8628 3.5 加 5 秒
      wait_ms = result.interval_ms > 0 ? std::max<int64_t>(1000, result.interval_ms)
                                       : std::max<int64_t>(1000, wait_ms + 5000);
    }
    const int64_t remaining = expires_at_ms - nowMs();
    if (remaining <= 0) break;
    if (!sleepInterruptible(std::min(wait_ms, remaining), stop)) {
      return loginError("CANCELLED", "login cancelled");
    }
    if (nowMs() >= expires_at_ms) break;
  }
  // 至少收到过一次 slow_down 时换用更具体的提示（对齐 pi-ai device-code.js）
  if (saw_slow_down) {
    return loginError("DEVICE_FLOW_TIMEOUT",
                       "Device flow timed out after one or more slow_down responses. This is often caused by "
                       "clock drift in WSL or VM environments.");
  }
  return loginError("DEVICE_FLOW_TIMEOUT", "Device flow timed out");
}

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

constexpr const char* kCodexClientId = "app_EMoamEEZ73f0CkXaXp7hrann";
constexpr const char* kCodexAuthBase = "https://auth.openai.com";
constexpr const char* kCodexDeviceRedirectUri = "https://auth.openai.com/deviceauth/callback";
constexpr int64_t kCodexDeviceTimeoutSeconds = 15 * 60;

std::string base64UrlDecodeToString(std::string_view encoded) {
  std::string s(encoded);
  for (char& c : s) {
    if (c == '-') c = '+';
    else if (c == '_') c = '/';
  }
  while (s.size() % 4 != 0) s.push_back('=');
  auto decoded = crypto::fromBase64(s);
  if (!decoded) return {};
  return std::string(decoded->begin(), decoded->end());
}

// 从 Codex access token（JWT）的固定 claim 取 chatgpt_account_id
std::string codexAccountIdFromToken(std::string_view access) {
  const size_t d1 = access.find('.');
  if (d1 == std::string_view::npos) return {};
  const size_t d2 = access.find('.', d1 + 1);
  if (d2 == std::string_view::npos) return {};
  const std::string payload = base64UrlDecodeToString(access.substr(d1 + 1, d2 - d1 - 1));
  auto claims = parseJson(payload);
  if (!claims) return {};
  auto it = claims->find("https://api.openai.com/auth");
  if (it == claims->end() || !it->is_object()) return {};
  return jsonString(*it, "chatgpt_account_id");
}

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

// 解析用户粘贴的授权输入：完整重定向 URL / code#state / code=...&state=... / 裸 code
struct ParsedAuthInput {
  std::string code;
  std::string state;
};

std::string percentDecodeText(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = nib(s[i + 1]);
      const int lo = nib(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i] == '+' ? ' ' : s[i]);
  }
  return out;
}

void parseQueryPairs(std::string_view q, ParsedAuthInput& out) {
  size_t pos = 0;
  while (pos <= q.size()) {
    const size_t amp = q.find('&', pos);
    const std::string_view pair = q.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
    const size_t eq = pair.find('=');
    if (eq != std::string_view::npos) {
      const std::string key(pair.substr(0, eq));
      const std::string val = percentDecodeText(pair.substr(eq + 1));
      if (key == "code") out.code = val;
      else if (key == "state") out.state = val;
    }
    if (amp == std::string_view::npos) break;
    pos = amp + 1;
  }
}

ParsedAuthInput parseAuthorizationInput(std::string_view raw) {
  ParsedAuthInput out;
  std::string value(raw);
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' ||
                            value.front() == '\n')) {
    value.erase(value.begin());
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
                            value.back() == '\n')) {
    value.pop_back();
  }
  if (value.empty()) return out;
  const size_t scheme = value.find("://");
  if (scheme != std::string::npos) {
    const size_t q = value.find('?', scheme);
    if (q != std::string::npos) parseQueryPairs(std::string_view(value).substr(q + 1), out);
    return out;
  }
  const size_t hash = value.find('#');
  if (hash != std::string::npos) {
    out.code = value.substr(0, hash);
    out.state = value.substr(hash + 1);
    return out;
  }
  if (value.find("code=") != std::string::npos) {
    parseQueryPairs(value, out);
    return out;
  }
  out.code = value;
  return out;
}

std::string hexEncodeLower(std::span<const uint8_t> bytes) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (uint8_t b : bytes) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0F]);
  }
  return out;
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

constexpr const char* kXaiClientId = "b1a00492-073a-47ea-816f-4c329264a828";
constexpr const char* kXaiScope = "openid profile email offline_access grok-cli:access api:access";
constexpr const char* kXaiDeviceCodeUrl = "https://auth.x.ai/oauth2/device/code";
constexpr const char* kXaiTokenUrl = "https://auth.x.ai/oauth2/token";
constexpr int64_t kXaiRefreshSkewMs = 5 * 60 * 1000;

// 校验响应里的验证地址必须是 https（避免被恶意响应引去打开非 http 协议）
bool isHttpsUrl(std::string_view u) { return u.starts_with("https://") && u.size() > 8; }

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

constexpr const char* kKimiClientId = "17e5f671-d194-4dfb-9706-5516cb48c098";

std::string kimiOauthHost() {
  for (const char* name : {"KIMI_CODE_OAUTH_HOST", "KIMI_OAUTH_HOST"}) {
    if (const char* v = std::getenv(name); v != nullptr && *v != '\0') {
      std::string host(v);
      while (!host.empty() && host.back() == '/') host.pop_back();
      return host;
    }
  }
  return "https://auth.kimi.com";
}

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

}  // namespace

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
