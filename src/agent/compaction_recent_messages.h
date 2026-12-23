#pragma once

#include "llm/types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace dsh::agent {

// 摘要请求与 recent-messages 引用共用的工具长内容限额（Unicode 码点）。
struct CompactionToolResultLimits {
  int64_t threshold_chars = 2048;
  int64_t head_chars = 1536;
  int64_t tail_chars = 448;
};

// 从被替换区间尾部取整条对话/工具步骤文字；预算不足时不拆 assistant 与工具结果。
std::optional<std::string> buildRecentMessages(
    const std::vector<llm::Message>& messages,
    int64_t budget_tokens,
    const std::function<int64_t(const llm::Message&)>& price,
    const std::function<std::string(const llm::ContentBlock&)>& file_text,
    const CompactionToolResultLimits& limits,
    bool include_failed_tool_calls = false);

// 将跨文本块的总码点中段替换为固定 marker；未超限返回 nullopt。
std::optional<std::vector<llm::ContentBlock>> pruneToolResultContent(
    const std::vector<llm::ContentBlock>& content,
    const CompactionToolResultLimits& limits);

// 固定 preamble + compacted-summary 标签；带引用时按 quoteBeforeSummary 前置或后置，并附历史说明。
std::vector<llm::ContentBlock> buildFramedCheckpointBlocks(
    const std::vector<llm::ContentBlock>& summary_blocks,
    const std::optional<std::string>& recent_messages = std::nullopt,
    bool quote_before_summary = false,
    bool include_failed_tool_calls = false);

struct BudgetedCheckpoint {
  std::vector<llm::ContentBlock> blocks;
  int64_t tokens = 0;
  bool shrunk = false;  // tokens 严格小于被替换区间路由价
};

// 引用预算失败回退：带引用全文超限 -> 去引用 -> 半预算重试一次；最终仍不小于 shadowed_route_tokens 则 shrunk=false。
BudgetedCheckpoint buildBudgetedCheckpointFrame(
    const std::vector<llm::ContentBlock>& summary_blocks,
    const std::vector<llm::Message>& replaced_messages,
    int64_t quote_tokens,
    bool quote_before_summary,
    bool include_failed_tool_calls,
    const CompactionToolResultLimits& summary_limits,
    int64_t shadowed_route_tokens,
    std::optional<int64_t> checkpoint_limit_tokens,
    const std::function<int64_t(const llm::Message&)>& price,
    const std::function<std::string(const llm::ContentBlock&)>& file_text);

}  // namespace dsh::agent
