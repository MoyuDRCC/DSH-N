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

void AppController::dispatchContinuationTurn() {
  if (!canRetryLastTurn()) return;
  dispatchPromptTurn({}, {}, false, std::nullopt, /*is_continuation=*/true);
}

void AppController::setItemFeedback(uint64_t stable_id,
                                    int fb,
                                    std::vector<std::string> categories,
                                    std::string note) {
  std::string msg_id;
  int next_fb = 0;
  for (auto& item : active_items_) {
    if (item.stable_id == stable_id) {
      item.feedback = (item.feedback == fb && categories.empty() && note.empty()) ? 0 : fb;
      next_fb = item.feedback;
      msg_id = item.assistant_msg_id;
      ++item.revision;
      break;
    }
  }
  if (msg_id.empty() || (active_log_path_.empty() && active_session_id_.empty())) {
    notifyUiChanged();
    return;
  }
  if (next_fb == 0) {
    active_feedback_by_msg_id_.erase(msg_id);
  } else {
    active_feedback_by_msg_id_[msg_id] = next_fb;
  }
  invalidateCachedTailView(active_session_id_);
  if (next_fb != 0) {
    showSidebarToast(std::wstring(tr(L"感谢你的反馈", L"Thanks for your feedback")), ToastTone::Success);
  }
  notifyUiChanged();

  const auto log_path = active_log_path_;
  const std::string captured_sid = active_session_id_;
  auto self = shared_from_this();
  // 统一走轻维护通道：冷写释放租约不挂 AgentLoop，并自动触发 OTLP 反馈上报与缓存失效
  mutateSessionOnStrand(
      captured_sid, log_path,
      [msg_id, next_fb, categories, note](const std::shared_ptr<agent::AgentLoop>& live) {
        return static_cast<bool>(live->recordMessageFeedback(msg_id, next_fb, categories, note));
      },
      [self, captured_sid, log_path, msg_id, next_fb, categories, note](
          const compat::SessionHeader&, compat::SessionSeq next_seq) {
        std::vector<compat::SessionEvent> existing_fb;
        (void)self->session_store_->scanSession(log_path, [&](compat::SessionEvent&& ev) {
          if (ev.type == "feedback/message-put" || ev.type == "feedback/message-delete") {
            existing_fb.push_back(std::move(ev));
          }
          return true;
        });
        compat::SessionEvent fev = agent::buildMessageFeedbackEvent(
            existing_fb, captured_sid, msg_id, next_fb, categories, note, nowEpochMs());
        fev.seq = next_seq;
        return std::vector<compat::SessionEvent>{std::move(fev)};
      });
}

void AppController::sendQuickPrompt(std::wstring prompt) {
  if (update_install_locked_ || isAgentRunning() || prompt.empty()) return;
  dispatchPromptTurn(utf::wideToUtf8(prompt), {}, false);
}

void AppController::sendPrompt(bool use_complementary) {
  if (update_install_locked_) return;
  std::string prompt = utf::wideToUtf8(composer_draft_);
  auto trimAscii = [](std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    s = s.substr(b, e - b);
  };
  std::string trimmed = prompt;
  trimAscii(trimmed);
  if (trimmed.empty() && pending_attachments_.empty() && !pending_quote_chip_.has_value()) return;

  // 若存在结构化引用胶囊，在发送时前置 Markdown 引用块并清空胶囊
  if (pending_quote_chip_.has_value()) {
    std::wstring qblock = L"> ";
    for (wchar_t ch : pending_quote_chip_->content) {
      qblock.push_back(ch);
      if (ch == L'\n') qblock += L"> ";
    }
    qblock += L"\n\n";
    prompt = utf::wideToUtf8(qblock) + prompt;
    trimmed = prompt;
    trimAscii(trimmed);
    pending_quote_chip_.reset();
  }

  std::vector<std::wstring> attachments_snapshot = pending_attachments_;
  const auto status = dispatchSlashCommandForSession(
      active_session_id_, /*is_main_composer=*/true, use_complementary, trimmed, attachments_snapshot, {});
  if (status != SlashDispatchStatus::NotSlashOrPassThrough) return;

  // 提交前校验图片附件与当前会话路由模型能力（不支持时阻止提交并完整保留草稿与附件）
  if (!checkVisionImagesForSession(active_session_id_, pending_attachments_)) return;

  std::vector<std::wstring> attached_paths;
  attached_paths.swap(pending_attachments_);
  composer_draft_.clear();
  saveCurrentSessionDraft();
  dispatchPromptTurn(std::move(trimmed), std::move(attached_paths), use_complementary);
}

void AppController::dispatchQueuedSequenceFromIdle(QueuedPromptItem first,
                                                   std::vector<QueuedPromptItem> rest) {
  if (update_install_locked_) return;
  // 一次性摘除旧收件箱条目并清空 UI 队列，避免逐条 removeQueuedPrompt 触发多次加锁与重绘
  std::vector<std::string> ids_to_remove;
  ids_to_remove.reserve(queued_prompts_.size());
  for (const auto& q : queued_prompts_) {
    if (!q.id.empty() && !q.id.starts_with("pre-")) ids_to_remove.push_back(q.id);
  }
  if (auto run = findRunState(active_session_id_)) {
    std::scoped_lock rlk(run->mu);
    run->pre_attach_inbox.clear();
    run->queued_attachments.clear();
  }
  if (auto ag = findLiveAgentFor(active_session_id_)) {
    for (const auto& qid : ids_to_remove) {
      (void)ag->removeQueuedMessage(qid);
    }
  }
  queued_prompts_.clear();

  dispatchPromptTurn(utf::wideToUtf8(first.text), std::move(first.attachments), false);
  for (auto& r : rest) {
    (void)tryEnqueueRunningTurn(
        utf::wideToUtf8(r.text),
        r.steering ? agent::InboxTarget::Steering : agent::InboxTarget::NextTurn,
        std::move(r.attachments));
  }
  notifyUiChanged();
}

void AppController::syncActiveViewportFromRun(const std::shared_ptr<SessionRunState>& run) {
  if (!run || active_session_id_ != run->session_id) return;
  bool need_clear = false;
  std::string delta_t;
  std::string delta_r;
  int64_t started_ms = 0;
  {
    std::scoped_lock rlk(run->mu);
    // 已结束或已收尾的轮次绝不再回灌流式正文，避免 30ms 节流延迟回调将已落盘回复重塞回 streaming_text_
    if (!run->running || run->proj_finished) return;
    if (viewport_stream_epoch_ != run->stream_epoch) {
      need_clear = true;
      viewport_stream_epoch_ = run->stream_epoch;
      viewport_synced_text_bytes_ = 0;
      viewport_synced_reasoning_bytes_ = 0;
    }
    if (run->live_text_utf8.size() > viewport_synced_text_bytes_) {
      delta_t = run->live_text_utf8.substr(viewport_synced_text_bytes_);
      viewport_synced_text_bytes_ = run->live_text_utf8.size();
    }
    if (run->live_reasoning_utf8.size() > viewport_synced_reasoning_bytes_) {
      delta_r = run->live_reasoning_utf8.substr(viewport_synced_reasoning_bytes_);
      viewport_synced_reasoning_bytes_ = run->live_reasoning_utf8.size();
    }
    started_ms = run->started_at_ms;
  }
  const bool was_empty = streaming_text_.wide().empty() && streaming_reasoning_.wide().empty();
  bool changed = need_clear;
  bool structural = need_clear;
  if (need_clear) {
    streaming_text_.clear();
    streaming_reasoning_.clear();
  }
  if (!delta_r.empty()) {
    streaming_reasoning_.appendUtf8(delta_r);
    changed = true;
  }
  if (!delta_t.empty()) {
    streaming_text_.appendUtf8(delta_t);
    changed = true;
  }
  if (started_ms > 0 && active_turn_start_ms_ == 0) {
    active_turn_start_ms_ = started_ms;
    changed = true;
    structural = true;
  }
  const bool now_empty = streaming_text_.wide().empty() && streaming_reasoning_.wide().empty();
  if (was_empty != now_empty) {
    // 首包到达或清空时同步唤醒输入框“等待首包”状态，其余稳态流式增量仅局部驱动对话流 Scope
    structural = true;
  }
  if (changed) {
    run->last_stream_sync_ms.store(nowEpochMs(), std::memory_order_relaxed);
    if (structural) {
      notifyUiChanged();
    } else {
      notifyChatStreamChanged();
    }
  }
}

void AppController::detachRunStreamObserver(const std::shared_ptr<SessionRunState>& run) {
  if (!run) return;
  std::shared_ptr<agent::AgentLoop> lp;
  uint64_t sub_id = 0;
  {
    std::scoped_lock rlk(run->mu);
    run->proj_finished = true;
    lp = run->loop;
    sub_id = std::exchange(run->stream_sub_id, 0);
  }
  if (lp && sub_id != 0) {
    lp->unsubscribeStream(sub_id);
  }
}

void AppController::attachRunStreamObserver(const std::shared_ptr<SessionRunState>& run,
                                            const std::shared_ptr<agent::AgentLoop>& loop,
                                            bool use_incremental_tail,
                                            compat::SessionSeq tail_start_seq,
                                            bool skip_init_sp) {
  if (!run || !loop) return;
  std::shared_ptr<agent::AgentLoop> prev_loop;
  uint64_t prev_sub = 0;
  {
    std::scoped_lock rlk(run->mu);
    if (run->loop == loop && run->stream_sub_id != 0) {
      run->use_incremental_tail = use_incremental_tail;
      run->tail_start_seq = tail_start_seq;
      run->skip_init_sp = skip_init_sp;
      run->proj_finished = false;
      return;
    }
    prev_loop = run->loop;
    prev_sub = std::exchange(run->stream_sub_id, 0);
    run->loop = loop;
    run->use_incremental_tail = use_incremental_tail;
    run->tail_start_seq = tail_start_seq;
    run->skip_init_sp = skip_init_sp;
    run->proj_finished = false;
    run->proj_dirty = false;
    run->proj_in_flight = false;
    run->proj_clear_stream = false;
    run->proj_asst_settled = false;
    run->proj_has_structural = false;
    run->proj_last_run_ms = 0;
    run->proj_admitted_ids.clear();
  }
  if (prev_loop && prev_sub != 0) {
    prev_loop->unsubscribeStream(prev_sub);
  }

  auto self = shared_from_this();
  const std::string sid = run->session_id;
  const std::string ws_utf8 = run->workspace_utf8;
  std::weak_ptr<agent::AgentLoop> weak_loop = loop;

  // 统一单飞节流投影调度器：前台增量与后台切回刷新共用同一路径，避免双重投影与竞态闪烁
  auto scheduleProjection = [self, run, sid, ws_utf8, weak_loop](bool urgent) {
    bool should_launch = false;
    {
      std::scoped_lock rlk(run->mu);
      if (run->proj_finished) return;
      run->proj_dirty = true;
      if (!run->proj_in_flight) {
        run->proj_in_flight = true;
        should_launch = true;
      }
    }
    if (!should_launch) return;

    self->pool_.post([self, run, sid, ws_utf8, weak_loop, urgent]() mutable {
      bool first_pass = true;
      while (true) {
        bool clear_stream = false;
        bool is_asst_settled = false;
        bool use_inc = false;
        compat::SessionSeq tail_seq = 0;
        bool skip_sp = false;
        std::filesystem::path log_path;
        std::unordered_set<std::string> admitted_ids;
        uint64_t cleared_epoch = 0;
        int64_t wait_ms = 0;
        {
          std::scoped_lock rlk(run->mu);
          if (run->proj_finished || !run->proj_dirty) {
            run->proj_in_flight = false;
            return;
          }
          const int64_t now = nowEpochMs();
          const bool urgent_now = (first_pass && urgent) || run->proj_clear_stream;
          const int64_t min_interval = run->use_incremental_tail ? 60 : 120;
          if (!urgent_now && run->proj_last_run_ms > 0 && (now - run->proj_last_run_ms) < min_interval) {
            wait_ms = min_interval - (now - run->proj_last_run_ms);
          } else {
            run->proj_dirty = false;
            run->proj_last_run_ms = now;
            clear_stream = std::exchange(run->proj_clear_stream, false);
            is_asst_settled = std::exchange(run->proj_asst_settled, false);
            use_inc = run->use_incremental_tail;
            tail_seq = run->tail_start_seq;
            skip_sp = run->skip_init_sp;
            log_path = run->log_path;
            cleared_epoch = run->stream_epoch;
            admitted_ids.swap(run->proj_admitted_ids);
          }
        }
        first_pass = false;
        if (wait_ms > 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
          continue;
        }

        auto sp = weak_loop.lock();
        if (!sp) {
          std::scoped_lock rlk(run->mu);
          run->proj_in_flight = false;
          return;
        }
        if (log_path.empty()) log_path = sp->logPath();

        const uint64_t ep = self->nextProjectionEpoch();
        ProjectedSessionView projected;
        std::shared_ptr<compat::SessionLogIndex> loaded_index;
        bool is_incremental_result = false;
        if (use_inc) {
          if (auto tail_snap = sp->tryEventsSnapshotFromSeq(tail_seq); tail_snap) {
            projected = self->projectSessionEvents(tail_snap.value(), sid, ws_utf8, true, false, skip_sp);
            is_incremental_result = true;
          } else {
            use_inc = false;
            std::scoped_lock rlk(run->mu);
            run->use_incremental_tail = false;
          }
        }
        if (!use_inc) {
          if (!log_path.empty()) {
            auto res = self->projectSessionLogFileIndexed(
                log_path, sid, ws_utf8, true, ep, false, kDefaultHistoryWindowTurns);
            if (res) {
              projected = std::move(res.value().view);
              loaded_index = std::move(res.value().index);
            } else {
              // 磁盘索引瞬时不可读时回退内存快照投影，保证 clear_stream 与 admitted_ids 不丢失
              projected = sp->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
                return self->projectSessionEvents(evs, sid, ws_utf8, true, false, false, kDefaultHistoryWindowTurns);
              });
            }
          } else {
            projected = sp->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
              return self->projectSessionEvents(evs, sid, ws_utf8, true, false, false, kDefaultHistoryWindowTurns);
            });
          }
        }

        self->postUi([self, run, sid, ep, clear_stream, is_asst_settled, is_incremental_result,
                      cleared_epoch, admitted_msg_ids = std::move(admitted_ids),
                      loaded_index = std::move(loaded_index), view = std::move(projected)]() mutable {
          if (!admitted_msg_ids.empty()) {
            std::scoped_lock rlk(run->mu);
            for (const auto& mid : admitted_msg_ids) run->queued_attachments.erase(mid);
          }
          if (self->active_session_id_ != sid) return;
          if (!admitted_msg_ids.empty() && !self->queued_prompts_.empty()) {
            self->queued_prompts_.erase(
                std::remove_if(self->queued_prompts_.begin(), self->queued_prompts_.end(),
                               [&](const QueuedPromptItem& q) { return admitted_msg_ids.contains(q.id); }),
                self->queued_prompts_.end());
          }
          if (ep != 0 && ep < self->applied_projection_epoch_) return;
          self->loading_active_session_ = false;
          self->session_load_skeleton_visible_ = false;
          if (clear_stream) {
            if (is_asst_settled && self->live_reasoning_open_) {
              for (auto it = view.items.rbegin(); it != view.items.rend(); ++it) {
                if (it->kind == ChatDisplayItem::Kind::Reasoning) {
                  self->user_collapsed_overrides_[it->stable_id] = false;
                  break;
                }
                if (it->kind == ChatDisplayItem::Kind::User) break;
              }
            }
            self->live_reasoning_open_ = false;
            self->streaming_text_.clear();
            self->streaming_reasoning_.clear();
            self->viewport_stream_epoch_ = cleared_epoch;
            self->viewport_synced_text_bytes_ = 0;
            self->viewport_synced_reasoning_bytes_ = 0;
            // 若下一步已先于本步投影落盘前吐出首批 delta，立即补齐避免短暂闪烁空白
            self->syncActiveViewportFromRun(run);
          }
          if (is_incremental_result) {
            if (self->live_turn_prefix_.valid &&
                self->live_turn_prefix_.session_id == sid &&
                self->live_turn_prefix_.item_count <= self->active_items_.size() &&
                self->live_turn_prefix_.nav_count <= self->active_turn_nav_.size()) {
              self->applyIncrementalTurnTailView(std::move(view), ep, false);
            } else {
              // 离开并切回后前缀快照已失效：平滑切换为全量尾窗刷新模式
              {
                std::scoped_lock rlk(run->mu);
                run->use_incremental_tail = false;
              }
              self->reloadActiveSessionProjectionAsync();
            }
          } else {
            if (loaded_index) self->active_session_index_ = std::move(loaded_index);
            self->applyProjectedSessionView(std::move(view), ep);
          }
        }, el::PostScope::Recompose);
      }
    });
  };

  const uint64_t sub_id = loop->subscribeStream(
      [self, run, sid, ws_utf8, weak_loop, scheduleProjection](const agent::StreamUpdate& u) {
    if (u.kind == agent::StreamUpdate::Kind::TextDelta ||
        u.kind == agent::StreamUpdate::Kind::ReasoningDelta) {
      const bool is_text = (u.kind == agent::StreamUpdate::Kind::TextDelta);
      {
        std::scoped_lock rlk(run->mu);
        if (is_text) {
          run->live_text_utf8 += u.text;
        } else {
          run->live_reasoning_utf8 += u.text;
        }
      }
      // 合并高频 delta 并按 ~33Hz 节流同步至 UI：首包零延迟落地，非当前会话零定时器开销，持续流式期避免高刷屏整窗重绘
      if (!run->stream_ui_pending.exchange(true, std::memory_order_acq_rel)) {
        self->postUi([self, run]() {
          if (self->active_session_id_ != run->session_id) {
            run->stream_ui_pending.store(false, std::memory_order_release);
            return;
          }
          constexpr int64_t kStreamSyncMinIntervalMs = 30;
          const int64_t now = nowEpochMs();
          const int64_t last = run->last_stream_sync_ms.load(std::memory_order_relaxed);
          const int64_t elapsed = now - last;
          if (last > 0 && elapsed >= 0 && elapsed < kStreamSyncMinIntervalMs) {
            const double wait_sec = static_cast<double>(kStreamSyncMinIntervalMs - elapsed) / 1000.0;
            el::postDelayed(wait_sec, [self, run]() {
              run->stream_ui_pending.store(false, std::memory_order_release);
              self->syncActiveViewportFromRun(run);
            });
            return;
          }
          run->stream_ui_pending.store(false, std::memory_order_release);
          self->syncActiveViewportFromRun(run);
        }, el::PostScope::CallbackOnly);
      }
    } else if (u.kind == agent::StreamUpdate::Kind::ToolCallStarted) {
      run->tool_calls.fetch_add(1, std::memory_order_relaxed);
    } else if (u.kind == agent::StreamUpdate::Kind::EventAppended && u.event.has_value()) {
      const std::string& et = u.event->type;
      // 实时同步流式 plan/mode 与 model/selection 事件，驱动底部 Plan 胶囊与模型选择器即时刷新
      if (et == "plan/mode" && u.event->data.is_object()) {
        const bool active = safeJsonBool(u.event->data, "active", safeJsonBool(u.event->data, "enabled", false));
        self->postUi([self, sid, active]() {
          if (self->active_session_id_ == sid && self->plan_mode_ != active) {
            self->plan_mode_ = active;
            self->notifyUiChanged();
          }
        }, el::PostScope::Recompose);
      } else if (et == "model/selection" && u.event->data.is_object()) {
        llm::ModelSelection next_sel;
        next_sel.provider = safeJsonStr(u.event->data, "provider");
        next_sel.model = safeJsonStr(u.event->data, "model");
        if (u.event->data.contains("reasoningEffort") && u.event->data["reasoningEffort"].is_string()) {
          next_sel.reasoning_effort = u.event->data["reasoningEffort"].get<std::string>();
        }
        if (!next_sel.provider.empty() && !next_sel.model.empty()) {
          self->postUi([self, sid, next_sel = std::move(next_sel)]() mutable {
            if (self->active_session_id_ == sid) {
              self->active_session_model_selection_ = std::move(next_sel);
              self->rebuildModelAndEffortOptions();
              self->notifyUiChanged();
            }
          }, el::PostScope::Recompose);
        }
      }
      if (et == "user/message" || et == "assistant/message" || et == "tool/call" || et == "tool/result" ||
          et == "tool/ptc-dispatch-start" || et == "tool/ptc-dispatch" ||
          et == "tool-workflow/run-start" || et == "tool-workflow/phase" ||
          et == "tool-workflow/agent-start" || et == "tool-workflow/agent-end" ||
          et == "tool-workflow/run-end" ||
          et == "developer/message" || et == "system/message" ||
          et == "turn/start" || et == "turn/end" ||
          et == "llm/retry" || et == "llm/retry-started" ||
          et == "compaction/start" || et == "compaction/summary" || et == "compaction/end" ||
          et == "goal/update" || et == "goal/change" || et == agent::kGoalCriteriaEventType ||
          et == "user-question/answer" || et == "command/run" || et == "command/done" ||
          et == "deliverables/presented" || et == "team/task" || et == "team/mode" ||
          et == "permission/preset" || et == "sandbox/mode" ||
          et == "subagent/catalog" || et == "subagent/spawn" || et == "subagent/end") {
        const bool clear_stream = (et == "assistant/message" || et == "turn/end");
        const bool is_asst_settled = (et == "assistant/message");
        {
          std::scoped_lock rlk(run->mu);
          if (clear_stream) {
            run->live_text_utf8.clear();
            run->live_reasoning_utf8.clear();
            ++run->stream_epoch;
            run->proj_clear_stream = true;
          }
          if (is_asst_settled) run->proj_asst_settled = true;
          if (et == "compaction/summary" || et == "compaction/end" || et == "session/title") {
            run->proj_has_structural = true;
          }
          if (et == "user/message" && u.event->data.is_object()) {
            if (auto it = u.event->data.find("id"); it != u.event->data.end() && it->is_string()) {
              run->proj_admitted_ids.insert(it->get<std::string>());
            } else if (auto mit = u.event->data.find("message"); mit != u.event->data.end() && mit->is_object()) {
              if (auto iid = mit->find("id"); iid != mit->end() && iid->is_string()) {
                run->proj_admitted_ids.insert(iid->get<std::string>());
              }
            }
          }
        }
        scheduleProjection(clear_stream);
      }
    } else if (u.kind == agent::StreamUpdate::Kind::StatusChanged &&
               u.status == agent::AgentStatus::Idle) {
      // 纯后台泵（SessionTurnPump）驱动的会话在空闲时自主收尾；前台驱动会话由 dispatchPromptTurn 收尾
      bool is_fg = false;
      {
        std::scoped_lock rlk(run->mu);
        is_fg = run->is_foreground_driver;
      }
      if (is_fg) return;
      auto sp = weak_loop.lock();
      if (!sp || sp->isActivelyRunning()) return;
      std::filesystem::path bg_log_path;
      {
        std::scoped_lock rlk(run->mu);
        run->running = false;
        run->proj_finished = true;
        bg_log_path = run->log_path;
      }
      self->detachRunStreamObserver(run);
      {
        std::scoped_lock lk(self->active_runs_mu_);
        if (auto it = self->active_runs_.find(sid); it != self->active_runs_.end() && it->second == run) {
          self->active_runs_.erase(it);
        }
      }
      const uint64_t ep = self->nextProjectionEpoch();
      if (bg_log_path.empty()) bg_log_path = sp->logPath();
      self->pool_.post([self, sid, ws_utf8, bg_log_path, ep, sp, run]() mutable {
        ProjectedSessionView view;
        std::shared_ptr<compat::SessionLogIndex> idx;
        bool projected = false;
        if (!bg_log_path.empty()) {
          if (auto res = self->projectSessionLogFileIndexed(
                  bg_log_path, sid, ws_utf8, false, ep, false, kDefaultHistoryWindowTurns);
              res) {
            view = std::move(res.value().view);
            idx = std::move(res.value().index);
            projected = true;
          }
        }
        if (!projected) {
          // 索引投影被并发纪元中断或磁盘瞬时失败时回退内存快照，确保 r.running_bg 与流式态必被收尾清理
          view = sp->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
            return self->projectSessionEvents(evs, sid, ws_utf8, false, false, false, kDefaultHistoryWindowTurns);
          });
        }
        self->postUi([self, sid, ep, run, idx = std::move(idx), view = std::move(view)]() mutable {
          // 若在投影异步期间该会话已启动新一轮执行，跳过旧轮次的空闲收尾以免污染新轮流式与状态栏
          if (const auto cur_run = self->findRunState(sid); cur_run && cur_run != run) return;
          for (auto& r : self->sessions_) {
            if (r.id == sid) {
              r.running_bg = false;
              break;
            }
          }
          if (self->active_session_id_ != sid) return;
          if (ep < self->applied_projection_epoch_) return;
          self->streaming_text_.clear();
          self->streaming_reasoning_.clear();
          self->viewport_stream_epoch_ = 0;
          self->viewport_synced_text_bytes_ = 0;
          self->viewport_synced_reasoning_bytes_ = 0;
          self->active_turn_start_ms_ = 0;
          if (idx) self->active_session_index_ = std::move(idx);
          self->applyProjectedSessionView(std::move(view), ep);
        }, el::PostScope::Recompose);
      });
    }
  });

  bool already_idle_bg = false;
  bool is_fg_driver = false;
  {
    std::scoped_lock rlk(run->mu);
    is_fg_driver = run->is_foreground_driver;
    if (run->loop == loop && !run->proj_finished) {
      run->stream_sub_id = sub_id;
      if (!is_fg_driver && !loop->isActivelyRunning()) {
        run->stream_sub_id = 0;
        run->running = false;
        run->proj_finished = true;
        already_idle_bg = true;
      }
    } else {
      already_idle_bg = true;
    }
  }
  if (already_idle_bg) {
    loop->unsubscribeStream(sub_id);
    if (!is_fg_driver) {
      {
        std::scoped_lock lk(active_runs_mu_);
        if (auto it = active_runs_.find(sid); it != active_runs_.end() && it->second == run) {
          active_runs_.erase(it);
        }
      }
      postUi([self, sid]() {
        for (auto& r : self->sessions_) {
          if (r.id == sid) {
            r.running_bg = false;
            break;
          }
        }
        if (self->active_session_id_ == sid) {
          self->reloadActiveSessionProjectionAsync();
        }
      }, el::PostScope::Recompose);
    }
  }
}

void AppController::dismissActiveSendErrorNotice() {
  if (send_error_notices_.erase(active_session_id_) > 0) {
    notifyUiChanged();
  }
}


}  // namespace dsh::ui
