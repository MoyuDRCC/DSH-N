#pragma once

#include "base/result.h"
#include "compat/session_types.h"

#include <cstdint>
#include <vector>

namespace dsh::agent {

// 扫描未闭合崩溃尾，生成严格满足 V4 生命周期不变量的闭合事件批次：
// 1) 未闭合的 compaction/start -> 补写带 error 的 compaction/end；
// 2) 未启动的悬空 tool-call -> 补写标准 TOOL_NOT_STARTED 修复 tool/result；
// 3) 已启动未结算的 tool/call -> 补写 TOOL_OUTCOME_UNKNOWN 修复 tool/result；
// 4) 开放的 step/start -> 补写 step/end；
// 5) 开放的 turn/start -> 补写 turn/end { reason: { kind: "interrupted" } }。
std::vector<compat::SessionEvent> computeInterruptedTurnClosers(
    const std::vector<compat::SessionEvent>& events,
    compat::SessionSeq next_seq,
    int64_t now_ms);

// 计算安全 Fork 前缀事件数量：严格截断至最后一条完整闭合的 turn/end（或继承种子边界），
// 剥离父会话当前正在执行分叉的半截开放轮次。
uint64_t completedTurnPrefixCount(const std::vector<compat::SessionEvent>& events) noexcept;

// 严格校验原生 V4 会话事件序列的跨事件生命周期与 Surface 折叠不变量（对齐原版 assertV4LifecycleRelationships）
Result<void> validateV4Lifecycle(const std::vector<compat::SessionEvent>& events);

}  // namespace dsh::agent
