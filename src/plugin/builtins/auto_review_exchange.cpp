#include "plugin/builtins/auto_review_exchange.h"

#include "agent/turn_maintenance.h"

#include <algorithm>
#include <cctype>
#include <optional>

namespace dsh::plugin {

namespace {

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

Error contextWindowError(int64_t estimate, int64_t context_window) {
  const int64_t over = estimate + kReviewReservedOutputTokens - context_window;
  return Error::make(ErrorDomain::Tool, "CONTEXT_WINDOW_EXCEEDED",
                     "the conversation does not fit the context window of the review model: request needs about " +
                         std::to_string(over) + " more tokens than allowed");
}

// 按 provider 重试策略计算本次重试等待（毫秒）；nullopt 表示不重试。
// normal：仅重试策略允许的错误码且不超过 max_retries，hint 超过 max_delay 不重试；
// always：不按错误码与次数限制，hint 超限时改用指数退避；上下文超窗永不重试。
std::optional<int64_t> providerRetryDelayMs(const llm::RetryPolicy& policy, const Error& err, int retry_number) {
  if (err.domain == ErrorDomain::Cancelled || policy.mode == "off") return std::nullopt;
  if (err.code == "CONTEXT_WINDOW_EXCEEDED") return std::nullopt;
  if (policy.mode != "always") {
    if (!policy.shouldRetry(err)) return std::nullopt;
    if (retry_number > policy.max_retries) return std::nullopt;
  }
  if (err.retry_after_ms.has_value() && *err.retry_after_ms > 0) {
    if (*err.retry_after_ms <= policy.max_delay_ms) return *err.retry_after_ms;
    if (policy.mode != "always") return std::nullopt;
  }
  int64_t delay = policy.computeDelayMs(std::max(0, retry_number - 1));
  delay = agent::applyRetryJitter(delay, policy.jitter_ratio);
  return std::clamp(delay, int64_t{0}, policy.max_delay_ms);
}

}  // namespace

int64_t estimateToolSchemaTokens(const llm::ToolSchema& schema) {
  const nlohmann::json j = {{"name", schema.name}, {"description", schema.description}, {"parameters", schema.input_schema}};
  return llm::estimateTokens(j.dump());
}

ExchangeResult runReviewExchange(const ReviewRoute& route, JudgingRules rules, std::string_view policy,
                                 int64_t context_window, std::vector<llm::Message> base_messages,
                                 bool include_verdict_tool, std::string_view invalid_failure_prefix,
                                 std::stop_token stop, ExchangeCallbacks callbacks) {
  ExchangeResult out;
  if (!route.provider) {
    out.error = Error::make(ErrorDomain::Internal, "NO_PROVIDER", "Reviewer model provider is unavailable");
    return out;
  }
  const llm::ToolSchema tool = verdictTool(rules);
  const int64_t fixed_tokens =
      llm::estimateTokens(policy) + (include_verdict_tool ? estimateToolSchemaTokens(tool) : 0);
  int invalid_attempts = 0;
  int provider_retries = 0;
  std::vector<llm::Message> correction;
  auto failInvalid = [&](const Error& invalid) {
    out.status = ExchangeResult::Status::Failed;
    out.error = Error::make(invalid.domain, invalid.code,
                            std::string(invalid_failure_prefix) + invalid.message);
    return out;
  };
  for (;;) {
    if (stop.stop_requested()) {
      out.status = ExchangeResult::Status::Cancelled;
      out.error = Error::make(ErrorDomain::Cancelled, "CANCELLED", "the review request was cancelled");
      return out;
    }
    llm::GenerateRequest req;
    req.selection = route.selection;
    req.system_prompt = std::string(policy);
    req.messages = base_messages;
    req.messages.insert(req.messages.end(), correction.begin(), correction.end());
    if (include_verdict_tool) req.tools.push_back(tool);
    req.disable_internal_retry = true;
    req.idle_timeout_ms = 30'000;
    req.deepseek_ext.session_id = route.session_id;
    if (context_window > 0) {
      int64_t estimate = fixed_tokens;
      for (const auto& message : req.messages) estimate += llm::estimateMessageTokens(message);
      if (estimate + kReviewReservedOutputTokens > context_window) {
        out.status = ExchangeResult::Status::Failed;
        out.error = contextWindowError(estimate, context_window);
        return out;
      }
    }
    ++out.attempts;
    llm::AssistantStreamAccumulator acc;
    auto gen = route.provider->generateStream(
        req, [&](const llm::StreamChunk& chunk) { acc.push(chunk); }, stop);
    if (stop.stop_requested()) {
      out.status = ExchangeResult::Status::Cancelled;
      out.error = Error::make(ErrorDomain::Cancelled, "CANCELLED", "the review request was cancelled");
      return out;
    }
    if (!gen) {
      const Error err = gen.error();
      if (err.domain == ErrorDomain::Cancelled) {
        out.status = ExchangeResult::Status::Cancelled;
        out.error = err;
        return out;
      }
      // 空响应与工具参数不是合法 JSON 属于回答读取失败：同一请求重试且不附纠错。
      if (err.code == "EMPTY_RESPONSE" || err.code == "INVALID_TOOL_ARGUMENTS") {
        Error invalid = Error::make(ErrorDomain::Format, "INVALID_ANSWER", err.message);
        if (invalid_attempts == 0) {
          invalid_attempts = 1;
          correction.clear();
          continue;
        }
        return failInvalid(invalid);
      }
      if (err.code == "CONTEXT_WINDOW_EXCEEDED") {
        out.status = ExchangeResult::Status::Failed;
        out.error = err;
        return out;
      }
      auto delay = providerRetryDelayMs(route.retry_policy, err, provider_retries + 1);
      if (delay.has_value()) {
        ++provider_retries;
        agent::sleepInterruptibly(*delay, stop);
        if (stop.stop_requested()) {
          out.status = ExchangeResult::Status::Cancelled;
          out.error = Error::make(ErrorDomain::Cancelled, "CANCELLED", "the review request was cancelled");
          return out;
        }
        continue;
      }
      out.status = ExchangeResult::Status::Failed;
      out.error = err;
      return out;
    }
    const std::string finish = acc.finishReason();
    const FinishCategory category = finishReasonCategory(finish);
    if (category == FinishCategory::Refused) {
      out.status = ExchangeResult::Status::Failed;
      out.error = Error::make(ErrorDomain::Llm, "CONTENT_REFUSED",
                              "the review model refused to answer (" + finish + ")");
      return out;
    }
    if (category == FinishCategory::ContextExceeded) {
      out.status = ExchangeResult::Status::Failed;
      out.error = Error::make(ErrorDomain::Llm, "CONTEXT_WINDOW_EXCEEDED",
                              "the review model reported that its context window was exceeded");
      return out;
    }
    ExchangeAnswer answer;
    answer.blocks = acc.assembledBlocks();
    for (const auto& block : answer.blocks) {
      if (block.type == llm::ContentBlock::Type::ToolCall) {
        answer.tool_calls.push_back(block);
      } else if (block.type == llm::ContentBlock::Type::Text) {
        answer.text += block.text;
      }
    }
    const bool has_content = !answer.tool_calls.empty() || !trimAscii(answer.text).empty();
    if (category == FinishCategory::Truncated || !has_content) {
      Error invalid = Error::make(ErrorDomain::Format, "INVALID_ANSWER",
                                  category == FinishCategory::Truncated
                                      ? "the answer stopped early (" + finish + ")"
                                      : "the answer is empty");
      if (invalid_attempts == 0) {
        invalid_attempts = 1;
        correction.clear();
        continue;
      }
      return failInvalid(invalid);
    }
    answer.message.role = llm::Message::Role::Assistant;
    answer.message.content = answer.blocks;
    answer.message.source = {{"kind", "model"},
                             {"provider", route.selection.provider},
                             {"model", route.selection.model}};
    if (stop.stop_requested()) {
      out.status = ExchangeResult::Status::Cancelled;
      out.error = Error::make(ErrorDomain::Cancelled, "CANCELLED", "the review request was cancelled");
      return out;
    }
    auto parsed = callbacks.parse(answer);
    if (parsed.ok()) {
      if (stop.stop_requested()) {
        out.status = ExchangeResult::Status::Cancelled;
        out.error = Error::make(ErrorDomain::Cancelled, "CANCELLED", "the review request was cancelled");
        return out;
      }
      out.status = ExchangeResult::Status::Ok;
      return out;
    }
    const Error parse_error = parsed.error();
    if (parse_error.domain != ErrorDomain::Format) {
      out.status = ExchangeResult::Status::Failed;
      out.error = parse_error;
      return out;
    }
    if (invalid_attempts == 0) {
      invalid_attempts = 1;
      correction = callbacks.correction ? callbacks.correction(answer, parse_error) : std::vector<llm::Message>{};
      continue;
    }
    return failInvalid(parse_error);
  }
}

}  // namespace dsh::plugin
