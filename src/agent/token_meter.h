#pragma once

#include "compat/session_types.h"
#include "llm/types.h"

#include <cstdint>
#include <vector>

namespace dsh::agent {

struct PricedSurfaceNode {
  compat::SessionSeq seq = 0;
  int64_t tokens = 0;
};

struct TokenMeasurement {
  int64_t total_tokens = 0;
  int64_t anchor_tokens = 0;
  int64_t delta_tokens = 0;
  int64_t tool_tokens = 0;
  bool anchored_by_usage = false;
  std::vector<PricedSurfaceNode> nodes;
};

int64_t estimateToolSchemaTokens(const llm::ToolSchema& schema) noexcept;
int64_t estimateToolListTokens(const std::vector<llm::ToolSchema>& tools) noexcept;

// 基于服务端最新 usage 锚点 + 活跃 Surface 增量节点 + 工具 Schema 计量的会话上下文计量器
TokenMeasurement measureConversationTokens(const std::vector<compat::SessionEvent>& events,
                                           const std::vector<llm::ToolSchema>& active_tools = {},
                                           bool model_supports_images = true);

// 按模型上下文窗口、输出预算与压缩余量动态计算自动压缩触发阈值（对齐原版 compaction-basic/config.ts）
int64_t computeAutoCompactTrigger(int64_t context_window,
                                  int max_output_tokens,
                                  int64_t configured_override = 0,
                                  int64_t headroom_tokens = 65'536) noexcept;

}  // namespace dsh::agent
