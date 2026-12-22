#pragma once

#include "compat/config_store.h"
#include "llm/protocol_wire.h"
#include "net/http_transport.h"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <functional>

namespace dsh::llm::detail {

// Mistral Conversations：OpenAI 风格但图片 URL 为字符串、思考片段与工具调用 ID 有独立约束。
nlohmann::json serializeMistralBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning);
struct MistralSseState {
  int text_block_idx = -1;
  int reasoning_block_idx = -1;
  int next_block_idx = 0;
  std::unordered_map<int, int> tool_idx_map;
  std::optional<Error> stream_error;
};
void handleMistralSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk, MistralSseState& state);

// OpenAI Codex Responses：请求体沿用 Responses，仅按 Codex 后端的固定字段补齐；SSE 复用 Responses 解析器。
nlohmann::json serializeCodexBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning);

// Radius 的 pi-messages：请求为 {model, context, options}，响应是 pi-ai 助手消息事件流。
nlohmann::json serializePiMessagesBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning,
                                         std::string_view cache_retention);
struct PiMessagesSseState {
  std::unordered_map<int, bool> tool_args_emitted;
  std::optional<Error> stream_error;
};
void handlePiMessagesSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk, PiMessagesSseState& state);

// Google Interactions（AI Ultra 订阅）：无状态步骤式输入，SSE 以 step.* / interaction.completed 结束。
nlohmann::json serializeGoogleInteractionsBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning);
struct GoogleInteractionsSseState {
  int next_block_idx = 0;
  std::unordered_map<int, int> step_to_block;
  std::unordered_map<int, bool> tool_args_emitted;
  bool completed = false;
  std::optional<Error> stream_error;
};
void handleGoogleInteractionsSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk,
                                      GoogleInteractionsSseState& state);

// Amazon Bedrock ConverseStream。
nlohmann::json serializeBedrockBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning,
                                      const compat::ThinkingBudgets& budgets, std::string_view model_id,
                                      std::string_view model_name, std::string_view cache_retention);
struct BedrockSseState {
  int next_block_idx = 0;
  std::unordered_map<int, int> block_index;
  std::unordered_map<int, bool> tool_args_emitted;
  std::unordered_map<int, bool> redacted_emitted;
  std::unordered_map<int, std::string> redacted_bytes;
  std::optional<Error> stream_error;
};
void handleBedrockSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk, BedrockSseState& state);

// Bedrock ConverseStream 的线缆是 AWS EventStream 二进制帧（非 SSE），此解码器只抽取事件类型与 JSON 负载。
class AwsEventStreamDecoder {
 public:
  using Callback = std::function<void(std::string_view event_type, std::string_view message_type, std::string_view payload)>;
  // 单帧上限：事件通常只有几十 KB，超过按协议错误中止，避免伪造帧把内存撑爆
  static constexpr size_t kMaxFrameBytes = 16u * 1024u * 1024u;
  explicit AwsEventStreamDecoder(Callback cb);
  void feed(std::string_view bytes);
  void finish();
  // 帧格式错误 / 超长 / finish 时仍有残帧；调用方在 finish() 后检查
  const std::optional<Error>& error() const noexcept { return error_; }
 private:
  Callback cb_;
  std::string buffer_;
  std::optional<Error> error_;
};

// AWS SigV4：为最终的 Bedrock ConverseStream HTTP 请求补齐签名头。
void signAwsBedrockRequest(net::HttpRequest& req, std::string_view access_key, std::string_view secret_key,
                           std::string_view session_token, std::string_view region);
// 从 Bedrock 模型 ARN 或标准运行时主机名提取签名区域。
std::string bedrockArnRegion(std::string_view model_id);
std::string bedrockEndpointRegion(std::string_view url);
std::string awsEndpointEncode(std::string_view value);

}  // namespace dsh::llm::detail
