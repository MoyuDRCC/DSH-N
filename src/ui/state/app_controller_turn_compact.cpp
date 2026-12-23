#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/goal_state.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/subagent.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/session_reference.h"
#include "agent/surface.h"
#include "agent/turn_maintenance.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/tools/builtin_tools.h"
#include "plugin/services/mcp_manager_service.h"
#include "plugin/services/session_ext_services.h"
#include "ui/model/session_projector.h"
#include "ui/state/session_log_ops.h"
#include "ui/views/inspect/timeline_views.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <thread>
#include <unordered_set>

#ifdef _WIN32
#  include <malloc.h>
#endif

namespace dsh::ui {

void AppController::stopActiveTurn() {
  stopSessionById(active_session_id_, "user stopped");
}

void AppController::compactActiveSession(std::string focus_instructions) {
  compactSessionById(active_session_id_, std::move(focus_instructions));
}

void AppController::compactSessionById(std::string target_sid, std::string focus_instructions) {
  if (update_install_locked_) {
    showSidebarToast(std::wstring(tr(L"正在准备重启安装更新…", L"Preparing to restart for update…")),
                     ToastTone::Warning);
    return;
  }
  if (target_sid.empty()) {
    showSidebarToast(std::wstring(tr(L"暂无可压缩的对话历史", L"No conversation history to compact")),
                     ToastTone::Neutral);
    return;
  }
  if (isSessionRunningLive(target_sid)) {
    showSidebarToast(std::wstring(tr(L"当前会话正在执行中，请等待本轮结束后再压缩",
                                     L"Session is running; wait for the turn to finish before compacting")),
                     ToastTone::Warning);
    return;
  }

  std::filesystem::path log_path;
  std::string cwd_utf8 = utf::wideToUtf8(active_workspace_w_);
  std::string preset = active_session_preset_id_;
  if (target_sid == active_session_id_) {
    log_path = active_log_path_;
  } else {
    for (const auto& r : sessions_) {
      if (r.id == target_sid) {
        log_path = r.log_path;
        if (!r.cwd.empty()) cwd_utf8 = r.cwd;
        if (!r.agent_preset.empty()) preset = r.agent_preset;
        break;
      }
    }
  }
  if (log_path.empty() && !findLiveAgentFor(target_sid)) {
    showSidebarToast(std::wstring(tr(L"暂无可压缩的对话历史", L"No conversation history to compact")),
                     ToastTone::Neutral);
    return;
  }

  // UI 线程预占运行槽并 pin 会话，支持冷会话经重维护通道挂载压缩；attach 完成前暂不开放直投
  auto run = std::make_shared<SessionRunState>();
  run->session_id = target_sid;
  run->log_path = log_path;
  run->workspace_utf8 = cwd_utf8;
  run->running = true;
  run->is_foreground_driver = true;
  run->primary_enqueued = false;
  run->started_at_ms = nowEpochMs();
  {
    std::scoped_lock lk(active_runs_mu_);
    active_runs_[target_sid] = run;
  }
  if (session_mgr_) session_mgr_->pinSession(target_sid);
  for (auto& r : sessions_) {
    if (r.id == target_sid) {
      r.running_bg = true;
      break;
    }
  }
  showSidebarToast(std::wstring(tr(L"正在压缩历史上下文…", L"Compacting context…")), ToastTone::Neutral);
  notifyUiChanged();

  const llm::ModelSelection sel = modelSelectionForSession(target_sid);
  const compat::NativeUiConfig cfg = config_;
  auto self = shared_from_this();
  sessionStrandFor(target_sid)->post(
      [self, target_sid, log_path, cwd_utf8, preset, sel, cfg, run,
       focus = std::move(focus_instructions)]() mutable {
    // 统一 RAII 守卫：无论正常结束、早退还是异常，均确保解绑流观测器、清理运行槽并解除 pinSession
    struct CompactRunGuard {
      std::shared_ptr<AppController> ctrl;
      std::string sid;
      std::shared_ptr<SessionRunState> run;
      bool stream_attached = false;
      bool released = false;
      void release() {
        if (released) return;
        released = true;
        if (stream_attached) {
          ctrl->detachRunStreamObserver(run);
          stream_attached = false;
        }
        {
          std::scoped_lock rlk(run->mu);
          run->running = false;
          run->primary_enqueued = false;
        }
        {
          std::scoped_lock lk(ctrl->active_runs_mu_);
          if (auto it = ctrl->active_runs_.find(sid); it != ctrl->active_runs_.end() && it->second == run) {
            ctrl->active_runs_.erase(it);
          }
        }
        if (ctrl->session_mgr_) ctrl->session_mgr_->unpinSession(sid);
      }
      ~CompactRunGuard() { release(); }
    } guard{self, target_sid, run};

    auto attached = self->attachExistingAgentOnStrand(target_sid, log_path, cwd_utf8, preset, sel, cfg);
    if (!attached) {
      guard.release();
      const std::wstring err_w = utf::utf8ToWide(attached.error().message);
      self->postUi([self, target_sid, err_w]() {
        for (auto& r : self->sessions_) {
          if (r.id == target_sid) { r.running_bg = false; break; }
        }
        self->showSidebarToast(std::wstring(self->tr(L"压缩失败: ", L"Compact failed: ")) + err_w,
                               ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }

    auto ag = attached.value();
    const std::filesystem::path eff_log = !ag->logPath().empty() ? ag->logPath() : log_path;
    bool stop_before_start = false;
    {
      std::scoped_lock rlk(run->mu);
      run->loop = ag;
      run->log_path = eff_log;
      stop_before_start = run->stop_before_attach;
      run->stop_before_attach = false;
    }
    // 排空 attach 前暂存的插话/排队消息（保持 FIFO 并同步真实 ID），随后再置 primary_enqueued = true
    while (true) {
      std::vector<SessionRunState::PreAttachInboxItem> pre_items;
      {
        std::scoped_lock rlk(run->mu);
        if (run->pre_attach_inbox.empty()) {
          if (run->stop_before_attach) {
            stop_before_start = true;
            run->stop_before_attach = false;
          }
          run->primary_enqueued = !stop_before_start;
          break;
        }
        pre_items.swap(run->pre_attach_inbox);
      }
      for (auto& pre : pre_items) {
        std::string real_id = ag->enqueueMessage(std::move(pre.llm_text), pre.target, std::move(pre.blocks));
        if (!pre.attachments.empty()) {
          std::scoped_lock rlk(run->mu);
          run->queued_attachments[real_id] = std::move(pre.attachments);
        }
        self->postUi([self, target_sid, pre_id = std::move(pre.id), real_id = std::move(real_id)]() {
          if (self->active_session_id_ != target_sid) return;
          for (auto& q : self->queued_prompts_) {
            if (q.id == pre_id) {
              q.id = real_id;
              break;
            }
          }
        }, el::PostScope::CallbackOnly);
      }
    }
    if (stop_before_start) {
      ag->cancel({agent::AgentCancelCause::Kind::User, "user stopped"}, /*keep_inbox=*/true);
      guard.release();
      self->postUi([self, target_sid]() {
        for (auto& r : self->sessions_) {
          if (r.id == target_sid) { r.running_bg = false; break; }
        }
        self->invalidateCachedTailView(target_sid);
        if (self->active_session_id_ != target_sid) {
          self->scheduleIdleSessionRelease(target_sid);
        } else {
          self->reloadActiveSessionProjectionAsync();
        }
        self->showSidebarToast(std::wstring(self->tr(L"已取消压缩", L"Compaction cancelled")),
                               ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }

    self->attachRunStreamObserver(run, ag, /*use_incremental_tail=*/false, 0, false);
    guard.stream_attached = true;

    const std::string cmd_id = "cmd-" + crypto::randomUuidV4().substr(0, 8);
    (void)ag->appendDomainEvent("command/run", {
        {"commandId", cmd_id},
        {"name", "compact"},
        {"args", focus},
        {"input", focus.empty() ? "/compact" : ("/compact " + focus)},
    });

    agent::CompactOptions copts;
    copts.focus_instructions = focus;
    copts.source_command_id = cmd_id;
    auto res = ag->compactHistoryWithOptions(copts, self->app_stop_.get_token());

    const bool compact_cancelled = !res && res.error().domain == ErrorDomain::Cancelled;
    const bool compact_ok = static_cast<bool>(res);
    const bool did_compact = compact_ok && res.value();
    (void)ag->appendDomainEvent("command/done", {
        {"commandId", cmd_id},
        {"kind", compact_ok ? "ok" : "error"},
        {"text", did_compact ? "Context compacted"
                             : (compact_ok ? "No conversation history to compact" : res.error().message)},
    });

    // 若压缩未被取消且用户在压缩期间排队了后续提问，压缩完成后立即接续驱动执行
    bool ran_queued_turns = false;
    bool queued_cancelled = false;
    Result<void> queued_res = Result<void>::success();
    if (!self->app_stop_.stop_requested() && !compact_cancelled &&
        !ag->wasLastTurnCancelled() && ag->hasPendingTurnWork()) {
      while (!self->app_stop_.stop_requested() && !ag->wasLastTurnCancelled() && ag->hasPendingTurnWork()) {
        ran_queued_turns = true;
        queued_res = ag->runPendingTurns(self->app_stop_.get_token());
        if (!queued_res) break;
      }
      queued_cancelled = ag->wasLastTurnCancelled();
    }
    guard.release();
    if (!eff_log.empty()) self->invalidateCachedSessionIndex(eff_log);

    self->postUi([self, target_sid, res, ran_queued_turns, queued_cancelled, queued_res]() {
      for (auto& r : self->sessions_) {
        if (r.id == target_sid) {
          r.running_bg = false;
          break;
        }
      }
      self->invalidateCachedTailView(target_sid);
      const bool still_active = (self->active_session_id_ == target_sid);
      if (!still_active) {
        self->scheduleIdleSessionRelease(target_sid);
      } else {
        self->streaming_text_.clear();
        self->streaming_reasoning_.clear();
        self->viewport_stream_epoch_ = 0;
        self->viewport_synced_text_bytes_ = 0;
        self->viewport_synced_reasoning_bytes_ = 0;
        self->active_turn_start_ms_ = 0;
        if (ran_queued_turns && !queued_cancelled) self->queued_prompts_.clear();
        self->reloadActiveSessionProjectionAsync();
      }
      if (ran_queued_turns && !queued_res && queued_res.error().domain != ErrorDomain::Cancelled) {
        self->showSidebarToast(
            std::wstring(self->tr(L"执行失败: ", L"Run failed: ")) + utf::utf8ToWide(queued_res.error().message),
            ToastTone::Warning);
      } else if (res && res.value()) {
        self->showSidebarToast(std::wstring(self->tr(L"历史上下文已压缩", L"Context compacted")),
                               ToastTone::Success);
      } else if (res && !res.value()) {
        self->showSidebarToast(std::wstring(self->tr(L"暂无可压缩的对话历史", L"No conversation history to compact")),
                               ToastTone::Neutral);
      } else if (res.error().domain == ErrorDomain::Cancelled) {
        self->showSidebarToast(std::wstring(self->tr(L"已取消压缩", L"Compaction cancelled")),
                               ToastTone::Warning);
      } else {
        self->showSidebarToast(
            std::wstring(self->tr(L"压缩失败: ", L"Compact failed: ")) + utf::utf8ToWide(res.error().message),
            ToastTone::Warning);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::resolveApproval(bool approved, std::string reason, bool always_allow) {
  interaction_gate_->resolveApproval(approved, std::move(reason), always_allow, active_session_id_);
  updateSidebarPendingInteractionBadges();
  notifyUiChanged();
}

void AppController::resolveUserQuestion(bool cancelled, std::vector<std::vector<std::string>> answers) {
  clearPlanReviewUiState(active_session_id_);
  interaction_gate_->resolveUserQuestion(cancelled, std::move(answers), active_session_id_);
  updateSidebarPendingInteractionBadges();
  notifyUiChanged();
}

bool AppController::holdUserQuestionDeadline() {
  const auto res = interaction_gate_->holdUserQuestionDeadline(active_session_id_);
  if (res == InteractionGate::DeadlineHoldResult::Noop) return false;
  if (res == InteractionGate::DeadlineHoldResult::Expired) {
    updateSidebarPendingInteractionBadges();
  }
  notifyUiChanged();
  return true;
}

void AppController::resolveSshTofuQuestion(bool trust) {
  interaction_gate_->resolveSshTofuQuestion(trust);
  updateSidebarPendingInteractionBadges();
  notifyUiChanged();
}

}  // namespace dsh::ui
