#pragma once

#include "llm/provider.h"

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
};

nlohmann::json serializeDeepSeekMessagesBodyEx(
    const GenerateRequest& req,
    const std::unordered_map<std::string, std::string>* file_ids = nullptr,
    const MessagesWireOptions& wire_opts = {},
    bool* out_has_tool_changes = nullptr);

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
