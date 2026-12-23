#pragma once

#include "llm/provider.h"
#include "llm/provider_route_utils.h"

#include <optional>
#include <string_view>
#include <unordered_map>

namespace dsh::llm::detail {

nlohmann::json parseToolArgsOrEmpty(std::string_view raw);

struct MessagesWireOptions {
  bool is_deepseek_protocol = true;       // DeepSeek Messages vs Anthropic Messages
  std::string_view system_prompt_update;  // "in-history" | "leading-only" (空视作 leading-only)
  std::string_view tool_update;           // "in-history" | "addition-only" | "leading-only"
  bool include_session_log = false;
  ReasoningWireSpec reasoning;
};

nlohmann::json serializeDeepSeekMessagesBodyEx(
    const GenerateRequest& req,
    const std::unordered_map<std::string, std::string>* file_ids = nullptr,
    const MessagesWireOptions& wire_opts = {},
    bool* out_has_tool_changes = nullptr);

// attach_default_cache_control=false（cacheRetention:none）时不注入任何默认 cache_control 断点。
// claude_code_tool_names=true（Anthropic OAuth）时把 Claude Code 已知工具名按大小写无关映射成规范大小写。
nlohmann::json serializeAnthropicMessagesBodyEx(
    const GenerateRequest& req,
    const ReasoningWireSpec& reasoning,
    bool attach_default_cache_control = true,
    bool claude_code_tool_names = false);

nlohmann::json serializeOpenAiCompletionsBodyEx(
    const GenerateRequest& req,
    const ReasoningWireSpec& reasoning,
    const OpenAiWireOptions& wire_opts = {});

nlohmann::json serializeOpenAiResponsesBodyEx(
    const GenerateRequest& req,
    const ReasoningWireSpec& reasoning,
    const OpenAiWireOptions& wire_opts = {});

// Gemini 线缆兼容：目录 compat.thinkingConfig / requiresToolCallId；无目录模型由调用方按模型 ID 回退。
struct GeminiWireOptions {
  bool uses_thinking_level = true;        // true: thinkingLevel；false: thinkingBudget
  bool requires_tool_call_id = false;     // 是否发送并规范化 functionCall / functionResponse 的 id
  const compat::ThinkingBudgets* thinking_budgets = nullptr;  // 预算型模型的自定义档位预算（空用模型默认）
};

nlohmann::json serializeGeminiBodyEx(
    const GenerateRequest& req,
    const ReasoningWireSpec& reasoning,
    const GeminiWireOptions& wire_opts = {});

void handleMessagesSseEvent(const net::SseEvent& ev,
                            const ChunkCallback& on_chunk,
                            TokenUsage& acc_usage,
                            std::optional<Error>& sse_error);

void handleOpenAiCompletionsSseEvent(const net::SseEvent& ev,
                                     const ChunkCallback& on_chunk,
                                     int& text_block_idx,
                                     int& reasoning_block_idx,
                                     std::unordered_map<int, int>& tool_idx_map,
                                     int& next_block_idx,
                                     std::optional<Error>& sse_error);

}  // namespace dsh::llm::detail
