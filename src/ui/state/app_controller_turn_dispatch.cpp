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
#include "base/log.h"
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
void AppController::dispatchPromptTurn(std::string prompt,
                                       std::vector<std::wstring> attached_paths,
                                       bool use_complementary,
                                       std::optional<std::string> seed_goal_objective,
                                       bool is_continuation) {
  if (update_install_locked_) {
    showSidebarToast(std::wstring(tr(L"正在准备重启安装更新…", L"Preparing to restart for update…")),
                     ToastTone::Warning);
    return;
  }
  if (is_continuation && (active_session_id_.empty() || active_log_path_.empty() || isAgentRunning())) {
    return;
  }
  send_error_notices_.erase(active_session_id_);
  const std::string user_visible_prompt = prompt;
  const llm::ModelSelection cur_sel = activeModelSelection();

  const bool prefer_steer = (config_.busy_enter_behavior == "steer");
  const bool actual_steer = use_complementary ? !prefer_steer : prefer_steer;
  const auto busy_target = actual_steer ? agent::InboxTarget::Steering : agent::InboxTarget::NextTurn;
  if (!is_continuation && !seed_goal_objective.has_value() &&
      tryEnqueueRunningTurn(user_visible_prompt, busy_target, attached_paths)) {
    notifyUiChanged();
    return;
  }

  // 空闲态且 QueueDock 仍有停止后保留的排队消息时，优先按 FIFO 启动首条非 steering 排队项，避免隐藏插话项被误升格为主轮次
  if (!is_continuation && !seed_goal_objective.has_value() && !queued_prompts_.empty()) {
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
    if (!active_workspace_id_.empty()) attachSessionToWorkspaceById(pre_sid, active_workspace_id_);
    else rebuildWorkspaceGroups(known_workspaces_);  // 活跃工作区未定：保留未分组，不按 cwd 猜。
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
  // 原地续跑属于当前轮次上下文的延续（groupTree: 'input'），不折叠上一轮过程
  if (!is_continuation) {
    foldPreviousTurnsForNextInput();
  }
  // 在插入本轮乐观节点前冻结历史前缀快照（Turns 1..N-1），续跑期间仅增量投影本轮尾部事件
  captureLiveTurnPrefixSnapshot();
  const bool detached_middle_window = hasLaterTurns();
  if (detached_middle_window) {
    // 正在浏览历史中间页时发起新轮次：先清空不连续中间窗口，防止新轮气泡与旧轮直接拼接出断层
    trimHistoryPage(/*forward=*/true, 0, 0);
    session_scroll_memory_.erase(active_session_id_);
  }
  loading_older_turns_ = false;
  active_turn_start_ms_ = prompt_ms;
  applied_projection_epoch_ = nextProjectionEpoch();  // 推进已应用代次，严格丢弃此前在途的旧扫描，防止覆盖乐观节点
  ++user_submit_seq_;

  const int next_turn_num = active_turn_nav_.empty()
                                ? (active_turn_count_ + 1)
                                : (std::max(active_turn_count_, active_turn_nav_.back().turn) + 1);
  if (is_continuation) {
    // 乐观渲染轻量「已请求继续生成」回执，不创建空白用户气泡与大纲条目
    ChatDisplayItem trig;
    trig.stable_id = static_cast<uint64_t>(prompt_ms);
    trig.turn = next_turn_num;
    trig.kind = ChatDisplayItem::Kind::TurnTrigger;
    trig.tool_name = L"retry";
    trig.title = std::wstring(tr(L"继续生成", L"Continuation"));
    trig.collapsed = false;
    active_items_.push_back(std::move(trig));
  } else {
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
      if (ua.type == UserAttachmentItem::Type::Image) {
        fillImageDimensionsFromPath(fp, ua.image_width, ua.image_height);
      }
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
       is_new_draft, is_continuation, prompt_ms]() {
    const auto t_start = std::chrono::steady_clock::now();

    agent::AgentOptions opts;
    opts.selection = cur_sel;
    opts.max_steps_per_turn = cfg.max_agent_steps;
    opts.context_gov.auto_compact_trigger_tokens = cfg.auto_compact_tokens;
    agent::applyCompactionBasicConfig(opts.context_gov, cfg.compaction_basic, cfg.compaction_basic_valid,
                                      cfg.compaction_basic_error);
    if (opts.selection.max_tokens <= 0) {
      if (auto mdef = self->providers_->findModelDefinition(cur_sel.provider, cur_sel.model)) {
        opts.selection.max_tokens = mdef->max_tokens;
      }
    }
    opts.workspace_root = cwd_utf8;
    opts.creator_workspace_id = is_new_draft ? self->active_workspace_id_ : std::string{};
    opts.workspace_registry = self->workspace_registry_;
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
    opts.include_harness_identity = cfg.include_harness_identity;
    opts.include_runtime_context = cfg.include_runtime_context;
    opts.prompt_live_settings = self->prompt_live_settings_;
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
          if (self->workspace_registry_ && self->workspace_registry_->isOpen()) {
            auto detached = self->workspace_registry_->detachSession("", target_sid);
            if (!detached) DSH_LOG_WARN("workspace", "detach failed draft session failed: " + detached.error().message);
            self->refreshWorkspaceStateFromRegistry();
          }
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
      if (is_continuation) {
        loop->enqueueMessageWithSource({}, {{"kind", "retry"}}, agent::InboxTarget::NextTurn);
      } else {
        loop->enqueueMessage(effective_prompt, agent::InboxTarget::NextTurn, std::move(user_att_blocks));
      }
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
    bool quota_is_account = false;
    std::wstring quota_detail;
    if (!run_res) {
      const std::wstring safe_msg = formatFailureMessage(run_res.error().code, run_res.error().message, en_ui);
      final_banner = utf::utf8ToWide((en_ui ? "Error [" : "错误 [") + run_res.error().code + "]: ") + safe_msg;
      error_title = utf::utf8ToWide((en_ui ? "Send failed [" : "发送失败 [") + run_res.error().code + "]");
      error_detail = safe_msg;
      if (run_res.error().code == "QUOTA" || run_res.error().code == "ACCOUNT_QUOTA") {
        quota_hit = true;
        quota_is_account = (run_res.error().code == "ACCOUNT_QUOTA");
        quota_detail = safe_msg;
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
        if (it->kind == ChatDisplayItem::Kind::User || it->kind == ChatDisplayItem::Kind::TurnTrigger) break;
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
                  user_msg_admitted, quota_hit, quota_is_account, quota_detail = std::move(quota_detail)]() mutable {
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
        const bool acct = quota_is_account || (self->providers_ && self->providers_->routeUsesAccountBilling(turn_provider));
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


}  // namespace dsh::ui
