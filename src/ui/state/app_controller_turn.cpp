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

void AppController::regenerateLastResponse() {
  if (update_install_locked_ || isAgentRunning()) return;
  std::wstring last_prompt;
  int last_turn = 0;
  for (auto it = active_items_.rbegin(); it != active_items_.rend(); ++it) {
    if (it->kind == ChatDisplayItem::Kind::User && !it->body.empty()) {
      last_prompt = it->body;
      last_turn = it->turn;
      break;
    }
  }
  if (last_prompt.empty()) return;

  // 单轮会话直接新建干净同工作区会话重发，避免在旧回答后重复堆叠同一问题且不干扰用户当前输入草稿
  if (last_turn <= 1 || active_session_id_.empty() || active_log_path_.empty()) {
    const std::string cur_ws = utf::wideToUtf8(active_workspace_w_);
    createNewSessionInWorkspace(cur_ws);
    dispatchPromptTurn(utf::wideToUtf8(last_prompt), {}, false);
    return;
  }

  // 多轮会话精确截取最后一轮 turn/start 之前的全部历史事件创建分支，再重发最后一轮提问（走 pool_ 不被运行中会话阻塞）
  bool expected_fork = false;
  if (!fork_in_flight_->compare_exchange_strong(expected_fork, true, std::memory_order_acq_rel)) return;
  auto in_flight_guard = std::shared_ptr<void>(nullptr, [flag = fork_in_flight_](void*) {
    flag->store(false, std::memory_order_release);
  });

  std::string src_cwd;
  for (const auto& r : sessions_) {
    if (r.id == active_session_id_) {
      src_cwd = r.cwd;
      break;
    }
  }
  ForkSessionDiskRequest req;
  req.parent_id = active_session_id_;
  req.src_log_path = active_log_path_;
  req.base_title = active_session_title_;
  req.cut_mode = ForkCutMode::BeforeLastTurn;
  req.taken_titles = collectTakenSessionTitles();

  const uint64_t origin_nav_seq = navigation_intent_seq_;
  const MainPage origin_page = active_page_;
  auto self = shared_from_this();
  pool_.post([self,
              req = std::move(req),
              cwd_utf8 = std::move(src_cwd),
              last_prompt = std::move(last_prompt),
              origin_nav_seq,
              origin_page,
              in_flight_guard = std::move(in_flight_guard)]() mutable {
    req.english = self->liveProjectionPrefs().english;
    self->syncLiveParentBeforeFork(req);
    auto res = createForkedSessionOnDisk(*self->session_store_, req);
    if (!res) {
      if (res.error().code == "SINGLE_TURN_SESSION") {
        self->postUi([self, cwd_utf8, last_prompt = std::move(last_prompt),
                      origin_nav_seq, origin_page,
                      in_flight_guard = std::move(in_flight_guard)]() mutable {
          in_flight_guard.reset();
          // 后台读盘期间若用户已切换会话或离开聊天页，不再抢占焦点新建会话并重发
          if (self->navigation_intent_seq_ != origin_nav_seq || self->active_page_ != origin_page) {
            return;
          }
          self->createNewSessionInWorkspace(cwd_utf8);
          self->dispatchPromptTurn(utf::wideToUtf8(last_prompt), {}, false);
        }, el::PostScope::Recompose);
        return;
      }
      self->postUi([self, msg = utf::utf8ToWide(res.error().message),
                    in_flight_guard = std::move(in_flight_guard)]() mutable {
        in_flight_guard.reset();
        self->showSidebarToast(msg, ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }
    self->syncForkedSessionSummary(res.value().row);
    self->postUi([self, parent_id = std::move(req.parent_id), forked = std::move(res.value()),
                  last_prompt = std::move(last_prompt),
                  origin_nav_seq,
                  origin_page,
                  in_flight_guard = std::move(in_flight_guard)]() mutable {
      in_flight_guard.reset();
      const std::string forked_id = forked.row.id;
      const std::string forked_cwd = forked.row.cwd;
      const std::wstring forked_title = forked.row.title;
      const std::filesystem::path forked_log_path = forked.row.log_path;
      const std::string forked_origin = forked.row.origin;
      const std::string forked_preset = forked.row.agent_preset;
      self->upsertSessionRow(std::move(forked.row), true);
      self->attachSessionToWorkspace(forked_id, forked_cwd, parent_id);
      self->placeForkedSessionInManualOrders(forked_id, parent_id);
      self->rebuildWorkspaceGroups(self->known_workspaces_);
      // 写盘期间若用户已切换会话或离开聊天页，不再强行抢切视图与重发提问
      if (self->navigation_intent_seq_ != origin_nav_seq || self->active_page_ != origin_page) {
        const std::wstring tip =
            self->isEnglish()
                ? (L"Branched conversation created: " + forked_title)
                : (L"已创建分支会话「" + forked_title + L"」");
        self->showSidebarToast(tip, ToastTone::Success);
        return;
      }

      self->cacheCurrentSessionTailSnapshot();
      self->saveCurrentSessionDraft();
      ++self->navigation_intent_seq_;
      self->active_page_ = MainPage::Chat;
      self->conversation_tab_ = ConversationTab::Chat;
      self->loading_older_turns_ = false;
      self->scheduleIdleSessionRelease(self->active_session_id_);
      self->active_session_id_ = forked_id;
      self->active_log_path_ = forked_log_path;
      self->active_session_title_ = forked_title;
      self->active_session_origin_ = forked_origin;
      self->active_session_recorded_preset_ =
          forked_preset.empty() ? std::nullopt : std::optional<std::string>(forked_preset);
      self->active_session_preset_id_ = forked_preset;
      self->active_session_index_.reset();
      self->restoreSessionDraft(forked_id);
      self->active_subagent_lineage_ = SubagentLineageView{};
      self->user_collapsed_overrides_.clear();
      ++self->session_switch_seq_;
      if (!forked_cwd.empty()) {
        self->active_workspace_w_ = utf::utf8ToWide(forked_cwd);
      }
      self->resolveActiveWorld();
      self->publishHostEvent("active_session_changed", self->buildActiveSessionJson());
      self->syncCuaPipWindow();
      self->dock_state_.switchSession(self->active_session_id_, self->active_workspace_w_);
      self->staged_preset_id_.reset();
      self->staged_preset_introduce_ = false;
      self->staged_team_mode_.reset();
      self->pending_team_disable_session_id_.reset();
      if (!self->isPlanModeAllowed()) self->plan_mode_ = false;
      self->rebuildDisplayItemsFromEvents(forked.seed_events);

      self->dispatchPromptTurn(utf::wideToUtf8(last_prompt), {}, false);
    }, el::PostScope::Recompose);
  });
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

namespace {

// 收集事件快照中已落盘 user/message 的真实 id，用于与投影落地同帧原子清理待发队列
std::unordered_set<std::string> collectAdmittedUserMessageIds(
    const std::vector<compat::SessionEvent>& events) {
  std::unordered_set<std::string> ids;
  for (const auto& ev : events) {
    if (ev.type != "user/message" || !ev.data.is_object()) continue;
    if (auto it = ev.data.find("id"); it != ev.data.end() && it->is_string()) {
      ids.insert(it->get<std::string>());
    } else if (auto mit = ev.data.find("message"); mit != ev.data.end() && mit->is_object()) {
      if (auto iid = mit->find("id"); iid != mit->end() && iid->is_string()) {
        ids.insert(iid->get<std::string>());
      }
    }
  }
  return ids;
}

}  // namespace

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

void AppController::dispatchPromptTurn(std::string prompt,
                                       std::vector<std::wstring> attached_paths,
                                       bool use_complementary,
                                       std::optional<std::string> seed_goal_objective) {
  if (update_install_locked_) {
    showSidebarToast(std::wstring(tr(L"正在准备重启安装更新…", L"Preparing to restart for update…")),
                     ToastTone::Warning);
    return;
  }
  send_error_notices_.erase(active_session_id_);
  const std::string user_visible_prompt = prompt;
  const llm::ModelSelection cur_sel = activeModelSelection();

  const bool prefer_steer = (config_.busy_enter_behavior == "steer");
  const bool actual_steer = use_complementary ? !prefer_steer : prefer_steer;
  const auto busy_target = actual_steer ? agent::InboxTarget::Steering : agent::InboxTarget::NextTurn;
  if (!seed_goal_objective.has_value() &&
      tryEnqueueRunningTurn(user_visible_prompt, busy_target, attached_paths)) {
    showSidebarToast(
        actual_steer
            ? std::wstring(tr(L"已插话发送，将在当前步骤完成后注入",
                              L"Sent as steer; will inject after current step"))
            : std::wstring(tr(L"已加入排队队列，将在本轮结束后发送",
                              L"Queued; will send after current turn")),
        ToastTone::Neutral);
    notifyUiChanged();
    return;
  }

  // 空闲态且 QueueDock 仍有停止后保留的排队消息时，优先按 FIFO 启动首条非 steering 排队项，避免隐藏插话项被误升格为主轮次
  if (!seed_goal_objective.has_value() && !queued_prompts_.empty()) {
    QueuedPromptItem appended;
    appended.text = utf::utf8ToWide(user_visible_prompt);
    appended.steering = false;
    appended.attachments = std::move(attached_paths);

    std::optional<QueuedPromptItem> first;
    std::vector<QueuedPromptItem> rest;
    rest.reserve(queued_prompts_.size());
    for (const auto& q : queued_prompts_) {
      if (!first.has_value() && !q.steering) {
        first = q;
      } else {
        rest.push_back(q);
      }
    }
    if (first.has_value()) {
      rest.push_back(std::move(appended));
    } else {
      first = std::move(appended);
    }
    dispatchQueuedSequenceFromIdle(std::move(*first), std::move(rest));
    return;
  }

  const std::string cwd_utf8 = utf::wideToUtf8(active_workspace_w_);
  const bool is_new_draft = active_session_id_.empty();
  const std::optional<bool> init_team_override = is_new_draft ? staged_team_mode_ : std::nullopt;
  const std::optional<std::string> origin_staged_perm = is_new_draft ? staged_permission_mode_ : std::nullopt;
  const std::string preset = is_new_draft ? heroSelectedPreset() : active_session_preset_id_;
  const std::string effective_perm = activeSessionPermissionMode();
  const bool has_pending_perm_override =
      !is_new_draft && pending_session_permission_overrides_.contains(active_session_id_);
  const bool has_pending_model_override =
      !is_new_draft && pending_session_model_overrides_.contains(active_session_id_);
  const int64_t prompt_ms = nowEpochMs();

  // 新建会话在 UI 线程立即预分配稳定 ID 与日志路径，防止秒切会话后丢身份或回写劫持当前视口
  if (is_new_draft) {
    const std::string pre_sid = "session-" + crypto::randomUuidV4();
    const std::filesystem::path pre_log =
        compat::generationLogPath(dsh_home_ / "sessions", cwd_utf8, pre_sid, 4);
    const std::string init_title_utf8 = utf::truncateUtf8Safe(user_visible_prompt, 48, "…");
    staged_preset_id_.reset();
    staged_preset_introduce_ = false;
    staged_team_mode_.reset();
    staged_permission_mode_.reset();
    staged_model_selection_.reset();
    ++navigation_intent_seq_;
    active_session_id_ = pre_sid;
    active_log_path_ = pre_log;
    active_session_title_ = utf::utf8ToWide(init_title_utf8);
    active_session_origin_.clear();
    active_session_preset_id_ = preset;
    active_session_recorded_preset_ = preset;
    active_session_preset_selectable_ = false;
    active_side_conversation_ids_.clear();
    active_session_permission_mode_ = effective_perm;
    active_session_model_selection_ = cur_sel;
    dock_state_.bindDraftSession(pre_sid);
    syncCuaPipWindow();

    SessionListRow row;
    row.id = pre_sid;
    row.title = active_session_title_;
    row.cwd = cwd_utf8;
    row.agent_preset = preset;
    std::filesystem::path p(utf::utf8ToWide(cwd_utf8));
    row.workspace_label = p.filename().wstring();
    if (row.workspace_label.empty()) row.workspace_label = utf::utf8ToWide(cwd_utf8);
    row.log_path = pre_log;
    row.created_ms = prompt_ms;
    row.modified_ms = prompt_ms;
    row.running_bg = true;
    upsertSessionRow(std::move(row), true);
    attachSessionToWorkspace(pre_sid, cwd_utf8);
    rebuildWorkspaceGroups(known_workspaces_);
  } else {
    // 发起新轮次时锁定当前会话模式（后续不再允许切换预设）
    active_session_preset_selectable_ = false;
    if (!active_session_recorded_preset_.has_value()) {
      active_session_recorded_preset_ = preset;
    }
    notifySidechatUsageIfNeeded(active_session_id_);
    bool need_resort = false;
    for (auto& r : sessions_) {
      if (r.id == active_session_id_) {
        r.blank = false;
        r.running_bg = true;
        r.failed = false;
        r.modified_ms = prompt_ms;
        bumpSidebarSearchRev();
        need_resort = true;
        break;
      }
    }
    if (need_resort) rebuildWorkspaceGroups(known_workspaces_);
  }
  if (seed_goal_objective.has_value()) {
    agent::GoalRecord g = active_goal_.has_value() && active_goal_->status != "completed"
                              ? *active_goal_
                              : agent::GoalRecord{};
    if (g.id.empty()) {
      g.id = "goal-" + crypto::randomUuidV4().substr(0, 8);
      g.status = "active";
      g.revision = 1;
      g.rounds_used = 0;
      g.max_rounds = agent::kDefaultMaxGoalRounds;
      g.created_at_ms = prompt_ms;
    } else {
      ++g.revision;
    }
    g.objective = *seed_goal_objective;
    g.updated_at_ms = prompt_ms;
    active_goal_ = std::move(g);
  }
  if (auto pdesc = agent::AgentPresetRegistry::shared().find(preset); pdesc && !pdesc->allow_plan_mode) {
    plan_mode_ = false;
  }

  streaming_text_.clear();
  streaming_reasoning_.clear();
  viewport_stream_epoch_ = 0;
  viewport_synced_text_bytes_ = 0;
  viewport_synced_reasoning_bytes_ = 0;
  foldPreviousTurnsForNextInput();
  // 在插入本轮乐观用户气泡前冻结历史前缀快照（Turns 1..N-1），续跑期间仅增量投影本轮尾部事件
  captureLiveTurnPrefixSnapshot();
  const bool detached_middle_window = hasLaterTurns();
  if (detached_middle_window) {
    // 正在浏览历史中间页时发起新轮次：先清空不连续中间窗口，防止新轮气泡与旧轮直接拼接出断层
    trimHistoryPage(/*forward=*/true, 0, 0);
    session_scroll_memory_.erase(active_session_id_);
  }
  loading_older_turns_ = false;
  active_turn_start_ms_ = prompt_ms;
  applied_projection_epoch_ = nextProjectionEpoch();  // 推进已应用代次，严格丢弃此前在途的旧扫描，防止覆盖乐观用户气泡
  ++user_submit_seq_;

  const int next_turn_num = active_turn_nav_.empty()
                                ? (active_turn_count_ + 1)
                                : (std::max(active_turn_count_, active_turn_nav_.back().turn) + 1);
  ChatDisplayItem user_item;
  user_item.stable_id = static_cast<uint64_t>(prompt_ms);
  user_item.turn = next_turn_num;
  user_item.kind = ChatDisplayItem::Kind::User;
  user_item.title = std::wstring(tr(L"用户", L"User"));
  user_item.body = utf::utf8ToWide(user_visible_prompt);
  user_item.collapsed = false;
  for (const auto& p : attached_paths) {
    UserAttachmentItem ua;
    const std::filesystem::path fp(p);
    ua.type = isSupportedVisionImagePath(p) ? UserAttachmentItem::Type::Image : UserAttachmentItem::Type::File;
    ua.file_name = fp.filename().wstring();
    std::error_code ec;
    const auto sz = std::filesystem::file_size(fp, ec);
    if (!ec) ua.bytes = static_cast<int64_t>(sz);
    user_item.attachments.push_back(std::move(ua));
  }
  const size_t new_anchor_idx = active_items_.size();
  active_items_.push_back(std::move(user_item));

  TurnNavItem optimistic_nav;
  optimistic_nav.turn = next_turn_num;
  optimistic_nav.prompt = utf::utf8ToWide(collapsePreviewUtf8(user_visible_prompt, 50));
  optimistic_nav.anchor_item_index = new_anchor_idx;
  optimistic_nav.loaded = true;
  active_turn_nav_.push_back(std::move(optimistic_nav));
  if (detached_middle_window) {
    active_loaded_from_turn_ = next_turn_num;
    active_unloaded_turn_count_ = static_cast<int>(active_turn_nav_.size()) - 1;
  }
  ++chat_view_generation_;

  const std::string target_sid = active_session_id_;
  const std::filesystem::path target_log_path = active_log_path_;
  const std::wstring origin_prompt_w = utf::utf8ToWide(user_visible_prompt);

  // 为该会话登记独立运行槽并钉住 LRU，确保并发运行期间绝不被回收且状态严格隔离
  auto run = std::make_shared<SessionRunState>();
  run->session_id = target_sid;
  run->log_path = target_log_path;
  run->workspace_utf8 = cwd_utf8;
  run->running = true;
  run->is_foreground_driver = true;
  run->started_at_ms = prompt_ms;
  if (is_new_draft) {
    run->pending_initial_prompt = origin_prompt_w;
    run->pending_initial_attachments = attached_paths;
  }
  {
    std::scoped_lock lk(active_runs_mu_);
    active_runs_[target_sid] = run;
  }
  if (session_mgr_) session_mgr_->pinSession(target_sid);

  notifyUiChanged();

  // 扫描用户消息中 @session:<id> 引用并在 UI 线程快照目标日志路径（最多 3 个跨会话引用）
  std::vector<ReferencedSessionTarget> ref_sessions;
  if (prompt.find("@session:") != std::string::npos) {
    std::unordered_set<std::string> seen_refs;
    size_t pos = 0;
    while (ref_sessions.size() < 3 && (pos = prompt.find("@session:", pos)) != std::string::npos) {
      const size_t id_start = pos + 9;
      size_t id_end = id_start;
      while (id_end < prompt.size()) {
        const unsigned char c = static_cast<unsigned char>(prompt[id_end]);
        if (std::isalnum(c) || c == '-' || c == '_') ++id_end;
        else break;
      }
      pos = id_end;
      if (id_end <= id_start) continue;
      const std::string ref_id = prompt.substr(id_start, id_end - id_start);
      if (ref_id == target_sid || !seen_refs.insert(ref_id).second) continue;
      for (const auto& s : sessions_) {
        if (s.id == ref_id && !s.log_path.empty()) {
          ref_sessions.push_back({s.id, utf::wideToUtf8(s.title), s.log_path});
          break;
        }
      }
    }
  }

  auto self = shared_from_this();
  const auto cfg = config_;
  const bool plan = plan_mode_;

  // 投递到按 target_sid 隔离的 SerialStrand：同会话严格串行，不同会话完全并发
  sessionStrandFor(target_sid)->post(
      [self, run, prompt, target_sid, origin_prompt_w, cur_sel,
       attached_paths = std::move(attached_paths),
       ref_sessions = std::move(ref_sessions), target_log_path, cwd_utf8, cfg, plan, preset,
       effective_perm, origin_staged_perm, has_pending_perm_override, has_pending_model_override,
       init_team_override, seed_goal_objective = std::move(seed_goal_objective),
       is_new_draft, prompt_ms]() {
    const auto t_start = std::chrono::steady_clock::now();

    agent::AgentOptions opts;
    opts.selection = cur_sel;
    opts.max_steps_per_turn = cfg.max_agent_steps;
    opts.context_gov.auto_compact_trigger_tokens = cfg.auto_compact_tokens;
    if (opts.selection.max_tokens <= 0) {
      if (auto mdef = self->providers_->findModelDefinition(cur_sel.provider, cur_sel.model)) {
        opts.selection.max_tokens = mdef->max_tokens;
      }
    }
    opts.workspace_root = cwd_utf8;
    opts.preset = preset;
    opts.plan_mode = plan;
    opts.ui_locale = cfg.language;
    if (is_new_draft) {
      opts.permission_preset = effective_perm;
      opts.sandbox_mode = agent::sandboxModeForPermissionPreset(effective_perm);
      opts.approval_policy = agent::approvalPolicyForPermissionPreset(effective_perm);
    } else {
      // 已有历史会话始终从组合基线 workspace-write 重放自身日志事件，绝不隐式注入全局默认权限
      opts.permission_preset.clear();
      opts.sandbox_mode = agent::SandboxMode::WorkspaceWrite;
      opts.approval_policy = "on-request";
    }
    opts.session_log_upload_enabled = cfg.session_log_upload_enabled;
    opts.disable_progress_updates = cfg.progress_updates_disabled;
    opts.interaction_gate = self->interaction_gate_.get();

    auto restoreDraftOnUi = [self, target_sid, origin_prompt_w, origin_attachments = attached_paths,
                             is_new_draft, origin_staged_perm]() {
      if (self->composer_draft_.empty() && !origin_prompt_w.empty()) {
        self->composer_draft_ = origin_prompt_w;
        self->saveCurrentSessionDraft();
      }
      if (self->pending_attachments_.empty() && !origin_attachments.empty()) {
        self->pending_attachments_ = origin_attachments;
      }
      if (is_new_draft && self->active_session_id_ == target_sid) {
        self->active_session_id_.clear();
        self->active_log_path_.clear();
        self->active_session_title_ = L"新会话";
        self->active_session_permission_mode_.clear();
        if (origin_staged_perm.has_value() && !self->staged_permission_mode_.has_value()) {
          self->staged_permission_mode_ = origin_staged_perm;
        }
        self->resolveActiveWorld();
        self->syncCuaPipWindow();
      }
    };

    auto failAttach = [self, run, target_sid, is_new_draft, restoreDraftOnUi](
                          std::wstring title_w, std::wstring detail_w = {}, bool is_danger = false) {
      {
        std::scoped_lock rlk(run->mu);
        run->pre_attach_inbox.clear();
        run->primary_enqueued = false;
        run->running = false;
        run->tail_holding = false;
        run->proj_finished = true;
      }
      {
        std::scoped_lock lk(self->active_runs_mu_);
        if (auto it = self->active_runs_.find(target_sid); it != self->active_runs_.end() && it->second == run) {
          self->active_runs_.erase(it);
        }
      }
      if (self->session_mgr_) self->session_mgr_->unpinSession(target_sid);
      self->postUi([self, target_sid, is_new_draft, restoreDraftOnUi,
                    title_w = std::move(title_w), detail_w = std::move(detail_w), is_danger]() {
        if (is_new_draft) {
          self->sessions_.erase(
              std::remove_if(self->sessions_.begin(), self->sessions_.end(),
                             [&](const SessionListRow& r) { return r.id == target_sid; }),
              self->sessions_.end());
          self->bumpSidebarSearchRev();
          bool ws_dirty = false;
          for (auto& [_, ws] : self->workspace_snapshot_.workspaces) {
            auto old_sz = ws.session_ids.size();
            ws.session_ids.erase(std::remove(ws.session_ids.begin(), ws.session_ids.end(), target_sid),
                                 ws.session_ids.end());
            if (ws.session_ids.size() != old_sz) ws_dirty = true;
          }
          for (auto& ws : self->known_workspaces_) {
            ws.session_ids.erase(std::remove(ws.session_ids.begin(), ws.session_ids.end(), target_sid),
                                 ws.session_ids.end());
          }
          if (ws_dirty) self->persistWorkspaceSnapshotAsync();
          self->rebuildWorkspaceGroups(self->known_workspaces_);
        } else {
          for (auto& r : self->sessions_) {
            if (r.id == target_sid) {
              r.running_bg = false;
              r.failed = true;
              break;
            }
          }
          // 已有会话持久化记录失败横幅，切回该会话时仍在输入框上方醒目提示
          self->send_error_notices_[target_sid] = SendErrorNotice{title_w, detail_w, is_danger};
        }
        const std::wstring summary_w = detail_w.empty() ? title_w : (title_w + L"：" + detail_w);
        self->showSidebarToast(summary_w, ToastTone::Warning);
        // 严格按会话隔离：仅当仍停留在发起会话时才回滚乐观气泡与恢复草稿，避免跨会话误伤
        if (self->active_session_id_ != target_sid) return;
        if (is_new_draft) {
          self->send_error_notices_[""] = SendErrorNotice{title_w, detail_w, is_danger};
        }
        self->active_turn_start_ms_ = 0;
        restoreDraftOnUi();
        if (self->live_turn_prefix_.valid &&
            self->live_turn_prefix_.session_id == target_sid &&
            self->live_turn_prefix_.item_count <= self->active_items_.size() &&
            self->live_turn_prefix_.nav_count <= self->active_turn_nav_.size()) {
          self->active_items_.resize(self->live_turn_prefix_.item_count);
          self->active_turn_nav_.resize(self->live_turn_prefix_.nav_count);
          self->live_turn_prefix_.valid = false;
          ++self->chat_view_generation_;
        } else if (!self->active_session_id_.empty()) {
          self->reloadActiveSessionProjectionAsync();
        }
      }, el::PostScope::Recompose);
    };

    // 严格按 target_sid 定位或创建活体 AgentLoop，绝不依赖全局视口指针，根绝跨会话串扰
    std::shared_ptr<agent::AgentLoop> loop = self->session_mgr_->findLiveSession(target_sid);
    if (loop && loop->sessionId() != target_sid) {
      loop.reset();
    }
    if (!loop) {
      if (!is_new_draft) {
        auto res = self->session_mgr_->attachForWrite(target_log_path, opts);
        if (!res) {
          const bool en_ui = self->liveProjectionPrefs().english;
          if (res.error().code == "SESSION_LOCKED") {
            failAttach(
                en_ui ? L"Session is locked by another DeepSeek Harness / DSH process"
                      : L"该会话正被另一个 DeepSeek Harness / DSH 进程占用",
                en_ui ? L"Close this session in the other window or exit the other DSH process, then retry."
                      : L"请先关闭另一窗口中的该会话或退出原版 DeepSeek Harness，然后点击重试",
                /*is_danger=*/false);
          } else {
            failAttach(
                utf::utf8ToWide((en_ui ? "Failed to open session for write [" : "无法获取会话写锁 [") +
                                res.error().code + "]"),
                utf::utf8ToWide(res.error().message),
                /*is_danger=*/true);
          }
          return;
        }
        loop = res.value();
        if (loop->sessionId() != target_sid) {
          const bool en_ui = self->liveProjectionPrefs().english;
          failAttach(
              en_ui ? L"Session ID mismatch — send cancelled" : L"会话标识校验不一致，已取消本次发送",
              en_ui ? L"Cancelled to prevent cross-session message bleed." : L"为防止跨会话串话已中止发送，请重新选择会话后重试",
              /*is_danger=*/true);
          return;
        }
        if (has_pending_perm_override) {
          loop->setPermissionPreset(effective_perm);
        }
        if (has_pending_model_override) {
          loop->setModelSelection(cur_sel);
        }
        const std::string resolved_perm = loop->permissionPreset();
        const std::string resolved_preset = loop->options().preset;
        const llm::ModelSelection resolved_sel = loop->options().selection;
        self->postUi([self, target_sid, resolved_perm, resolved_preset, resolved_sel,
                      has_pending_perm_override, has_pending_model_override]() {
          if (has_pending_perm_override) {
            self->pending_session_permission_overrides_.erase(target_sid);
          }
          if (has_pending_model_override) {
            self->pending_session_model_overrides_.erase(target_sid);
          }
          if (!resolved_preset.empty()) {
            for (auto& r : self->sessions_) {
              if (r.id == target_sid) {
                r.agent_preset = resolved_preset;
                break;
              }
            }
          }
          if (self->active_session_id_ == target_sid) {
            self->active_session_permission_mode_ = resolved_perm;
            if (!resolved_sel.provider.empty() && !resolved_sel.model.empty()) {
              self->active_session_model_selection_ = resolved_sel;
              self->rebuildModelAndEffortOptions();
            }
            if (!resolved_preset.empty()) {
              self->active_session_preset_id_ = resolved_preset;
              self->active_session_recorded_preset_ = resolved_preset;
            }
            self->resolveActiveWorld();
          }
        }, el::PostScope::Recompose);
      } else {
        compat::SessionHeader h;
        h.id = target_sid;
        h.created_at_ms = prompt_ms;
        h.cwd = cwd_utf8;
        h.agent_preset = preset;
        auto res = self->session_mgr_->createAndAttach(h, opts);
        if (!res) {
          const bool en_ui = self->liveProjectionPrefs().english;
          failAttach(en_ui ? L"Failed to create session" : L"创建会话失败",
                     utf::utf8ToWide(res.error().message),
                     /*is_danger=*/true);
          return;
        }
        loop = res.value();
        loop->setPermissionPreset(effective_perm, /*force_persist=*/true);
        if (init_team_override.has_value()) {
          if (self->plugin_mgr_) {
            if (auto tsvc = self->plugin_mgr_->services().get<agent::TeamService>()) {
              (void)tsvc->setEnabled(h.id, *init_team_override);
            } else {
              (void)loop->appendTeamEvent("team/mode", {{"enabled", *init_team_override}});
            }
          }
        }
      }
    }

    const std::string sid = loop->sessionId();
    const compat::SessionSeq tail_start_seq = loop->nextSeq();
    const std::filesystem::path turn_log_path =
        !loop->logPath().empty() ? loop->logPath() : target_log_path;
    const bool skip_init_sp = !is_new_draft && tail_start_seq > 0;
    {
      std::scoped_lock rlk(run->mu);
      run->log_path = turn_log_path;
      run->pending_initial_prompt.clear();
      run->pending_initial_attachments.clear();
    }

    self->attachRunStreamObserver(run, loop, /*use_incremental_tail=*/true, tail_start_seq, skip_init_sp);

    // /goal <objective> 创建或更新目标并立即启动 Round 1：同批写入 goal/change + 伴随 goal-criteria + command 审计
    if (seed_goal_objective.has_value() && !seed_goal_objective->empty()) {
      const std::string cmd_id = "cmd-" + crypto::randomUuidV4().substr(0, 8);
      (void)loop->appendDomainEvent("command/run", {
          {"commandId", cmd_id},
          {"name", "goal"},
          {"args", *seed_goal_objective},
          {"input", "/goal " + *seed_goal_objective},
      });
      std::optional<agent::GoalRecord> persisted_goal;
      auto gr = loop->mutateGoalEventBatch(
          [&](const std::optional<agent::GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
            const int64_t now_ms = nowEpochMs();
            agent::GoalRecord next;
            std::string op;
            if (cur.has_value() && cur->status != "completed") {
              next = *cur;
              next.objective = *seed_goal_objective;
              next.status = "active";
              ++next.revision;
              next.updated_at_ms = std::max(next.updated_at_ms, now_ms);
              op = "edit";
            } else {
              next.id = "goal-" + crypto::randomUuidV4().substr(0, 8);
              next.objective = *seed_goal_objective;
              next.status = "active";
              next.revision = 1;
              next.rounds_used = 0;
              next.max_rounds = agent::kDefaultMaxGoalRounds;
              next.created_at_ms = now_ms;
              next.updated_at_ms = now_ms;
              op = "create";
            }
            persisted_goal = next;
            std::vector<compat::SessionEvent> batch;
            batch.push_back({"goal/change", 0, next.updated_at_ms,
                             agent::buildGoalChangeSnapshotData(op, next, next.updated_at_ms)});
            if (!next.criteria.empty()) {
              compat::SessionEvent cev;
              cev.type = std::string(agent::kGoalCriteriaEventType);
              cev.time_ms = next.updated_at_ms;
              cev.ignorable = true;
              cev.data = agent::buildGoalCriteriaEventData(next, next.updated_at_ms);
              batch.push_back(std::move(cev));
            }
            return batch;
          });
      const bool goal_ok = gr.ok() && gr.value();
      (void)loop->appendDomainEvent("command/done", {
          {"commandId", cmd_id},
          {"kind", goal_ok ? "ok" : "error"},
          {"text", goal_ok ? ("Goal set: " + *seed_goal_objective) : "Failed to set goal"},
      });
      if (goal_ok) {
        loop->setGoalArmed(true);
        if (persisted_goal.has_value()) {
          self->postUi([self, sid, g = *persisted_goal]() {
            if (self->active_session_id_ == sid) self->active_goal_ = g;
          }, el::PostScope::Recompose);
        }
      }
    }

    // 图片与非图片附件统一通过 AttachmentStore 落盘为标准 Image / File ContentBlock
    auto user_att_blocks = self->encodeAttachmentBlocks(attached_paths, loop->options().selection);
    std::string effective_prompt =
        ref_sessions.empty()
            ? prompt
            : expandReferencedSessionsInPrompt(*self->session_store_, prompt, ref_sessions);
    if (prompt.find("dsh-session://") != std::string::npos && self->session_store_) {
      const std::string ref_xml = agent::buildSessionReferenceContextXml(*self->session_store_, prompt, cwd_utf8);
      if (!ref_xml.empty()) {
        effective_prompt += "\n\n" + ref_xml;
      }
    }

    // 严格保持 FIFO 顺序：先入队首条主提示，再循环排空 pre_attach_inbox 后才置 primary_enqueued = true，
    // 防止 UI 线程 tryEnqueueRunningTurn() 抢先将跟进消息插队到主提示之前
    bool stop_before_start = false;
    {
      std::scoped_lock rlk(run->mu);
      run->loop = loop;
      stop_before_start = run->stop_before_attach;
      run->stop_before_attach = false;
    }

    if (!stop_before_start) {
      loop->enqueueMessage(effective_prompt, agent::InboxTarget::NextTurn, std::move(user_att_blocks));
    }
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
        std::string real_id = loop->enqueueMessage(std::move(pre.llm_text), pre.target, std::move(pre.blocks));
        if (!pre.attachments.empty()) {
          std::scoped_lock rlk(run->mu);
          run->queued_attachments[real_id] = std::move(pre.attachments);
        }
        self->postUi([self, sid, pre_id = std::move(pre.id), real_id = std::move(real_id)]() {
          if (self->active_session_id_ != sid) return;
          for (auto& q : self->queued_prompts_) {
            if (q.id == pre_id) {
              q.id = real_id;
              break;
            }
          }
        }, el::PostScope::CallbackOnly);
      }
    }

    Result<void> run_res = Result<void>::success();
    if (stop_before_start) {
      loop->cancel({agent::AgentCancelCause::Kind::User, "user stopped"}, /*keep_inbox=*/true);
      std::scoped_lock rlk(run->mu);
      run->primary_enqueued = false;
      run->tail_holding = true;
      run->running = false;
    } else {
      while (true) {
        run_res = loop->runPendingTurns(self->app_stop_.get_token());
        if (!run_res || self->app_stop_.stop_requested() ||
            loop->wasLastTurnCancelled() || !loop->hasPendingTurnWork()) {
          std::scoped_lock rlk(run->mu);
          run->primary_enqueued = false;
          run->tail_holding = true;
          run->running = false;
          break;
        }
      }
    }

    bool need_full_disk_resync = false;
    bool was_incremental = false;
    {
      std::scoped_lock rlk(run->mu);
      need_full_disk_resync = run->proj_has_structural;
      was_incremental = run->use_incremental_tail;
    }
    self->detachRunStreamObserver(run);

    if (!self->app_stop_.stop_requested()) {
      std::scoped_lock rlk(self->post_turn_refresh_mu_);
      agent::AgentPresetRegistry::shared().reloadUserPresets(self->dsh_home_);
      if (self->plugin_mgr_ && self->plugin_mgr_->discoverBundles() > 0) {
        self->plugin_mgr_->startAll();
      }
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t_start)
                                .count();
    auto final_tail_res = loop->tryEventsSnapshotFromSeq(tail_start_seq);
    const bool final_tail_ok = static_cast<bool>(final_tail_res);
    auto final_tail_events =
        final_tail_ok ? std::move(final_tail_res.value()) : std::vector<compat::SessionEvent>{};

    TurnStatsView stats;
    stats.elapsed_ms = elapsed_ms;
    stats.tool_calls = run->tool_calls.load(std::memory_order_relaxed);
    auto extractUsageFromEvents = [&](const std::vector<compat::SessionEvent>& evs, compat::SessionSeq min_seq) {
      for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
        if (it->seq < min_seq) break;
        if (it->type == "assistant/message" && it->data.is_object() &&
            it->data.contains("usage") && it->data["usage"].is_object()) {
          const auto& u = it->data["usage"];
          stats.input_tokens = safeJsonInt(u, "inputTokens", 0);
          stats.output_tokens = safeJsonInt(u, "outputTokens", 0);
          break;
        }
      }
    };
    const uint64_t final_ep = self->nextProjectionEpoch();
    std::unordered_set<std::string> final_admitted_ids;
    if (final_tail_ok) {
      extractUsageFromEvents(final_tail_events, tail_start_seq);
      final_admitted_ids = collectAdmittedUserMessageIds(final_tail_events);
    } else {
      // 尾部磁盘快照不可用时直接从内存活跃事件提取末轮用量与已接纳消息 ID，避免误触发草稿回滚或漏清排队项
      loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        extractUsageFromEvents(evs, tail_start_seq);
        auto it = std::lower_bound(
            evs.begin(), evs.end(), tail_start_seq,
            [](const compat::SessionEvent& ev, compat::SessionSeq target) { return ev.seq < target; });
        std::vector<compat::SessionEvent> mem_tail;
        mem_tail.reserve(static_cast<size_t>(evs.end() - it));
        for (; it != evs.end(); ++it) {
          if (it->type == "user/message") mem_tail.push_back(*it);
        }
        final_admitted_ids = collectAdmittedUserMessageIds(mem_tail);
      });
    }
    bool final_is_full_view = false;
    ProjectedSessionView final_projected;
    std::shared_ptr<compat::SessionLogIndex> final_index;
    if ((!final_tail_ok || need_full_disk_resync || !was_incremental) && !turn_log_path.empty()) {
      if (auto full_res = self->projectSessionLogFileIndexed(
              turn_log_path, sid, cwd_utf8, false, 0, false, kDefaultHistoryWindowTurns);
          full_res) {
        final_projected = std::move(full_res.value().view);
        final_index = std::move(full_res.value().index);
        final_is_full_view = true;
      }
    }
    if (!final_is_full_view) {
      if (final_tail_ok) {
        final_projected = self->projectSessionEvents(final_tail_events, sid, cwd_utf8, false, false, skip_init_sp);
      } else {
        // 磁盘回读与索引双失败时以内存活跃事件做整窗投影，绝不用空增量尾部覆盖刚完成的轮次
        final_projected = loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          return self->projectSessionEvents(evs, sid, cwd_utf8, false, false, false, kDefaultHistoryWindowTurns);
        });
        final_is_full_view = true;
      }
    }
    final_tail_events.clear();
    final_tail_events.shrink_to_fit();

    const bool en_ui = self->liveProjectionPrefs().english;
    std::wstring final_banner = en_ui ? L"Ready" : L"就绪";
    std::wstring error_title;
    std::wstring error_detail;
    bool quota_hit = false;
    std::wstring quota_detail;
    if (!run_res) {
      final_banner = utf::utf8ToWide((en_ui ? "Error [" : "错误 [") + run_res.error().code + "]: " +
                                     run_res.error().message);
      error_title = utf::utf8ToWide((en_ui ? "Send failed [" : "发送失败 [") + run_res.error().code + "]");
      error_detail = utf::utf8ToWide(run_res.error().message);
      if (run_res.error().code == "QUOTA") {
        quota_hit = true;
        quota_detail = utf::utf8ToWide(run_res.error().message);
      }
    }

    const bool turn_failed = !run_res;
    bool turn_cancelled = stop_before_start || loop->wasLastTurnCancelled() ||
                          (!run_res && run_res.error().code == "CANCELLED");
    if (!turn_cancelled) {
      for (auto it = final_projected.items.rbegin(); it != final_projected.items.rend(); ++it) {
        if (it->kind == ChatDisplayItem::Kind::TurnProcess) {
          turn_cancelled = it->interrupted;
          break;
        }
      }
    }
    const bool user_msg_admitted = !final_admitted_ids.empty();
    bool has_visible_error_item = false;
    if (turn_failed && user_msg_admitted) {
      for (auto it = final_projected.items.rbegin(); it != final_projected.items.rend(); ++it) {
        if (it->kind == ChatDisplayItem::Kind::User) break;
        if (it->kind == ChatDisplayItem::Kind::TurnError) {
          has_visible_error_item = true;
          break;
        }
      }
    }

    const std::string turn_provider = loop->options().selection.provider;
    self->postUi([self, run, sid, turn_provider, restoreDraftOnUi, final_ep, final_is_full_view,
                  final_index = std::move(final_index), view = std::move(final_projected),
                  final_admitted_ids = std::move(final_admitted_ids), final_banner,
                  error_title = std::move(error_title), error_detail = std::move(error_detail),
                  stats, turn_failed, turn_cancelled, has_visible_error_item,
                  user_msg_admitted, quota_hit, quota_detail = std::move(quota_detail)]() mutable {
      {
        std::scoped_lock rlk(run->mu);
        run->tail_holding = false;
      }
      bool superseded = false;
      {
        std::scoped_lock lk(self->active_runs_mu_);
        if (auto it = self->active_runs_.find(sid); it != self->active_runs_.end()) {
          if (it->second == run) {
            self->active_runs_.erase(it);
          } else {
            superseded = true;
          }
        }
      }
      if (self->session_mgr_) self->session_mgr_->unpinSession(sid);
      // 若在 tail_holding 窗口内用户已对同一会话发起新一轮，不覆盖新轮次的运行态与视口状态
      if (superseded) return;

      self->interaction_gate_->clearModalsForSession(sid);
      self->updateSidebarPendingInteractionBadges();

      if (quota_hit) {
        const bool acct = self->providers_ && self->providers_->routeUsesAccountBilling(turn_provider);
        self->quota_notice_ = {true, false, acct, std::move(quota_detail)};
      } else if (!turn_failed && self->active_session_id_ == sid) {
        self->quota_notice_.visible = false;
        self->quota_notice_.dismissed = false;
      }
      if (!turn_failed) {
        self->send_error_notices_.erase(sid);
      } else if (!turn_cancelled && !quota_hit && !has_visible_error_item) {
        // 聊天流中未落盘可见错误气泡时，持久化至该会话输入框上方横幅（含后台会话切回场景）
        self->send_error_notices_[sid] = SendErrorNotice{std::move(error_title), std::move(error_detail), true};
      }
      bool mark_unread = false;
      for (auto& r : self->sessions_) {
        if (r.id == sid) {
          r.running_bg = false;
          r.running_subagents = 0;
          r.failed = turn_failed;
          r.modified_ms = nowEpochMs();
          self->bumpSidebarSearchRev();
          if (self->active_session_id_ != sid && !turn_failed &&
              !r.archived && !r.blank && !compat::isHiddenChildOrigin(r.origin)) {
            mark_unread = true;
          }
          break;
        }
      }
      if (mark_unread) {
        self->setSessionUnread(sid, true);
      }
      if (self->active_session_id_ != sid) {
        self->scheduleIdleSessionRelease(sid);
        self->invalidateCachedTailView(sid);
        return;
      }
      self->live_reasoning_open_ = false;
      self->streaming_text_.clear();
      self->streaming_reasoning_.clear();
      self->viewport_stream_epoch_ = 0;
      self->viewport_synced_text_bytes_ = 0;
      self->viewport_synced_reasoning_bytes_ = 0;
      if (!turn_cancelled) {
        self->queued_prompts_.clear();
      } else if (!final_admitted_ids.empty() && !self->queued_prompts_.empty()) {
        self->queued_prompts_.erase(
            std::remove_if(self->queued_prompts_.begin(), self->queued_prompts_.end(),
                           [&](const QueuedPromptItem& q) { return final_admitted_ids.contains(q.id); }),
            self->queued_prompts_.end());
      }
      self->active_turn_start_ms_ = 0;
      self->last_turn_stats_ = stats;
      if (final_is_full_view) {
        if (final_index) self->active_session_index_ = std::move(final_index);
        self->applyProjectedSessionView(std::move(view), final_ep);
      } else if (self->live_turn_prefix_.valid && self->live_turn_prefix_.session_id == sid) {
        self->applyIncrementalTurnTailView(std::move(view), final_ep, true);
      } else {
        self->reloadActiveSessionProjectionAsync();
      }
      if (turn_failed && !turn_cancelled && !quota_hit && !has_visible_error_item) {
        self->showSidebarToast(final_banner, ToastTone::Warning);
        if (!user_msg_admitted) {
          restoreDraftOnUi();
        }
      }
    }, el::PostScope::Recompose);
  });
}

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
