#include "agent/multi/session_turn_pump.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"

namespace dsh::agent {

namespace {

// 仅后台子代理完成与后台作业退出属于被动收尾通知；其余（用户、Dock 跟进、定时任务等）均为主动唤醒
bool isPassiveBackgroundWakeSource(const nlohmann::json& source) noexcept {
  if (!source.is_object()) return false;
  const auto it = source.find("kind");
  if (it == source.end() || !it->is_string()) return false;
  const std::string_view kind = it->get_ref<const std::string&>();
  return kind == "subagent-settled" || kind == "subagent-notification" || kind == "tool-job";
}

}  // namespace

SessionTurnPump::SessionTurnPump(std::shared_ptr<SessionManager> session_mgr,
                                 std::shared_ptr<EventBus> bus,
                                 ThreadPool& pool)
    : session_mgr_(std::move(session_mgr)),
      bus_(std::move(bus)),
      pool_(pool),
      sub_guard_(std::make_shared<SubGuard>()) {
  sub_guard_->self = this;
  if (bus_) {
    auto guard = sub_guard_;
    event_sub_ = bus_->subscribe<SessionEventNotice>([guard](const SessionEventNotice& n) {
      if (n.event.type == "user/message" && n.event.data.is_object() &&
          n.event.data.contains("source") && n.event.data["source"].is_object() &&
          n.event.data["source"].value("kind", std::string{}) == "user") {
        std::scoped_lock lk(guard->mu);
        if (guard->self != nullptr) {
          guard->self->resetJobWakeCounter(n.session.session_id);
        }
      }
    });
    idle_pending_sub_ =
        bus_->subscribe<SessionIdlePendingWorkNotice>([guard](const SessionIdlePendingWorkNotice& n) {
          std::shared_ptr<SessionTurnPump> self_sp;
          {
            std::scoped_lock lk(guard->mu);
            if (guard->self == nullptr || guard->self->stopped_.load(std::memory_order_acquire)) {
              return;
            }
            self_sp = guard->self->weak_from_this().lock();
          }
          if (self_sp && self_sp->session_mgr_) {
            if (auto loop = self_sp->session_mgr_->findLiveSession(n.session_id)) {
              self_sp->ensurePumpWorkerScheduled(loop);
            }
          }
        });
  }
}

SessionTurnPump::~SessionTurnPump() {
  stop();
}

void SessionTurnPump::stop() {
  stopped_.store(true, std::memory_order_release);
  stop_src_.request_stop();
  if (sub_guard_) {
    std::scoped_lock lk(sub_guard_->mu);
    sub_guard_->self = nullptr;
  }
  event_sub_.reset();
  idle_pending_sub_.reset();
}

void SessionTurnPump::resetJobWakeCounter(std::string_view session_id) {
  if (session_id.empty()) return;
  std::scoped_lock lk(mu_);
  consecutive_job_wakes_.erase(std::string(session_id));
}

bool SessionTurnPump::isPumpingSession(std::string_view session_id) const {
  std::scoped_lock lk(mu_);
  return pumping_sessions_.contains(std::string(session_id));
}

Result<void> SessionTurnPump::resumeQueue(std::string_view session_id) {
  if (stopped_.load(std::memory_order_acquire) || !session_mgr_) {
    return Error::make(ErrorDomain::Cancelled, "PUMP_STOPPED", "SessionTurnPump is stopped");
  }
  if (admission_locked_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "UPDATE_INSTALL_LOCKED",
                       "New turns are blocked while preparing update installation");
  }
  if (session_id.empty()) {
    return Error::make(ErrorDomain::Internal, "EMPTY_SESSION_ID", "Target session_id is empty");
  }
  // 冷会话先挂载（恢复持久化事件与收件箱投影），再由统一泵消费 pending
  auto attached = session_mgr_->attachSessionById(std::string(session_id));
  if (!attached) return attached.error();
  auto loop = attached.value();
  const auto& header = loop->sessionHeader();
  // 队列归属 fence：仅普通会话可恢复；子代理（含 continuable 子会话）的队列由父上下文/控制面投递
  if (header.delegation_depth > 0 || (header.origin.has_value() && *header.origin == "subagent")) {
    return Error::make(ErrorDomain::Tool, "session/queue-not-owned",
                       "Subagent sessions cannot resume their queue directly");
  }
  if (!loop->hasPendingTurnWork()) {
    if (loop->status() == AgentStatus::Running) return Result<void>::success();
    return Error::make(ErrorDomain::Internal, "session/queue-empty", "no queued messages are pending");
  }
  // 显式恢复：清掉取消冻结并锁存 wake，running 时由当前轮自然消费，idle 时拉起泵线程
  loop->wake();
  if (loop->status() == AgentStatus::Idle) {
    ensurePumpWorkerScheduled(loop, /*allow_wake_cancelled=*/true);
  }
  return Result<void>::success();
}

bool SessionTurnPump::hasActivePumps() const {
  std::scoped_lock lk(mu_);
  return !pumping_sessions_.empty();
}

void SessionTurnPump::ensurePumpWorkerScheduled(const std::shared_ptr<AgentLoop>& loop,
                                                bool allow_wake_cancelled) {
  if (!loop || stopped_.load(std::memory_order_acquire) ||
      admission_locked_.load(std::memory_order_acquire)) {
    return;
  }
  const std::string sid = loop->sessionId();

  // 若会话已处于 Running 状态（如正在由桌面端或另一个泵线程驱动），入队消息会被该轮自动消费
  if (loop->status() == AgentStatus::Running) {
    return;
  }
  // 用户已手动停止且为被动后台收尾通知时，仅静默入队保留，不自动重启父会话；显式主动唤醒允许正常拉起
  if (!allow_wake_cancelled && loop->wasLastTurnCancelled() && loop->status() == AgentStatus::Idle) {
    return;
  }

  {
    std::scoped_lock lk(mu_);
    if (!pumping_sessions_.insert(sid).second) {
      return;
    }
  }

  if (session_mgr_) session_mgr_->pinSession(sid);
  if (bus_) bus_->publish(BackgroundTurnStateNotice{sid, true});

  auto self = shared_from_this();
  const auto tok = stop_src_.get_token();
  pool_.post([self, loop, sid, tok]() {
    while (!tok.stop_requested() && !self->stopped_.load(std::memory_order_acquire)) {
      auto res = loop->runPendingTurns(tok);
      if (!res) {
        DSH_LOG_WARN("pump", "Background turn failed in session=" + sid +
                                 " [" + res.error().code + "]: " + res.error().message);
        break;
      }
      if (loop->wasLastTurnCancelled() || !loop->hasPendingTurnWork()) {
        break;
      }
    }

    {
      std::scoped_lock lk(self->mu_);
      self->pumping_sessions_.erase(sid);
    }
    if (self->session_mgr_) self->session_mgr_->unpinSession(sid);
    if (self->bus_) self->bus_->publish(BackgroundTurnStateNotice{sid, false});

    // 若释放泵标记窗口内恰好又有新消息入队且无人接管，补调一次避免漏跑（已取消冻结的保留队列不自动重拉）
    if (!tok.stop_requested() && !self->stopped_.load(std::memory_order_acquire) &&
        !loop->wasLastTurnCancelled() && loop->hasPendingTurnWork() &&
        loop->status() == AgentStatus::Idle) {
      self->ensurePumpWorkerScheduled(loop);
    }
  });
}

Result<WakeupDeliveryOutcome> SessionTurnPump::wakeSession(
    std::string_view session_id,
    std::string text,
    nlohmann::json source,
    InboxTarget target) {
  if (stopped_.load(std::memory_order_acquire) || !session_mgr_) {
    return Error::make(ErrorDomain::Cancelled, "PUMP_STOPPED", "SessionTurnPump is stopped");
  }
  if (admission_locked_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "UPDATE_INSTALL_LOCKED",
                       "New turns are blocked while preparing update installation");
  }
  if (session_id.empty()) {
    return Error::make(ErrorDomain::Internal, "EMPTY_SESSION_ID", "Target session_id is empty");
  }

  // 严格遵守锁序 SessionManager::mu_ > SessionTurnPump::mu_：不持泵锁调用 attachSessionById
  auto attached = session_mgr_->attachSessionById(session_id);
  if (!attached) return attached.error();
  auto loop = attached.value();

  const bool allow_wake_cancelled = !isPassiveBackgroundWakeSource(source);
  std::string msg_id = loop->enqueueMessageWithSource(std::move(text), std::move(source), target);
  ensurePumpWorkerScheduled(loop, allow_wake_cancelled);
  return WakeupDeliveryOutcome{loop->sessionId(), std::move(msg_id)};
}

Result<WakeupDeliveryOutcome> SessionTurnPump::wakeOrCreateSession(
    std::string_view reserved_session_id,
    const WakeupDestination& destination,
    std::string session_title,
    std::string text,
    nlohmann::json source) {
  if (stopped_.load(std::memory_order_acquire) || !session_mgr_) {
    return Error::make(ErrorDomain::Cancelled, "PUMP_STOPPED", "SessionTurnPump is stopped");
  }
  if (admission_locked_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "UPDATE_INSTALL_LOCKED",
                       "New turns are blocked while preparing update installation");
  }

  const std::string sid = reserved_session_id.empty()
                              ? ("session-" + crypto::randomUuidV4())
                              : std::string(reserved_session_id);

  std::shared_ptr<WorkspaceRegistry> registry;
  if (!destination.workspace_id.empty()) {
    registry = workspaceRegistry();
    if (!registry || !registry->isOpen()) {
      return Error::make(ErrorDomain::Tool, "session/workspace-attach-failed",
                         "workspace registry is unavailable");
    }
  }

  std::shared_ptr<AgentLoop> loop;
  if (auto existing = session_mgr_->attachSessionById(sid)) {
    loop = existing.value();
  } else if (existing.error().code != "SESSION_NOT_FOUND") {
    return existing.error();
  } else {
    compat::SessionHeader hdr;
    hdr.id = sid;
    hdr.created_at_ms = nowEpochMs();
    AgentOptions opts = session_mgr_->defaultAgentOptions();
    if (destination.cwd.has_value() && !destination.cwd->empty()) {
      hdr.cwd = *destination.cwd;
      opts.workspace_root = *destination.cwd;
    } else if (!opts.workspace_root.empty()) {
      hdr.cwd = opts.workspace_root;
    }
    if (destination.agent_preset.has_value() && !destination.agent_preset->empty()) {
      hdr.agent_preset = *destination.agent_preset;
      opts.preset = *destination.agent_preset;
    } else if (!opts.preset.empty()) {
      hdr.agent_preset = opts.preset;
    }

    auto created = session_mgr_->createAndAttach(hdr, opts);
    if (!created) return created.error();
    loop = created.value();
    loop->setPermissionPreset(loop->permissionPreset(), /*force_persist=*/true);
    if (!session_title.empty()) {
      (void)loop->updateSessionTitle(std::move(session_title), "user");
    }
  }

  if (registry) {
    auto attached = registry->attachSession(destination.workspace_id, sid);
    if (!attached) {
      return Error::make(ErrorDomain::Tool, "session/workspace-attach-failed", attached.error().message);
    }
  }

  const bool allow_wake_cancelled = !isPassiveBackgroundWakeSource(source);
  std::string msg_id = loop->enqueueMessageWithSource(
      std::move(text), std::move(source), InboxTarget::NextTurn);
  ensurePumpWorkerScheduled(loop, allow_wake_cancelled);
  return WakeupDeliveryOutcome{loop->sessionId(), std::move(msg_id)};
}

std::shared_ptr<WorkspaceRegistry> SessionTurnPump::workspaceRegistry() const {
  if (!session_mgr_) return nullptr;
  return session_mgr_->defaultAgentOptions().workspace_registry;
}

void SessionTurnPump::injectSessionNotice(std::string_view session_id,
                                          std::string text,
                                          nlohmann::json source) {
  if (stopped_.load(std::memory_order_acquire) || session_id.empty() || !session_mgr_) return;
  if (auto loop = session_mgr_->findLiveSession(session_id)) {
    (void)loop->enqueueMessageWithSource(std::move(text), std::move(source), InboxTarget::Inject);
  }
}

bool SessionTurnPump::isSessionBusy(std::string_view session_id) const {
  if (session_id.empty()) return false;
  if (isPumpingSession(session_id)) return true;
  if (!session_mgr_) return false;
  if (auto loop = session_mgr_->findLiveSession(session_id)) {
    if (loop->status() != AgentStatus::Idle) return true;
    if (loop->wasLastTurnCancelled()) return false;
    return loop->hasPendingTurnWork();
  }
  return false;
}

bool SessionTurnPump::recoverOutstandingDelivery(std::string_view session_id,
                                                 std::string_view message_id) {
  if (stopped_.load(std::memory_order_acquire) || admission_locked_.load(std::memory_order_acquire) ||
      session_id.empty() || message_id.empty() || !session_mgr_) {
    return false;
  }
  auto attached = session_mgr_->attachSessionById(session_id);
  if (!attached) return false;
  auto loop = attached.value();
  const auto snap = loop->pendingInboxSnapshot();
  auto it = std::find_if(snap.begin(), snap.end(),
                         [&](const PendingInboxItem& item) { return item.id == message_id; });
  if (it == snap.end()) {
    return false;
  }
  // 滞留于收件箱的定时提醒在空闲会话上需主动重新唤醒泵线程，避免冷启动后永久停滞
  if (loop->status() == AgentStatus::Idle) {
    ensurePumpWorkerScheduled(loop, /*allow_wake_cancelled=*/true);
  }
  return true;
}

TargetSessionCheck SessionTurnPump::checkTargetSession(std::string_view session_id) const {
  if (session_id.empty() || !session_mgr_) return TargetSessionCheck::NotFound;
  if (auto hdr = session_mgr_->findKnownHeader(session_id)) {
    if (hdr->delegation_depth > 0 || hdr->origin == "subagent") {
      return TargetSessionCheck::Subagent;
    }
    return TargetSessionCheck::Valid;
  }
  if (auto loop = session_mgr_->findLiveSession(session_id)) {
    const auto& hdr = loop->sessionHeader();
    if (hdr.delegation_depth > 0 || hdr.origin == "subagent") {
      return TargetSessionCheck::Subagent;
    }
    return TargetSessionCheck::Valid;
  }
  return TargetSessionCheck::NotFound;
}

void SessionTurnPump::notifyBackgroundJobExited(
    std::string_view session_id,
    std::string_view job_id,
    int exit_code,
    std::string_view description,
    std::string_view combined_output) {
  if (stopped_.load(std::memory_order_acquire) || admission_locked_.load(std::memory_order_acquire) ||
      session_id.empty() || job_id.empty() || !session_mgr_) {
    return;
  }

  const std::string sid(session_id);
  const std::string jid(job_id);
  {
    std::scoped_lock lk(mu_);
    int& count = consecutive_job_wakes_[sid];
    if (count >= kMaxConsecutiveJobWakes) {
      DSH_LOG_WARN("pump", "Suppressed job wake for session=" + sid + " job=" + jid +
                               " after " + std::to_string(count) + " consecutive job wakes");
      return;
    }
    ++count;
  }

  std::string notice = "[Background Job `" + jid + "`";
  if (!description.empty()) {
    notice += " (" + utf::truncateUtf8Safe(description, 64, "…") + ")";
  }
  notice += " exited with code " + std::to_string(exit_code) + ".]";
  if (!combined_output.empty() && combined_output.size() <= kMaxInlineJobOutputBytes) {
    notice += "\nOutput:\n" + std::string(combined_output);
  } else {
    notice += " Call `job_output` with `job_id: \"" + jid + "\"` to inspect its output.";
  }

  auto attached = session_mgr_->attachSessionById(sid);
  if (!attached) return;
  auto loop = attached.value();

  // 若会话正在运行中，以 Steering 在下一步注入；若已空闲，以 NextTurn 唤醒新轮次
  const InboxTarget target =
      (loop->status() == AgentStatus::Running) ? InboxTarget::Steering : InboxTarget::NextTurn;
  std::string msg_id = loop->enqueueMessageWithSource(
      std::move(notice),
      nlohmann::json{{"kind", "tool-job"}, {"jobId", jid}, {"exitCode", exit_code}},
      target);

  {
    std::scoped_lock lk(mu_);
    pending_job_notices_[sid + '\0' + jid] = std::move(msg_id);
  }

  ensurePumpWorkerScheduled(loop);
}

void SessionTurnPump::onJobOutputRead(std::string_view session_id,
                                      std::string_view job_id,
                                      bool job_settled) {
  if (!job_settled || session_id.empty() || job_id.empty() || !session_mgr_) return;
  std::string msg_id;
  {
    std::scoped_lock lk(mu_);
    const std::string key = std::string(session_id) + '\0' + std::string(job_id);
    auto it = pending_job_notices_.find(key);
    if (it == pending_job_notices_.end()) return;
    msg_id = std::move(it->second);
    pending_job_notices_.erase(it);
  }

  // 在释放 SessionTurnPump::mu_ 后调用 removeQueuedMessage，严格保持锁序
  if (!msg_id.empty()) {
    if (auto loop = session_mgr_->findLiveSession(session_id)) {
      (void)loop->removeQueuedMessage(msg_id);
    }
  }
}

}  // namespace dsh::agent
