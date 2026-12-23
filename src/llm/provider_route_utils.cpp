#include "llm/provider_route_utils.h"

#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <locale>
#include <optional>
#include <random>
#include <sstream>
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
  // 严格按 retryable_codes 判定（传输/超时与中途断流归一为 TIMEOUT / TRANSPORT）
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

// 解析数值秒或 RFC 7231 IMF-fixdate 格式的 Retry-After
std::optional<int64_t> parseRetryAfterMs(std::string_view val) {
  while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
  while (!val.empty() && (val.back() == ' ' || val.back() == '\t' || val.back() == '\r' || val.back() == '\n')) {
    val.remove_suffix(1);
  }
  if (val.empty()) return std::nullopt;
  const std::string s(val);
  char* end_p = nullptr;
  const double sec = std::strtod(s.c_str(), &end_p);
  if (end_p != s.c_str() && *end_p == '\0' && sec > 0.0 && sec <= 600.0) {
    return static_cast<int64_t>(std::llround(sec * 1000.0));
  }
  std::tm tm{};
  std::istringstream iss(s);
  iss.imbue(std::locale::classic());
  iss >> std::get_time(&tm, "%a, %d %b %Y %H:%M:%S GMT");
  if (!iss.fail()) {
#ifdef _WIN32
    const std::time_t target_sec = _mkgmtime(&tm);
#else
    const std::time_t target_sec = timegm(&tm);
#endif
    if (target_sec > 0) {
      const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
      const int64_t delta_ms = static_cast<int64_t>(target_sec) * 1000 - now_ms;
      if (delta_ms > 0 && delta_ms <= 600'000) return delta_ms;
    }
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
  if (protocol == "openai-responses" || protocol == "google-generative-ai" || protocol == "google-vertex" ||
      protocol == "google-interactions" || protocol == "openai-codex-responses" ||
      protocol == "bedrock-converse-stream" || protocol == "mistral-conversations" || protocol == "pi-messages" ||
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

namespace {

std::string toLowerAscii(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  for (char c : src) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view trimAsciiSv(std::string_view sv) noexcept {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return sv;
}

// 识别上下文窗口超限表述
bool isContextWindowExceededDetail(std::string_view detail) {
  const std::string low = toLowerAscii(detail);
  return low.find("context_length_exceeded") != std::string::npos ||
         low.find("context_window_exceeded") != std::string::npos ||
         low.find("context length exceeded") != std::string::npos ||
         low.find("context window exceeded") != std::string::npos ||
         low.find("context_length_overflow") != std::string::npos ||
         low.find("maximum context length") != std::string::npos ||
         low.find("max context length") != std::string::npos ||
         low.find("maximum context window") != std::string::npos ||
         low.find("prompt is too long") != std::string::npos ||
         low.find("input is too long") != std::string::npos ||
         low.find("too long for this model") != std::string::npos ||
         low.find("too large for this model") != std::string::npos ||
         low.find("too long for context") != std::string::npos ||
         low.find("too large for context") != std::string::npos ||
         low.find("exceeds the context") != std::string::npos ||
         low.find("exceeds model context") != std::string::npos ||
         low.find("token count exceeds") != std::string::npos;
}

// 识别额度/余额用尽表述
bool isQuotaExceededDetail(std::string_view detail) {
  const std::string low = toLowerAscii(detail);
  return low.find("insufficient_quota") != std::string::npos ||
         low.find("insufficient quota") != std::string::npos ||
         low.find("insufficient_balance") != std::string::npos ||
         low.find("insufficient balance") != std::string::npos ||
         low.find("insufficient_credit") != std::string::npos ||
         low.find("insufficient credit") != std::string::npos ||
         low.find("quota_exceeded") != std::string::npos ||
         low.find("quota exceeded") != std::string::npos ||
         low.find("quota_exhausted") != std::string::npos ||
         low.find("quota exhausted") != std::string::npos ||
         low.find("usage_limit_exceeded") != std::string::npos ||
         low.find("usage limit exceeded") != std::string::npos ||
         low.find("usage limit reached") != std::string::npos ||
         low.find("exceeded your current quota") != std::string::npos ||
         low.find("exceeded your quota") != std::string::npos ||
         low.find("balance exhausted") != std::string::npos ||
         low.find("balance depleted") != std::string::npos ||
         low.find("credits exhausted") != std::string::npos ||
         low.find("out of credits") != std::string::npos ||
         low.find("out of budget") != std::string::npos;
}

// 从 HTML 网关错误页中提取 <title> 文本并解码常见实体，避免将整段源码暴露到聊天区
std::string extractHtmlTitle(std::string_view body) {
  const std::string low = toLowerAscii(body);
  const size_t open_pos = low.find("<title");
  if (open_pos == std::string::npos) return {};
  const size_t gt_pos = low.find('>', open_pos + 6);
  if (gt_pos == std::string::npos) return {};
  const size_t close_pos = low.find("</title>", gt_pos + 1);
  if (close_pos == std::string::npos || close_pos <= gt_pos + 1) return {};
  std::string raw(body.substr(gt_pos + 1, close_pos - gt_pos - 1));
  auto replaceAll = [&](std::string_view from, std::string_view to) {
    size_t pos = 0;
    while ((pos = raw.find(from, pos)) != std::string::npos) {
      raw.replace(pos, from.size(), to);
      pos += to.size();
    }
  };
  replaceAll("&amp;", "&");
  replaceAll("&lt;", "<");
  replaceAll("&gt;", ">");
  replaceAll("&quot;", "\"");
  replaceAll("&#39;", "'");
  replaceAll("&nbsp;", " ");
  return utf::truncateUtf8Safe(raw, 240);
}

bool looksLikeHtmlBody(std::string_view trimmed) {
  const std::string head = toLowerAscii(trimmed.substr(0, std::min<size_t>(trimmed.size(), 128)));
  return head.starts_with("<!doctype html") || head.starts_with("<html") ||
         head.find("<head") != std::string::npos || head.find("<title") != std::string::npos;
}

struct ParsedHttpBodyError {
  std::string err_type;
  std::string err_code;
  std::string message;
};

// 解析响应体：优先抽取 JSON 错误字段；HTML 网关页仅提取标题摘要；纯文本按 UTF-8 码点边界安全截断
ParsedHttpBodyError parseHttpErrorBody(int status_code, std::string_view body) {
  ParsedHttpBodyError out;
  const std::string fallback = "LLM request failed (HTTP " + std::to_string(status_code) + ")";
  const std::string_view trimmed = trimAsciiSv(body);
  if (trimmed.empty()) {
    out.message = fallback;
    return out;
  }
  if (trimmed.front() == '{' || trimmed.front() == '[') {
    const auto parsed = nlohmann::json::parse(trimmed, nullptr, false);
    // 兼容 Gemini 流式接口返回的数组包裹错误体 [{"error": {...}}]
    const nlohmann::json* root = nullptr;
    if (parsed.is_object()) {
      root = &parsed;
    } else if (parsed.is_array() && !parsed.empty() && parsed.front().is_object()) {
      root = &parsed.front();
    }
    if (root != nullptr) {
      std::string extracted;
      if (root->contains("error") && (*root)["error"].is_object()) {
        const auto& eo = (*root)["error"];
        if (eo.contains("type") && eo["type"].is_string()) out.err_type = eo["type"].get<std::string>();
        if (eo.contains("code") && eo["code"].is_string()) out.err_code = eo["code"].get<std::string>();
        if (out.err_code.empty() && eo.contains("status") && eo["status"].is_string()) {
          out.err_code = eo["status"].get<std::string>();
        }
        if (eo.contains("message") && eo["message"].is_string()) extracted = eo["message"].get<std::string>();
      } else if (root->contains("error") && (*root)["error"].is_string()) {
        extracted = (*root)["error"].get<std::string>();
      }
      if (extracted.empty() && root->contains("message") && (*root)["message"].is_string()) {
        extracted = (*root)["message"].get<std::string>();
      }
      if (extracted.empty() && root->contains("detail") && (*root)["detail"].is_string()) {
        extracted = (*root)["detail"].get<std::string>();
      }
      if (!extracted.empty()) {
        out.message = (extracted.size() > 600) ? (utf::capUtf8Prefix(extracted, 600) + "...") : std::move(extracted);
        return out;
      }
    }
  }
  if (looksLikeHtmlBody(trimmed)) {
    const std::string title = extractHtmlTitle(trimmed);
    out.message = title.empty() ? fallback : (fallback + ": " + title);
    return out;
  }
  const std::string preview = (trimmed.size() > 400)
                                  ? (utf::capUtf8Prefix(trimmed, 400) + "...")
                                  : std::string(trimmed);
  out.message = fallback + ": " + preview;
  return out;
}

}  // namespace

Error classifyHttpError(int status_code, std::string_view body, std::string_view retry_after_hdr) {
  const auto parsed = parseHttpErrorBody(status_code, body);
  const std::string detail = parsed.err_type + " " + parsed.err_code + " " + parsed.message;
  const auto server_retry_ms = parseRetryAfterMs(retry_after_hdr);

  if (status_code == 401 || status_code == 403 ||
      parsed.err_type == "authentication_error" || parsed.err_type == "permission_error" ||
      parsed.err_code == "UNAUTHENTICATED" || parsed.err_code == "PERMISSION_DENIED") {
    return Error::make(ErrorDomain::Credential, "AUTH", parsed.message, false);
  }
  if (status_code == 402 || isQuotaExceededDetail(detail)) {
    return Error::make(ErrorDomain::Llm, "QUOTA", parsed.message, false, server_retry_ms);
  }
  if (status_code == 429 || parsed.err_type == "rate_limit_error" ||
      parsed.err_code == "rate_limit_exceeded" || parsed.err_code == "RESOURCE_EXHAUSTED") {
    return Error::make(ErrorDomain::Llm, "RATE_LIMIT", parsed.message, true, server_retry_ms);
  }
  if (isContextWindowExceededDetail(detail)) {
    return Error::make(ErrorDomain::Llm, "CONTEXT_WINDOW_EXCEEDED", parsed.message, false);
  }
  if (status_code == 400 || status_code == 413 ||
      parsed.err_type == "invalid_request_error" || parsed.err_code == "INVALID_ARGUMENT") {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST", parsed.message, false);
  }
  if (status_code == 408 || status_code == 504 || parsed.err_code == "DEADLINE_EXCEEDED") {
    return Error::make(ErrorDomain::Llm, "TIMEOUT", parsed.message, true, server_retry_ms);
  }
  if (status_code >= 500 || parsed.err_type == "api_error" || parsed.err_type == "overloaded_error" ||
      parsed.err_code == "UNAVAILABLE" || parsed.err_code == "INTERNAL") {
    return Error::make(ErrorDomain::Llm, "SERVER", parsed.message, true, server_retry_ms);
  }
  return Error::make(ErrorDomain::Llm, "HTTP_" + std::to_string(status_code), parsed.message, false);
}

Error normalizeTransportError(Error err) {
  if (err.domain == ErrorDomain::Cancelled) return err;
  const std::string low_code = toLowerAscii(err.code);
  if (low_code.find("timeout") != std::string::npos) {
    err.domain = ErrorDomain::Llm;
    err.code = "TIMEOUT";
    err.retryable = true;
    return err;
  }
  if (err.domain == ErrorDomain::Network) {
    err.domain = ErrorDomain::Llm;
    err.code = "TRANSPORT";
    err.retryable = true;
    return err;
  }
  return err;
}

Error classifySseStreamErrorImpl(std::string_view raw_code, std::string msg) {
  const std::string detail = std::string(raw_code) + " " + msg;
  if (raw_code == "authentication_error" || raw_code == "permission_error" ||
      raw_code == "UNAUTHENTICATED" || raw_code == "PERMISSION_DENIED") {
    return Error::make(ErrorDomain::Credential, "AUTH", std::move(msg), false);
  }
  if (isQuotaExceededDetail(detail)) {
    return Error::make(ErrorDomain::Llm, "QUOTA", std::move(msg), false);
  }
  if (raw_code == "rate_limit_error" || raw_code == "rate_limit_exceeded" ||
      raw_code == "RESOURCE_EXHAUSTED") {
    return Error::make(ErrorDomain::Llm, "RATE_LIMIT", std::move(msg), true);
  }
  if (isContextWindowExceededDetail(detail)) {
    return Error::make(ErrorDomain::Llm, "CONTEXT_WINDOW_EXCEEDED", std::move(msg), false);
  }
  if (raw_code == "invalid_request_error" || raw_code == "INVALID_ARGUMENT") {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST", std::move(msg), false);
  }
  if (raw_code == "DEADLINE_EXCEEDED") {
    return Error::make(ErrorDomain::Llm, "TIMEOUT", std::move(msg), true);
  }
  if (raw_code == "overloaded_error" || raw_code == "api_error" ||
      raw_code == "server_error" || raw_code == "internal_error" ||
      raw_code == "UNAVAILABLE" || raw_code == "INTERNAL") {
    return Error::make(ErrorDomain::Llm, "SERVER", std::move(msg), true);
  }
  // 无 HTTP 状态的流错误文本里出现严格 schema 终止原因时与上游 classifyPiAiError 一致归为可重试的 SERVER。
  if (toLowerAscii(detail).find("schema_enforcement_failed") != std::string::npos) {
    return Error::make(ErrorDomain::Llm, "SERVER", std::move(msg), true);
  }
  std::string code = raw_code.empty() ? std::string{"SSE_STREAM_ERROR"} : std::string(raw_code);
  return Error::make(ErrorDomain::Llm, std::move(code), std::move(msg), false);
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

Error classifySseStreamError(std::string_view raw_code, std::string msg) {
  return detail::classifySseStreamErrorImpl(raw_code, std::move(msg));
}

}  // namespace dsh::llm
