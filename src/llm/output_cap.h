#pragma once

#include "llm/types.h"

#include <cstdint>

namespace dsh::llm {

// 摘要请求的固定 4 chars/token（按 JS UTF-16 码元长度）估值：输入 messages + tools。
int64_t estimateRequestInputTokens(const GenerateRequest& req);
int64_t estimateMessageInputTokens(const Message& msg);

// 上游 fittedOutputCap / inputBudget（仅纯计算，不下调实际 HTTP 请求）。
int64_t fittedOutputCap(int64_t max_tokens, int64_t context_window, int64_t input_tokens);
int64_t inputBudget(int64_t min_summary_tokens, int64_t context_window);

}  // namespace dsh::llm
