#pragma once

#include "compat/session_types.h"
#include "llm/types.h"

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

enum class InboxQueueKind : uint8_t {
  NextTurn,
  NextStep,
};

struct InboxClaimResult {
  std::vector<llm::Message> messages;
  std::vector<compat::SessionEvent> events;
};

// 事件溯源双队列收件箱：
// - NextTurn：每轮认领至多 1 条排队输入（确保多条排队提问各自独立成轮）；
// - NextStep：在当前步结束或下一轮开始时全量认领（完整保留多模态附件块与结构化 source）；
// - 按原版 @deepseek-ai/dsh-agent-loop 契约产出标准 agent/inbox/spliced 审计事件（target/start/removedCount/inserted/outcome）。
class AgentInbox {
public:
  std::string enqueue(llm::Message msg, InboxQueueKind queue);
  // 入队并生成对应的 agent/inbox/spliced 持久化审计事件（使排队消息在崩溃/重载后可恢复）
  std::pair<std::string, compat::SessionEvent> enqueueWithEvent(
      llm::Message msg, InboxQueueKind queue, int64_t now_ms);

  // 清空待处理队列并产出 agent/inbox/spliced 审计事件（用于 cancel 清理，带 outcome: "canceled"）
  std::vector<compat::SessionEvent> clear(int64_t now_ms);

  // 从历史日志回放未认领的 agent/inbox/spliced 状态（同时兼容原版规范格式与旧历史格式）；
  // 同步按 rc.4 inboxProjection 折叠 claim：removed 无 outcome 记 pending，step/start 结算 pending，
  // turn/end(interrupted) 将 pending 转 interrupted，session/end-seed(inherited) 清空继承 claim
  void hydrateFromEvents(const std::vector<compat::SessionEvent>& events);

  // 认领下一轮输入并生成对应 claim splice 持久化事件：先全量取出 NextStep，再取出至多 1 条 NextTurn
  InboxClaimResult claimNextTurnWithEvents(int64_t now_ms);
  // 认领下一步引导/注入项并生成对应 claim splice 持久化事件：全量取出 NextStep
  InboxClaimResult claimNextStepWithEvents(int64_t now_ms);

  std::vector<llm::Message> claimNextTurn();
  std::vector<llm::Message> claimNextStep();

  // 对齐原版 ReactLoopInbox::returnClaims：把已认领但未打开 step 的消息按原顺序归还 next-turn 队首（clear 取消后不归还）
  std::vector<compat::SessionEvent> returnPendingClaims(int64_t now_ms);
  // 对齐原版 ReactLoopInbox::restoreInterrupted：把中断轮次遗留的未打开 step claim 恢复到 next-turn 队首
  std::vector<compat::SessionEvent> restoreInterruptedClaims(int64_t now_ms);
  // 对齐原版 inbox 投影：step/start 结算当前 pending claim
  void markStepStarted() noexcept { claim_pending_.clear(); }
  // 对齐原版 inbox 投影：turn/end 时仅 interrupted 保留 pending 为 interrupted，其余原因丢弃
  void markTurnEnded(std::string_view reason_kind);
  // claim 事件尚未落盘（turn/start 前失败）时撤销内存认领：消息回到 next-turn 队首且不追加日志事件
  void undoUnpersistedClaims();

  bool hasNextTurnWork() const noexcept { return !next_step_.empty() || !next_turn_.empty(); }
  bool hasNextStepWork() const noexcept { return !next_step_.empty(); }
  size_t nextTurnSize() const noexcept { return next_turn_.size(); }
  size_t nextStepSize() const noexcept { return next_step_.size(); }
  const std::deque<llm::Message>& nextTurnQueue() const noexcept { return next_turn_; }
  const std::deque<llm::Message>& nextStepQueue() const noexcept { return next_step_; }

  std::optional<compat::SessionEvent> removeById(std::string_view message_id, int64_t now_ms);
  std::optional<compat::SessionEvent> replaceById(std::string_view message_id,
                                                  llm::Message replacement,
                                                  int64_t now_ms);
  // 原子将 next-turn 中的排队消息转为 next-step 插话（保留原 id 与多模态附件，产出两条标准 splice 审计事件）
  std::vector<compat::SessionEvent> steerById(std::string_view message_id, int64_t now_ms);

private:
  std::deque<llm::Message> next_turn_;
  std::deque<llm::Message> next_step_;
  // 已离开队列但尚未被 step/start 结算的消息（rc.4 claim.pending），以及中断轮次遗留待恢复的消息（rc.4 claim.interrupted）
  std::deque<llm::Message> claim_pending_;
  std::deque<llm::Message> claim_interrupted_;
  // clear() 丢弃当前 claim 后置位，下一次 claim 复位；对应 rc.4 ReactLoopInbox.claimDiscarded
  bool claim_discarded_ = false;
};

}  // namespace dsh::agent
