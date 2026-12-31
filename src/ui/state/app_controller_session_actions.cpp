#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_export.h"
#include "compat/session_store.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/read_aloud_service.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/model/session_projector.h"
#include "ui/state/session_log_ops.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cwctype>
#include <fstream>

#ifdef _WIN32
#  include <malloc.h>
#endif

namespace dsh::ui {
namespace {

// 会话切换时自动取消进行中的语音录音，并通知朗读服务停止旧会话朗读
void stopVoiceAndReadAloudForSessionChange(plugin::PluginManager* mgr, std::string_view next_session_id) {
  if (!mgr) return;
  if (auto vsvc = mgr->services().get<plugin::VoiceInputService>(); vsvc && vsvc->isRecording()) {
    vsvc->cancelRecording();
  }
  if (auto rsvc = mgr->services().get<plugin::ReadAloudService>()) {
    rsvc->onSessionChanged(next_session_id);
  }
}

}  // namespace
void AppController::selectSession(const std::string& session_id) {
  // 点击当前已选中的会话时直接切回对话页，避免重复重放引起界面闪烁
  if (session_id == active_session_id_ && active_page_ == MainPage::Chat &&
      !loading_active_session_ && active_session_load_error_.empty()) {
    if (conversation_tab_ != ConversationTab::Chat) {
      conversation_tab_ = ConversationTab::Chat;
      offloadTrajectoryRowsAsync();
      notifyUiChanged();
    }
    return;
  }

  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end() && session_mgr_) {
    // 支持点击刚由当前运行期派生的子代理会话动态登记并打开只读记录
    if (auto hdr = session_mgr_->findKnownHeader(session_id)) {
      SessionListRow dyn;
      dyn.id = hdr->id;
      dyn.title = utf::utf8ToWide(hdr->id);
      dyn.cwd = hdr->cwd.value_or(utf::wideToUtf8(active_workspace_w_));
      dyn.agent_preset = hdr->agent_preset.value_or("");
      dyn.origin = hdr->origin.value_or(std::string{});
      dyn.parent_session_id = hdr->parent_session.value_or(std::string{});
      dyn.is_seeded = hdr->is_seeded;
      dyn.log_path = compat::generationLogPath(dsh_home_ / "sessions", hdr->cwd, hdr->id, 4);
      dyn.created_ms = hdr->created_at_ms;
      dyn.modified_ms = hdr->created_at_ms;
      // 动态打开的子会话没有侧栏标题：用共享 catalog 的 role/name，多级祖先面包屑才显示可读名称。
      if (const auto* ce = subagent_catalog_store_.findEntryByChild(session_id)) {
        if (!ce->label.empty()) dyn.title = ce->label;
        else if (!ce->name.empty()) dyn.title = ce->name;
      }
      sessions_.push_back(std::move(dyn));
      sessions_.back().running_subagents = subagent_catalog_store_.runningCount(session_id);
      bumpSidebarSearchRev();
      it = sessions_.end() - 1;
    }
  }
  if (it == sessions_.end()) return;

  // 已归档会话点击时拦截打开，提示用户先取消归档
  if (it->archived) {
    showSidebarToast(
        std::wstring(tr(L"已归档对话暂时无法查看，请取消归档后查看",
                        L"Archived sessions cannot be viewed until unarchived")),
        ToastTone::Warning);
    return;
  }

  // 切换到需读盘的会话时，先在同一后台任务释放大型闲置 Agent，降低新旧会话重叠峰值。
  ++navigation_intent_seq_;
  const auto leaving = active_session_id_ != session_id && !isSessionActivelyExecuting(active_session_id_)
                           ? active_session_id_ : std::string{};
  cacheCurrentSessionTailSnapshot();
  saveCurrentSessionDraft();
  // 离开运行中会话时关闭其增量前缀快径，后续切回直接走全量尾窗对齐，免去无效增量计算与二次重载
  if (!active_session_id_.empty() && active_session_id_ != session_id) {
    scheduleIdleSessionRelease(active_session_id_);
    if (auto prev_run = findRunState(active_session_id_)) {
      std::scoped_lock rlk(prev_run->mu);
      prev_run->use_incremental_tail = false;
    }
  }
  const bool prev_active_blank = isActiveSessionBlank();
  const bool next_active_blank = it->blank;
  setSessionUnread(it->id, false);
  it->failed = false;
  active_page_ = MainPage::Chat;
  conversation_tab_ = ConversationTab::Chat;
  session_panel_overlay_open_ = false;
  active_session_id_ = it->id;
  if (prev_active_blank || next_active_blank) {
    rebuildWorkspaceGroups(known_workspaces_);
  }
  stopVoiceAndReadAloudForSessionChange(plugin_mgr_.get(), active_session_id_);
  publishHostEvent("active_session_changed", buildActiveSessionJson());
  syncCuaPipWindow();
  if (reveal_session_id_ != active_session_id_) reveal_session_id_.clear();
  if (reveal_flash_session_id_ != active_session_id_) {
    reveal_flash_session_id_.clear();
    reveal_flash_start_ms_ = -1.0;
  }
  active_log_path_ = it->log_path;
  active_session_title_ = it->title;
  active_session_origin_ = it->origin;
  active_session_recorded_preset_ =
      it->agent_preset.empty() ? std::nullopt : std::optional<std::string>(it->agent_preset);
  // 打开未选定预设的历史会话（含导入对话）或聊天会话时自动启用聊天模式；显式关闭后不再触发。
  // 会话不记录 requestHeader，以“无预设 + 已有轮次 + 非子会话”近似上游的导入对话判定。
  if (!config_.chat_enabled.has_value() &&
      ((it->agent_preset.empty() && !it->blank && it->origin.empty()) || it->agent_preset == "chat")) {
    config_.chat_enabled = true;
    persistConfigAsync();
  }
  active_session_preset_id_ = it->agent_preset.empty() ? defaultAgentPreset() : it->agent_preset;
  // 加载未完成前保守置 false，待真实日志投影完成后再显露输入框模式选择器，消除切会话闪烁
  active_session_preset_selectable_ = false;
  active_side_conversation_ids_.clear();
  staged_permission_mode_.reset();
  staged_model_selection_.reset();
  if (auto mit = pending_session_model_overrides_.find(active_session_id_);
      mit != pending_session_model_overrides_.end()) {
    active_session_model_selection_ = mit->second;
  } else if (session_mgr_) {
    if (auto live = session_mgr_->findLiveSession(active_session_id_)) {
      auto lsel = live->options().selection;
      if (!lsel.provider.empty() && !lsel.model.empty()) active_session_model_selection_ = std::move(lsel);
      else active_session_model_selection_.reset();
    } else {
      active_session_model_selection_.reset();
    }
  } else {
    active_session_model_selection_.reset();
  }
  rebuildModelAndEffortOptions();
  if (auto pit = pending_session_permission_overrides_.find(active_session_id_);
      pit != pending_session_permission_overrides_.end()) {
    active_session_permission_mode_ = pit->second;
  } else if (session_mgr_) {
    if (auto live = session_mgr_->findLiveSession(active_session_id_)) {
      active_session_permission_mode_ = live->permissionPreset();
    } else {
      active_session_permission_mode_.clear();
    }
  } else {
    active_session_permission_mode_.clear();
  }
  restoreSessionDraft(active_session_id_);
  // 自动展开所属工作区及其在工作区树中的祖先目录（优先匹配实际包含当前会话的分组）
  std::string ws_key;
  for (const auto& g : workspace_groups_) {
    const bool has_cur = std::any_of(g.session_indices.begin(), g.session_indices.end(),
                                     [&](size_t idx) { return sessions_[idx].id == active_session_id_; });
    if (has_cur) {
      ws_key = g.key;
      break;
    }
  }
  if (ws_key.empty()) {
    ws_key = it->cwd.empty() ? "__ungrouped__" : normalizeWorkspacePathKey(it->cwd);
  }
  bool expanded_changed = false;
  std::string cur_key = ws_key;
  while (!cur_key.empty()) {
    std::string next_parent;
    for (auto& g : workspace_groups_) {
      if (g.key == cur_key) {
        if (!g.expanded) {
          g.expanded = true;
          config_.workspace_expanded[g.key] = true;
          expanded_changed = true;
        }
        next_parent = g.parent_key;
        break;
      }
    }
    cur_key = next_parent;
  }
  if (expanded_changed) persistConfigAsync();
  const std::wstring next_ws_w = !it->cwd.empty() ? utf::utf8ToWide(it->cwd) : active_workspace_w_;
  dock_state_.switchSession(active_session_id_, next_ws_w);
  staged_preset_id_.reset();
  staged_preset_introduce_ = false;
  staged_team_mode_.reset();
  pending_team_disable_session_id_.reset();
  active_team_projection_ = {};
  auto owned_session_ws = workspace_registry_ ? workspace_registry_->resolveBySession(active_session_id_) : std::nullopt;
  active_workspace_id_ = owned_session_ws ? owned_session_ws->id : std::string{};
  if (!it->cwd.empty()) {
    const std::string prev_ws_key = normalizeWorkspacePathKey(utf::wideToUtf8(active_workspace_w_));
    const std::string next_ws_key = normalizeWorkspacePathKey(it->cwd);
    active_workspace_w_ = utf::utf8ToWide(it->cwd);
    resolveActiveWorld();
    if (prev_ws_key != next_ws_key) {
      refreshWorkspaceFiles();
    }
  } else {
    resolveActiveWorld();
  }
  if (world_) {
    for (const auto& rpath : dock_state_.takePendingAsyncRestoreFiles()) {
      const auto* ft = dock_state_.findOpenFile(rpath);
      if (!ft) continue;
      if (ft->is_remote && !world_->isRemote()) continue;
      reloadOpenFileInDock(rpath);
    }
  }
  session_stats_ = {};
  context_meter_ = {};
  active_turn_start_ms_ = 0;
  active_continuable_error_seq_ = 0;
  queued_prompts_.clear();
  auto target_run = findRunState(session_id);
  if (target_run) {
    std::scoped_lock rlk(target_run->mu);
    target_run->use_incremental_tail = false;
  }
  auto live = findLiveAgentFor(session_id);
  if (auto pit = pending_session_plan_overrides_.find(session_id);
      pit != pending_session_plan_overrides_.end()) {
    plan_mode_ = pit->second && isPlanModeAllowed();
  } else if (live) {
    plan_mode_ = live->planMode() && isPlanModeAllowed();
  } else {
    plan_mode_ = false;
  }
  queued_prompts_ = snapshotSessionInbox(session_id);
  if (!isPlanModeAllowed()) plan_mode_ = false;
  last_esc_stop_ms_ = 0;  // 切换会话时重置双击 Esc 停止计时
  streaming_text_.clear();
  streaming_reasoning_.clear();
  viewport_stream_epoch_ = 0;
  viewport_synced_text_bytes_ = 0;
  viewport_synced_reasoning_bytes_ = 0;
  live_reasoning_open_ = false;
  active_session_load_error_.clear();
  clearFocusedChatNode();
  loading_active_session_ = true;
  session_load_skeleton_visible_ = false;
  active_history_window_turns_ = kDefaultHistoryWindowTurns;
  active_unloaded_turn_count_ = 0;
  active_loaded_from_turn_ = 1;
  loading_older_turns_ = false;
  refreshSubagentLineageAsync(session_id);

  const uint64_t load_epoch = nextProjectionEpoch();
  applied_projection_epoch_ = load_epoch;
  bindLiveBackgroundSessionIfActive(session_id);
  if (session_mgr_) {
    // 异步在后台线程池执行闲置淘汰，避免 UI 主线程同步析构大实例或调用 _heapmin()
    pool_.post([mgr = session_mgr_]() { mgr->evictIdleSessions(); });
  }

  const auto path = it->log_path;
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  const bool live_now = isSessionActivelyExecuting(session_id);

  // 预分配 ID 的全新会话尚未完成磁盘建档时直接渲染内存首轮提问气泡，避免秒切回误报文件不存在
  if (target_run) {
    std::wstring init_prompt;
    std::vector<std::wstring> init_atts;
    int64_t init_start_ms = 0;
    {
      std::scoped_lock rlk(target_run->mu);
      if (target_run->running && !target_run->pending_initial_prompt.empty()) {
        init_prompt = target_run->pending_initial_prompt;
        init_atts = target_run->pending_initial_attachments;
        init_start_ms = target_run->started_at_ms;
      }
    }
    std::error_code ec;
    if (!init_prompt.empty() && (path.empty() || !std::filesystem::exists(compat::toNativeLongPath(path), ec))) {
      offloadActiveSessionBuffersAsync();
      loading_active_session_ = false;
      session_load_skeleton_visible_ = false;
      last_switch_was_instant_ = true;
      active_turn_start_ms_ = init_start_ms > 0 ? init_start_ms : nowEpochMs();
      ChatDisplayItem user_item;
      user_item.stable_id = static_cast<uint64_t>(active_turn_start_ms_);
      user_item.turn = 1;
      user_item.kind = ChatDisplayItem::Kind::User;
      user_item.title = std::wstring(tr(L"用户", L"User"));
      user_item.body = init_prompt;
      for (const auto& p : init_atts) {
        UserAttachmentItem ua;
        const std::filesystem::path fp(p);
        ua.type = isSupportedVisionImagePath(p) ? UserAttachmentItem::Type::Image : UserAttachmentItem::Type::File;
        ua.file_name = fp.filename().wstring();
        if (ua.type == UserAttachmentItem::Type::Image) {
          fillImageDimensionsFromPath(fp, ua.image_width, ua.image_height);
        }
        user_item.attachments.push_back(std::move(ua));
      }
      active_items_.push_back(std::move(user_item));
      TurnNavItem nav;
      nav.turn = 1;
      nav.prompt = utf::utf8ToWide(collapsePreviewUtf8(utf::wideToUtf8(init_prompt), 50));
      nav.anchor_item_index = 0;
      nav.loaded = true;
      active_turn_nav_.push_back(std::move(nav));
      ++session_switch_seq_;
      ++chat_view_generation_;
      syncActiveViewportFromRun(target_run);
      notifyUiChanged();
      return;
    }
  }

  // 热缓存命中快径：非运行中会话且磁盘 size/mtime 与展示偏好均未变时，毫秒级同步切换上屏
  if (!live_now) {
    if (auto cached = lookupCachedTailView(session_id, path)) {
      offloadActiveSessionBuffersAsync();
      loading_active_session_ = false;
      session_load_skeleton_visible_ = false;
      last_switch_was_instant_ = true;
      active_session_index_ = std::move(cached->index);
      const std::wstring extracted_title = cached->view.title;
      if (!extracted_title.empty() && extracted_title != L"Untitled Session" && extracted_title != L"新会话") {
        active_session_title_ = extracted_title;
      }
      ++session_switch_seq_;
      applyProjectedSessionView(std::move(cached->view), load_epoch);
      notifyUiChanged();
      return;
    }
  }

  last_switch_was_instant_ = false;
  active_session_index_.reset();
  // 仅当旧会话本身极其庞大时立即异步卸载，避免切会话期两份超大视图双峰叠堆；普通会话保留 140ms 防闪烁
  if (active_items_.size() > 1500) {
    offloadActiveSessionBuffersAsync();
    ++chat_view_generation_;
  }
  notifyUiChanged();

  auto self = shared_from_this();

  // 延迟 140ms 阈值：普通会话在阈值内完成加载时不闪出骨架屏；超大历史加载超时后再卸载旧内容并平滑淡入骨架屏
  el::postDelayed(0.140, [self, sid = session_id, load_epoch]() {
    if (!self->ui_alive_->load(std::memory_order_acquire)) return;
    if (!self->loading_active_session_ || self->active_session_id_ != sid ||
        self->projection_epoch_.load(std::memory_order_acquire) != load_epoch) {
      return;
    }
    self->offloadActiveSessionBuffersAsync();
    ++self->chat_view_generation_;
    self->session_load_skeleton_visible_ = true;
    self->notifyUiChanged();
  });

  const int initial_window = active_history_window_turns_;
  const auto load_t0 = std::chrono::steady_clock::now();
  pool_.post([self, path, sid = session_id, ws_utf8, live_now, load_epoch, initial_window, load_t0, leaving]() mutable {
    if (!leaving.empty() && self->session_mgr_ && self->projection_epoch_.load() == load_epoch)
      self->session_mgr_->releaseLargeIdleSession(leaving);
    auto res = self->projectSessionLogFileIndexed(path, sid, ws_utf8, live_now, load_epoch, false, initial_window);
    if (!res) {
      if (res.error().code == "SESSION_LOAD_SUPERSEDED") return;
      const auto msg = utf::utf8ToWide("加载失败 [" + res.error().code + "]: " + res.error().message);
      self->postUi([self, sid, load_epoch, msg]() {
        if (self->active_session_id_ == sid &&
            self->projection_epoch_.load(std::memory_order_acquire) == load_epoch) {
          self->offloadActiveSessionBuffersAsync();
          self->loading_active_session_ = false;
          self->session_load_skeleton_visible_ = false;
          self->active_session_load_error_ = msg;
          ++self->session_switch_seq_;
          ++self->chat_view_generation_;
        }
        self->showSidebarToast(msg, ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }

    auto loaded = std::move(res.value());
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_t0).count();

    self->postUi([self, sid, load_epoch, elapsed_ms, loaded = std::move(loaded)]() mutable {
      if (self->active_session_id_ != sid ||
          self->projection_epoch_.load(std::memory_order_acquire) != load_epoch) {
        return;
      }
      self->offloadActiveSessionBuffersAsync();
      self->loading_active_session_ = false;
      self->session_load_skeleton_visible_ = false;
      self->last_switch_was_instant_ = (elapsed_ms < 60.0);
      self->active_session_index_ = std::move(loaded.index);
      const std::wstring extracted_title = loaded.view.title;
      if (!extracted_title.empty() && extracted_title != L"Untitled Session" && extracted_title != L"新会话") {
        self->active_session_title_ = extracted_title;
      }
      ++self->session_switch_seq_;
      self->applyProjectedSessionView(std::move(loaded.view), load_epoch);
      // 节流温裁剪冷文本布局与高亮缓存（每 4 次冷切执行一次），避免来回切会话频繁清空热缓存
      if ((++self->session_switch_trim_counter_ % 4u) == 0u) {
        el::trimWindowCaches(false);
      }
      if (auto live_run = self->findRunState(sid)) {
        bool still_running = false;
        {
          std::scoped_lock rlk(live_run->mu);
          still_running = live_run->running;
        }
        if (still_running) {
          self->syncActiveViewportFromRun(live_run);
        }
      }
      bool blank_state_changed = false;
      const bool detected_blank = (self->active_turn_count_ == 0 && !self->isSessionRunningLive(sid));
      for (auto& r : self->sessions_) {
        if (r.id == sid) {
          if (!extracted_title.empty() && extracted_title != L"Untitled Session" && extracted_title != L"新会话") {
            if (r.title != extracted_title) self->bumpSidebarSearchRev();
            r.title = extracted_title;
            r.title_hydrated = true;
          }
          if (r.blank != detected_blank) {
            r.blank = detected_blank;
            if (r.blank && r.unread) self->setSessionUnread(r.id, false);
            self->bumpSidebarSearchRev();
            blank_state_changed = true;
          }
          break;
        }
      }
      if (blank_state_changed) {
        self->rebuildWorkspaceGroups(self->known_workspaces_);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::createNewSession() {
  // 新会话目录取活跃工作区默认环境主目录，不继承当前会话的 worktree/历史 cwd；修改环境只影响之后新建的草稿。
  if (!active_workspace_id_.empty() && workspace_registry_ && workspace_registry_->isOpen()) {
    auto snap = workspace_registry_->snapshot();
    if (auto wit = snap->workspaces.find(active_workspace_id_); wit != snap->workspaces.end()) {
      if (auto env = workspace_registry_->environment(wit->second.default_environment_id); env) {
        const std::string main = mainDirectoryOf(*env);
        if (!main.empty()) active_workspace_w_ = utf::utf8ToWide(main);
      }
    }
  }
  scheduleIdleSessionRelease(active_session_id_);
  ++navigation_intent_seq_;
  cacheCurrentSessionTailSnapshot();
  saveCurrentSessionDraft();
  if (!active_session_id_.empty()) {
    if (auto prev_run = findRunState(active_session_id_)) {
      std::scoped_lock rlk(prev_run->mu);
      prev_run->use_incremental_tail = false;
    }
  }
  const bool prev_active_blank = isActiveSessionBlank();
  active_page_ = MainPage::Chat;
  conversation_tab_ = ConversationTab::Chat;
  active_session_id_.clear();
  if (prev_active_blank) {
    rebuildWorkspaceGroups(known_workspaces_);
  }
  stopVoiceAndReadAloudForSessionChange(plugin_mgr_.get(), active_session_id_);
  publishHostEvent("active_session_changed", buildActiveSessionJson());
  syncCuaPipWindow();
  active_session_index_.reset();
  active_plugin_records_.clear();
  active_feedback_by_msg_id_.clear();
  active_compaction_shadows_.clear();
  active_max_human_turn_ = 0;
  last_switch_was_instant_ = true;
  reveal_session_id_.clear();
  reveal_flash_session_id_.clear();
  reveal_flash_start_ms_ = -1.0;
  active_log_path_.clear();
  send_error_notices_.erase(std::string{});
  restoreSessionDraft({});
  plan_mode_ = false;
  ++session_switch_seq_;
  dock_state_.resetToNewDraftSession();
  staged_preset_id_.reset();
  staged_preset_introduce_ = false;
  staged_team_mode_.reset();
  staged_permission_mode_.reset();
  staged_model_selection_.reset();
  active_session_model_selection_.reset();
  active_session_permission_mode_.clear();
  rebuildModelAndEffortOptions();
  pending_team_disable_session_id_.reset();
  active_session_origin_.clear();
  active_session_recorded_preset_.reset();
  active_session_preset_selectable_ = true;
  active_side_conversation_ids_.clear();
  active_session_preset_id_ = defaultAgentPreset();
  resolveActiveWorld();
  if (session_mgr_) {
    // 异步在后台线程池执行闲置淘汰，避免 UI 主线程同步析构大实例或调用 _heapmin()
    pool_.post([mgr = session_mgr_]() { mgr->evictIdleSessions(); });
  }
  offloadActiveSessionBuffersAsync();
  queued_prompts_.clear();
  active_turn_start_ms_ = 0;
  active_continuable_error_seq_ = 0;
  applied_projection_epoch_ = nextProjectionEpoch();
  clearFocusedChatNode();
  active_subagent_lineage_ = SubagentLineageView{};
  active_team_projection_ = {};
  active_team_projection_.enabled = defaultTeamModeEnabled();
  el::trimWindowCaches(false);
  ++chat_view_generation_;
  active_turn_count_ = 0;
  active_step_count_ = 0;
  active_history_window_turns_ = kDefaultHistoryWindowTurns;
  active_unloaded_turn_count_ = 0;
  active_loaded_from_turn_ = 1;
  loading_older_turns_ = false;
  total_session_tokens_ = 0;
  cache_hit_percent_ = 0;
  session_duration_ms_ = 0;
  streaming_text_.clear();
  streaming_reasoning_.clear();
  viewport_stream_epoch_ = 0;
  viewport_synced_text_bytes_ = 0;
  viewport_synced_reasoning_bytes_ = 0;
  loading_active_session_ = false;
  session_load_skeleton_visible_ = false;
  last_esc_stop_ms_ = 0;  // 新建会话时重置双击 Esc 停止计时
  last_turn_stats_ = {};
  session_stats_ = {};
  context_meter_ = {};
  dock_focused_ = false;
  const auto cur_sel = activeModelSelection();
  if (auto mdef = providers_->findModelDefinition(cur_sel.provider, cur_sel.model)) {
    if (mdef->context_window > 0) context_meter_.context_window = mdef->context_window;
  }
  active_session_title_ = L"新会话";
  notifyUiChanged();
}

void AppController::createNewSessionInWorkspace(const std::string& workspace_path) {
  auto resolved = resolveWorkspaceRef(workspace_path);
  if (resolved) { createNewSessionInWorkspaceById(resolved.value()); return; }
  showSidebarToast(std::wstring(tr(L"工作区引用不存在或不唯一，保留未分组", L"Workspace reference is missing or ambiguous; left ungrouped")), ToastTone::Warning);
  createNewSession();
}

Result<void> AppController::createSessionInWorkspaceChecked(const std::string& workspace_ref) {
  auto resolved = resolveWorkspaceRef(workspace_ref);
  if (!resolved) return resolved.error();
  createNewSessionInWorkspaceById(resolved.value());
  return Result<void>::success();
}

void AppController::createNewSessionInWorkspaceById(const std::string& workspace_id) {
  auto snap = workspace_registry_ ? workspace_registry_->snapshot() : nullptr;
  if (!snap || !snap->workspaces.contains(workspace_id)) { createNewSession(); return; }
  auto env = workspace_registry_->environment(snap->workspaces.at(workspace_id).default_environment_id);
  const std::string main = env ? mainDirectoryOf(*env) : std::string{};
  active_workspace_id_ = workspace_id;
  if (!main.empty()) {
    active_workspace_w_ = utf::utf8ToWide(main);
    setWorkspaceGroupExpanded(workspace_id, true);
    setWorkspaceGroupExpanded(normalizeWorkspacePathKey(main), true);
    resolveActiveWorld();
    refreshWorkspaceFiles();
  }
  createNewSession();
}

bool AppController::canForkSession(const SessionListRow& row) const noexcept {
  if (update_install_locked_ || row.id.empty()) return false;
  if (row.id == active_session_id_ && (isActiveSessionBlank() || active_log_path_.empty())) return false;
  return !row.blank && !row.archived && !row.log_path.empty();
}

bool AppController::canForkSession(std::string_view session_id) const noexcept {
  if (update_install_locked_ || session_id.empty()) return false;
  if (session_id == active_session_id_) {
    if (isActiveSessionBlank() || active_log_path_.empty()) return false;
  }
  for (const auto& r : sessions_) {
    if (r.id == session_id) {
      return !r.blank && !r.archived && !r.log_path.empty();
    }
  }
  const auto& archived = workspace_snapshot_.archived_session_ids;
  if (std::find(archived.begin(), archived.end(), session_id) != archived.end()) return false;
  if (session_id == active_session_id_) return !active_log_path_.empty();
  return session_mgr_ && session_mgr_->findKnownLogPath(session_id).has_value();
}

std::optional<AppController::ForkSourceInfo> AppController::resolveForkSource(
    const std::string& session_id) const {
  if (session_id.empty()) return std::nullopt;
  for (const auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.log_path.empty()) return std::nullopt;
      const std::wstring title =
          (session_id == active_session_id_ && !active_session_title_.empty()) ? active_session_title_ : r.title;
      return ForkSourceInfo{r.id, r.log_path, title};
    }
  }
  if (session_id == active_session_id_ && !active_log_path_.empty()) {
    return ForkSourceInfo{active_session_id_, active_log_path_, active_session_title_};
  }
  if (session_mgr_) {
    if (auto lp = session_mgr_->findKnownLogPath(session_id); lp.has_value()) {
      return ForkSourceInfo{session_id, *lp, {}};
    }
  }
  return std::nullopt;
}

std::unordered_set<std::wstring> AppController::collectTakenSessionTitles() const {
  std::unordered_set<std::wstring> taken;
  taken.reserve(sessions_.size() + 2);
  for (const auto& r : sessions_) {
    if (!r.archived && !compat::isHiddenChildOrigin(r.origin) && !r.title.empty()) {
      taken.insert(r.title);
    }
  }
  if (!active_session_title_.empty()) {
    taken.insert(active_session_title_);
  }
  return taken;
}

void AppController::syncForkedSessionSummary(const SessionListRow& row) const {
  if (!session_mgr_) return;
  compat::SessionSummary sum;
  sum.header.version = compat::kSessionFormatVersion;
  sum.header.id = row.id;
  sum.header.created_at_ms = row.created_ms;
  if (!row.cwd.empty()) sum.header.cwd = row.cwd;
  if (!row.agent_preset.empty()) sum.header.agent_preset = row.agent_preset;
  if (!row.parent_session_id.empty()) sum.header.parent_session = row.parent_session_id;
  if (!row.origin.empty()) sum.header.origin = row.origin;
  sum.header.is_seeded = row.is_seeded;
  sum.log_path = row.log_path;
  sum.physical_version = compat::kSessionFormatVersion;
  sum.modified_ms = row.modified_ms;
  sum.title = utf::wideToUtf8(row.title);
  session_mgr_->upsertSummary(std::move(sum));
}

void AppController::forkActiveSession() {
  if (!active_session_id_.empty()) forkSessionById(active_session_id_);
}

void AppController::forkSessionById(const std::string& session_id) {
  if (!canForkSession(session_id)) return;
  auto src = resolveForkSource(session_id);
  if (!src.has_value()) return;
  forkSessionFromLog(std::move(*src), ForkCutMode::LatestCompletedTurn, 0);
}

void AppController::forkSessionAtSeq(uint64_t end_seq) {
  forkSessionAtSeqFor(active_session_id_, end_seq);
}

// 按指定会话与轮末 end_seq 精确截断创建新分支会话
void AppController::forkSessionAtSeqFor(const std::string& session_id, uint64_t end_seq) {
  if (!canForkSession(session_id)) {
    showSidebarToast(std::wstring(tr(L"当前会话尚无已完成轮次可分支", L"No completed turn available to branch from")),
                     ToastTone::Neutral);
    return;
  }
  auto src = resolveForkSource(session_id);
  if (!src.has_value()) {
    showSidebarToast(std::wstring(tr(L"当前会话尚无已完成轮次可分支", L"No completed turn available to branch from")),
                     ToastTone::Neutral);
    return;
  }
  forkSessionFromLog(std::move(*src), ForkCutMode::ExactSeq, end_seq);
}

void AppController::syncLiveParentBeforeFork(ForkSessionDiskRequest& req) const {
  if (!session_mgr_ || req.parent_id.empty()) return;
  auto live = session_mgr_->findLiveSession(req.parent_id);
  if (!live) return;
  // 通过活跃 AgentLoop 的 write_mu_ 同步等待已接受写入完成刷盘，并锁定一致的前缀上界与当前日志代际路径
  req.max_persisted_count = live->nextSeq();
  if (const auto& lp = live->logPath(); !lp.empty()) {
    req.src_log_path = lp;
  }
}

void AppController::forkSessionFromLog(ForkSourceInfo src, ForkCutMode cut_mode, uint64_t target_seq) {
  bool expected = false;
  if (!fork_in_flight_->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
  // RAII 单飞守卫：无论后台成功、报错、抛异常还是提前销毁，析构时必然复位 fork_in_flight_
  auto in_flight_guard = std::shared_ptr<void>(nullptr, [flag = fork_in_flight_](void*) {
    flag->store(false, std::memory_order_release);
  });

  ForkSessionDiskRequest req;
  req.parent_id = src.id;
  req.src_log_path = std::move(src.log_path);
  req.base_title = std::move(src.base_title);
  req.cut_mode = cut_mode;
  req.target_seq = target_seq;
  req.taken_titles = collectTakenSessionTitles();

  const uint64_t origin_nav_seq = navigation_intent_seq_;
  const MainPage origin_page = active_page_;

  auto self = shared_from_this();
  pool_.post([self,
              req = std::move(req),
              origin_nav_seq,
              origin_page,
              in_flight_guard = std::move(in_flight_guard)]() mutable {
    req.english = self->liveProjectionPrefs().english;
    self->syncLiveParentBeforeFork(req);
    auto res = createForkedSessionOnDisk(*self->session_store_, req);
    if (!res) {
      const bool direct_msg =
          (res.error().code == "EMPTY_SOURCE_SESSION" || res.error().code == "NO_COMPLETED_TURN" ||
           res.error().code == "FORK_TARGET_NOT_FOUND");
      const std::string err_utf8 =
          direct_msg ? res.error().message
                     : ((req.english ? "Failed to branch conversation: " : "分叉会话失败: ") + res.error().message);
      const auto err = utf::utf8ToWide(err_utf8);
      self->postUi([self, err, in_flight_guard = std::move(in_flight_guard)]() mutable {
        in_flight_guard.reset();
        self->showSidebarToast(err, ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }

    // 分叉落盘后即时同步元数据至 SessionManager 索引，免去后续冷查定位
    self->syncForkedSessionSummary(res.value().row);

    self->postUi([self,
                  parent_id = std::move(req.parent_id),
                  origin_nav_seq,
                  origin_page,
                  forked = std::move(res.value()),
                  in_flight_guard = std::move(in_flight_guard)]() mutable {
      in_flight_guard.reset();
      const std::string forked_id = forked.row.id;
      const std::string forked_cwd = forked.row.cwd;
      const std::wstring forked_title = forked.row.title;
      // 若源会话为隐藏子会话（subagent / side），沿父链追溯到可见根会话，确保分支归属同一工作区并紧邻插入
      std::string anchor_parent_id = parent_id;
      for (int depth = 0; depth < 16 && !anchor_parent_id.empty(); ++depth) {
        auto pit = std::find_if(self->sessions_.begin(), self->sessions_.end(),
                                [&](const SessionListRow& r) { return r.id == anchor_parent_id; });
        if (pit == self->sessions_.end()) break;
        if (!compat::isHiddenChildOrigin(pit->origin)) break;
        if (pit->parent_session_id.empty()) break;
        anchor_parent_id = pit->parent_session_id;
      }
      const auto owner = self->workspace_registry_ ? self->workspace_registry_->resolveBySession(anchor_parent_id) : std::nullopt;
      const std::string attach_ws_id = owner ? owner->id : std::string{};
      self->upsertSessionRow(std::move(forked.row), true);
      if (!attach_ws_id.empty()) self->attachSessionToWorkspaceById(forked_id, attach_ws_id, anchor_parent_id);
      self->placeForkedSessionInManualOrders(forked_id, anchor_parent_id);
      self->workspace_initial_scan_done_ = true;
      self->rebuildWorkspaceGroups(self->known_workspaces_);

      // 仅当后台拷贝期间未发生任何新的同步导航切换时，统一委托 selectSession 切入新分支
      if (self->navigation_intent_seq_ == origin_nav_seq && self->active_page_ == origin_page) {
        self->selectSession(forked_id);
        self->showSidebarToast(
            std::wstring(self->tr(L"已在新对话中创建分支", L"Branched into a new conversation")),
            ToastTone::Success);
      } else {
        const std::wstring tip =
            self->isEnglish()
                ? (L"Branched conversation created: " + forked_title)
                : (L"已创建分支会话「" + forked_title + L"」");
        self->showSidebarToast(tip, ToastTone::Success);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::inspectToolCallInTrajectory(const std::string& call_id, uint64_t fallback_seq) {
  focused_trajectory_call_id_ = call_id;
  focused_trajectory_seq_ = fallback_seq;
  ++trajectory_focus_rev_;
  conversation_tab_ = ConversationTab::Trajectory;
  loadActiveTrajectoryAsync();
  notifyUiChanged();
}

void AppController::openCompactionInDock(const ChatDisplayItem& item) {
  CompactionPreviewTab tab;
  // 按会话前缀隔离压缩摘要页签键，防止跨会话 seq 冲突互相覆盖
  tab.tab_key = utf::utf8ToWide(active_session_id_) + L":compact-" + std::to_wstring(item.seq);
  tab.title = item.title;
  tab.summary_markdown = utf::utf8ToWide(item.compaction_summary_utf8);
  tab.shadowed_event_count = item.shadowed_event_count;
  tab.shadowed_tokens = item.shadowed_tokens;
  tab.manual = item.manual_compaction;

  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openCompactionPreviewTab(std::move(tab));
  notifyUiChanged();
}

void AppController::openPlanInDock(std::wstring title, std::wstring markdown) {
  CompactionPreviewTab tab;
  tab.tab_key = utf::utf8ToWide(active_session_id_) + L":plan-preview";
  tab.title = title.empty() ? std::wstring(tr(L"实施方案", L"Implementation Plan")) : std::move(title);
  tab.summary_markdown = std::move(markdown);
  tab.manual = false;

  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openCompactionPreviewTab(std::move(tab));
  notifyUiChanged();
}

void AppController::openSkillInDock(std::wstring_view skill_name) {
  if (skill_name.empty()) return;
  const std::string target = utf::wideToUtf8(skill_name);
  std::optional<std::filesystem::path> ws_opt;
  if (!active_workspace_w_.empty() && active_workspace_w_.find(L"://") == std::wstring::npos) {
    std::error_code ec;
    std::filesystem::path wp(active_workspace_w_);
    if (std::filesystem::exists(wp, ec)) ws_opt = std::move(wp);
  }
  for (const auto& sk : compat::discoverSkills(dsh_home_, ws_opt)) {
    if (sk.name == target && !sk.skill_md_path.empty()) {
      openWorkspaceFileInDock(sk.skill_md_path.wstring());
      return;
    }
  }
  showSidebarToast(std::wstring(tr(L"未找到技能定义文件：", L"Skill definition not found: ")) + std::wstring(skill_name),
                   ToastTone::Warning);
}

void AppController::openTurnDiffInDock(int turn, const std::vector<ChangedFileEntry>& files, size_t initial_idx) {
  if (files.empty()) return;
  TurnDiffReviewTab tab;
  // 按会话前缀隔离轮次变更审查页签键，防止跨会话 turn 号冲突
  tab.tab_key = utf::utf8ToWide(active_session_id_) + L":diff-turn-" + std::to_wstring(turn);
  tab.turn = turn;
  tab.selected_file_idx = std::min(initial_idx, files.size() - 1);
  tab.side_by_side = true;
  tab.files = files;

  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openTurnDiffReviewTab(std::move(tab));
  notifyUiChanged();
}

void AppController::selectTurnDiffFile(std::wstring_view content_id, size_t file_idx) {
  if (auto* mut = dock_state_.findTurnDiffReviewMut(content_id)) {
    if (file_idx < mut->files.size()) {
      mut->selected_file_idx = file_idx;
      notifyUiChanged();
    }
  }
}

void AppController::toggleTurnDiffSideBySide(std::wstring_view content_id) {
  if (auto* mut = dock_state_.findTurnDiffReviewMut(content_id)) {
    mut->side_by_side = !mut->side_by_side;
    notifyUiChanged();
  }
}

void AppController::toggleTurnDiffWordWrap(std::wstring_view content_id) {
  if (auto* mut = dock_state_.findTurnDiffReviewMut(content_id)) {
    mut->word_wrap = !mut->word_wrap;
    notifyUiChanged();
  }
}

std::wstring AppController::renameModalTargetTitle() const {
  if (!rename_target_session_id_.empty()) {
    for (const auto& r : sessions_) {
      if (r.id == rename_target_session_id_) return r.title.empty() ? active_session_title_ : r.title;
    }
  }
  return active_session_title_;
}

void AppController::setRenameModalOpen(bool open) {
  if (open && rename_target_session_id_.empty()) {
    rename_target_session_id_ = active_session_id_;
  } else if (!open) {
    rename_target_session_id_.clear();
  }
  rename_modal_open_ = open;
  notifyUiChanged();
}

void AppController::openRenameForSession(const std::string& session_id) {
  for (const auto& r : sessions_) {
    if (r.id == session_id && r.blank) return;
  }
  rename_target_session_id_ = session_id;
  rename_modal_open_ = true;
  notifyUiChanged();
}

void AppController::renameSessionDirect(const std::string& session_id, std::wstring new_title) {
  if (session_id.empty() || new_title.empty()) return;
  if (session_id == active_session_id_) {
    active_session_title_ = new_title;
  }
  std::filesystem::path log_path;
  for (auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.blank) return;
      r.title = new_title;
      r.title_hydrated = true;
      log_path = r.log_path;
      bumpSidebarSearchRev();
      break;
    }
  }
  const std::string title_utf8 = utf::wideToUtf8(new_title);
  auto self = shared_from_this();
  pool_.submit([self, session_id, title_utf8, log_path]() {
    (void)self->workspace_store_->updateCachedSessionTitle(session_id, title_utf8);
    std::shared_ptr<agent::AgentLoop> live = self->findLiveAgentFor(session_id);
    if (live) {
      (void)live->updateSessionTitle(title_utf8, "user");
      return;
    }
    if (!log_path.empty()) {
      auto wh = self->session_store_->openForWrite(log_path);
      if (wh) {
        compat::SessionEvent tev;
        tev.seq = wh.value().nextSeq();
        tev.time_ms = nowEpochMs();
        tev.type = "session/title";
        tev.data = {{"title", title_utf8}, {"messageSeqs", nlohmann::json::array()}, {"source", {{"kind", "user"}}}};
        (void)wh.value().appendEvents({std::move(tev)});
        wh.value().close();
      }
    }
  });
  showSidebarToast(std::wstring(tr(L"会话标题已更新", L"Session renamed")), ToastTone::Success);
  notifyUiChanged();
}

void AppController::renameActiveSession(std::wstring new_title) {
  const std::string target_id = rename_target_session_id_.empty() ? active_session_id_ : rename_target_session_id_;
  rename_target_session_id_.clear();
  rename_modal_open_ = false;
  if (target_id.empty() || new_title.empty()) {
    notifyUiChanged();
    return;
  }
  renameSessionDirect(target_id, std::move(new_title));
}

bool AppController::canRetryLastTurn() const noexcept {
  if (isAgentRunning() || loading_active_session_ || active_session_id_.empty() ||
      active_log_path_.empty() || active_continuable_error_seq_ == 0 ||
      !queued_prompts_.empty() || hasLaterTurns()) {
    return false;
  }
  if (compat::isHiddenChildOrigin(active_session_origin_) || active_session_origin_ == "subagent") {
    return false;
  }
  return true;
}

void AppController::retryLastTurn() {
  if (!canRetryLastTurn()) return;
  dispatchContinuationTurn();
}

bool AppController::canResumeQueuedTurn() const noexcept {
  if (update_install_locked_ || isAgentRunning() || loading_active_session_ ||
      active_session_id_.empty()) {
    return false;
  }
  if (compat::isHiddenChildOrigin(active_session_origin_) || active_session_origin_ == "subagent") {
    return false;
  }
  if (hasNextTurnQueue()) return true;
  for (const auto& q : queued_prompts_) {
    if (q.steering) return true;
  }
  if (auto ag = findLiveAgentFor(active_session_id_)) {
    return ag->hasPendingTurnWork();
  }
  return false;
}

void AppController::resumeQueuedTurn() {
  if (!canResumeQueuedTurn() || !turn_pump_) return;
  auto resumed = turn_pump_->resumeQueue(active_session_id_);
  if (!resumed) {
    if (resumed.error().code != "session/queue-empty") {
      showSidebarToast(std::wstring(tr(L"无法恢复排队消息：", L"Could not resume queued messages: ")) +
                           utf::utf8ToWide(resumed.error().message),
                       ToastTone::Warning);
    }
    notifyUiChanged();
    return;
  }
  notifyUiChanged();
}


}  // namespace dsh::ui
