#pragma once

#include "plugin/builtins/auto_review_protocol.h"
#include "llm/provider.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <stop_token>
#include <vector>

namespace dsh::plugin {

// 审查/压缩请求共用的输出预留（与审查默认 max_tokens 一致）。
inline constexpr int64_t kReviewReservedOutputTokens = 8192;

// 审查/压缩路由：provider、模型选择、重试策略与会话 id。
struct ReviewRoute {
  llm::ILlmProvider* provider = nullptr;
  llm::ModelSelection selection;
  llm::RetryPolicy retry_policy;
  std::string session_id;
};

// 一次完整回答：累积块（含推理与工具调用）、工具调用、拼接文本与可回放的 assistant 消息。
struct ExchangeAnswer {
  std::vector<llm::ContentBlock> blocks;
  std::vector<llm::ContentBlock> tool_calls;
  std::string text;
  llm::Message message;
};

// 交换循环的两个注入点：解析答案（Format 域错误视为无效回答）与生成纠错回放消息。
struct ExchangeCallbacks {
  std::function<Result<void>(const ExchangeAnswer&)> parse;
  std::function<std::vector<llm::Message>(const ExchangeAnswer&, const Error&)> correction;
};

struct ExchangeResult {
  enum class Status { Ok, Failed, Cancelled };
  Status status = Status::Failed;
  Error error;
  int attempts = 0;
};

// 工具 schema 计入请求预算时使用的 token 估算。
int64_t estimateToolSchemaTokens(const llm::ToolSchema& schema);

// 一次审查/压缩交换：流式收集、invalid 同请求/纠错重试、provider 重试、窗口预算与取消。
// include_verdict_tool 决定请求是否附带 verdict 工具；审查与压缩均附带。
ExchangeResult runReviewExchange(const ReviewRoute& route, JudgingRules rules, std::string_view policy,
                                 int64_t context_window, std::vector<llm::Message> base_messages,
                                 bool include_verdict_tool, std::string_view invalid_failure_prefix,
                                 std::stop_token stop, ExchangeCallbacks callbacks);

}  // namespace dsh::plugin
