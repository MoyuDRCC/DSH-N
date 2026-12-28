#pragma once

#include "base/result.h"
#include "compat/session_types.h"

#include <cstdint>
#include <vector>

namespace dsh::agent {

// 扫描未闭合尾，生成严格满足 V4 生命周期不变量的闭合事件批次：
// 1) 未闭合的 compaction/start -> 补写带 error 的 compaction/end；
// 2) 未启动的悬空 tool-call -> 补写标准 TOOL_NOT_STARTED 修复 tool/result；
// 3) 已启动未结算的 tool/call -> 补写 TOOL_OUTCOME_UNKNOWN 修复 tool/result；
// 4) 开放的 step/start -> 补写 step/end；
// 5) 开放的 turn/start -> 补写 turn/end { reason: { kind: turn_end_reason } }（中断恢复为 "interrupted"，分叉截断为 "forked"）。
std::vector<compat::SessionEvent> computeInterruptedTurnClosers(
    const std::vector<compat::SessionEvent>& events,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    std::string_view turn_end_reason = "interrupted");

// 计算安全 Fork 前缀事件数量：严格截断至最后一条完整闭合的 turn/end（或继承种子边界），
// 剥离父会话当前正在执行分叉的半截开放轮次。
uint64_t completedTurnPrefixCount(const std::vector<compat::SessionEvent>& events) noexcept;

// 计算子代理 fork 前缀长度：开放 turn 内截断到最后一个 step/start（排除当前活动步骤），
// 无开放 turn 或开放步骤位于别处时取全部事件；空历史返回 nullopt（调用方回退新建子代理）。
std::optional<uint64_t> completedStepPrefixCount(const std::vector<compat::SessionEvent>& events) noexcept;

// 生成 Fork 种子边界与收口后的清理事件：
// 1) 所有分支（含普通分支与 sidechat）均清理继承的排队输入（agent/inbox/spliced）；
// 2) 仅 sidechat 额外清理活跃 Plan 模式、Todo 清单与递增 revision 后的 Goal 状态。
std::vector<compat::SessionEvent> computeForkResetEvents(
    const std::vector<compat::SessionEvent>& events,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    bool is_sidechat);

// 严格校验原生 V4 会话事件序列的跨事件生命周期与 Surface 折叠不变量
Result<void> validateV4Lifecycle(const std::vector<compat::SessionEvent>& events);

}  // namespace dsh::agent
