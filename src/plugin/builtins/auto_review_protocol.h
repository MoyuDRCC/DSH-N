#pragma once

#include "base/result.h"
#include "llm/types.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

// 审查模型使用的判断规则：普通模型用标准规则，id 含 deepseek 的模型用严格规则。
enum class JudgingRules { Standard, Strict };

JudgingRules judgingRulesFor(std::string_view model);

// 单条待审调用的裁决；user_approval 缺省或 null 时记为 "none"。
struct Verdict {
  std::string risk;
  std::string user_approval;
  std::string rationale;
  std::string outcome;
};

// 结束原因分类：截断/拒绝/上下文超限按协议归类，其余非空原因按完整回答解析。
enum class FinishCategory { Complete, Truncated, Refused, ContextExceeded, EmptyReason };
FinishCategory finishReasonCategory(std::string_view reason);

std::string_view reviewPolicy(JudgingRules rules);
// 压缩请求末尾的指令；结束时按其指令输出摘要而不调用 verdict 工具。
std::string_view compactionInstruction();

// 审查与压缩共用的唯一工具 verdict 的 schema（standard/strict 两套字段描述）。
llm::ToolSchema verdictTool(JudgingRules rules);

// 从完整回答的 verdict 工具调用（或仅含 verdicts 的裸 JSON 文本回退）解析裁决。
// 有工具调用时所有调用必须为 verdict，多个调用的 entry 合并、顺序任意，每个待审 index 恰好一次。
Result<std::vector<Verdict>> parseVerdictAnswer(const std::vector<llm::ContentBlock>& tool_calls,
                                               std::string_view text, size_t pending_calls,
                                               JudgingRules rules);

// 压缩回答不得调用任何工具，且必须且仅有一个非空的 <user-instructions> 块。
Result<std::string> parseCompactionSummary(const std::vector<llm::ContentBlock>& tool_calls,
                                           std::string_view text);

// 完整回答解析失败后的纠错回放：assistant 消息、每个工具调用的错误结果与 feedback 用户消息。
std::vector<llm::Message> verdictCorrection(const llm::Message& answer_message,
                                            const std::vector<llm::ContentBlock>& tool_calls,
                                            const std::string& error_message, size_t pending_calls);
std::vector<llm::Message> compactionCorrection(const llm::Message& answer_message,
                                               const std::vector<llm::ContentBlock>& tool_calls,
                                               const std::string& error_message);

}  // namespace dsh::plugin
