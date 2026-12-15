#pragma once

#include "base/result.h"
#include "compat/session_types.h"
#include "llm/types.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace dsh::agent {

struct SurfaceNode {
  compat::SessionSeq seq = 0;
  std::string event_type;
  llm::Message message;
};

struct TurnOutlineEntry {
  int turn = 0;
  compat::SessionSeq start_seq = 0;
  std::string preview;
};

// 从单条会话事件提取结构化消息；max_tool_output_bytes > 0 时按 UTF-8 码点边界截断巨型工具输出
// 若压缩 tool/result 正文解包失败且提供 out_unpack_failed，则置 true 供严格调用方中止生成
llm::Message extractEventMessage(const compat::SessionEvent& ev,
                                 size_t max_tool_output_bytes = 0,
                                 bool* out_unpack_failed = nullptr);

// 流式增量 Surface 状态机（唯一真源）：
// 逐事件处理 append 与 SurfaceReplace[startSeq..endSeq] 原地裁剪，供 Agent 上下文重建与 UI 流式投影共同复用。
class SurfaceAccumulator {
public:
  explicit SurfaceAccumulator(size_t initial_reserve = 256);

  void feed(const compat::SessionEvent& ev, size_t max_tool_output_bytes = 0);

  const std::vector<SurfaceNode>& nodes() const noexcept { return nodes_; }
  std::vector<SurfaceNode> take() noexcept { return std::move(nodes_); }
  uint64_t replaceGeneration() const noexcept { return replace_generation_; }
  uint64_t contentGeneration() const noexcept { return content_generation_; }

private:
  std::vector<SurfaceNode> nodes_;
  uint64_t replace_generation_ = 0;
  uint64_t content_generation_ = 0;
};

// Model-visible ⟺ Logged 纯函数投影：
// 按 surfaceOp (append / replace[startSeq..endSeq]) 计算当前模型可见的精确 Surface 序列。
std::vector<SurfaceNode> buildSurfacePrefix(std::span<const compat::SessionEvent> events);
std::vector<SurfaceNode> buildSurfaceNodes(const std::vector<compat::SessionEvent>& events);
std::vector<llm::Message> deriveMessages(const std::vector<compat::SessionEvent>& events);
// 严格投影模型可见消息；若活跃节点中的内存压缩 tool/result 解包失败返回明确错误，防止空正文发给模型
Result<std::vector<llm::Message>> tryDeriveMessages(const std::vector<compat::SessionEvent>& events);

// 裁剪已被 SurfaceReplace 遮蔽的历史大事件，仅保留活跃 Surface、锚点上下文、结构替换端点空壳及必要元数据。
// 若发生实际裁剪返回 true，并将被裁/精简的最高 seq 写入 out_pruned_below_seq。
// preserve_inbox_events=true 仅用于冷挂载流式读盘期间保留 agent/inbox/spliced，待 AgentLoop 完成收件箱水合后再终裁。
bool pruneShadowedHistoryEvents(std::vector<compat::SessionEvent>& events,
                                compat::SessionSeq* out_pruned_below_seq = nullptr,
                                bool preserve_inbox_events = false);

// 从事件日志提取会话标题（优先 session/title 事件，否则首条真实 user/message 摘要）
std::string extractSessionTitle(const std::vector<compat::SessionEvent>& events, size_t max_bytes = 60);

// 提取整段会话的回合大纲（用于对话区右侧 TurnOutlineRail 快速跳转）
std::vector<TurnOutlineEntry> buildTurnOutline(const std::vector<compat::SessionEvent>& events);

// 检查日志末尾是否存在未闭合的 turn/start（异常崩溃遗留）
std::optional<int> findUnclosedTurn(const std::vector<compat::SessionEvent>& events);

}  // namespace dsh::agent
