#pragma once

#include "agent/session_manager.h"
#include "agent/wakeup_driver.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace dsh::agent {

// 统一会话异步唤醒泵（无脑裂承接定时日程、后台子代理与后台作业完成通知）
class SessionTurnPump final : public ISessionWakeupDriver,
                              public std::enable_shared_from_this<SessionTurnPump> {
public:
  static constexpr size_t kMaxInlineJobOutputBytes = 2048;
  static constexpr int kMaxConsecutiveJobWakes = 8;

  SessionTurnPump(std::shared_ptr<SessionManager> session_mgr,
                  std::shared_ptr<EventBus> bus,
                  ThreadPool& pool);
  ~SessionTurnPump() override;

  void stop();
  // 更新安装确认期准入锁：锁定后拒绝后台定时任务/子代理唤醒新轮次，避免重启移交前再启任务
  void setAdmissionLocked(bool locked) noexcept {
    admission_locked_.store(locked, std::memory_order_release);
  }
  bool hasActivePumps() const;

  // 当用户在某会话主动发送消息时重置后台作业连续唤醒熔断计数
  void resetJobWakeCounter(std::string_view session_id);

  bool isPumpingSession(std::string_view session_id) const;

  // 唤醒已存在/冷挂载会话的待处理收件箱（不插入新消息）：无 pending 且非 running 返回 session/queue-empty；
  // 仅 root 会话可经此入口恢复队列（子代理队列由父上下文控制，避免越权消费）。
  Result<void> resumeQueue(std::string_view session_id);

  Result<WakeupDeliveryOutcome> wakeSession(
      std::string_view session_id,
      std::string text,
      nlohmann::json source,
      InboxTarget target = InboxTarget::NextTurn) override;

  Result<WakeupDeliveryOutcome> wakeOrCreateSession(
      std::string_view reserved_session_id,
      const WakeupDestination& destination,
      std::string session_title,
      std::string text,
      nlohmann::json source) override;

  std::shared_ptr<WorkspaceRegistry> workspaceRegistry() const override;

  void injectSessionNotice(std::string_view session_id,
                           std::string text,
                           nlohmann::json source) override;

  bool isSessionBusy(std::string_view session_id) const override;

  bool recoverOutstandingDelivery(std::string_view session_id,
                                  std::string_view message_id) override;

  TargetSessionCheck checkTargetSession(std::string_view session_id) const override;

  void notifyBackgroundJobExited(
      std::string_view session_id,
      std::string_view job_id,
      int exit_code,
      std::string_view description,
      std::string_view combined_output) override;

  void onJobOutputRead(std::string_view session_id,
                       std::string_view job_id,
                       bool job_settled) override;

private:
  struct SubGuard {
    std::mutex mu;
    SessionTurnPump* self = nullptr;
  };

  void ensurePumpWorkerScheduled(const std::shared_ptr<AgentLoop>& loop,
                                 bool allow_wake_cancelled = false);

  std::shared_ptr<SessionManager> session_mgr_;
  std::shared_ptr<EventBus> bus_;
  ThreadPool& pool_;
  std::stop_source stop_src_;
  std::atomic<bool> stopped_{false};
  std::atomic<bool> admission_locked_{false};
  std::shared_ptr<SubGuard> sub_guard_;
  Subscription event_sub_;
  Subscription idle_pending_sub_;

  mutable std::mutex mu_;
  std::unordered_set<std::string> pumping_sessions_;
  std::unordered_map<std::string, int> consecutive_job_wakes_;
  std::unordered_map<std::string, std::string> pending_job_notices_;  // session_id\0job_id -> message_id
};

}  // namespace dsh::agent
