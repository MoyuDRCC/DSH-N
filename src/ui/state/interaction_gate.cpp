#include "ui/state/interaction_gate.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/i18n_catalog.h"

#include <chrono>

namespace dsh::ui {

namespace {

constexpr std::string_view kGlobalSshTofuSid = "ssh-tofu";

bool isGlobalInteractionSession(std::string_view sid) noexcept {
  return sid == kGlobalSshTofuSid;
}

}  // namespace

void InteractionGate::bindCallbacks(PostUiFn post_ui,
                                    BannerFn on_banner,
                                    QuestionWithdrawnFn on_question_withdrawn) {
  post_ui_ = std::move(post_ui);
  on_banner_ = std::move(on_banner);
  on_question_withdrawn_ = std::move(on_question_withdrawn);
}

void InteractionGate::shutdown() {
  shutting_down_.store(true, std::memory_order_release);
  {
    std::scoped_lock lk(approval_mu_);
    for (auto& [_, w] : approval_waits_) {
      w->ready = true;
      w->granted = false;
      w->deny_reason = "Application shutting down";
    }
  }
  approval_cv_.notify_all();
  {
    std::scoped_lock lk(question_mu_);
    for (auto& [_, w] : question_waits_) {
      w->ready = true;
      w->response.cancelled = true;
      w->response.answers.clear();
    }
  }
  question_cv_.notify_all();
}

bool InteractionGate::canAlwaysAllowTool(std::string_view tool_name, bool is_mutating) noexcept {
  return !is_mutating && !tool_name.empty() &&
         tool_name != "bash" && tool_name != "pwsh" &&
         tool_name != "run_shell" && tool_name != "run_code";
}

const std::optional<PendingApproval>& InteractionGate::pendingApprovalFor(
    std::string_view session_id) const noexcept {
  static const std::optional<PendingApproval> kEmpty;
  if (!session_id.empty()) {
    if (auto it = pending_approvals_.find(std::string(session_id));
        it != pending_approvals_.end() && it->second.has_value()) {
      return it->second;
    }
  }
  return kEmpty;
}

const std::optional<PendingUserQuestion>& InteractionGate::pendingUserQuestionFor(
    std::string_view session_id) const noexcept {
  static const std::optional<PendingUserQuestion> kEmpty;
  if (!session_id.empty()) {
    if (auto it = pending_questions_.find(std::string(session_id));
        it != pending_questions_.end() && it->second.has_value()) {
      return it->second;
    }
  }
  return kEmpty;
}

const std::optional<PendingUserQuestion>& InteractionGate::pendingSshTofuQuestion() const noexcept {
  static const std::optional<PendingUserQuestion> kEmpty;
  if (auto git = pending_questions_.find(std::string(kGlobalSshTofuSid));
      git != pending_questions_.end() && git->second.has_value()) {
    return git->second;
  }
  return kEmpty;
}

void InteractionGate::collectPendingSessions(std::unordered_set<std::string>& approval_sids,
                                             std::unordered_set<std::string>& question_sids) const {
  approval_sids.clear();
  question_sids.clear();
  for (const auto& [sid, opt] : pending_approvals_) {
    if (opt.has_value() && !isGlobalInteractionSession(sid)) approval_sids.insert(sid);
  }
  for (const auto& [sid, opt] : pending_questions_) {
    if (opt.has_value() && !isGlobalInteractionSession(sid)) question_sids.insert(sid);
  }
}

std::unordered_set<std::string> InteractionGate::pendingPlanReviewSessionIds() const {
  std::unordered_set<std::string> plan_sids;
  for (const auto& [sid, opt] : pending_questions_) {
    if (opt.has_value() && !isGlobalInteractionSession(sid) && isPlanReviewQuestion(*opt)) {
      plan_sids.insert(sid);
    }
  }
  return plan_sids;
}

bool InteractionGate::requestApproval(const agent::ToolPreExecuteContext& pre,
                                      std::string& deny_reason,
                                      std::stop_token app_stop) {
  auto isCancelled = [&]() {
    return shutting_down_.load(std::memory_order_acquire) ||
           app_stop.stop_requested() ||
           pre.stop.stop_requested();
  };
  if (isCancelled()) {
    deny_reason = pre.stop.stop_requested() ? "User stopped the active turn" : "Application shutting down";
    return false;
  }

  // 在持锁前注册带锁 stop_callback，确保零丢唤醒且 LIFO 析构不自锁
  std::stop_callback app_cb(app_stop, [this]() {
    { std::scoped_lock slk(approval_mu_); }
    approval_cv_.notify_all();
  });
  std::stop_callback turn_cb(pre.stop, [this]() {
    { std::scoped_lock slk(approval_mu_); }
    approval_cv_.notify_all();
  });

  const std::string sid = pre.session_id;
  std::shared_ptr<ApprovalWait> wait;
  uint64_t req_seq = 0;

  std::unique_lock lk(approval_mu_);
  // 仅在同一会话并发工具批次同时请求审批时排队，不同会话互不阻塞
  approval_cv_.wait(lk, [&]() { return !approval_waits_.contains(sid) || isCancelled(); });
  if (isCancelled()) {
    deny_reason = pre.stop.stop_requested() ? "User stopped the active turn" : "Application shutting down";
    return false;
  }

  // 仅允许同一会话的只读安全工具命中会话级自动放行
  if (canAlwaysAllowTool(pre.tool_name, pre.is_mutating) && !sid.empty()) {
    if (auto sit = always_allowed_by_session_.find(sid);
        sit != always_allowed_by_session_.end() && sit->second.contains(pre.tool_name)) {
      return true;
    }
  }

  wait = std::make_shared<ApprovalWait>();
  req_seq = ++approval_req_seq_;
  wait->req_seq = req_seq;
  approval_waits_[sid] = wait;
  lk.unlock();

  PendingApproval pa;
  pa.session_id = sid;
  pa.call_id = pre.call_id;
  pa.tool_name = utf::utf8ToWide(pre.tool_name);
  pa.arguments = utf::utf8ToWide(pre.raw_arguments);
  pa.is_mutating = pre.is_mutating;
  pa.req_seq = req_seq;

  if (post_ui_) {
    std::weak_ptr<InteractionGate> weak_self = weak_from_this();
    post_ui_([weak_self, sid, req_seq, wait, pa = std::move(pa)]() mutable {
      auto self = weak_self.lock();
      if (!self || self->shutting_down_.load(std::memory_order_acquire)) return;
      {
        std::scoped_lock slk(self->approval_mu_);
        if (wait->ready) return;
      }
      self->pending_approvals_[sid] = std::move(pa);
      if (self->on_banner_) {
        self->on_banner_(sid, std::wstring(I18nCatalog::shared().translate(
                                   L"等待审批工具执行…", L"Waiting for tool approval…")));
      }
    });
  }

  lk.lock();
  approval_cv_.wait(lk, [&]() { return wait->ready || isCancelled(); });

  const bool resolved_by_ui = wait->ready;
  const bool granted = resolved_by_ui ? wait->granted : false;
  const std::string resolved_reason =
      resolved_by_ui ? wait->deny_reason
                     : (pre.stop.stop_requested() ? "User stopped the active turn" : "Application shutting down");
  wait->ready = true;
  if (auto it = approval_waits_.find(sid); it != approval_waits_.end() && it->second == wait) {
    approval_waits_.erase(it);
  }
  lk.unlock();
  approval_cv_.notify_all();

  if (!resolved_by_ui && post_ui_) {
    std::weak_ptr<InteractionGate> weak_self = weak_from_this();
    post_ui_([weak_self, sid, req_seq]() {
      auto self = weak_self.lock();
      if (!self) return;
      if (auto it = self->pending_approvals_.find(sid);
          it != self->pending_approvals_.end() && it->second.has_value() && it->second->req_seq == req_seq) {
        self->pending_approvals_.erase(it);
      }
    });
  }

  deny_reason = resolved_reason;
  return granted;
}

agent::UserQuestionResponse InteractionGate::askQuestions(
    std::string_view session_id,
    std::string_view call_id,
    const std::vector<agent::UserQuestionItem>& questions,
    std::stop_token stop) {
  auto isCancelled = [&]() {
    return shutting_down_.load(std::memory_order_acquire) || stop.stop_requested();
  };
  if (isCancelled()) {
    agent::UserQuestionResponse cancelled_resp;
    cancelled_resp.cancelled = true;
    return cancelled_resp;
  }

  std::stop_callback turn_cb(stop, [this]() {
    { std::scoped_lock slk(question_mu_); }
    question_cv_.notify_all();
  });

  const std::string sid(session_id);
  std::shared_ptr<QuestionWait> wait;
  uint64_t req_seq = 0;

  std::unique_lock lk(question_mu_);
  // 仅同会话串行排队，不同会话并发提问互不阻塞
  question_cv_.wait(lk, [&]() { return !question_waits_.contains(sid) || isCancelled(); });
  if (isCancelled()) {
    agent::UserQuestionResponse cancelled_resp;
    cancelled_resp.cancelled = true;
    return cancelled_resp;
  }

  wait = std::make_shared<QuestionWait>();
  req_seq = ++question_req_seq_;
  wait->req_seq = req_seq;
  const int64_t blocking_timeout_ms =
      (!questions.empty() && questions[0].blocking_timeout_ms > 0) ? questions[0].blocking_timeout_ms : 0;
  int64_t deadline_steady_ms = 0;
  if (blocking_timeout_ms > 0) {
    wait->has_deadline = true;
    wait->deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(blocking_timeout_ms);
    // 统一使用 steady_clock 毫秒时间戳，杜绝 NTP 校时或系统时钟回拨造成倒计时与真实截止点漂移
    deadline_steady_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             wait->deadline.time_since_epoch())
                             .count();
  }
  question_waits_[sid] = wait;
  lk.unlock();

  PendingUserQuestion pq;
  pq.session_id = sid;
  pq.call_id = std::string(call_id);
  pq.questions = questions;
  pq.req_seq = req_seq;
  pq.deadline_steady_ms = deadline_steady_ms;
  pq.deadline_held = false;

  if (post_ui_) {
    std::weak_ptr<InteractionGate> weak_self = weak_from_this();
    post_ui_([weak_self, sid, req_seq, wait, pq = std::move(pq)]() mutable {
      auto self = weak_self.lock();
      if (!self || self->shutting_down_.load(std::memory_order_acquire)) return;
      {
        std::scoped_lock slk(self->question_mu_);
        if (wait->ready || wait->timed_out) return;
      }
      const bool is_plan_review = isPlanReviewQuestion(pq);
      const bool is_cua = pq.isCuaFirstUse() || pq.isCuaApproval();
      self->pending_questions_[sid] = std::move(pq);
      if (self->on_banner_) {
        const wchar_t* zh = L"等待回答澄清问题…";
        const wchar_t* en = L"Waiting for answers to clarifying questions…";
        if (isGlobalInteractionSession(sid)) {
          zh = L"等待确认 SSH 主机密钥指纹…";
          en = L"Waiting to confirm the SSH host key fingerprint…";
        } else if (is_plan_review) {
          zh = L"等待审阅执行方案…";
          en = L"Waiting to review the execution plan…";
        } else if (is_cua) {
          zh = L"等待确认自动电脑操作…";
          en = L"Waiting to confirm computer use…";
        }
        self->on_banner_(sid, std::wstring(I18nCatalog::shared().translate(zh, en)));
      }
    });
  }

  lk.lock();
  while (!wait->ready && !isCancelled()) {
    if (wait->has_deadline && !wait->deadline_held) {
      if (std::chrono::steady_clock::now() >= wait->deadline) {
        wait->timed_out = true;
        break;
      }
      (void)question_cv_.wait_until(lk, wait->deadline);
    } else {
      question_cv_.wait(lk);
    }
  }

  const bool resolved_by_ui = wait->ready && !wait->timed_out;
  const bool expired = wait->timed_out;
  agent::UserQuestionResponse out_resp;
  if (resolved_by_ui) {
    out_resp = std::move(wait->response);
  } else {
    out_resp.cancelled = true;
    out_resp.timed_out = expired;
  }
  wait->ready = true;
  if (auto it = question_waits_.find(sid); it != question_waits_.end() && it->second == wait) {
    question_waits_.erase(it);
  }
  lk.unlock();
  question_cv_.notify_all();

  if (!resolved_by_ui && post_ui_) {
    std::weak_ptr<InteractionGate> weak_self = weak_from_this();
    post_ui_([weak_self, sid, req_seq]() {
      auto self = weak_self.lock();
      if (!self) return;
      if (auto it = self->pending_questions_.find(sid);
          it != self->pending_questions_.end() && it->second.has_value() && it->second->req_seq == req_seq) {
        PendingUserQuestion withdrawn = std::move(*it->second);
        self->pending_questions_.erase(it);
        self->notifyQuestionWithdrawnIfNeeded(std::move(withdrawn));
      }
    });
  }

  return out_resp;
}

void InteractionGate::resolveApproval(bool approved,
                                      std::string reason,
                                      bool always_allow,
                                      std::string_view expected_session_id) {
  std::string target_sid;
  if (!expected_session_id.empty()) {
    auto it = pending_approvals_.find(std::string(expected_session_id));
    if (it != pending_approvals_.end() && it->second.has_value()) {
      target_sid = it->first;
    }
  } else if (pending_approvals_.size() == 1 && pending_approvals_.begin()->second.has_value()) {
    target_sid = pending_approvals_.begin()->first;
  }
  if (target_sid.empty()) return;

  const PendingApproval pa = *pending_approvals_[target_sid];
  const uint64_t modal_seq = pa.req_seq;
  std::string approved_tool_u8;
  bool allow_persist = false;
  if (approved && always_allow) {
    approved_tool_u8 = utf::wideToUtf8(pa.tool_name);
    allow_persist = !pa.session_id.empty() && !isGlobalInteractionSession(pa.session_id) &&
                    canAlwaysAllowTool(approved_tool_u8, pa.is_mutating);
  }
  pending_approvals_.erase(target_sid);

  {
    std::scoped_lock lk(approval_mu_);
    auto wit = approval_waits_.find(target_sid);
    if (wit == approval_waits_.end() || wit->second->req_seq != modal_seq || wit->second->ready) {
      return;
    }
    if (allow_persist && !approved_tool_u8.empty()) {
      always_allowed_by_session_[pa.session_id].insert(std::move(approved_tool_u8));
    }
    wit->second->granted = approved;
    wit->second->deny_reason = std::move(reason);
    wit->second->ready = true;
  }
  approval_cv_.notify_all();
}

void InteractionGate::clearSessionAlwaysAllow(std::string_view session_id) {
  std::scoped_lock lk(approval_mu_);
  if (session_id.empty()) {
    always_allowed_by_session_.clear();
  } else {
    always_allowed_by_session_.erase(std::string(session_id));
  }
}

void InteractionGate::resolveUserQuestion(bool cancelled,
                                          std::vector<std::vector<std::string>> answers,
                                          std::string_view expected_session_id) {
  std::string target_sid;
  if (!expected_session_id.empty()) {
    auto it = pending_questions_.find(std::string(expected_session_id));
    if (it != pending_questions_.end() && it->second.has_value()) {
      target_sid = it->first;
    }
  } else {
    // 无指定会话时仅在存在唯一非全局提问时决议，避免误伤 ssh-tofu
    for (const auto& [sid, opt] : pending_questions_) {
      if (!opt.has_value() || isGlobalInteractionSession(sid)) continue;
      if (!target_sid.empty()) {
        target_sid.clear();
        break;
      }
      target_sid = sid;
    }
  }
  if (target_sid.empty()) return;

  PendingUserQuestion pq = std::move(*pending_questions_[target_sid]);
  const uint64_t modal_seq = pq.req_seq;
  pending_questions_.erase(target_sid);

  bool should_notify = false;
  bool expired_now = false;
  {
    std::scoped_lock lk(question_mu_);
    auto wit = question_waits_.find(target_sid);
    if (wit == question_waits_.end() || wit->second->req_seq != modal_seq || wit->second->ready) {
      // 工作线程在提交前已超时/外部取消并移出 wait（其排队清理回调因 pending_questions_ 已被擦除将空跑），
      // 由此处单次补发撤回回调以保全用户已填写的草稿
      if (!shutting_down_.load(std::memory_order_acquire)) {
        expired_now = true;
      }
    } else if (wit->second->has_deadline && !wit->second->deadline_held &&
               std::chrono::steady_clock::now() >= wit->second->deadline) {
      // 即使定时唤醒略微延迟，Host 仍严格复检截止点，拒绝到期后的迟到回答
      wit->second->timed_out = true;
      expired_now = true;
      should_notify = true;
    } else {
      wit->second->response.cancelled = cancelled;
      wit->second->response.dismissed_by_user = true;
      wit->second->response.answers = std::move(answers);
      wit->second->ready = true;
      should_notify = true;
    }
  }
  if (should_notify) question_cv_.notify_all();
  if (expired_now) notifyQuestionWithdrawnIfNeeded(std::move(pq));
}

void InteractionGate::notifyQuestionWithdrawnIfNeeded(PendingUserQuestion&& pq) {
  // 提问被超时/PTC 截止/外部停止撤回时通知宿主保留未提交草稿；全局 ssh-tofu、plan-review 与 CUA 专属卡片跳过回灌
  if (on_question_withdrawn_ &&
      !isGlobalInteractionSession(pq.session_id) &&
      !isPlanReviewQuestion(pq) &&
      !pq.isCuaFirstUse() &&
      !pq.isCuaApproval()) {
    on_question_withdrawn_(std::move(pq.session_id), std::move(pq.call_id), std::move(pq.questions));
  }
}

InteractionGate::DeadlineHoldResult InteractionGate::holdUserQuestionDeadline(std::string_view expected_session_id) {
  if (expected_session_id.empty()) return DeadlineHoldResult::Noop;
  auto it = pending_questions_.find(std::string(expected_session_id));
  if (it == pending_questions_.end() || !it->second.has_value()) return DeadlineHoldResult::Noop;
  const std::string target_sid = it->first;
  auto& pq = *it->second;
  if (pq.deadline_held || pq.deadline_steady_ms <= 0) return DeadlineHoldResult::Noop;
  const uint64_t modal_seq = pq.req_seq;

  bool held_now = false;
  bool expired_now = false;
  bool should_notify = false;
  {
    std::scoped_lock lk(question_mu_);
    auto wit = question_waits_.find(target_sid);
    if (wit == question_waits_.end() || wit->second->req_seq != modal_seq || wit->second->ready) {
      if (shutting_down_.load(std::memory_order_acquire)) return DeadlineHoldResult::Noop;
      expired_now = true;
    } else if (wit->second->has_deadline && !wit->second->deadline_held) {
      if (std::chrono::steady_clock::now() >= wit->second->deadline) {
        wit->second->timed_out = true;
        expired_now = true;
        should_notify = true;
      } else {
        wit->second->deadline_held = true;
        held_now = true;
        should_notify = true;
      }
    }
  }
  if (expired_now) {
    PendingUserQuestion withdrawn = std::move(pq);
    pending_questions_.erase(target_sid);
    if (should_notify) question_cv_.notify_all();
    notifyQuestionWithdrawnIfNeeded(std::move(withdrawn));
    return DeadlineHoldResult::Expired;
  }
  if (held_now) {
    pq.deadline_held = true;
    pq.deadline_steady_ms = 0;
    question_cv_.notify_all();
    return DeadlineHoldResult::Held;
  }
  return DeadlineHoldResult::Noop;
}

void InteractionGate::resolveSshTofuQuestion(bool trust) {
  const std::string target_sid(kGlobalSshTofuSid);
  auto it = pending_questions_.find(target_sid);
  if (it == pending_questions_.end() || !it->second.has_value()) return;

  const uint64_t modal_seq = it->second->req_seq;
  pending_questions_.erase(it);

  {
    std::scoped_lock lk(question_mu_);
    auto wit = question_waits_.find(target_sid);
    if (wit == question_waits_.end() || wit->second->req_seq != modal_seq || wit->second->ready) {
      return;
    }
    wit->second->response.cancelled = !trust;
    if (trust) {
      wit->second->response.answers = {{"Trust and connect"}};
    } else {
      wit->second->response.answers.clear();
    }
    wit->second->ready = true;
  }
  question_cv_.notify_all();
}

void InteractionGate::cancelPendingForSession(std::string_view session_id) {
  auto matches = [&](std::string_view sid) {
    return session_id.empty() || sid == session_id;
  };

  for (auto it = pending_approvals_.begin(); it != pending_approvals_.end();) {
    if (matches(it->first)) it = pending_approvals_.erase(it);
    else ++it;
  }
  bool wake_approval = false;
  {
    std::scoped_lock lk(approval_mu_);
    for (auto& [sid, w] : approval_waits_) {
      if (!w->ready && matches(sid)) {
        w->granted = false;
        w->deny_reason = "User stopped the active turn";
        w->ready = true;
        wake_approval = true;
      }
    }
  }
  if (wake_approval) approval_cv_.notify_all();

  std::vector<PendingUserQuestion> withdrawn_questions;
  for (auto it = pending_questions_.begin(); it != pending_questions_.end();) {
    if (matches(it->first)) {
      if (it->second.has_value()) withdrawn_questions.push_back(std::move(*it->second));
      it = pending_questions_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto& wq : withdrawn_questions) {
    notifyQuestionWithdrawnIfNeeded(std::move(wq));
  }
  bool wake_question = false;
  {
    std::scoped_lock lk(question_mu_);
    for (auto& [sid, w] : question_waits_) {
      if (!w->ready && matches(sid)) {
        w->response.cancelled = true;
        w->response.answers.clear();
        w->ready = true;
        wake_question = true;
      }
    }
  }
  if (wake_question) question_cv_.notify_all();
}

void InteractionGate::clearModalsForSession(std::string_view session_id) noexcept {
  if (session_id.empty()) {
    pending_approvals_.clear();
    pending_questions_.clear();
    return;
  }
  pending_approvals_.erase(std::string(session_id));
  pending_questions_.erase(std::string(session_id));
}

}  // namespace dsh::ui
