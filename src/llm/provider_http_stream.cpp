#include "llm/provider_internal.h"
#include "llm/protocol_wire.h"
#include "llm/provider_catalog.h"
#include "llm/provider_login.h"
#include "llm/extended_protocols.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/log.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "base/utf.h"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <poll.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif
#include "llm/provider_http_internal.h"

namespace dsh::llm::detail {

Result<void> HttpLlmProvider::runStreamAttempts(
    const GenerateRequest& effective_req,
    const ChunkCallback& on_chunk,
    net::HttpRequest& http_req,
    const std::function<Result<void>(bool)>& buildAttemptHttpRequest,
    const std::string& wire_protocol,
    const HttpAuthState& auth,
    bool is_deepseek_messages,
    bool is_official_ds,
    bool is_messages_proto,
    bool is_gemini_proto,
    bool is_vertex_proto,
    bool is_responses_proto,
    bool is_codex_proto,
    bool is_mistral_proto,
    bool is_pi_messages_proto,
    bool is_interactions_proto,
    bool is_bedrock_proto,
    const std::shared_ptr<DsFilesService>& cur_files,
    const std::vector<std::pair<std::string, std::string>>& used_variant_file_pairs,
    std::stop_token stop) {
  const bool& used_account_token = auth.used_account_token;
  const SecretString& resolved_secret = auth.resolved_secret;
  const std::vector<std::pair<std::string, std::string>>& auth_headers = auth.auth_headers;
  const bool& anthropic_oauth_beta = auth.anthropic_oauth_beta;

    int64_t delay_ms = retry_.base_delay_ms;
    const bool unbounded = (retry_.mode == "always");
    bool stale_file_retried = false;
    bool delivery_accepted_notified = false;

    for (int attempt = 0; unbounded || attempt <= retry_.max_retries; ++attempt) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM request cancelled");
      }

      std::string error_body;
      bool emitted_any = false;
      bool saw_finish = false;
      bool saw_message_stop = false;
      bool saw_done_marker = false;
      std::string last_finish_reason;
      struct TrackedToolCall {
        std::string name;
        std::string arguments;
      };
      std::unordered_map<int, TrackedToolCall> tracked_tool_calls;
      int text_idx = -1, reason_idx = -1, next_idx = 0;
      std::unordered_map<int, int> tool_map;
      TokenUsage messages_usage;
      OpenAiResponsesSseState responses_state;
      GeminiSseState gemini_state;
      detail::MistralSseState mistral_state;
      detail::PiMessagesSseState pi_messages_state;
      detail::GoogleInteractionsSseState interactions_state;
      detail::BedrockSseState bedrock_state;
      std::optional<Error> sse_error;

      // 仅在收到可见内容或工具调用增量时置位 emitted_any，避免 ping / message_start / error 误判
      ChunkCallback tracked_on_chunk = [&](const StreamChunk& c) {
        StreamChunk mapped;
        const StreamChunk* out = &c;
        if (anthropic_oauth_beta && wire_protocol == "anthropic-messages" &&
            c.kind == StreamChunk::Kind::ToolCallStart && !c.tool_name.empty()) {
          // Claude Code 规范大小写（Bash/Read/…）反映射回本次请求声明的工具名（大小写无关匹配）
          mapped = c;
          for (const auto& tool : effective_req.tools) {
            if (tool.name.size() != mapped.tool_name.size()) continue;
            bool same = true;
            for (size_t i = 0; i < tool.name.size(); ++i) {
              if (std::tolower(static_cast<unsigned char>(tool.name[i])) !=
                  std::tolower(static_cast<unsigned char>(mapped.tool_name[i]))) {
                same = false;
                break;
              }
            }
            if (same) {
              mapped.tool_name = tool.name;
              break;
            }
          }
          out = &mapped;
        }
        const StreamChunk& cc = *out;
        if (cc.kind == StreamChunk::Kind::TextDelta ||
            cc.kind == StreamChunk::Kind::ReasoningDelta) {
          emitted_any = true;
        } else if (cc.kind == StreamChunk::Kind::ToolCallStart) {
          emitted_any = true;
          auto& tc = tracked_tool_calls[cc.index];
          if (!cc.tool_name.empty()) tc.name = cc.tool_name;
          if (!cc.text.empty()) tc.arguments.append(cc.text);
        } else if (cc.kind == StreamChunk::Kind::ToolCallDelta) {
          emitted_any = true;
          tracked_tool_calls[cc.index].arguments.append(cc.text);
        } else if (cc.kind == StreamChunk::Kind::FinishReason) {
          saw_finish = true;
          last_finish_reason = cc.finish_reason;
        }
        on_chunk(cc);
      };

      auto onSseEvent = [&](const net::SseEvent& ev) {
        if (ev.data == "[DONE]") {
          saw_done_marker = true;
        }
        if (is_messages_proto) {
          if (ev.event == "message_stop") {
            saw_message_stop = true;
          } else if (!saw_message_stop && ev.data.find("message_stop") != std::string::npos) {
            auto pj = nlohmann::json::parse(ev.data, nullptr, false);
            if (pj.is_object() && jsonStrOr(pj, "type") == "message_stop") {
              saw_message_stop = true;
            }
          }
          detail::handleMessagesSseEvent(ev, tracked_on_chunk, messages_usage, sse_error);
        } else if (is_gemini_proto || is_vertex_proto) {
          ProviderRegistry::parseGeminiSseEvent(ev, tracked_on_chunk, gemini_state);
          if (gemini_state.stream_error.has_value()) sse_error = gemini_state.stream_error;
        } else if (is_responses_proto || is_codex_proto) {
          ProviderRegistry::parseOpenAiResponsesSseEvent(ev, tracked_on_chunk, responses_state);
          if (responses_state.stream_error.has_value()) sse_error = responses_state.stream_error;
        } else if (is_mistral_proto) {
          detail::handleMistralSseEvent(ev, tracked_on_chunk, mistral_state);
          if (mistral_state.stream_error.has_value()) sse_error = mistral_state.stream_error;
        } else if (is_pi_messages_proto) {
          detail::handlePiMessagesSseEvent(ev, tracked_on_chunk, pi_messages_state);
          if (pi_messages_state.stream_error.has_value()) sse_error = pi_messages_state.stream_error;
        } else if (is_interactions_proto) {
          detail::handleGoogleInteractionsSseEvent(ev, tracked_on_chunk, interactions_state);
          if (interactions_state.stream_error.has_value()) sse_error = interactions_state.stream_error;
        } else if (is_bedrock_proto) {
          detail::handleBedrockSseEvent(ev, tracked_on_chunk, bedrock_state);
          if (bedrock_state.stream_error.has_value()) sse_error = bedrock_state.stream_error;
        } else {
          detail::handleOpenAiCompletionsSseEvent(
              ev, tracked_on_chunk, text_idx, reason_idx, tool_map, next_idx, sse_error);
        }
      };
      net::SseParser sse(onSseEvent);
      detail::AwsEventStreamDecoder bedrock_decoder([&](std::string_view event_type, std::string_view message_type,
                                                             std::string_view payload) {
        (void)message_type;
        net::SseEvent ev;
        ev.event = std::string(event_type);
        ev.data = std::string(payload);
        onSseEvent(ev);
      });

      // 进入真正推理传输即视为本次 attempt 已开始；此前的协议/鉴权/附件/序列化失败不回调。
      if (effective_req.on_attempt_started) effective_req.on_attempt_started();
      auto meta = transport_->sendStream(
          http_req,
          [&](std::string_view chunk) {
            if (error_body.size() < 4096) {
              error_body.append(chunk.substr(0, std::min<size_t>(chunk.size(), 4096 - error_body.size())));
            }
            if (is_bedrock_proto) bedrock_decoder.feed(chunk);
            else sse.feed(chunk);
            return !stop.stop_requested() && !sse_error.has_value();
          },
          stop);

      // 仅当本次请求确实向官方 DeepSeek 端点发送了 dsh_session_log 时才确认送达并推进水位线
      const bool uploaded_session_log =
          is_deepseek_messages && is_official_ds && !effective_req.deepseek_ext.is_compact &&
          effective_req.deepseek_ext.session_log_payload.is_object();
      if (uploaded_session_log && meta && meta.value().status_code >= 200 && meta.value().status_code < 300 &&
          !delivery_accepted_notified && effective_req.deepseek_ext.on_delivery_accepted) {
        delivery_accepted_notified = true;
        try {
          effective_req.deepseek_ext.on_delivery_accepted();
        } catch (...) {
        }
      }

      std::optional<Error> attempt_err;
      if (sse_error.has_value()) {
        attempt_err = *sse_error;
      } else if (!meta) {
        attempt_err = detail::normalizeTransportError(meta.error());
      } else if (meta.value().status_code >= 200 && meta.value().status_code < 300) {
        if (is_bedrock_proto) bedrock_decoder.finish();
        else sse.finish();
        const bool stream_completed = is_messages_proto
                                          ? (saw_message_stop || saw_finish)
                                          : (saw_finish || saw_done_marker);
        if (sse_error.has_value()) {
          attempt_err = *sse_error;
        } else if (is_bedrock_proto && bedrock_decoder.error().has_value()) {
          attempt_err = *bedrock_decoder.error();
        } else if (!emitted_any) {
          attempt_err = Error::make(ErrorDomain::Llm, "EMPTY_RESPONSE", "Provider returned an empty stream", true);
        } else if (!stream_completed) {
          attempt_err = Error::make(ErrorDomain::Llm, "STREAM_CLOSED",
                                    "Provider stream closed abruptly before completion", true);
        } else {
          // 非 max_tokens/length 截断时，校验所有已闭合工具调用参数必须为合法 JSON 对象
          const bool hit_length = (last_finish_reason == "max_tokens" || last_finish_reason == "length" ||
                                   last_finish_reason == "MAX_TOKENS");
          if (!hit_length) {
            for (const auto& [_, tc] : tracked_tool_calls) {
              std::string_view sv = tc.arguments;
              while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
                sv.remove_prefix(1);
              }
              if (sv.empty()) continue;
              const auto parsed = nlohmann::json::parse(sv, nullptr, false);
              if (parsed.is_discarded() || !parsed.is_object()) {
                const std::string detail =
                    "Tool call \"" + tc.name + "\": Tool arguments must be a valid JSON object\n\nReceived arguments:\n" +
                    tc.arguments.substr(0, std::min<size_t>(tc.arguments.size(), 512));
                attempt_err = Error::make(ErrorDomain::Llm, "INVALID_TOOL_ARGUMENTS", detail, true);
                break;
              }
            }
          }
          if (!attempt_err.has_value()) {
            return Result<void>::success();
          }
        }
      } else {
        if (used_account_token && account_ != nullptr &&
            account::DeepSeekAccountService::isTokenUnauthorizedResponse(meta.value().status_code, error_body)) {
          account_->invalidateIfTokenMatches(resolved_secret.expose());
          return Error::make(ErrorDomain::Credential, "ACCOUNT_EXPIRED",
                             "登录信息已失效，请重新登录 (DeepSeek account session expired)", false);
        }
        // 若远端提示 file_id 过期或不存在，精准剔除本地 files-v3.json 映射并立即重传重试 1 次
        if (is_deepseek_messages && cur_files != nullptr && !used_variant_file_pairs.empty() &&
            isDeepSeekStaleFileIdError(error_body)) {
          cur_files->invalidateMappings(profile_.base_url, auth_headers, used_variant_file_pairs);
          if (!stale_file_retried) {
            stale_file_retried = true;
            auto re_prep = buildAttemptHttpRequest(false);
            if (re_prep) {
              --attempt;
              continue;
            }
            if (re_prep.error().domain == ErrorDomain::Cancelled) {
              return re_prep.error();
            }
          }
        }
        attempt_err = detail::classifyHttpError(
            meta.value().status_code, error_body, meta.value().headerValue("retry-after"));
      }

      // 官方账号认证路径的额度耗尽归类为 ACCOUNT_QUOTA
      if (attempt_err.has_value() && used_account_token && attempt_err->code == "QUOTA") {
        attempt_err->code = "ACCOUNT_QUOTA";
      }

      DSH_LOG_WARN("llm", "Provider=" + profile_.provider_id + " model=" + effective_req.selection.model +
                              " attempt=" + std::to_string(attempt) + " error=[" + attempt_err->code + "] " +
                              attempt_err->message);

      const bool last_attempt = effective_req.disable_internal_retry || (!unbounded && attempt >= retry_.max_retries);
      if (emitted_any || last_attempt || !retry_.shouldRetry(*attempt_err)) {
        return *attempt_err;
      }

      int64_t wait_ms = std::min(delay_ms, retry_.max_delay_ms);
      if (attempt_err->retry_after_ms.has_value()) {
        wait_ms = std::max(wait_ms, *attempt_err->retry_after_ms);
      }
      wait_ms = detail::applySymmetricJitter(wait_ms, retry_.jitter_ratio);
      if (!detail::sleepInterruptible(wait_ms, stop)) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "LLM request cancelled");
      }
      delay_ms = std::min(delay_ms * 2, retry_.max_delay_ms);
    }
    return Error::make(ErrorDomain::Llm, "RETRY_EXHAUSTED", "LLM retries exhausted");
}

}  // namespace dsh::llm::detail
