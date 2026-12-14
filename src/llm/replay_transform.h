#pragma once

#include "llm/types.h"

#include <string>
#include <vector>

namespace dsh::llm {

enum class TargetProtocol : uint8_t {
  DeepSeekMessages = 0,
  AnthropicMessages,
  OpenAiCompletions,
  OpenAiResponses,
  Gemini,
};

struct ReplayTransformResult {
  std::vector<Message> messages;
  std::string prefix_digest;  // 仅 AnthropicMessages 非空：用于绑定本次回复思考签名
};

// 对齐原版 pi-ai transformMessages 与 prefix-binding：
// 1. 跨模型切换时剥离非本模型产出的 Reasoning 块与 thinking/thoughtSignature；
// 2. 跳过仅含思考无可见内容的残缺中断回复，并为孤儿 tool_call 补齐错误 tool_result；
// 3. 跨协议归一化 tool_call_id（Anthropic 64 字符白名单 / OpenAI Completions 40 字符上限）；
// 4. Anthropic 协议拆分 is_error 工具结果中的图片块，并基于前缀 SHA-256 摘要剔除压缩/剪枝后失效的签名思考块。
ReplayTransformResult transformMessagesForTarget(const GenerateRequest& req,
                                                 TargetProtocol proto,
                                                 bool manual_thinking = false);

}  // namespace dsh::llm
