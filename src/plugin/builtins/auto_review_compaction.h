#pragma once

#include "agent/agent_loop.h"
#include "plugin/builtins/auto_review_exchange.h"
#include "plugin/builtins/auto_review_protocol.h"

#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>

namespace dsh::plugin {

// 审查/压缩转录中的一条事件条目；工具事实会被窗口裁剪优先丢弃，可信用户消息不可裁剪。
struct ReviewItem {
  nlohmann::json payload;
  bool is_tool_fact = false;
  bool is_trusted_user = false;
};

// 拼接主会话 compaction/summary 的 summary 数组里的 text block。
std::string compactionSummaryText(const nlohmann::json& data);

// 对全量事件按 seq 顺序分类 user/message 角色；审查与压缩共用同一张表。
std::unordered_map<compat::SessionSeq, std::string> classifyUserMessages(
    const agent::AgentLoop& live, const std::vector<compat::SessionEvent>& events);

// 渲染事件为审查/压缩转录条目；pending_ids 命中的工具调用在审查中跳过，压缩不含 tool/result。
std::vector<ReviewItem> renderReviewItems(const std::vector<compat::SessionEvent>& events,
                                          const std::unordered_map<compat::SessionSeq, std::string>& roles,
                                          const std::unordered_set<std::string>& pending_ids,
                                          bool include_assistant_text);

enum class CatchUpStatus { Ok, Failed, Cancelled };

struct CompactionCatchUpResult {
  CatchUpStatus status = CatchUpStatus::Failed;
  Error error;
  std::string summary;                          // 补齐后链上最新摘要
  compat::SessionSeq review_min_seq = 0;        // 审查重读快照的起始 seq（最新主压缩 summary）
  std::unordered_map<compat::SessionSeq, std::string> roles;
};

// 补齐所有尚无 plugin:auto-review/compaction 记录的主压缩块：无可信消息沿用前摘要，有可信消息调用审查交换并写记录。
CompactionCatchUpResult runCompactionCatchUp(agent::AgentLoop& live, const ReviewRoute& route,
                                             JudgingRules rules, std::string_view policy,
                                             int64_t context_window, std::stop_token stop);

}  // namespace dsh::plugin
