#include "llm/provider_route_utils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <random>
#include <thread>

namespace dsh::llm {

RetryPolicy RetryPolicy::fromConfig(const compat::RetryPolicyConfig& cfg) {
  RetryPolicy rp;
  if (cfg.mode == "always" || cfg.mode == "normal" || cfg.mode == "off") {
    rp.mode = cfg.mode;
  }
  if (cfg.max_retries.has_value()) {
    rp.max_retries = std::max(0, *cfg.max_retries);
  }
  if (!cfg.retryable_codes.empty()) {
    rp.retryable_codes = cfg.retryable_codes;
  }
  if (cfg.initial_delay_ms.has_value()) {
    rp.base_delay_ms = std::clamp<int64_t>(*cfg.initial_delay_ms, 1, 300'000);
  }
  if (cfg.max_delay_ms.has_value()) {
    rp.max_delay_ms = std::clamp<int64_t>(*cfg.max_delay_ms, rp.base_delay_ms, 600'000);
  } else {
    rp.max_delay_ms = std::max(rp.base_delay_ms, rp.max_delay_ms);
  }
  if (cfg.jitter_ratio.has_value()) {
    rp.jitter_ratio = std::clamp(*cfg.jitter_ratio, 0.0, 1.0);
  }
  return rp;
}

bool RetryPolicy::shouldRetry(const Error& err) const noexcept {
  if (err.domain == ErrorDomain::Cancelled || mode == "off") return false;
  if (mode == "always") return true;
  if (max_retries <= 0) return false;
  // 将网络/超时细分错误码归一为标准重试码，严格按 retryable_codes 判定（不兜底重试 402 QUOTA 等未列错误）
  std::string_view code = err.code;
  if (code.find("TIMEOUT") != std::string_view::npos) {
    code = "TIMEOUT";
  } else if (err.domain == ErrorDomain::Network || code == "STREAM_CLOSED") {
    code = "TRANSPORT";
  }
  for (const auto& rc : retryable_codes) {
    if (rc == code) return true;
  }
  return false;
}

namespace detail {

namespace {

std::optional<int64_t> parseRetryAfterMs(std::string_view val) noexcept {
  while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
  if (val.empty()) return std::nullopt;
  char* end_p = nullptr;
  const std::string s(val);
  const double sec = std::strtod(s.c_str(), &end_p);
  if (end_p != s.c_str() && sec > 0.0 && sec <= 600.0) {
    return static_cast<int64_t>(std::llround(sec * 1000.0));
  }
  return std::nullopt;
}

std::string normalizeMessagesEndpoint(std::string base) {
  while (!base.empty() && base.back() == '/') base.pop_back();
  if (base.ends_with("/messages")) return base;
  if (base.ends_with("/v1")) return base + "/messages";
  return base + "/v1/messages";
}

bool hasEmptyUrlPath(std::string_view url) noexcept {
  const size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos) return false;
  return url.find('/', scheme_end + 3) == std::string_view::npos;
}

}  // namespace

bool eqAsciiIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool isBooleanThinkingFormat(std::string_view fmt) noexcept {
  return fmt == "deepseek" || fmt == "zai" || fmt == "qwen" || fmt == "qwen-chat-template";
}

ReasoningWireSpec resolveReasoningWireSpec(std::string_view protocol,
                                           std::string_view effective_thinking_format,
                                           const compat::ModelDefinition* mdef,
                                           std::string_view req_effort) {
  ReasoningWireSpec spec;
  const std::string_view eff = req_effort.empty() ? std::string_view{"off"} : req_effort;
  const bool is_off = (eff == "off");

  // 1. 模型显式声明 reasoningEfforts: false —— 彻底禁止下发任何推理控制字段
  if (mdef != nullptr && mdef->reasoning_efforts_specified && !mdef->has_reasoning_efforts) {
    spec.mode = ReasoningWireSpec::Mode::Omit;
    spec.canonical_effort = "off";
    return spec;
  }

  // 2. 模型声明了显式 reasoningEfforts 映射表（含空对象 {}）—— 严格按表内映射判定 Omit / Disable / Enable
  if (mdef != nullptr && mdef->has_reasoning_efforts) {
    for (const auto& [lvl, wire] : mdef->reasoning_efforts) {
      if (lvl == eff) {
        spec.canonical_effort = std::string(eff);
        spec.wire_effort = wire;
        if (is_off) {
          spec.mode = ReasoningWireSpec::Mode::Disable;
        } else if (!wire.empty() || protocol == "deepseek-messages" ||
                   protocol == "anthropic-messages" || isBooleanThinkingFormat(effective_thinking_format)) {
          spec.mode = ReasoningWireSpec::Mode::Enable;
        } else {
          // 显式将非 off 档位映射为 null 时省略线缆字段
          spec.mode = ReasoningWireSpec::Mode::Omit;
        }
        return spec;
      }
    }
    // 未在表中声明该档位（如常驻推理模型无 off 项或空表 {}）：省略控制字段，避免下发非法 disabled
    spec.mode = ReasoningWireSpec::Mode::Omit;
    spec.canonical_effort = std::string(eff);
    return spec;
  }

  // 3. 未声明档位表时，仅对自带显式关闭指令的协议/格式发送 Disable；其余协议省略推理字段避免非思考模型 400
  if (is_off) {
    spec.canonical_effort = "off";
    if (protocol == "deepseek-messages" || isBooleanThinkingFormat(effective_thinking_format)) {
      spec.mode = ReasoningWireSpec::Mode::Disable;
    } else {
      spec.mode = ReasoningWireSpec::Mode::Omit;
    }
    return spec;
  }

  // 4. 非 off 且无显式表：支持档位字符串直传的协议/格式（含泛型 openai-completions、openrouter、responses、gemini）填充 wire_effort
  spec.mode = ReasoningWireSpec::Mode::Enable;
  spec.canonical_effort = std::string(eff);
  if (protocol == "openai-responses" || protocol == "google-generative-ai" ||
      (protocol == "openai-completions" && !isBooleanThinkingFormat(effective_thinking_format))) {
    spec.wire_effort = std::string(eff);
  }
  return spec;
}

ReasoningWireSpec makeLegacyReasoningSpec(std::string_view req_effort,
                                          std::string_view wire_effort,
                                          bool can_disable_reasoning,
                                          bool disable_on_empty) {
  ReasoningWireSpec spec;
  const bool is_empty = req_effort.empty();
  const bool explicit_off = (req_effort == "off");
  if (!is_empty && !explicit_off) {
    spec.mode = ReasoningWireSpec::Mode::Enable;
    spec.canonical_effort = std::string(req_effort);
    spec.wire_effort = wire_effort.empty() ? std::string(req_effort) : std::string(wire_effort);
    return spec;
  }
  if (!explicit_off && !wire_effort.empty() && !eqAsciiIgnoreCase(wire_effort, "none") &&
      !eqAsciiIgnoreCase(wire_effort, "off") && wire_effort != "0") {
    spec.mode = ReasoningWireSpec::Mode::Enable;
    spec.canonical_effort = std::string(wire_effort);
    spec.wire_effort = std::string(wire_effort);
    return spec;
  }
  spec.canonical_effort = "off";
  spec.wire_effort = std::string(wire_effort);
  if (!wire_effort.empty() || (can_disable_reasoning && (explicit_off || disable_on_empty))) {
    spec.mode = ReasoningWireSpec::Mode::Disable;
  } else {
    spec.mode = ReasoningWireSpec::Mode::Omit;
  }
  return spec;
}

std::string resolveEffectiveThinkingFormat(const compat::ModelRouteProfile& profile,
                                           std::string_view endpoint,
                                           bool model_disables_reasoning) {
  if (model_disables_reasoning) return {};
  if (!profile.thinking_format.empty()) return profile.thinking_format;
  if (endpoint.find("api.deepseek.com") != std::string_view::npos) return "deepseek";
  if (endpoint.find("openrouter.ai") != std::string_view::npos) return "openrouter";
  if (endpoint.find("dashscope") != std::string_view::npos) return "qwen";
  return {};
}

std::string resolveRouteEndpoint(const compat::ModelRouteProfile& profile,
                                 std::string_view model_id) {
  std::string endpoint = profile.base_url;
  while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
  if (profile.protocol == "deepseek-messages" || profile.protocol == "anthropic-messages") {
    return normalizeMessagesEndpoint(std::move(endpoint));
  }
  if (profile.protocol == "google-generative-ai") {
    if (hasEmptyUrlPath(endpoint)) endpoint += "/v1beta";
    std::string model_seg(model_id);
    if (model_seg.starts_with("models/")) model_seg.erase(0, 7);
    return endpoint + "/models/" + model_seg + ":streamGenerateContent?alt=sse";
  }
  if (profile.protocol == "openai-responses") {
    if (hasEmptyUrlPath(endpoint)) endpoint += "/v1";
    if (!endpoint.ends_with("/responses")) endpoint += "/responses";
    return endpoint;
  }
  if (hasEmptyUrlPath(endpoint)) endpoint += "/v1";
  if (!endpoint.ends_with("/chat/completions")) endpoint += "/chat/completions";
  return endpoint;
}

bool isOfficialDeepSeekHttpsUrl(std::string_view url) noexcept {
  // 仅允许 https 官方端点；零分配校验协议、端口范围（1..65535）与主机字符，拒绝 userinfo(@) 并将反斜杠视为路径分隔符
  constexpr std::string_view kHttps = "https://";
  if (url.size() <= kHttps.size()) return false;
  if (!eqAsciiIgnoreCase(url.substr(0, kHttps.size()), kHttps)) return false;
  url.remove_prefix(kHttps.size());
  const size_t delim = url.find_first_of("/?#\\");
  if (delim != std::string_view::npos) url = url.substr(0, delim);
  if (url.empty() || url.find('@') != std::string_view::npos || url.front() == '[') return false;
  if (const size_t colon = url.rfind(':'); colon != std::string_view::npos) {
    const std::string_view port = url.substr(colon + 1);
    if (port.empty() || port.size() > 5) return false;
    uint32_t port_num = 0;
    for (char c : port) {
      if (!std::isdigit(static_cast<unsigned char>(c))) return false;
      port_num = port_num * 10u + static_cast<uint32_t>(c - '0');
    }
    if (port_num == 0 || port_num > 65535u) return false;
    url = url.substr(0, colon);
  }
  if (url.empty()) return false;
  for (char c : url) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc) && c != '.' && c != '-') return false;
  }
  constexpr std::string_view kRoot = "deepseek.com";
  constexpr std::string_view kSub = ".deepseek.com";
  return eqAsciiIgnoreCase(url, kRoot) ||
         (url.size() > kSub.size() && eqAsciiIgnoreCase(url.substr(url.size() - kSub.size()), kSub));
}

void applyOpenRouterAnthropicCacheControl(nlohmann::json& body_json) {
  const nlohmann::json ephemeral_cc = {{"type", "ephemeral"}};
  auto markTextMsg = [&](nlohmann::json& m) -> bool {
    if (!m.is_object() || !m.contains("content")) return false;
    if (m["content"].is_string()) {
      const std::string txt = m["content"].get<std::string>();
      if (txt.empty()) return false;
      m["content"] = nlohmann::json::array({{{"type", "text"}, {"text", txt}, {"cache_control", ephemeral_cc}}});
      return true;
    }
    if (m["content"].is_array()) {
      for (auto it = m["content"].rbegin(); it != m["content"].rend(); ++it) {
        if (it->is_object() && it->value("type", std::string{}) == "text") {
          (*it)["cache_control"] = ephemeral_cc;
          return true;
        }
      }
    }
    return false;
  };
  if (body_json.contains("messages") && body_json["messages"].is_array()) {
    auto& msgs = body_json["messages"];
    for (auto& m : msgs) {
      const std::string r = m.is_object() ? m.value("role", std::string{}) : std::string{};
      if (r == "system" || r == "developer") {
        markTextMsg(m);
        break;
      }
    }
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
      const std::string r = it->is_object() ? it->value("role", std::string{}) : std::string{};
      if ((r == "user" || r == "assistant" || r == "tool") && markTextMsg(*it)) break;
    }
  }
  if (body_json.contains("tools") && body_json["tools"].is_array() && !body_json["tools"].empty()) {
    if (body_json["tools"].back().is_object()) {
      body_json["tools"].back()["cache_control"] = ephemeral_cc;
    }
  }
}

Error classifyHttpError(int status_code, std::string_view body, std::string_view retry_after_hdr) {
  std::string preview(body.substr(0, std::min<size_t>(body.size(), 400)));
  const auto server_retry_ms = parseRetryAfterMs(retry_after_hdr);
  if (status_code == 401 || status_code == 403) {
    return Error::make(ErrorDomain::Credential, "INVALID_CREDENTIAL",
                       "Provider rejected API key (HTTP " + std::to_string(status_code) + "): " + preview, false);
  }
  if (status_code == 402 || preview.find("insufficient_quota") != std::string::npos ||
      preview.find("quota") != std::string::npos) {
    return Error::make(ErrorDomain::Llm, "QUOTA",
                       "Quota exceeded (HTTP " + std::to_string(status_code) + "): " + preview, true, server_retry_ms);
  }
  if (status_code == 429) {
    return Error::make(ErrorDomain::Llm, "RATE_LIMIT",
                       "Rate limited by provider (HTTP 429): " + preview, true,
                       server_retry_ms.value_or(1500));
  }
  if (status_code == 408 || status_code == 504) {
    return Error::make(ErrorDomain::Llm, "TIMEOUT",
                       "Provider timed out (HTTP " + std::to_string(status_code) + "): " + preview, true, server_retry_ms);
  }
  if (status_code == 500 || status_code == 502 || status_code == 503 || status_code == 529) {
    return Error::make(ErrorDomain::Llm, "SERVER",
                       "Provider temporarily unavailable (HTTP " + std::to_string(status_code) + "): " + preview,
                       true, server_retry_ms);
  }
  if (status_code == 413 ||
      preview.find("context_length") != std::string::npos ||
      preview.find("maximum context length") != std::string::npos ||
      preview.find("context window") != std::string::npos ||
      preview.find("prompt is too long") != std::string::npos) {
    return Error::make(ErrorDomain::Llm, "CONTEXT_LENGTH_EXCEEDED",
                       "Prompt exceeded model context window: " + preview, false);
  }
  return Error::make(ErrorDomain::Llm, "HTTP_" + std::to_string(status_code),
                     "LLM request failed (HTTP " + std::to_string(status_code) + "): " + preview, false);
}

int64_t applySymmetricJitter(int64_t delay_ms, double jitter_ratio) {
  if (jitter_ratio <= 0.0 || delay_ms <= 0) return delay_ms;
  thread_local std::mt19937_64 rng{std::random_device{}()};
  std::uniform_real_distribution<double> dist(1.0 - jitter_ratio, 1.0 + jitter_ratio);
  return std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(delay_ms) * dist(rng))));
}

bool sleepInterruptible(int64_t total_ms, std::stop_token stop) {
  auto remaining = std::chrono::milliseconds(std::max<int64_t>(0, total_ms));
  while (remaining.count() > 0) {
    if (stop.stop_requested()) return false;
    const auto slice = std::min(remaining, std::chrono::milliseconds(50));
    std::this_thread::sleep_for(slice);
    remaining -= slice;
  }
  return !stop.stop_requested();
}

}  // namespace detail
}  // namespace dsh::llm
