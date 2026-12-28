#include "ui/state/app_controller.h"
#include "ui/state/app_controller_internal.h"

#include "ui/widgets/markdown_image_cache.h"
#include "ui/views/plugins/cua_pip_window.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/subagent_events.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/sandbox_runner.h"
#include "exec/tools/builtin_tools.h"
#include "exec/tools/office_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/world/world_registry.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/builtins/telemetry_otel_plugin.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/connector_account_service.h"
#include "ui/model/session_projector.h"
#include "ui/state/connectors_controller.h"
#include "ui/state/dock_file_ops.h"
#include "ui/state/session_log_ops.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/shortcut_catalog.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <fstream>

#ifdef _WIN32
#  include <malloc.h>
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace dsh::ui {

void AppController::updateSidebarPendingInteractionBadges() {
  if (!interaction_gate_) return;
  std::unordered_set<std::string> approval_sids;
  std::unordered_set<std::string> question_sids;
  interaction_gate_->collectPendingSessions(approval_sids, question_sids);
  const auto plan_sids = interaction_gate_->pendingPlanReviewSessionIds();
  for (auto& r : sessions_) {
    if (approval_sids.contains(r.id)) {
      r.pending_interaction = "approval";
    } else if (plan_sids.contains(r.id)) {
      r.pending_interaction = "plan";
    } else if (question_sids.contains(r.id)) {
      r.pending_interaction = "question";
    } else if (r.pending_interaction == "approval" || r.pending_interaction == "plan" ||
               r.pending_interaction == "question") {
      r.pending_interaction.clear();
    }
  }
}

void AppController::mutateSessionOnStrand(
    std::string session_id,
    std::filesystem::path log_path,
    std::function<bool(const std::shared_ptr<agent::AgentLoop>&)> live_fn,
    std::function<std::vector<compat::SessionEvent>(const compat::SessionHeader&, compat::SessionSeq)> cold_events_builder,
    std::function<void(bool)> on_done,
    std::function<void(bool, compat::SessionSeq)> on_cold_persisted) {
  if (session_id.empty()) {
    if (on_cold_persisted) on_cold_persisted(false, 0);
    if (on_done) on_done(false);
    return;
  }
  if (log_path.empty()) {
    if (session_id == active_session_id_) {
      log_path = active_log_path_;
    } else {
      for (const auto& r : sessions_) {
        if (r.id == session_id) {
          log_path = r.log_path;
          break;
        }
      }
    }
  }
  auto self = shared_from_this();
  sessionStrandFor(session_id)->post([self, sid = std::move(session_id), lp = std::move(log_path),
                                      live_fn = std::move(live_fn),
                                      cold_builder = std::move(cold_events_builder),
                                      cb = std::move(on_done),
                                      cold_persisted = std::move(on_cold_persisted)]() mutable {
    bool ok = false;
    std::filesystem::path touched_log = lp;
    if (auto live = self->findLiveAgentFor(sid)) {
      if (touched_log.empty()) touched_log = live->logPath();
      ok = live_fn ? live_fn(live) : false;
      if (ok && !touched_log.empty()) {
        self->invalidateCachedSessionIndex(touched_log);
      }
    } else {
      bool persisted_ok = false;
      compat::SessionSeq first_seq = 0;
      if (!lp.empty() && self->session_store_ && cold_builder) {
        if (auto wh = self->session_store_->openForWrite(lp); wh) {
          const compat::SessionHeader hdr = wh.value().header();
          compat::SessionSeq next_seq = wh.value().nextSeq();
          auto batch = cold_builder(hdr, next_seq);
          if (!batch.empty()) {
            for (auto& ev : batch) {
              if (ev.seq == 0) ev.seq = next_seq;
              if (first_seq == 0) first_seq = ev.seq;
              next_seq = ev.seq + 1;
              if (ev.time_ms == 0) ev.time_ms = nowEpochMs();
            }
            ok = static_cast<bool>(wh.value().appendEvents(batch));
            wh.value().close();
            if (ok) {
              persisted_ok = true;
              self->invalidateCachedSessionIndex(lp);
              // 冷写反馈事件绕过 AgentLoop EventBus，需主动触发 OTLP 实时上报
              if (self->plugin_mgr_) {
                if (auto tel = self->plugin_mgr_->services().get<plugin::TelemetryOtelService>()) {
                  for (const auto& ev : batch) {
                    if (ev.type == "feedback/record" || ev.type == "feedback/message-put" ||
                        ev.type == "feedback/message-delete") {
                      tel->onSessionEventAppended(sid, lp, hdr, 0, ev);
                    }
                  }
                }
              }
            } else {
              first_seq = 0;
            }
          } else {
            wh.value().close();
            ok = true;
          }
        }
      }
      // 仅在真正落盘并释放租约后通知冷写结果；打开失败、写盘失败或空批次统一回报 (false, 0)
      if (cold_persisted) cold_persisted(persisted_ok, persisted_ok ? first_seq : 0);
    }
    self->postUi([self, sid, ok, cb = std::move(cb)]() mutable {
      if (ok) self->invalidateCachedTailView(sid);
      if (cb) cb(ok);
    }, el::PostScope::Recompose);
  });
}

Result<std::shared_ptr<agent::AgentLoop>> AppController::attachExistingAgentOnStrand(
    const std::string& session_id,
    const std::filesystem::path& log_path,
    const std::string& cwd_utf8,
    const std::string& preset,
    const llm::ModelSelection& sel,
    const compat::NativeUiConfig& cfg) {
  if (auto live = findLiveAgentFor(session_id)) {
    return live;
  }
  if (!session_mgr_ || log_path.empty()) {
    return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND", "Session log path not found");
  }
  // 与 dispatchPromptTurn 完全一致的历史基线选项：绝不覆盖已有会话的权限事件回放
  agent::AgentOptions opts;
  opts.selection = sel;
  if (opts.selection.max_tokens <= 0 && providers_) {
    if (auto mdef = providers_->findModelDefinition(sel.provider, sel.model)) {
      opts.selection.max_tokens = mdef->max_tokens;
    }
  }
  opts.max_steps_per_turn = cfg.max_agent_steps;
  opts.context_gov.auto_compact_trigger_tokens = cfg.auto_compact_tokens;
  agent::applyCompactionBasicConfig(opts.context_gov, cfg.compaction_basic, cfg.compaction_basic_valid,
                                    cfg.compaction_basic_error);
  opts.workspace_root = cwd_utf8;
  opts.workspace_registry = workspace_registry_;
  opts.preset = preset.empty() ? "standard" : preset;
  opts.ui_locale = cfg.language;
  opts.permission_preset.clear();
  opts.sandbox_mode = agent::SandboxMode::WorkspaceWrite;
  opts.approval_policy = "on-request";
  opts.session_log_upload_enabled = cfg.session_log_upload_enabled;
  opts.disable_progress_updates = cfg.progress_updates_disabled;
  opts.include_harness_identity = cfg.include_harness_identity;
  opts.include_runtime_context = cfg.include_runtime_context;
  opts.prompt_live_settings = prompt_live_settings_;
  opts.interaction_gate = interaction_gate_.get();
  return session_mgr_->attachForWrite(log_path, opts);
}

std::shared_ptr<SerialStrand> AppController::sessionStrandFor(const std::string& session_id) {
  std::scoped_lock lk(session_strands_mu_);
  if (auto it = session_strands_.find(session_id); it != session_strands_.end()) {
    if (auto existing = it->second.lock()) return existing;
  }
  // 顺手清理已排空析构的弱引用条目，避免长期运行累积空槽
  for (auto it = session_strands_.begin(); it != session_strands_.end();) {
    if (it->second.expired()) it = session_strands_.erase(it);
    else ++it;
  }
  auto st = SerialStrand::create(globalAgentControlPool());
  session_strands_[session_id] = st;
  return st;
}

std::shared_ptr<SerialStrand> AppController::goalStrandFor(const std::string& session_id) {
  std::scoped_lock lk(session_strands_mu_);
  if (auto it = goal_strands_.find(session_id); it != goal_strands_.end()) {
    if (auto existing = it->second.lock()) return existing;
  }
  for (auto it = goal_strands_.begin(); it != goal_strands_.end();) {
    if (it->second.expired()) it = goal_strands_.erase(it);
    else ++it;
  }
  // 独立于轮次执行通道的目标变更串行通道，确保运行中暂停/清除目标可立即落盘并中止轮次而不死锁
  auto st = SerialStrand::create(globalAgentControlPool());
  goal_strands_[session_id] = st;
  return st;
}

std::shared_ptr<AppController::SessionRunState> AppController::findRunState(
    std::string_view session_id) const {
  if (session_id.empty()) return nullptr;
  std::scoped_lock lk(active_runs_mu_);
  auto it = active_runs_.find(std::string(session_id));
  return (it != active_runs_.end()) ? it->second : nullptr;
}

std::shared_ptr<agent::AgentLoop> AppController::findLiveAgentFor(std::string_view session_id) const {
  if (session_id.empty()) return nullptr;
  if (auto run = findRunState(session_id)) {
    std::scoped_lock rlk(run->mu);
    if (run->loop && run->loop->sessionId() == session_id) {
      return run->loop;
    }
  }
  if (session_mgr_) {
    return session_mgr_->findLiveSession(session_id);
  }
  return nullptr;
}

bool AppController::hasAnyActiveRun() const noexcept {
  std::scoped_lock lk(active_runs_mu_);
  for (const auto& [_, run] : active_runs_) {
    std::scoped_lock rlk(run->mu);
    if (run->running) return true;
  }
  return false;
}

bool AppController::isAgentRunning() const noexcept {
  if (active_session_id_.empty()) return false;
  if (auto run = findRunState(active_session_id_)) {
    std::scoped_lock rlk(run->mu);
    if (run->running) return true;
  }
  if (session_mgr_) {
    if (auto live = session_mgr_->findLiveSession(active_session_id_)) {
      return live->isActivelyRunning();
    }
  }
  return false;
}

bool AppController::isTailHolding() const noexcept {
  if (active_session_id_.empty()) return false;
  if (auto run = findRunState(active_session_id_)) {
    std::scoped_lock rlk(run->mu);
    return run->tail_holding;
  }
  return false;
}

void AppController::stopSessionById(const std::string& session_id, const std::string& reason) {
  if (session_id.empty()) return;

  // 先置位 stop_before_attach 并请求 AgentLoop 取消，再唤醒交互门控，确保等待线程看到 stop_requested() == true
  std::shared_ptr<agent::AgentLoop> ag;
  bool marked_pre_attach = false;
  if (auto run = findRunState(session_id)) {
    std::scoped_lock rlk(run->mu);
    ag = run->loop;
    if (!run->primary_enqueued && run->running) {
      run->stop_before_attach = true;
      marked_pre_attach = true;
    }
  }
  if (!ag && session_mgr_) {
    ag = session_mgr_->findLiveSession(session_id);
  }
  if (ag) {
    ag->cancel({agent::AgentCancelCause::Kind::User, reason}, /*keep_inbox=*/true);
  }

  interaction_gate_->cancelPendingForSession(session_id);
  updateSidebarPendingInteractionBadges();

  if (ag || marked_pre_attach) {
    showSidebarToast(std::wstring(tr(L"正在停止…", L"Stopping…")), ToastTone::Neutral);
    notifyUiChanged();
  }
}

bool AppController::isSupportedVisionImagePath(std::wstring_view path) noexcept {
  auto endsCi = [&](std::wstring_view ext) {
    if (path.size() < ext.size()) return false;
    const size_t off = path.size() - ext.size();
    for (size_t i = 0; i < ext.size(); ++i) {
      if (std::towlower(path[off + i]) != ext[i]) return false;
    }
    return true;
  };
  return endsCi(L".png") || endsCi(L".jpg") || endsCi(L".jpeg") ||
         endsCi(L".gif") || endsCi(L".webp");
}

bool AppController::tryEnqueueRunningTurn(std::string text,
                                          agent::InboxTarget target,
                                          std::vector<std::wstring> attachments) {
  const llm::ModelSelection cur_sel = activeModelSelection();
  auto extra_blocks = encodeAttachmentBlocks(attachments, cur_sel);
  std::string llm_text = text;

  if (active_session_id_.empty()) return false;
  auto run = findRunState(active_session_id_);
  std::shared_ptr<agent::AgentLoop> live_loop;
  bool is_running = false;
  bool primary_enqueued = false;
  if (run) {
    std::scoped_lock rlk(run->mu);
    is_running = run->running;
    primary_enqueued = run->primary_enqueued;
    live_loop = run->loop;
  }
  if (!is_running) {
    if (!live_loop && session_mgr_) {
      live_loop = session_mgr_->findLiveSession(active_session_id_);
    }
    if (!live_loop || !live_loop->isActivelyRunning()) {
      return false;
    }
    is_running = true;
    primary_enqueued = true;
  }

  auto att_metas = buildQueuedAttachmentMetas(attachments);
  std::string msg_id;
  if (live_loop && primary_enqueued) {
    msg_id = live_loop->enqueueMessage(llm_text, target, std::move(extra_blocks));
    if (run && !attachments.empty()) {
      std::scoped_lock rlk(run->mu);
      run->queued_attachments[msg_id] = attachments;
    }
  } else if (run) {
    std::scoped_lock rlk(run->mu);
    if (!run->running) return false;
    if (run->loop && run->primary_enqueued) {
      live_loop = run->loop;
    } else {
      msg_id = "pre-" + std::to_string(nowEpochMs()) + "-" + std::to_string(run->pre_attach_inbox.size());
      SessionRunState::PreAttachInboxItem item;
      item.id = msg_id;
      item.llm_text = std::move(llm_text);
      item.display_text = utf::utf8ToWide(text);
      item.target = target;
      item.blocks = std::move(extra_blocks);
      item.attachments = attachments;
      item.attachment_metas = att_metas;
      run->pre_attach_inbox.push_back(std::move(item));
    }
  } else {
    return false;
  }
  if (msg_id.empty() && live_loop) {
    msg_id = live_loop->enqueueMessage(llm_text, target, std::move(extra_blocks));
    if (run && !attachments.empty()) {
      std::scoped_lock rlk(run->mu);
      run->queued_attachments[msg_id] = attachments;
    }
  }
  QueuedPromptItem qi;
  qi.id = std::move(msg_id);
  qi.text = utf::utf8ToWide(text);
  qi.steering = (target == agent::InboxTarget::Steering);
  qi.has_non_text = !attachments.empty();
  qi.attachment_metas = std::move(att_metas);
  qi.attachments = std::move(attachments);
  queued_prompts_.push_back(std::move(qi));
  ++user_submit_seq_;
  return true;
}

// 双击 Esc 停止当前轮次（500ms 窗口，过滤只读子代理）
void AppController::handleEscStopAttempt() {
  if (!isAgentRunning()) return;
  if (active_subagent_lineage_.is_subagent && !active_subagent_lineage_.continuable) return;
  const int64_t now = nowEpochMs();
  const bool same_turn =
      (last_esc_session_id_ == active_session_id_ && last_esc_turn_count_ == active_turn_count_);
  if (same_turn && last_esc_stop_ms_ > 0 && (now - last_esc_stop_ms_) <= 500) {
    last_esc_stop_ms_ = 0;
    last_esc_session_id_.clear();
    last_esc_turn_count_ = -1;
    dismissSidebarToast();
    stopActiveTurn();
    return;
  }
  last_esc_stop_ms_ = now;
  last_esc_session_id_ = active_session_id_;
  last_esc_turn_count_ = active_turn_count_;
  showSidebarToast(std::wstring(tr(L"再按一次 Esc 停止生成", L"Press Esc again to stop")),
                   ToastTone::Neutral);
}

bool AppController::hasNextTurnQueue() const noexcept {
  for (const auto& q : queued_prompts_) {
    if (!q.steering) return true;
  }
  return false;
}

std::vector<AppController::QueuedPromptAttachment> AppController::buildQueuedAttachmentMetas(
    const std::vector<std::wstring>& paths) {
  std::vector<QueuedPromptAttachment> out;
  out.reserve(paths.size());
  for (const auto& att_p : paths) {
    QueuedPromptAttachment meta;
    meta.is_image = isSupportedVisionImagePath(att_p);
    meta.local_path = att_p;
    const std::filesystem::path fp(att_p);
    meta.name = fp.filename().wstring();
    std::error_code ec;
    const auto fsz = std::filesystem::file_size(compat::toNativeLongPath(fp), ec);
    if (!ec) meta.bytes = static_cast<int64_t>(fsz);
    if (meta.is_image) fillImageDimensionsFromPath(fp, meta.width, meta.height);
    out.push_back(std::move(meta));
  }
  return out;
}

void AppController::fillImageDimensionsFromPath(const std::filesystem::path& file_path,
                                                int& width,
                                                int& height) {
  el::ImageStore* store = el::imagesOrNull();
  if (!store) return;
  const el::ImageInfo info = store->info(compat::toNativeLongPath(file_path).wstring());
  if (!info.ready || info.width <= 0.f || info.height <= 0.f) return;
  width = static_cast<int>(std::lround(info.width));
  height = static_cast<int>(std::lround(info.height));
}

// 统一装配指定会话的待消费队列快照（合并已挂载 AgentLoop 收件箱与挂接前预入队缓冲）
std::vector<AppController::QueuedPromptItem> AppController::snapshotSessionInbox(
    std::string_view session_id) const {
  if (session_id.empty()) return {};
  const std::string sid(session_id);
  std::vector<QueuedPromptItem> out;
  auto target_run = findRunState(sid);
  std::unordered_map<std::string, std::vector<std::wstring>> att_map;
  if (target_run) {
    std::scoped_lock rlk(target_run->mu);
    att_map = target_run->queued_attachments;
  }
  if (auto live = findLiveAgentFor(sid)) {
    for (auto& item : live->pendingInboxSnapshot()) {
      QueuedPromptItem qi;
      qi.id = std::move(item.id);
      qi.text = utf::utf8ToWide(item.text);
      qi.steering = item.steering;
      qi.has_non_text = item.has_non_text;
      if (auto ait = att_map.find(qi.id); ait != att_map.end()) {
        qi.attachments = std::move(ait->second);
      }
      if (!item.attachments.empty()) {
        qi.attachment_metas.reserve(item.attachments.size());
        for (const auto& att : item.attachments) {
          QueuedPromptAttachment meta;
          meta.is_image = att.is_image;
          meta.local_path = resolveAttachmentImagePath(att.attachment_id);
          meta.name = utf::utf8ToWide(att.name);
          meta.bytes = att.bytes;
          meta.width = att.width;
          meta.height = att.height;
          qi.attachment_metas.push_back(std::move(meta));
        }
      } else if (!qi.attachments.empty()) {
        qi.has_non_text = true;
        qi.attachment_metas = buildQueuedAttachmentMetas(qi.attachments);
      }
      out.push_back(std::move(qi));
    }
  }
  if (target_run) {
    std::scoped_lock rlk(target_run->mu);
    for (const auto& pre : target_run->pre_attach_inbox) {
      QueuedPromptItem qi;
      qi.id = pre.id;
      qi.text = pre.display_text;
      qi.steering = (pre.target == agent::InboxTarget::Steering);
      qi.has_non_text = !pre.attachments.empty();
      qi.attachments = pre.attachments;
      qi.attachment_metas = pre.attachment_metas;
      out.push_back(std::move(qi));
    }
  }
  return out;
}

std::vector<AppController::QueuedPromptItem> AppController::queuedPromptsForSession(
    std::string_view session_id) const {
  if (session_id.empty()) return {};
  if (session_id == active_session_id_) return queued_prompts_;
  return snapshotSessionInbox(session_id);
}

bool AppController::hasNextTurnQueueForSession(std::string_view session_id) const {
  if (session_id == active_session_id_) return hasNextTurnQueue();
  for (const auto& q : queuedPromptsForSession(session_id)) {
    if (!q.steering) return true;
  }
  return false;
}

// 仅回溯当前会话内用户历史输入，剥离合成附件尾巴且不向空白会话泄漏跨会话历史
std::vector<std::wstring> AppController::sessionPromptHistory() const {
  if (active_session_id_.empty()) return {};
  std::vector<std::wstring> out;
  auto append = [&](std::wstring clean) {
    if (const size_t pos = clean.find(L"\n\n[Attached files]"); pos != std::wstring::npos) {
      clean.resize(pos);
    }
    while (!clean.empty() && std::iswspace(clean.back())) clean.pop_back();
    if (!clean.empty() && (out.empty() || out.back() != clean)) out.push_back(std::move(clean));
  };
  for (const auto& entry : earlier_prompts_) if (entry.first < active_loaded_from_turn_) append(entry.second);
  for (const auto& it : active_items_) {
    if ((it.kind == ChatDisplayItem::Kind::User || it.kind == ChatDisplayItem::Kind::Steering) &&
        !it.body.empty()) {
      append(it.body);
    }
  }
  for (const auto& entry : earlier_prompts_) if (entry.first >= active_loaded_from_turn_) append(entry.second);
  return out;
}

bool AppController::removeQueuedPrompt(const std::string& id) {
  return removeQueuedPromptForSession(active_session_id_, id);
}

bool AppController::removeQueuedPromptForSession(std::string_view session_id, const std::string& id) {
  if (id.empty() || session_id.empty()) return false;
  const std::string sid(session_id);
  const bool is_active = (sid == active_session_id_);

  bool removed_backend = false;
  bool backend_attempted = false;
  if (!id.starts_with("pre-")) {
    if (auto ag = findLiveAgentFor(sid)) {
      backend_attempted = true;
      auto res = ag->removeQueuedMessage(id);
      if (res && res.value()) {
        removed_backend = true;
      }
    }
  }
  if (auto run = findRunState(sid)) {
    std::scoped_lock rlk(run->mu);
    run->queued_attachments.erase(id);
    if (id.starts_with("pre-")) backend_attempted = true;
    const size_t before = run->pre_attach_inbox.size();
    run->pre_attach_inbox.erase(
        std::remove_if(run->pre_attach_inbox.begin(), run->pre_attach_inbox.end(),
                       [&](const auto& item) { return item.id == id; }),
        run->pre_attach_inbox.end());
    if (run->pre_attach_inbox.size() < before) {
      removed_backend = true;
    }
  }
  if (is_active) {
    queued_prompts_.erase(
        std::remove_if(queued_prompts_.begin(), queued_prompts_.end(),
                       [&](const QueuedPromptItem& q) { return q.id == id; }),
        queued_prompts_.end());
  }
  if (backend_attempted && !removed_backend) {
    showSidebarToast(std::wstring(tr(L"删除失败：这条消息可能已经开始发送。",
                                     L"Failed to remove: this message may already be sending.")),
                     ToastTone::Warning);
    notifyUiChanged();
    return false;
  }
  notifyUiChanged();
  return true;
}

bool AppController::editQueuedPrompt(const std::string& id, std::wstring new_text) {
  return editQueuedPromptForSession(active_session_id_, id, std::move(new_text));
}

bool AppController::editQueuedPromptForSession(std::string_view session_id,
                                               const std::string& id,
                                               std::wstring new_text) {
  if (id.empty() || session_id.empty()) return false;
  while (!new_text.empty() && std::iswspace(new_text.front())) new_text.erase(new_text.begin());
  while (!new_text.empty() && std::iswspace(new_text.back())) new_text.pop_back();
  if (new_text.empty()) return false;

  const std::string sid(session_id);
  const bool is_active = (sid == active_session_id_);
  const std::string u8 = utf::wideToUtf8(new_text);

  bool updated_backend = false;
  bool backend_attempted = false;
  if (!id.starts_with("pre-")) {
    if (auto ag = findLiveAgentFor(sid)) {
      backend_attempted = true;
      auto res = ag->replaceQueuedMessage(id, u8);
      if (res && res.value()) {
        updated_backend = true;
      }
    }
  } else if (auto run = findRunState(sid)) {
    backend_attempted = true;
    std::scoped_lock rlk(run->mu);
    for (auto& item : run->pre_attach_inbox) {
      if (item.id == id) {
        item.llm_text = u8;
        item.display_text = new_text;
        updated_backend = true;
      }
    }
  }

  if (backend_attempted && !updated_backend) {
    if (is_active) {
      queued_prompts_.erase(
          std::remove_if(queued_prompts_.begin(), queued_prompts_.end(),
                         [&](const QueuedPromptItem& q) { return q.id == id; }),
          queued_prompts_.end());
    }
    showSidebarToast(std::wstring(tr(L"编辑失败：这条消息可能已经开始发送。",
                                     L"Failed to edit: this message may already be sending.")),
                     ToastTone::Warning);
    notifyUiChanged();
    return false;
  }

  if (is_active) {
    for (auto& q : queued_prompts_) {
      if (q.id == id) {
        q.text = std::move(new_text);
        break;
      }
    }
  }
  notifyUiChanged();
  return true;
}

}  // namespace dsh::ui
