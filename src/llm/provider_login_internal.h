#pragma once

// provider_login.cpp 拆分后的内部共享定义：登录流程共用的 HTTP / JSON / 设备码轮询辅助。
#include "llm/provider_login.h"

#include "base/crypto.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace dsh::llm {

inline constexpr int64_t kRequestTimeoutMs = 30'000;

inline std::string formUrlEncode(std::string_view s) {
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

inline std::string joinForm(const std::vector<std::pair<std::string, std::string>>& fields) {
  std::string out;
  for (const auto& [k, v] : fields) {
    if (!out.empty()) out.push_back('&');
    out += formUrlEncode(k);
    out.push_back('=');
    out += formUrlEncode(v);
  }
  return out;
}

inline std::optional<nlohmann::json> parseJson(std::string_view body) {
  auto j = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) return std::nullopt;
  return j;
}

inline std::string jsonString(const nlohmann::json& j, const char* key) {
  auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return {};
  return it->get<std::string>();
}

inline std::optional<int64_t> jsonNumber(const nlohmann::json& j, const char* key) {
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

inline Result<HttpResponse> httpRequest(net::IHttpTransport& transport, const std::string& method,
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
inline bool sleepInterruptible(int64_t ms, std::stop_token stop) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(ms, 0));
  while (std::chrono::steady_clock::now() < deadline) {
    if (stop.stop_requested()) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return !stop.stop_requested();
}

inline int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

inline Error loginError(const char* code, std::string message) {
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
inline int64_t slowDownIntervalMs(const nlohmann::json& j) {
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

// 解析用户粘贴的授权输入：完整重定向 URL / code#state / code=...&state=... / 裸 code
struct ParsedAuthInput {
  std::string code;
  std::string state;
};

inline std::string percentDecodeText(std::string_view s) {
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

inline void parseQueryPairs(std::string_view q, ParsedAuthInput& out) {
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

inline ParsedAuthInput parseAuthorizationInput(std::string_view raw) {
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

inline std::string hexEncodeLower(std::span<const uint8_t> bytes) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (uint8_t b : bytes) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0F]);
  }
  return out;
}

inline std::string base64UrlDecodeToString(std::string_view encoded) {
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
inline std::string codexAccountIdFromToken(std::string_view access) {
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

inline constexpr const char* kCodexClientId = "app_EMoamEEZ73f0CkXaXp7hrann";
inline constexpr const char* kCodexAuthBase = "https://auth.openai.com";
inline constexpr const char* kXaiClientId = "b1a00492-073a-47ea-816f-4c329264a828";
inline constexpr const char* kXaiTokenUrl = "https://auth.x.ai/oauth2/token";
inline constexpr int64_t kXaiRefreshSkewMs = 5 * 60 * 1000;
inline constexpr const char* kKimiClientId = "17e5f671-d194-4dfb-9706-5516cb48c098";

// Kimi OAuth 主机：可由环境变量覆盖
inline std::string kimiOauthHost() {
  for (const char* name : {"KIMI_CODE_OAUTH_HOST", "KIMI_OAUTH_HOST"}) {
    if (const char* v = std::getenv(name); v != nullptr && *v != '\0') {
      std::string host(v);
      while (!host.empty() && host.back() == '/') host.pop_back();
      return host;
    }
  }
  return "https://auth.kimi.com";
}

// 校验响应里的验证地址必须是 https（避免被恶意响应引去打开非 http 协议）
inline bool isHttpsUrl(std::string_view u) { return u.starts_with("https://") && u.size() > 8; }

// 跨编译单元的登录流程与 Copilot 请求头辅助（定义在 provider_login.cpp）。
std::vector<std::pair<std::string, std::string>> copilotHeaders();
Result<void> runGitHubCopilotLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport);
Result<void> runOpenAICodexLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport);
Result<void> runXaiLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport);
Result<void> runKimiCodingLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport);
Result<void> runOpenRouterLogin(compat::AuthorizationSession& session, net::IHttpTransport& transport);

}  // namespace dsh::llm
