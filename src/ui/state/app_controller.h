#pragma once

#include "account/deepseek_account.h"
#include "agent/multi/schedule_service.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"
#include "base/utf.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/ssh_host_store.h"
#include "compat/storage_json.h"
#include "el/ui.h"
#include "exec/ssh/ssh_session_pool.h"
#include "llm/provider.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/cua_service.h"
#include "plugin/services/session_auto_resume_service.h"
#include "ui/model/session_activity_hub.h"
#include "ui/model/session_projector.h"
#include "ui/model/stats_projector.h"
#include "ui/model/subagent_catalog_store.h"
#include "ui/model/view_types.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/state/account_controller.h"
#include "ui/state/dock_workbench_state.h"
#include "ui/state/interaction_gate.h"
#include "ui/theme/i18n_catalog.h"
#include "update/update_coordinator.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace dsh::compat {
class AttachmentStore;
class SessionStore;
}  // namespace dsh::compat

namespace dsh::exec {
class WorldRegistry;
}  // namespace dsh::exec

namespace dsh::agent {
class AgentLoop;
class ScheduleService;
class SessionManager;
class SessionTurnPump;
class SlashCommandRegistry;
class ToolRegistry;
}  // namespace dsh::agent

namespace dsh::ui {

class ConnectorsController;
class CuaPipController;
class MarkdownImageCache;
struct ScheduleDraftStore;
struct ForkSessionDiskRequest;
enum class ForkCutMode : uint8_t;

// SSH 连接诊断日志条目（仅展示在连接弹窗中，不落盘会话日志，不发送给模型）
struct SshModalLogLine {
  exec::ssh::SshProgressLogLevel level = exec::ssh::SshProgressLogLevel::Info;
  std::wstring text;
};

// SSH 远程工作区弹窗聚合状态（统一收口连接阶段、取消令牌、诊断日志与目录项生命周期）
struct SshWorkspaceModalState {
  bool open = false;
  std::string host_id;
  std::wstring current_dir = L"/";
  bool loading = false;
  bool connecting = false;
  bool show_progress = false;
  bool progress_delay_elapsed = false;
  exec::ssh::SshConnectStage stage = exec::ssh::SshConnectStage::Resolve;
  std::wstring error;
  std::wstring error_code;
  std::deque<SshModalLogLine> logs;
  uint64_t log_seq = 0;
  std::shared_ptr<std::stop_source> stop;
  std::vector<SshRemoteDirEntryView> entries;
  uint64_t req_gen = 0;

  void cancelStop() {
    if (stop) {
      stop->request_stop();
      stop.reset();
    }
  }

  void resetAttempt() {
    loading = false;
    connecting = false;
    show_progress = false;
    progress_delay_elapsed = false;
    stage = exec::ssh::SshConnectStage::Resolve;
    error.clear();
    error_code.clear();
    logs.clear();
    log_seq = 0;
    entries.clear();
  }
};

// DSH-N 原生桌面顶层应用协调器（会话路由、Agent 执行调度与跨模块状态协调）
class AppController : public std::enable_shared_from_this<AppController>,
                      public IUiHostBridge {
public:
  explicit AppController(std::optional<std::filesystem::path> override_home = std::nullopt);
  ~AppController() override;

  void bindWindow(el::WindowPostToken token);
  void bindAuxApp(el::App* app);
  // 绑定主窗口根级与流式对话局部响应槽位（使状态通知保留 Scope/MemoScope 局部重绘边界）
  void bindReactiveStates(el::State<uint64_t> ui_rev, el::State<uint64_t> chat_stream_rev);
  void observeChatStream() const;
  void applySystemPreferences(const el::Platform::SystemPreferences& prefs);
  void syncCuaPipWindow();
  void onCuaStateChanged() override;
  void startInitialLoad(std::string initial_session_id = {},
                        std::string initial_dock_schedule_id = {});
  void syncExternalSharedConfigIfNeeded();
  void shutdown();

  // ---- UI 线程只读状态 ----
  bool isDarkTheme() const noexcept override { return config_.dark_theme; }
  bool isEnglish() const noexcept override { return !config_.language.starts_with("zh"); }
  std::wstring_view tr(const wchar_t* zh, const wchar_t* en) const noexcept {
    return I18nCatalog::shared().translate(zh, en);
  }
  bool isSidebarOpen() const noexcept { return sidebar_open_; }
  bool isSidebarSearchOpen() const noexcept { return sidebar_search_open_; }
  bool isDockOpen() const noexcept { return dock_state_.isExpanded(); }
  bool isDockFullscreen() const noexcept { return dock_state_.isFullscreen(); }
  bool isDockVisibleOnCurrentPage() const noexcept {
    return active_page_ == MainPage::Chat && dock_state_.isExpanded();
  }
  bool hasDockFloatingPanes() const noexcept {
    return active_page_ == MainPage::Chat && dock_state_.hasFloatingPanes();
  }
  bool isDockFocused() const noexcept { return dock_focused_; }
  void setDockFocused(bool focused) noexcept { dock_focused_ = focused; }
  float sidebarWidth() const noexcept { return std::clamp(config_.sidebar_width, 264.f, 420.f); }
  float dockWidth() const noexcept { return config_.dock_width; }
  float resolveEffectiveDockWidth(float win_w, float sidebar_w) const noexcept {
    const float w = (win_w > 1.f) ? win_w : 1440.f;
    const float desired = (config_.dock_width > 1.f) ? config_.dock_width : (w * 0.45f);
    const float max_w = std::max(300.f, std::min(w * 0.70f, w - sidebar_w - 400.f));
    return std::clamp(desired, 300.f, max_w);
  }
  float chatContentWidth() const noexcept { return config_.chat_content_width; }
  bool isLoadingActiveSession() const noexcept { return loading_active_session_; }
  bool isSessionLoadSkeletonVisible() const noexcept {
    return loading_active_session_ && session_load_skeleton_visible_;
  }
  bool isSessionBlank() const noexcept {
    return active_session_id_.empty() && active_items_.empty() && !isAgentRunning() && !loading_active_session_ &&
           streaming_text_.wide().empty() && streaming_reasoning_.wide().empty();
  }
  struct SessionScrollMemory {
    float offset = 0.f;
    bool sticking = true;
  };
  void saveSessionScrollState(const std::string& session_id, float offset, bool sticking);
  std::optional<SessionScrollMemory> savedSessionScrollState(const std::string& session_id) const;
  bool isSettingsOpen() const noexcept { return settings_open_; }
  MainPage activePage() const noexcept { return active_page_; }
  ConversationTab activeConversationTab() const noexcept { return conversation_tab_; }
  SettingsSection activeSettingsSection() const noexcept { return settings_section_; }
  SessionFilterMode sessionFilterMode() const noexcept { return session_filter_mode_; }
  SessionGroupMode sessionGroupMode() const noexcept { return session_group_mode_; }
  SessionOrderMode sessionOrderMode() const noexcept { return session_order_mode_; }
  bool isSidebarSearching() const noexcept { return sidebar_searching_; }
  bool isSidebarSearchRemoteHasMore() const noexcept { return sidebar_search_remote_has_more_; }
  uint64_t sidebarSearchRev() const noexcept { return sidebar_search_rev_; }
  bool isActiveSessionBlank() const noexcept;
  const std::optional<SidebarToastNotice>& sidebarToast() const noexcept { return sidebar_toast_; }
  const SidebarActionModal& sidebarActionModal() const noexcept { return sidebar_action_modal_; }
  bool isSidebarPanelPinned(std::string_view panel_id, bool default_pinned = true) const noexcept;
  // 外部插件侧栏分组视图与持久化偏好（持久化于 dsh-native/config.json）
  std::string activePluginGroupModeId() const;
  void setPluginSidebarGroupMode(std::string full_mode_id);
  const std::string& sidebarGroupView() const noexcept { return config_.sidebar_group_view; }
  void setSidebarGroupView(std::string view);
  bool sidebarGroupNested() const noexcept { return config_.sidebar_group_nested; }
  void setSidebarGroupNested(bool nested);
  std::string sidebarGroupDrillId(std::string_view full_mode_id) const;
  void setSidebarGroupDrillId(std::string_view full_mode_id, std::string group_id);
  bool isSidebarGroupCollapsed(std::string_view full_mode_id, std::string_view group_id) const;
  void toggleSidebarGroupCollapsed(std::string_view full_mode_id, std::string_view group_id);
  void setSidebarGroupCollapsed(std::string_view full_mode_id, std::string_view group_id, bool collapsed);
  void setAllSidebarGroupsCollapsed(std::string_view full_mode_id,
                                    const std::vector<std::string>& group_ids,
                                    bool collapsed);
  bool isSessionRunningLive(const std::string& session_id) const noexcept;
  bool isSessionActivelyExecuting(const std::string& session_id) const noexcept;
  // 一次收集当前所有处于运行态的会话 ID 集合（仅扫运行表与 SessionManager，供侧栏按帧 O(1) 查询）
  std::unordered_set<std::string> collectLiveRunningSessionIds() const;
  bool isAgentRunning() const noexcept;
  bool isTailHolding() const noexcept;
  bool isLiveReasoningOpen() const noexcept { return live_reasoning_open_; }
  void setLiveReasoningOpen(bool open) { live_reasoning_open_ = open; notifyUiChanged(); }
  const std::wstring& activeSessionLoadError() const noexcept { return active_session_load_error_; }
  bool isPlanMode() const noexcept { return plan_mode_; }
  bool isPlanModeAllowed() const;
  bool isPlanModeAllowedForSession(std::string_view session_id) const;
  bool isPlanModeForSession(std::string_view session_id) const;
  bool isReadOnlySubagentSession(std::string_view session_id) const;
  std::wstring workspacePathForSession(std::string_view session_id) const;
  bool isLoadingSessions() const noexcept { return loading_sessions_; }

  const std::filesystem::path& dshHome() const noexcept { return dsh_home_; }
  const compat::NativeUiConfig& config() const noexcept { return config_; }
  std::string defaultAgentPreset() const;
  std::string heroSelectedPreset() const;
  const std::string& activeSessionPreset() const noexcept { return active_session_preset_id_; }
  const std::string& activeSessionOrigin() const noexcept { return active_session_origin_; }
  const std::optional<std::string>& activeSessionRecordedPreset() const noexcept {
    return active_session_recorded_preset_;
  }
  bool isActiveSessionPresetSelectable() const noexcept {
    return active_session_id_.empty() || active_session_preset_selectable_;
  }
  const std::vector<std::string>& activeSideConversationIds() const noexcept {
    return active_side_conversation_ids_;
  }
  std::string activeSessionPermissionMode() const;
  std::string permissionModeForSession(std::string_view session_id) const;
  bool isPresetIntroducedCue() const noexcept { return staged_preset_introduce_; }
  void clearPresetIntroducedCue() noexcept { staged_preset_introduce_ = false; }
  bool isComposerPresetNoticeYielded(std::string_view session_id = {}) const noexcept;
  bool shouldShowComposerPresetNotice() const noexcept;
  std::wstring presetDisplayLabel(std::string_view preset_id) const;
  std::wstring presetDisplayDescription(std::string_view preset_id) const;
  llm::ModelSelection activeModelSelection() const;
  llm::ModelSelection modelSelectionForSession(std::string_view session_id) const;
  std::wstring currentModelDisplayName() const;
  bool currentModelBadge(std::wstring& out_text, std::string& out_tone) const;
  std::wstring activeWorkspaceDisplayName() const;
  std::wstring formatRelativeAge(int64_t modified_ms, int64_t now_ms = 0) const;
  std::wstring formatAbsoluteDateTime(int64_t epoch_ms) const;
  std::wstring formatAbbreviatedPath(std::string_view path_utf8) const;

  const std::vector<SessionListRow>& sessions() const noexcept { return sessions_; }
  const std::vector<compat::WorkspaceRecord>& knownWorkspaces() const noexcept { return known_workspaces_; }
  const std::vector<WorkspaceGroup>& workspaceGroups() const noexcept { return workspace_groups_; }
  const std::vector<ChatDisplayItem>& activeItems() const noexcept { return active_items_; }
  const std::vector<TurnNavItem>& activeTurnNav() const noexcept { return active_turn_nav_; }
  const std::vector<TodoItemView>& activeTodos() const noexcept { return active_todos_; }
  const std::optional<agent::GoalRecord>& activeGoal() const noexcept { return active_goal_; }
  const std::vector<SubagentSpawnRecord>& spawnedSubagents() const noexcept { return active_spawned_subagents_; }
  const SubagentLineageView& activeSubagentLineage() const noexcept { return active_subagent_lineage_; }
  // 共享子代理目录：侧栏/Dock/live lineage 与 R1–R8 面板都从这一份内存事实读取。
  const SubagentCatalogStore& subagentCatalogStore() const noexcept { return subagent_catalog_store_; }
  const agent::TeamProjection& activeTeamProjection() const noexcept { return active_team_projection_; }
  bool canConfigureTeamMode() const noexcept;
  bool isTeamModeEnabled() const noexcept;
  bool isTeamDisableConfirmOpen() const noexcept { return pending_team_disable_session_id_.has_value(); }
  const std::string& activeSessionId() const noexcept override { return active_session_id_; }
  const std::string& activePluginPageId() const noexcept { return active_plugin_page_id_; }
  plugin::PluginManager& pluginManager() noexcept { return *plugin_mgr_; }
  const plugin::PluginManager& pluginManager() const noexcept { return *plugin_mgr_; }
  UiPluginHost& uiPluginHost() noexcept { return *ui_plugin_host_; }
  const UiPluginHost& uiPluginHost() const noexcept { return *ui_plugin_host_; }
  const std::shared_ptr<ConnectorsController>& connectorsController() const noexcept { return connectors_ctrl_; }

  // ---- IUiHostBridge 窄桥接接口实现 ----
  std::string activeWorkspaceUtf8() const override { return utf::wideToUtf8(active_workspace_w_); }
  std::vector<compat::SessionEvent> activeSessionEvents() const override;
  MainPage currentMainPage() const noexcept override { return active_page_; }
  std::string currentPluginPageId() const override { return active_plugin_page_id_; }
  void postUi(std::function<void()> fn) override { postUi(std::move(fn), el::PostScope::Recompose); }
  void postUiCallbackOnly(std::function<void()> fn) override { postUi(std::move(fn), el::PostScope::CallbackOnly); }
  void requestRecompose() override { notifyUiChanged(); }
  void navigateMainPage(MainPage page, std::string plugin_page_id = {}) override;
  void openDockTab(std::wstring_view kind, std::wstring_view title = {}) override;
  bool isDockTabVisible(std::wstring_view kind) const override;
  void toggleDockTab(std::wstring_view kind, std::wstring_view title = {}) override;
  bool isSessionRunning() const noexcept override { return isAgentRunning(); }
  bool isSessionBlankState() const noexcept override { return isSessionBlank(); }
  bool isSessionIdleForDraft() const noexcept override {
    return !isAgentRunning() && active_turn_count_ == 0 && active_items_.empty();
  }
  float windowWidth() const noexcept override;
  float contentFontSizePx() const noexcept override {
    return std::clamp(static_cast<float>(textFontSizePx()) - 1.f, 11.f, 17.f);
  }
  bool sendTimelineFollowUp(std::string message_utf8) override;
  void setLiveWindowWidth(float w) noexcept {
    if (w > 1.f) last_window_width_ = w;
  }
  void openFileInDock(std::wstring_view path, size_t line = 0) override { openWorkspaceFileInDock(path, line); }
  void appendComposerDraft(std::wstring_view text) override;
  std::pair<std::wstring, int> snapshotComposerDraftAndCaret() const override;
  void insertVoiceTranscript(std::wstring_view text,
                             const std::wstring& recorded_draft_snapshot,
                             int recorded_caret_pos) override;
  void onWindowDeactivated();
  bool isVoiceOnboardingModalOpen() const noexcept { return voice_onboarding_modal_open_; }
  void dismissVoiceOnboardingModal();
  void showBanner(std::wstring text) override { showSidebarToast(std::move(text), ToastTone::Neutral); }
  void savePluginConfig(std::string_view plugin_id, nlohmann::json patch) override;
  void pickAndImportDeepSeekChat() override;
  bool hasCredentialRef(std::string_view ref) const override;
  void onWorktreeRootChanged(const std::string& new_workspace_utf8) override;
  plugin::PluginManager* hostPluginManager() noexcept override { return plugin_mgr_.get(); }
  void openLink(std::wstring_view url) override { openChatLink(url); }
  bool isModalObscuringWebView() const noexcept override;
  bool hasAnyBlockingModalOpen() const noexcept;
  void openSessionById(std::string_view session_id) override;
  void showToast(std::wstring msg, bool warning = false) override;
  void restartPlugin(std::string_view plugin_id) override;
  void loadActiveSessionEventsAsync(
      std::function<void(std::string session_id, uint64_t gen, std::vector<compat::SessionEvent> events)> on_loaded) override;

  // 新会话隔离工作树开关（Welcome Hero 控栏）
  bool isHeroWorktreeEnabled() const noexcept { return hero_worktree_enabled_; }
  bool isHeroWorktreeBusy() const noexcept { return hero_worktree_busy_; }
  const std::string& heroWorktreeBranch() const noexcept { return hero_worktree_branch_; }
  void createHeroWorktreeWithOptionsAsync(std::string base_branch, std::string custom_branch_name);
  void toggleHeroWorktree();
  void syncHeroWorktreeBinding();

  // 插件中心控制动作
  bool isRefreshingPlugins() const noexcept { return refreshing_plugins_; }
  bool isExternalPluginInstalling() const noexcept { return external_plugin_install_inflight_ > 0; }
  void refreshPluginsUi();
  void setPluginEnabledUi(std::string_view plugin_id, bool enabled);
  void restartPluginUi(std::string_view plugin_id);
  void actOnActionCard(std::string card_id,
                       std::string action,
                       std::string verb,
                       nlohmann::json details = nlohmann::json::object());
  std::wstring pickDirectoryForPluginInstall();
  std::wstring pickPackageFileForPluginInstall();
  Result<plugin::PackagePreviewInfo> inspectPluginPackage(const std::filesystem::path& pkg_path) const;
  Result<std::string> installLocalBundleFromPath(const std::filesystem::path& src_dir,
                                                 bool enable_immediately = true);
  void installPluginFromPathAsync(std::filesystem::path src_path,
                                  bool enable_immediately,
                                  std::function<void(Result<std::string>)> on_done = {});
  Result<std::string> installPluginFromPath(const std::filesystem::path& src_path,
                                            bool enable_immediately = true);
  void pickAndInstallLocalBundle();
  void installMarketPluginUi(std::string_view entry_id);
  void uninstallExternalPluginUi(std::string_view plugin_id, bool purge_data = false);

  const std::wstring& activeSessionTitle() const noexcept { return active_session_title_; }
  const std::wstring& activeWorkspacePath() const noexcept { return active_workspace_w_; }
  const std::wstring& streamingText() const noexcept { return streaming_text_.wide(); }
  const std::wstring& streamingReasoning() const noexcept { return streaming_reasoning_.wide(); }
  const std::wstring& composerDraft() const noexcept { return composer_draft_; }
  const std::wstring& sidebarFilter() const noexcept { return sidebar_filter_; }
  const std::wstring& trajectoryFilter() const noexcept { return trajectory_filter_; }
  const std::wstring& scheduleFilterStatus() const noexcept { return schedule_filter_status_; }
  const std::wstring& scheduleSearchQuery() const noexcept { return schedule_search_query_; }
  const std::optional<PendingApproval>& pendingApproval() const noexcept {
    return interaction_gate_->pendingApprovalFor(active_session_id_);
  }
  const std::optional<PendingUserQuestion>& pendingUserQuestion() const noexcept {
    return interaction_gate_->pendingUserQuestionFor(active_session_id_);
  }
  const std::optional<PendingUserQuestion>& pendingSshTofuQuestion() const noexcept {
    return interaction_gate_->pendingSshTofuQuestion();
  }
  const std::vector<std::string>& managedCredentialRefs() const noexcept { return managed_cred_refs_; }
  const std::vector<std::wstring>& pendingAttachments() const noexcept { return pending_attachments_; }
  const std::vector<el::ui::SelectOption>& modelSelectOptions() const noexcept { return model_select_options_; }
  const std::vector<el::ui::SelectOption>& effortSelectOptions() const noexcept { return effort_select_options_; }
  const std::vector<ScheduledItemView>& scheduledItems() const noexcept { return scheduled_items_view_; }
  const TurnStatsView& lastTurnStats() const noexcept { return last_turn_stats_; }
  const SessionStatsSummary& sessionStats() const noexcept { return session_stats_; }
  const SessionStatsTable& sessionStatsTable() const noexcept { return session_stats_table_; }
  bool isSessionStatsLoading() const noexcept { return stats_loading_; }
  uint64_t sessionStatsGeneration() const noexcept { return stats_load_gen_; }
  void ensureSessionStatsLoaded();
  const ContextMeterView& contextMeter() const noexcept { return context_meter_; }
  const std::vector<TrajectoryRow>& trajectoryRows() const noexcept { return trajectory_rows_; }
  int activeTurnCount() const noexcept { return active_turn_count_; }
  int activeStepCount() const noexcept { return active_step_count_; }
  int64_t totalSessionTokens() const noexcept { return total_session_tokens_; }
  int cacheHitPercent() const noexcept { return cache_hit_percent_; }
  int64_t sessionDurationMs() const noexcept { return session_duration_ms_; }
  int64_t activeTurnStartMs() const noexcept { return active_turn_start_ms_; }
  uint64_t chatViewGeneration() const noexcept override { return chat_view_generation_; }
  uint64_t sessionSwitchSeq() const noexcept { return session_switch_seq_; }
  uint64_t navigationIntentSeq() const noexcept { return navigation_intent_seq_; }
  uint64_t userSubmitSeq() const noexcept { return user_submit_seq_; }
  uint64_t trajectoryFocusRevision() const noexcept { return trajectory_focus_rev_; }
  const std::string& focusedTrajectoryCallId() const noexcept { return focused_trajectory_call_id_; }
  uint64_t focusedTrajectorySeq() const noexcept { return focused_trajectory_seq_; }
  int previewTurnOverride() const noexcept { return preview_turn_override_; }
  void setPreviewTurnOverride(int turn) noexcept { preview_turn_override_ = turn; }
  const std::string& initialModelsEditor() const noexcept { return initial_models_editor_; }
  void setInitialModelsEditor(std::string id) { initial_models_editor_ = std::move(id); }
  bool isRenameModalOpen() const noexcept { return rename_modal_open_; }
  const std::string& renameModalTargetId() const noexcept { return rename_target_session_id_; }
  std::wstring renameModalTargetTitle() const;
  bool isQuitConfirmModalOpen() const noexcept { return quit_confirm_open_; }
  bool quitConfirmHasActiveTasks() const noexcept { return quit_confirm_active_tasks_; }
  bool quitConfirmHasScheduledTasks() const noexcept { return quit_confirm_scheduled_tasks_; }
  void requestAppQuit(std::function<void()> on_need_focus, std::function<void()> do_quit);
  void confirmAppQuit();
  void cancelAppQuit();
  bool isSignInModalOpen() const noexcept { return account_ctrl_->isSignInModalOpen(); }
  bool isSignOutModalOpen() const noexcept { return account_ctrl_->isSignOutModalOpen(); }
  bool isShortcutsModalOpen() const noexcept { return shortcuts_modal_open_; }
  bool isShortcutRecording() const noexcept { return shortcut_recording_; }
  void setShortcutRecording(bool v) noexcept { shortcut_recording_ = v; }
  // 统一判断路径是否为视觉模型支持的多模态图片格式（.png/.jpg/.jpeg/.gif/.webp）
  static bool isSupportedVisionImagePath(std::wstring_view path) noexcept;

  static bool& splitterLiveDraggingFlag() noexcept {
    static thread_local bool flag = false;
    return flag;
  }
  const account::AccountSnapshot& accountSnapshot() const noexcept { return account_ctrl_->snapshot(); }
  const std::vector<account::AccountNotification>& accountNotifications() const noexcept {
    return account_ctrl_->notifications();
  }
  void dismissAccountNotificationUi(const std::string& notification_id);
  void reportAccountNotificationCtaClickedUi(const std::string& notification_id);
  std::wstring accountDisplayName() const { return account_ctrl_->displayName(isEnglish()); }
  std::wstring accountAvatarInitial() const { return account_ctrl_->avatarInitial(isEnglish()); }
  bool isActiveTurnUsingAccount() const noexcept;
  bool needsOnboardingSetup() const;

  struct QuotaNoticeState {
    bool visible = false;
    bool dismissed = false;
    bool account_billing = false;
    std::wstring detail;
  };
  const QuotaNoticeState& quotaNotice() const noexcept { return quota_notice_; }
  void dismissQuotaNotice();

  // 输入框上方持久化发送/附加失败横幅（按会话 ID 隔离，空串对应欢迎页新草稿）
  struct SendErrorNotice {
    std::wstring title;
    std::wstring detail;
    bool danger = false;
  };
  const SendErrorNotice* activeSendErrorNotice() const noexcept {
    auto it = send_error_notices_.find(active_session_id_);
    return it == send_error_notices_.end() ? nullptr : &it->second;
  }
  void dismissActiveSendErrorNotice();

  // 托盘首次提示标记与崩溃转储诊断横幅
  void markTrayNoticeShown();
  bool hasPendingCrashBanner() const noexcept { return crash_dump_count_ > 0 && !crash_banner_dismissed_; }
  int crashDumpCount() const noexcept { return crash_dump_count_; }
  void dismissCrashBanner();
  void openCrashDumpFolder();
  void exportCrashDiagnosticZip();

  bool isPluginActive(std::string_view plugin_id) const noexcept {
    return plugin_mgr_ && plugin_mgr_->isActive(plugin_id);
  }
  bool expVoiceInput() const noexcept { return plugin_mgr_ && plugin_mgr_->isActive("voice-input"); }
  bool expPluginIndex() const noexcept { return plugin_mgr_ && plugin_mgr_->isActive("plugin-market"); }
  bool expAutoReview() const noexcept { return plugin_mgr_ && plugin_mgr_->isActive("auto-review"); }
  bool expWorktree() const noexcept { return plugin_mgr_ && plugin_mgr_->isActive("worktree"); }
  bool isSidechatEnabled() const noexcept { return plugin_mgr_ && plugin_mgr_->isActive("sidechat"); }

  // 线程安全实时投影配置快照（供后台流式回调在设置变更后即时生效）
  struct LiveProjectionPrefs {
    std::string step_display_mode = "standard";
    std::string step_collapse_timing = "after_turn";
    std::string folded_replies = "all";
    bool english = false;

    bool operator==(const LiveProjectionPrefs&) const = default;
  };
  LiveProjectionPrefs liveProjectionPrefs() const;
  bool lastSwitchWasInstant() const noexcept { return last_switch_was_instant_; }

  bool isItemHiddenByFold(const ChatDisplayItem& item) const noexcept;
  std::wstring resolveAttachmentImagePath(std::string_view sha256_hex) const;
  std::vector<llm::ProviderInfo> listAllProviders() const { return providers_->listProviders(); }
  compat::CredentialStatusInfo describeCredentialRef(std::string_view ref) const { return account_ctrl_->describeCredentialRef(ref); }
  float resolvedBodyFontSize() const noexcept;
  int textFontSizePx() const noexcept;
  int codeFontSizePx() const noexcept;
  int terminalFontSizePx() const noexcept;
  std::wstring resolvedCodeFontFamilyW() const;
  std::wstring resolvedTerminalFontFamilyW() const;

  // 右侧工作台只读与状态访问委托接口
  DockWorkbenchState& dockState() noexcept { return dock_state_; }
  const std::wstring& fileTreeFilter(el::dock::PaneId pane_id = {}) const noexcept {
    return dock_state_.fileTreeFilter(pane_id);
  }
  bool isFilesSearchOpen(el::dock::PaneId pane_id = {}) const noexcept {
    return dock_state_.isFilesSearchOpen(pane_id);
  }
  bool paneNavigatorOpen(el::dock::PaneId pane_id = {}) const noexcept {
    return dock_state_.paneNavigatorOpen(pane_id);
  }
  float paneNavigatorWidth(el::dock::PaneId pane_id = {}) const noexcept {
    return dock_state_.paneNavigatorWidth(pane_id);
  }
  bool showHiddenFiles() const noexcept { return dock_state_.showHiddenFiles(); }
  bool respectGitignore() const noexcept { return dock_state_.respectGitignore(); }
  const std::vector<FileExclusionRule>& fileExclusionRules() const noexcept {
    return dock_state_.exclusionRules();
  }
  bool isGuideCardPinned(std::wstring_view card_id) const {
    return dock_state_.isGuideCardPinned(card_id);
  }
  const std::wstring& preferredShell() const noexcept { return dock_state_.preferredShell(); }
  const std::vector<std::wstring>& workspaceFiles() const noexcept { return dock_state_.workspaceFilesWide(); }
  const std::vector<FileTreeRow>& visibleFileTreeRows() const noexcept { return dock_state_.visibleFileTreeRows(); }
  std::shared_ptr<el::dock::DockModel> dockModel() const noexcept { return dock_state_.dockModel(); }
  const OpenFileTab* findOpenFile(std::wstring_view content_id) const { return dock_state_.findOpenFile(content_id); }
  TerminalTabState* findTerminal(std::wstring_view content_id) { return dock_state_.findTerminal(content_id); }
  const BrowserTabState* findBrowser(std::wstring_view content_id) const { return dock_state_.findBrowser(content_id); }
  const CompactionPreviewTab* findCompactionPreview(std::wstring_view content_id) const { return dock_state_.findCompactionPreview(content_id); }
  const TurnDiffReviewTab* findTurnDiffReview(std::wstring_view content_id) const { return dock_state_.findTurnDiffReview(content_id); }
  bool canAddTabInPane(el::dock::PaneId pane_id) const { return dock_state_.canAddTabInPane(pane_id); }

  // ---- UI 动作入口 ----
  void toggleDarkTheme();
  void setDarkTheme(bool dark);
  void setTransientThemeOverride(bool dark);
  void setThemePreference(std::string pref);
  void toggleSidebar();
  void setSidebarOpen(bool open);
  void toggleSidebarSearch();
  void setSidebarSearchOpen(bool open);
  void toggleDock();
  void setDockOpen(bool open);
  void toggleDockFullscreen();
  void setSidebarWidth(float width, bool persist = true);
  void setDockWidth(float width, bool persist = true);
  void setChatContentWidth(float width, bool persist = true);
  void setActivePage(MainPage page);
  void setConversationTab(ConversationTab tab);
  void setSettingsOpen(bool open);
  void openSettings(SettingsSection section);
  void setSettingsSection(SettingsSection section);
  void openPluginsPage(std::string focus_plugin_id = {});
  std::string consumePendingFocusPluginId();
  void setSessionFilterMode(SessionFilterMode mode);
  void setSessionGroupMode(SessionGroupMode mode);
  void setSessionOrderMode(SessionOrderMode mode);
  void setSidebarPanelPinned(std::string panel_id, bool pinned);
  // 按文本长度计算提示条停留时长：clamp(text_len * 80, 3000, 8000) 毫秒
  static constexpr int computeToastHoldMs(size_t text_len) noexcept {
    if (text_len >= 100u) return 8000;
    const int scaled = static_cast<int>(text_len * 80u);
    return scaled < 3000 ? 3000 : scaled;
  }
  void showSidebarToast(std::wstring message,
                        ToastTone tone = ToastTone::Neutral,
                        std::string undo_archive_session_id = {},
                        bool show_filter_archived = false,
                        int duration_ms = 0);
  void showActionToast(std::wstring message,
                       ToastTone tone,
                       std::wstring action_label,
                       std::function<void()> on_action,
                       int duration_ms = 0);
  void showPluginToast(std::wstring message,
                       ToastTone tone,
                       std::wstring action_label,
                       std::string action_plugin_id,
                       std::string action_id,
                       nlohmann::json action_payload,
                       int duration_ms = 0);
  void dismissSidebarToast();

  // 外部插件反向宿主 API 所需的只读快照与直接操作入口（实现于 app_controller_plugin_ext.cpp）
  nlohmann::json buildWorkspacesJsonSnapshot() const;
  nlohmann::json buildSessionsJsonSnapshot(const nlohmann::json& filter = nlohmann::json::object()) const;
  nlohmann::json buildActiveSessionJson() const;
  nlohmann::json buildActivePageJson() const;
  void openSshWorkspaceModalForGroup(std::string mode_id, std::string group_id);
  nlohmann::json pickAndAddWorkspaceFolderForGroup(std::string mode_id, std::string group_id);
  void renameWorkspaceDirect(const std::string& key_or_id, std::wstring new_name);
  void removeWorkspaceDirect(const std::string& key_or_id);
  void setSessionPinnedDirect(const std::string& session_id, bool pinned);
  void schedulePublishWorkspacesEvent();
  void publishHostEvent(std::string topic, nlohmann::json data);
  void closeSidebarActionModal();
  void reloadAgentPresets();
  void setDefaultAgentPreset(std::string preset_id);
  void stageNextSessionPreset(std::string preset_id);
  void selectActiveSessionPreset(std::string preset_id);
  void dismissComposerPresetNotice();
  void yieldComposerPresetNotice(std::string session_id = {});
  void startCreatorDraft();
  void startCreatePluginDraft();
  void toggleExperimentalPlugin(std::string_view key);
  bool worktreeUseBranchPrefix() const noexcept { return config_.worktree_use_branch_prefix; }
  void setWorktreeUseBranchPrefix(bool use_prefix);

  // 偏好设置
  void setLanguage(std::string lang);
  void setFontSize(std::string sz);
  void setTextFontSize(int px);
  void setCodeFontSize(int px);
  void setTerminalFontSize(int px);
  void adjustFontSize(int delta);
  void setTextFontFamily(std::string family_list);
  void setCodeFontFamily(std::string family_list);
  void setTerminalFontFamily(std::string family_list);
  void setStepDisplayMode(std::string mode);
  void setStepCollapseTiming(std::string timing);
  void setFoldedReplies(std::string mode);
  void setShowCodeWorkView(bool show);
  void setLinkOpening(std::string mode);
  void setBusyEnterBehavior(std::string mode);
  void setShowUsageStats(bool show);
  void setActionCardsEnabled(bool enabled);
  void setSessionLogUploadEnabled(bool enabled);
  void setUpdateChannel(std::string channel);
  void selectUpdateChannel(std::string channel, bool unlock_nightly = false);
  void bindUpdateHostCallbacks(std::function<void()> on_focus,
                               std::function<void()> on_quit,
                               std::function<bool()> is_window_visible = {});
  void startUpdateSchedule();
  void onWindowActivatedForUpdateCheck();
  void onWindowActivatedForForgeRefresh();
  void onWindowActivatedForCuaStatus();
  void openUpdatePrompt(bool manual = false);
  void startUpdateDownload();
  void confirmInstallAndRestart();
  void dismissUpdateDialog();
  void toggleUpdateDialogDetails();
  void reloadUpdateSettingsFromDisk();
  void revealUpdateConfigFile();
  bool hasActiveUpdateBlockingTasks() const;
  std::optional<update::PendingUpdateHandoff> takePendingUpdateHandoff();

  struct UpdateDialogState {
    enum class Kind : uint8_t {
      None,
      Checking,
      UpToDate,
      Available,
      DownloadingInfo,
      ReadyConfirm,
      ActiveTasksConfirm,
      Failure,
      ConfigError,
    };
    Kind kind = Kind::None;
    uint64_t generation = 0;
    std::string version;
    bool had_active_tasks = false;
    update::UpdateFailureKind failure_kind = update::UpdateFailureKind::None;
    std::string config_error;
    std::string config_file_path;
    std::string technical_details;
    bool details_expanded = false;
    bool reloading = false;
  };
  const update::UpdateSnapshot& updateSnapshot() const noexcept { return update_snapshot_; }
  const UpdateDialogState& updateDialog() const noexcept { return update_dialog_; }
  bool isUpdateDialogOpen() const noexcept { return update_dialog_.kind != UpdateDialogState::Kind::None; }
  bool isUpdateInstallLocked() const noexcept { return update_install_locked_; }
  void setDefaultPermissionMode(std::string mode);
  void setShortcutsModalOpen(bool open);
  void setCustomShortcut(std::string command_id, const el::KeyChord& chord);
  void resetCustomShortcut(std::string command_id);
  void resetAllCustomShortcuts();
  void applyShortcutBindings();
  void openChatLink(std::wstring_view url, std::wstring_view base_dir = {});
  std::wstring resolveChatInlineCodeLink(int turn, std::wstring_view code) const;
  uint64_t chatInlineCodeResolverKey() const noexcept;

  void setSidebarFilter(std::wstring text);
  void setTrajectoryFilter(std::wstring text);
  void setScheduleFilterStatus(std::wstring status);
  void setScheduleSearchQuery(std::wstring q);
  void setComposerDraft(std::wstring text);
  void setModelSelection(std::string provider,
                         std::string model,
                         std::string effort,
                         bool preserve_effort_if_compatible = false);
  void setModelSelectionForSession(std::string_view session_id,
                                   std::string provider,
                                   std::string model,
                                   std::string effort,
                                   bool preserve_effort_if_compatible = false);
  void setReasoningEffort(std::string effort);
  void setSandboxMode(std::string mode);
  void setSandboxModeForSession(std::string_view session_id,
                                std::string mode,
                                bool record_audit = false,
                                std::string raw_input = {});
  void togglePlanMode();
  void setPlanModeForSession(std::string_view session_id,
                             bool enabled,
                             bool record_audit = false,
                             std::string raw_input = {});
  void requestSetTeamMode(bool enabled);
  void confirmDisableTeamMode();
  void cancelDisableTeamMode();
  void toggleWorkspaceGroup(const std::string& key);
  void setWorkspaceGroupExpanded(const std::string& key, bool expanded);
  void revealAndSelectSession(const std::string& session_id);
  bool canLocateActiveSession() const noexcept;
  void locateActiveSession();
  const std::string& pendingRevealSessionId() const noexcept { return reveal_session_id_; }
  void acknowledgeSessionReveal(const std::string& session_id);
  float revealFlashProgress(const std::string& session_id, double now_ms) const noexcept;

  // 工作区与会话生命周期
  void pickAndAddWorkspaceFolder();
  void addWorkspaceFolder(std::string path);
  void openRenameWorkspaceModal(const std::string& workspace_key);
  void confirmRenameWorkspace(std::wstring new_name);
  void revealWorkspaceInExplorer(const std::string& workspace_path);
  struct DirectoryAppEntry {
    std::string id;
    std::wstring label;
    std::wstring exe_path;
  };
  const std::vector<DirectoryAppEntry>& detectInstalledDirectoryApps() const;
  void openWorkspaceInApp(const std::string& app_id, const std::string& workspace_path);
  void openDeleteWorkspaceModal(const std::string& workspace_key);
  void confirmDeleteWorkspace();
  void archiveAllSessionsInWorkspace(const std::string& workspace_key);
  void reorderWorkspace(const std::string& src_key, const std::string& target_key, bool insert_after);
  void reorderSession(const std::string& scope_key,
                      const std::string& src_id,
                      const std::string& target_id,
                      bool insert_after);
  void switchActiveWorkspace(const std::string& path);
  void selectSession(const std::string& session_id);
  void createNewSession();
  void createNewSessionInWorkspace(const std::string& workspace_path);
  void togglePinSession(const std::string& session_id);
  void setSessionUnread(const std::string& session_id, bool unread, bool persist = true);
  void toggleSessionUnread(const std::string& session_id);
  void copySessionId(const std::string& session_id);
  void copyActiveSessionAsMarkdown();
  void exportActiveSessionLog();
  void exportSessionLogById(std::string session_id, std::filesystem::path log_path);
  void revealPathInFileManager(std::wstring_view path);
  struct CommandAuditSpec {
    std::string name;
    std::string args;
    std::string raw_input;
    std::string ok_text;
  };
  void recordSessionFeedback(std::vector<std::string> categories,
                             std::string note,
                             std::string target_session_id = {},
                             bool record_audit = false,
                             std::string raw_input = {},
                             std::function<void(bool)> on_done = {});
  void createOrUpdateActiveGoal(std::string objective,
                                std::optional<CommandAuditSpec> audit = std::nullopt);
  void editActiveGoal(std::string objective);
  void setActiveGoalPaused(bool paused, std::optional<CommandAuditSpec> audit = std::nullopt);
  void clearActiveGoal(std::optional<CommandAuditSpec> audit = std::nullopt);
  void handleGoalSlashCommand(std::string_view args,
                              std::vector<std::wstring> attachments = {},
                              bool record_audit = false,
                              std::string raw_input = {});
  void appendSessionEventAsync(std::string session_id,
                               std::filesystem::path log_path,
                               std::string event_type,
                               nlohmann::json data,
                               std::function<void(bool)> on_done = {},
                               std::function<void(bool, compat::SessionSeq)> on_persisted = {});
  void copyTextWithToast(std::wstring_view text, std::wstring toast_msg);
  void quoteTextToComposer(std::wstring_view text);
  struct PendingQuoteChip {
    std::wstring label;
    std::wstring content;
  };
  const std::optional<PendingQuoteChip>& pendingQuoteChip() const noexcept { return pending_quote_chip_; }
  void setPendingQuoteChip(std::wstring label, std::wstring content);
  void clearPendingQuoteChip();
  void copyImageToClipboard(std::wstring_view image_path);
  void saveImageAsDialog(std::wstring_view src_path);
  Result<std::vector<compat::SessionEvent>> loadSessionEventsSnapshot(std::string_view session_id) const;
  // 后台线程池直接完成 Dock 嵌入会话投影，避免大历史会话在 UI 主线程同步投影卡顿
  void loadDockSessionProjectionAsync(
      std::string session_id,
      bool session_live,
      std::function<void(Result<ProjectedSessionView>)> on_done);
  // 按需懒加载单条轨迹行的正文/输入输出与原始 JSON（避免全量驻留数十 MB 轨迹检查器字符串）
  void loadTrajectoryInspectorDetailAsync(
      uint64_t seq,
      uint64_t result_seq,
      std::function<void(TrajectoryRowDetail)> on_done);
  void sendToSession(std::string_view session_id,
                     std::string message,
                     std::vector<std::wstring> attachments = {},
                     std::function<void(bool)> on_done = {},
                     bool use_complementary = false);
  void openSessionInDock(std::string_view session_id, std::wstring title = {}, el::dock::PaneId pane = {});
  void openChatLinkInFloat(std::wstring_view url, std::wstring_view base_dir = {});
  bool closeTopmostModal();
  bool isInspectorCrosshairActive() const noexcept { return inspector_crosshair_active_; }
  void setInspectorCrosshairActive(bool active) { inspector_crosshair_active_ = active; notifyUiChanged(); }
  uint64_t focusedChatNodeId() const noexcept { return focused_chat_node_id_; }
  uint64_t focusedChatNodeRev() const noexcept { return focused_chat_node_rev_; }
  bool isFocusedChatNodeInstant() const noexcept { return focused_chat_node_instant_; }
  void setFocusedChatNodeId(uint64_t stable_id, bool instant = false) {
    focused_chat_node_id_ = stable_id;
    focused_chat_node_instant_ = instant;
    ++focused_chat_node_rev_;
    notifyUiChanged();
  }
  void clearFocusedChatNode() noexcept {
    focused_chat_node_id_ = 0;
    focused_chat_node_instant_ = false;
  }
  int unloadedTurnCount() const noexcept { return active_unloaded_turn_count_; }
  bool hasLaterTurns() const noexcept { return !active_turn_nav_.empty() && !active_turn_nav_.back().loaded; }
  void loadLaterTurns();
  void returnToLatestTurns() { if (hasLaterTurns()) reloadActiveSessionProjectionAsync(); }
  void trimHistoryPage(bool forward, int keep_from, int keep_to);
  int loadedFromTurn() const noexcept { return active_loaded_from_turn_; }
  bool isLoadingOlderTurns() const noexcept { return loading_older_turns_; }
  int nextEarlierBatchTurnCount(int max_turns = 8) const noexcept;
  void loadEarlierTurns(int extra_turns = 8, uint64_t preserve_anchor_stable_id = 0);
  void loadEarlierTurnsToTurn(int target_turn);
  void requestArchiveSession(const std::string& session_id);
  void confirmStopAndArchiveSession();
  void undoArchiveSession(const std::string& session_id);
  void setSessionArchived(const std::string& session_id, bool archived, bool silent = false);
  void setRenameModalOpen(bool open);
  void openRenameForSession(const std::string& session_id);
  void renameActiveSession(std::wstring new_title);
  bool canForkSession(std::string_view session_id) const noexcept;
  bool canForkSession(const SessionListRow& row) const noexcept;
  void forkActiveSession();
  void forkSessionById(const std::string& session_id);
  void forkSessionAtSeq(uint64_t end_seq);
  void forkSessionAtSeqFor(const std::string& session_id, uint64_t end_seq);
  void forkSideSession(std::string initial_prompt = {}, el::dock::PaneId target_pane = {});
  void insertSidechatQuoteToMain(std::wstring quote_text);
  void notifySidechatUsageIfNeeded(const std::string& sid);
  void archiveUnusedSidechatIfClosed(const std::string& sid);

  std::shared_ptr<plugin::SessionAutoResumeService> autoResumeService() const;

  // 会话面板与会话岛状态（剩余宽度 ≥ 348px 时自动停靠，支持跨重启持久化钉住与分区顺序）
  bool isSessionPanelPinned() const noexcept { return session_panel_pinned_; }
  void setSessionPanelPinned(bool p);
  bool isSessionPanelOverlayOpen() const noexcept { return session_panel_overlay_open_; }
  void setSessionPanelOverlayOpen(bool o);
  void toggleSessionPanel(bool can_dock);
  const std::vector<std::string>& sessionPanelSectionOrder() const noexcept { return session_panel_section_order_; }
  void setSessionPanelSectionOrder(std::vector<std::string> order);
  bool isActionCardNoticeDismissed() const noexcept { return action_card_notice_dismissed_; }
  void setActionCardNoticeDismissed(bool v) { action_card_notice_dismissed_ = v; notifyUiChanged(); }
  SessionPanelSnapshot buildActiveSessionPanelSnapshot();
  void inspectToolCallInTrajectory(const std::string& call_id, uint64_t fallback_seq = 0);
  void openCompactionInDock(const ChatDisplayItem& item);
  void openPlanInDock(std::wstring title, std::wstring markdown);
  void openSkillInDock(std::wstring_view skill_name);
  void openTurnDiffInDock(int turn, const std::vector<ChangedFileEntry>& files, size_t initial_idx = 0);

  // 提问向导按请求 ID 持久化草稿（切换会话不丢已选答案、修改标记与当前页码）
  struct QuestionWizardDraft {
    size_t cur_idx = 0;
    std::vector<std::vector<std::wstring>> answers;
    std::vector<std::wstring> custom_inputs;
    std::vector<bool> touched;
    bool take_time_held = false;
  };
  QuestionWizardDraft& questionWizardDraft(const std::string& request_id) {
    return question_wizard_drafts_[request_id];
  }
  void clearQuestionWizardDraft(const std::string& request_id) {
    question_wizard_drafts_.erase(request_id);
  }
  void preserveWithdrawnQuestionAnswers(const std::string& sid,
                                        const std::string& call_id,
                                        const std::vector<agent::UserQuestionItem>& questions);
  void preserveUnsavedQueuedEditToComposer(std::string sid, std::wstring unsaved_text);
  void insertSessionReferenceAtCaret(const std::string& session_id);
  bool isComposerDropHovered() const noexcept { return composer_drop_hovered_; }
  void setComposerDropHovered(bool hovered);
  void selectTurnDiffFile(std::wstring_view content_id, size_t file_idx);
  void toggleTurnDiffSideBySide(std::wstring_view content_id);
  void toggleTurnDiffWordWrap(std::wstring_view content_id);
  void renameSessionDirect(const std::string& session_id, std::wstring new_title);
  // 实施方案审阅席位持久化状态（按 session_id 托管，切走再切回不重复强弹 Dock 且保留修订草稿）
  struct PlanReviewUiState {
    uint64_t req_seq = 0;
    uint64_t auto_opened_seq = 0;
    bool revising = false;
    std::wstring feedback;
  };
  PlanReviewUiState& planReviewUiState(const std::string& session_id, uint64_t req_seq) {
    auto& st = plan_review_ui_states_[session_id];
    if (st.req_seq != req_seq) {
      st = PlanReviewUiState{req_seq, 0u, false, {}};
    }
    return st;
  }
  void clearPlanReviewUiState(const std::string& session_id) {
    plan_review_ui_states_.erase(session_id);
  }
  struct PendingFeedbackModal {
    uint64_t stable_id = 0;
    int rating = 0;  // 1 点赞，-1 点踩
    std::string target_session_id;
  };

  void setItemFeedback(uint64_t stable_id,
                       int fb,
                       std::vector<std::string> categories = {},
                       std::string note = {});
  const std::optional<PendingFeedbackModal>& pendingFeedbackModal() const noexcept { return pending_feedback_modal_; }
  void openFeedbackDialog(uint64_t stable_id, int rating, std::string target_session_id = {}) {
    pending_feedback_modal_ = PendingFeedbackModal{stable_id, rating, std::move(target_session_id)};
    notifyUiChanged();
  }
  void closeFeedbackDialog() {
    pending_feedback_modal_.reset();
    notifyUiChanged();
  }

  // 输入框排队消息附件元数据（统一本地草稿路径与收件箱快照回显）
  struct QueuedPromptAttachment {
    bool is_image = false;
    std::wstring local_path;
    std::wstring name;
    int64_t bytes = 0;
    int width = 0;
    int height = 0;
  };

  // 输入框排队消息条目
  struct QueuedPromptItem {
    std::string id;
    std::wstring text;
    bool steering = false;
    bool has_non_text = false;
    std::vector<std::wstring> attachments;
    std::vector<QueuedPromptAttachment> attachment_metas;
  };

  // 对话执行、附件与审批
  void pickAndAddAttachments();
  void addPendingAttachment(std::wstring path);
  void addDroppedFiles(const std::vector<std::wstring>& paths);
  bool handleComposerPasteFiles(const std::vector<std::wstring>& paths);
  bool handleComposerPasteFilesForSession(std::string_view session_id, const std::vector<std::wstring>& paths);
  bool addPendingClipboardImage(const el::ClipboardImage& img);
  bool pasteClipboardPayloadIfAvailable();
  void sweepStaleClipboardAttachments();
  // 会话级隔离草稿与附件访问器（供右侧 Dock 嵌入式会话共享无状态输入子组件，零串台）
  std::wstring sessionDraft(std::string_view session_id) const;
  void setSessionDraft(std::string_view session_id, std::wstring text);
  std::vector<std::wstring> sessionAttachments(std::string_view session_id) const;
  void pickAndAddAttachmentsForSession(std::string_view session_id);
  void addPendingAttachmentForSession(std::string_view session_id, std::wstring path);
  void removePendingAttachmentForSession(std::string_view session_id, size_t index);
  void addDroppedFilesForSession(std::string_view session_id, const std::vector<std::wstring>& paths);
  bool addPendingClipboardImageForSession(std::string_view session_id, const el::ClipboardImage& img);
  bool consumeSessionDraftRange(std::string_view session_id, size_t start, size_t end);
  uint64_t composerFocusRequestSeq() const noexcept { return composer_focus_request_seq_; }
  void requestFocusComposer() { ++composer_focus_request_seq_; notifyUiChanged(); }
  int composerCaretPos() const noexcept { return composer_caret_pos_; }
  void setComposerCaretPos(int pos) noexcept { composer_caret_pos_ = pos; }
  uint64_t composerCaretRequestSeq() const noexcept { return composer_caret_seq_; }
  int composerCaretRequestPos() const noexcept { return composer_caret_target_; }
  void requestComposerCaretAt(int pos) noexcept {
    composer_caret_target_ = pos;
    ++composer_caret_seq_;
  }
  void removePendingAttachment(size_t index);
  bool tryExecuteBareSlashCommand(std::wstring_view cmd_name);
  bool tryExecuteBareSlashCommandForSession(std::string_view session_id,
                                            std::wstring_view cmd_name,
                                            bool is_main_composer = false);
  void copyToClipboard(std::wstring_view text);
  void sendPrompt(bool use_complementary = false);
  void sendQuickPrompt(std::wstring prompt);
  void stopActiveTurn();
  void stopSessionById(const std::string& session_id, const std::string& reason = "user stopped");
  void handleEscStopAttempt();
  void compactActiveSession(std::string focus_instructions = {});
  void compactSessionById(std::string session_id, std::string focus_instructions = {});
  void toggleItemCollapsed(uint64_t stable_id);
  void setItemCollapsed(uint64_t stable_id, bool collapsed);
  bool hasUserCollapsedOverride(uint64_t stable_id) const;
  MarkdownImageCache& markdownImageCache();
  void markSettledJobsCleared(const std::string& session_id, const std::vector<std::string>& job_ids);
  bool isSettledJobCleared(const std::string& session_id, const std::string& job_id) const;
  void resolveApproval(bool approved, std::string reason = {}, bool always_allow = false);
  void resolveUserQuestion(bool cancelled, std::vector<std::vector<std::string>> answers = {});
  bool holdUserQuestionDeadline();
  void resolveSshTofuQuestion(bool trust);
  bool canRetryLastTurn() const noexcept;
  void retryLastTurn();
  const std::vector<QueuedPromptItem>& queuedPrompts() const noexcept { return queued_prompts_; }
  std::vector<QueuedPromptItem> queuedPromptsForSession(std::string_view session_id) const;
  bool hasNextTurnQueue() const noexcept;
  bool hasNextTurnQueueForSession(std::string_view session_id) const;
  bool removeQueuedPrompt(const std::string& id);
  bool removeQueuedPromptForSession(std::string_view session_id, const std::string& id);
  bool editQueuedPrompt(const std::string& id, std::wstring new_text);
  bool editQueuedPromptForSession(std::string_view session_id, const std::string& id, std::wstring new_text);
  void steerQueuedPrompt(const std::string& id);
  void steerQueuedPromptForSession(std::string_view session_id, const std::string& id);
  void steerAllQueuedPrompts();
  void steerAllQueuedPromptsForSession(std::string_view session_id);
  std::vector<std::wstring> sessionPromptHistory() const;

  // DeepSeek 账号与余额动作（委托 AccountController）
  void openAccountSignInModal(bool auto_start = true);
  void closeAccountSignInModal();
  void startAccountSignIn(bool auto_open_browser = true);
  void cancelAccountSignIn();
  void reopenAccountAuthorizeBrowser();
  void copyAccountAuthorizeLink();
  void refreshAccountDetails();
  void requestAccountSignOut();
  void setSignOutModalOpen(bool open);
  void confirmAccountSignOut();
  void openPlatformWebPath(std::string_view path);

  // 提供商、凭据与 MCP
  void saveCredentialRef(std::string ref, std::string secret);
  void unsetCredentialRef(std::string ref);
  void addOrUpdateCustomProvider(compat::ModelRouteProfile profile);
  void removeCustomProvider(const std::string& provider_id, bool also_remove_credential = false);
  void saveDeepSeekOfficialSettings(std::string base_url,
                                    bool models_overridden,
                                    std::vector<compat::ModelDefinition> models,
                                    compat::RetryPolicyConfig retry_policy);
  void discoverProviderModelsAsync(
      std::string base_url,
      std::string protocol,
      std::string api_key_or_ref,
      bool is_raw_key,
      std::function<void(Result<std::vector<compat::ModelDefinition>>)> on_done);
  bool isChatImportModalOpen() const noexcept;
  void closeChatImportModal();
  bool isMcpImportModalOpen() const noexcept { return mcp_import_modal_open_; }
  void setMcpImportModalOpen(bool open);
  bool isMcpImportBusy() const noexcept { return mcp_import_busy_; }
  void setMcpImportBusy(bool busy) noexcept { mcp_import_busy_ = busy; }
  bool isMcpImportRiskOpen() const noexcept { return mcp_import_risk_open_; }
  void setMcpImportRiskOpen(bool open, std::function<void()> close_cb = {});
  std::shared_ptr<account::DeepSeekAccountService> accountService() const noexcept {
    return account_ctrl_ ? account_ctrl_->service() : nullptr;
  }
  std::shared_ptr<net::IHttpTransport> httpTransport() const noexcept { return http_; }
  ThreadPool& workerPool() noexcept { return pool_; }

  // SSH 双模远程配置与远程工作区目录选择（实现于 app_controller_ssh.cpp）
  bool isActiveWorkspaceRemote() const noexcept { return world_ && world_->isRemote(); }
  std::vector<compat::SshHostProfile> listSshHosts() const;
  bool hasSshHostSecret(std::string_view id) const;
  std::optional<std::string> readSshHostSecret(const compat::SshHostProfile& profile) const;
  std::wstring pickSshIdentityFile();
  Result<compat::SshHostProfile> saveSshHostProfile(compat::SshHostProfile profile,
                                                    std::optional<std::string> secret_value = std::nullopt);
  void deleteSshHostProfile(const std::string& id);
  void syncSystemSshConfigUi();
  void testSshHostConnectionAsync(const std::string& id);
  const SshConnectionTestUiState* findSshTestState(const std::string& id) const;
  std::vector<SshActiveConnectionUiView> listSshConnectionStates() const;
  void disconnectSshHostAsync(const std::string& id);
  Result<std::vector<SshKnownHostKeyUiView>> querySshHostFingerprints(const std::string& id) const;
  Result<size_t> forgetSshHostFingerprints(const std::string& id);

  std::vector<SshPortForwardUiView> listSshPortForwards() const;
  bool isSshForwardBusy() const noexcept { return ssh_forward_busy_; }
  const std::wstring& sshForwardError() const noexcept { return ssh_forward_error_; }
  void clearSshForwardError();
  void openSshPortForwardAsync(std::string host_id,
                               std::string local_host,
                               uint16_t local_port,
                               std::string remote_host,
                               uint16_t remote_port,
                               std::function<void(bool ok, std::wstring error)> on_done = {});
  void closeSshPortForwardAsync(std::string forward_id);

  bool isSshWorkspaceModalOpen() const noexcept { return ssh_modal_.open; }
  uint64_t sshModalReqGen() const noexcept { return ssh_modal_.req_gen; }
  void openSshWorkspaceModal(std::string preselect_host_id = {});
  void closeSshWorkspaceModal(bool clear_pending_group = true);
  void finalizeSshWorkspaceModalClosed(uint64_t closed_gen);
  const std::string& sshModalSelectedHostId() const noexcept { return ssh_modal_.host_id; }
  const std::wstring& sshModalCurrentDir() const noexcept { return ssh_modal_.current_dir; }
  bool isSshModalLoading() const noexcept { return ssh_modal_.loading; }
  bool isSshModalConnecting() const noexcept { return ssh_modal_.connecting; }
  bool shouldShowSshModalProgress() const noexcept { return ssh_modal_.show_progress; }
  exec::ssh::SshConnectStage sshModalConnectStage() const noexcept { return ssh_modal_.stage; }
  const std::wstring& sshModalError() const noexcept { return ssh_modal_.error; }
  const std::wstring& sshModalErrorCode() const noexcept { return ssh_modal_.error_code; }
  const std::deque<SshModalLogLine>& sshModalLogs() const noexcept { return ssh_modal_.logs; }
  uint64_t sshModalLogSeq() const noexcept { return ssh_modal_.log_seq; }
  const std::vector<SshRemoteDirEntryView>& sshModalEntries() const noexcept { return ssh_modal_.entries; }
  void selectSshModalHost(std::string host_id);
  void navigateSshModalDir(std::wstring remote_dir);
  void navigateSshModalParent();
  void cancelSshModalConnect();
  void retrySshModalConnect();
  void copySshModalLogs();
  void confirmSshWorkspaceModal(std::wstring override_dir = {});

  // 自动化定时任务
  const std::string& selectedScheduleId() const noexcept { return selected_schedule_id_; }
  void setSelectedScheduleId(std::string task_id);
  bool isScheduleManualCreateOpen() const noexcept { return schedule_manual_create_open_; }
  void setScheduleManualCreateOpen(bool open);
  void openScheduleDetail(const std::string& task_id);
  void openScheduleCreateInline();
  void startNewSessionWithPrompt(std::wstring prompt, bool append = true);
  const ScheduledItemView* findScheduledItem(std::string_view task_id) const noexcept;
  std::vector<const ScheduledItemView*> activeSchedulesForSession(std::string_view session_id) const;
  agent::ScheduleDeliveryLimits scheduleDeliveryLimits() const noexcept;
  const std::vector<std::string>& recentScheduleTimeZones() const noexcept { return recent_schedule_tzs_; }
  void rememberScheduleTimeZone(std::string tz);
  ScheduleDraftStore& scheduleDraftStore();
  void openScheduleTaskInDock(const std::string& task_id, el::dock::PaneId pane_id = {});

  Result<agent::ScheduleRecord> createScheduleDirect(std::string title,
                                                     std::string prompt,
                                                     nlohmann::json timing_spec,
                                                     agent::ScheduleTargetSpec target);
  Result<agent::ScheduleRecord> editScheduledTask(const std::string& task_id,
                                                  const agent::ScheduleService::EditPatch& patch,
                                                  std::optional<std::string> expected_updated_at = std::nullopt);
  void runScheduledTaskNow(const std::string& task_id,
                           std::function<void(bool ok, std::string code, std::string message)> on_done = {});
  void togglePauseScheduledTask(const std::string& task_id);
  bool deleteScheduledTask(const std::string& task_id);
  int clearEndedScheduledTasks();
  Result<agent::ScheduleDeliveryHistoryPage> loadScheduleDeliveryHistory(const std::string& task_id,
                                                                         size_t limit = 20,
                                                                         const std::string& before_message_id = {}) const;

  // 右侧工作台动作
  void setFileTreeFilter(std::wstring text, el::dock::PaneId pane_id = {});
  void toggleFilesSearch(el::dock::PaneId pane_id = {});
  void setFilesSearchOpen(bool open, el::dock::PaneId pane_id = {});
  void setPaneNavigatorOpen(el::dock::PaneId pane_id, bool open);
  void setPaneNavigatorWidth(el::dock::PaneId pane_id, float width, bool persist = true);
  void toggleShowHiddenFiles();
  void setRespectGitignore(bool respect);
  void addFileExclusionRule(std::wstring pattern);
  void toggleFileExclusionRule(size_t index);
  void removeFileExclusionRule(size_t index);
  void setGuideCardPinned(std::wstring card_id, bool pinned);
  void handleDockLayoutChanged();
  void persistDockLayout();
  void pollLocalOpenFilesExternalChanges();
  void ensureLocalFilePollLoop();
  void setPreferredShell(std::wstring shell_kind);
  void openGuideInDockPane(el::dock::PaneId pane_id = {});
  void openFilesInDock(el::dock::PaneId pane_id = {}, el::dock::TabId replace_tab = {});
  void openTerminalInDock(std::wstring shell_kind = {}, el::dock::PaneId pane_id = {}, el::dock::TabId replace_tab = {});
  void openBrowserInDock(std::wstring initial_url = {}, el::dock::PaneId pane_id = {}, el::dock::TabId replace_tab = {});
  void openPluginDockTab(std::wstring_view kind,
                         std::wstring_view title = {},
                         el::dock::PaneId pane_id = {},
                         el::dock::TabId replace_tab = {});
  void openForgeReviewTab(std::string pr_url,
                          std::wstring title = {},
                          el::dock::PaneId pane_id = {});
  void splitDockPane(el::dock::PaneId pane_id = {});
  void handleDockTabClosed(const el::dock::DockTab& tab);
  void closeActiveDockTab();
  void refreshActiveDockTab();
  bool canFindInActiveDockFile() const noexcept;
  void openFindInActiveDockFile();
  void openWorkspaceFileInDock(std::wstring_view rel_or_abs_path,
                               size_t flash_line = 0,
                               el::dock::PaneId preferred_pane = {},
                               el::dock::TabId replace_tab = {});
  void reloadOpenFileInDock(std::wstring_view content_id);
  void toggleOpenFilePreviewMode(std::wstring_view content_id);
  void setOpenFilePreviewMode(std::wstring_view content_id, bool preview_mode);
  void toggleOpenFileWordWrap(std::wstring_view content_id);
  void openConfigFileInDock();
  void updateOpenFileContent(std::wstring_view content_id, std::wstring new_content);
  void saveOpenFile(std::wstring_view content_id);
  void toggleDirExpanded(const std::wstring& rel_dir);
  void refreshWorkspaceFiles();
  void ensureTerminalStarted(std::wstring_view content_id);
  void restartTerminal(std::wstring_view content_id);
  void setBrowserDraft(std::wstring_view content_id, std::wstring draft);
  void setBrowserAddressFocused(std::wstring_view content_id, bool focused);
  void navigateBrowser(std::wstring_view content_id, std::wstring raw_url);
  void restoreBrowserTab(std::wstring_view content_id);
  void setBrowserViewport(std::wstring_view content_id,
                          const plugin::BrowserViewportSpec& spec,
                          bool reload_on_mobile_change = true);
  void updateBrowserMeta(std::wstring_view content_id,
                         const std::wstring* url,
                         const std::wstring* title,
                         const bool* can_back,
                         const bool* can_forward,
                         const bool* loading);
  void openExternalPath(std::wstring_view path_or_url);

  // 自动补全、命令与按提供商分组的模型目录
  std::vector<ModelProviderGroupView> modelProviderGroups() const;
  std::vector<SlashCommandUiItem> listComposerSlashCommands() const;
  std::vector<SlashCommandUiItem> listComposerSlashCommandsForSession(std::string_view session_id,
                                                                      bool include_main_only = true) const;
  std::vector<SlashCommandUiItem> listComposerSkills() const;
  std::vector<SlashCommandUiItem> listComposerSkillsForSession(std::string_view session_id) const;
  std::vector<el::ui::MentionItem> queryComposerSuggestions(std::wstring_view query,
                                                            wchar_t prefix = 0,
                                                            bool leading = true) const;
  std::vector<el::ui::MentionItem> queryComposerSuggestionsForSession(std::string_view session_id,
                                                                      std::wstring_view query,
                                                                      wchar_t prefix = 0,
                                                                      bool leading = true,
                                                                      bool is_main_composer = true) const;

  // 斜杠命令就地选择器（/model、/permission 浮层，支持主区与 Dock 按 target_session_id 隔离）
  ComposerCommandPopup composerCommandPopup() const noexcept { return composer_cmd_popup_; }
  const std::string& composerCommandPopupTargetSid() const noexcept { return composer_cmd_popup_target_sid_; }
  bool isComposerCommandPopupMain() const noexcept { return composer_cmd_popup_is_main_; }
  void openComposerCommandPopup(ComposerCommandPopup kind,
                                size_t consume_start = std::wstring::npos,
                                size_t consume_end = 0,
                                std::string target_session_id = {},
                                bool is_main_composer = true);
  void closeComposerCommandPopup(bool consume_token = false);
  bool consumeComposerRange(size_t start, size_t end);

private:
  void postUi(el::Slot fn, el::PostScope scope = el::PostScope::Recompose);
  void notifyUiChanged();
  void notifyChatStreamChanged();
  DockWorkbenchState::PostUiFn makeSafePostUi();
  void applyProjectedSessionView(ProjectedSessionView&& view, uint64_t epoch = 0);
  void applyIncrementalTurnTailView(ProjectedSessionView&& tail_view,
                                    uint64_t epoch = 0,
                                    bool finalize_turn = false);
  void prependProjectedHistorySlice(SessionViewProjector::TurnRangeSlice&& slice,
                                    int from_turn,
                                    int to_turn,
                                    int focus_target_turn);
  void captureLiveTurnPrefixSnapshot();
  void expandHistoryWindowAsync(int next_window,
                                uint64_t preserve_anchor_stable_id,
                                int focus_target_turn);
  void loadEarlierTurnRangeAsync(int page_turns,
                                 int to_turn,
                                 uint64_t preserve_anchor_stable_id,
                                 int focus_target_turn);
  bool isSessionIndexFresh(const compat::SessionLogIndex& index,
                           const std::filesystem::path& log_path,
                           bool allow_append_growth) const;
  void invalidateCachedSessionIndex(const std::filesystem::path& log_path) const;
  void loadActiveTrajectoryAsync();
  void offloadTrajectoryRowsAsync();
  void scheduleDeferredHeapTrim();
  void trimCompletedChatHistory();
  void scheduleIdleSessionRelease(const std::string& session_id);
  void cacheCurrentSessionTailSnapshot();
  struct CachedTailViewEntry {
    size_t estimated_bytes = 0;
    std::string session_id;
    std::filesystem::path log_path;
    uint64_t file_size = 0;
    int64_t mtime_ns = 0;
    LiveProjectionPrefs prefs;
    ProjectedSessionView view;
    std::shared_ptr<compat::SessionLogIndex> index;
  };
  std::optional<CachedTailViewEntry> lookupCachedTailView(const std::string& session_id,
                                                          const std::filesystem::path& log_path);
  void invalidateCachedTailView(const std::string& session_id);
  std::shared_ptr<compat::SessionLogIndex> findCachedSessionIndex(const std::filesystem::path& log_path) const;
  void storeCachedSessionIndex(std::shared_ptr<compat::SessionLogIndex> index) const;
  void resetChildrenUnderTurnProcess(uint64_t turn_process_id);
  void foldPreviousTurnsForNextInput();
  uint64_t nextProjectionEpoch() noexcept;
  ProjectedSessionView projectSessionEvents(const std::vector<compat::SessionEvent>& events,
                                            std::string session_id,
                                            std::string workspace_utf8,
                                            bool session_live,
                                            bool include_trajectory = false,
                                            bool skip_initial_system_prompt = false,
                                            int max_materialized_turns = 0) const;
  Result<SessionViewProjector::IndexedLoadResult> projectSessionLogFileIndexed(
      const std::filesystem::path& log_path,
      std::string session_id,
      std::string workspace_utf8,
      bool session_live,
      uint64_t expected_epoch = 0,
      bool include_trajectory = false,
      int max_materialized_turns = 0) const;
  Result<ProjectedSessionView> projectSessionLogFile(const std::filesystem::path& log_path,
                                                     std::string session_id,
                                                     std::string workspace_utf8,
                                                     bool session_live,
                                                     uint64_t expected_epoch = 0,
                                                     bool include_trajectory = false,
                                                     int max_materialized_turns = 0) const;
  void offloadActiveSessionBuffersAsync();
  void rebuildDisplayItemsFromEvents(const std::vector<compat::SessionEvent>& events);
  void reloadActiveSessionProjectionAsync();
  void hydrateColdSessionTitlesAsync();
  void runSessionContentSearchAsync(uint64_t search_gen, std::wstring query_w);
  void refreshSubagentLineageAsync(const std::string& session_id);
  // 把共享目录的当前父会话/活动血缘/所有父行计数派生到 UI 视图缓冲；不读盘、不清其他父行。
  void syncSubagentCatalogDerived();
  struct ForkSourceInfo {
    std::string id;
    std::filesystem::path log_path;
    std::wstring base_title;
  };
  std::optional<ForkSourceInfo> resolveForkSource(const std::string& session_id) const;
  std::unordered_set<std::wstring> collectTakenSessionTitles() const;
  void syncForkedSessionSummary(const SessionListRow& row) const;
  void syncLiveParentBeforeFork(ForkSessionDiskRequest& req) const;
  void forkSessionFromLog(ForkSourceInfo src, ForkCutMode cut_mode, uint64_t target_seq);
  void placeForkedSessionInManualOrders(const std::string& child_id, const std::string& source_id);
  void upsertSessionRow(SessionListRow row, bool move_to_front = true);
  void attachSessionToWorkspace(const std::string& session_id,
                                const std::string& cwd,
                                std::string_view insert_before_session_id = {});
  void rebuildWorkspaceGroups(const std::vector<compat::WorkspaceRecord>& known_workspaces);
  void rebuildModelAndEffortOptions();
  void syncScheduledItemsFromService();
  void persistConfigAsync();
  void persistWorkspaceSnapshotAsync();
  bool defaultTeamModeEnabled() const noexcept;
  void commitSetTeamMode(std::string target_session_id, bool enabled);
  // 按 session_id 隔离的活跃运行态与单一流式观测器状态（执行层与 UI 视口彻底解耦）
  struct SessionRunState {
    struct PreAttachInboxItem {
      std::string id;
      std::string llm_text;
      std::wstring display_text;
      agent::InboxTarget target = agent::InboxTarget::NextTurn;
      std::vector<llm::ContentBlock> blocks;
      std::vector<std::wstring> attachments;
      std::vector<QueuedPromptAttachment> attachment_metas;
    };

    std::string session_id;
    std::filesystem::path log_path;
    std::string workspace_utf8;

    mutable std::mutex mu;
    std::shared_ptr<agent::AgentLoop> loop;
    uint64_t stream_sub_id = 0;
    bool running = false;
    bool tail_holding = false;
    bool is_foreground_driver = false;
    bool primary_enqueued = false;
    bool stop_before_attach = false;
    int64_t started_at_ms = 0;

    // 新会话首轮尚未落盘前的乐观首条提问缓存（供秒切走又秒切回时展示，不误报文件未找到）
    std::wstring pending_initial_prompt;
    std::vector<std::wstring> pending_initial_attachments;

    // 当前步未落盘的流式增量缓存（按 stream_epoch + 字节偏移增量同步至 UI 视口，切回无重复零丢失）
    uint64_t stream_epoch = 1;
    std::string live_text_utf8;
    std::string live_reasoning_utf8;
    std::atomic<bool> stream_ui_pending{false};
    std::atomic<int64_t> last_stream_sync_ms{0};
    std::atomic<int> tool_calls{0};

    std::vector<PreAttachInboxItem> pre_attach_inbox;
    std::unordered_map<std::string, std::vector<std::wstring>> queued_attachments;

    // 单飞节流投影状态（统一承载前台增量投影与切回/后台全量刷新）
    bool proj_dirty = false;
    bool proj_in_flight = false;
    bool proj_finished = false;
    bool proj_clear_stream = false;
    bool proj_asst_settled = false;
    bool proj_has_structural = false;
    int64_t proj_last_run_ms = 0;
    compat::SessionSeq tail_start_seq = 0;
    bool skip_init_sp = false;
    bool use_incremental_tail = false;
    std::unordered_set<std::string> proj_admitted_ids;
  };

  std::shared_ptr<SerialStrand> sessionStrandFor(const std::string& session_id);
  std::shared_ptr<SerialStrand> goalStrandFor(const std::string& session_id);
  enum class SteerItemOutcome { Steered, Gone, HardError };
  static std::vector<QueuedPromptAttachment> buildQueuedAttachmentMetas(const std::vector<std::wstring>& paths);
  static void fillImageDimensionsFromPath(const std::filesystem::path& file_path, int& width, int& height);
  std::vector<QueuedPromptItem> snapshotSessionInbox(std::string_view session_id) const;
  SteerItemOutcome steerOneQueuedItem(const std::string& sid,
                                      bool is_active,
                                      const std::shared_ptr<agent::AgentLoop>& ag,
                                      const std::shared_ptr<SessionRunState>& run,
                                      const std::string& id);
  std::shared_ptr<SessionRunState> findRunState(std::string_view session_id) const;
  std::shared_ptr<agent::AgentLoop> findLiveAgentFor(std::string_view session_id) const;
  bool hasAnyActiveRun() const noexcept;
  void attachRunStreamObserver(const std::shared_ptr<SessionRunState>& run,
                               const std::shared_ptr<agent::AgentLoop>& loop,
                               bool use_incremental_tail,
                               compat::SessionSeq tail_start_seq,
                               bool skip_init_sp);
  void detachRunStreamObserver(const std::shared_ptr<SessionRunState>& run);
  void syncActiveViewportFromRun(const std::shared_ptr<SessionRunState>& run);
  void bindLiveBackgroundSessionIfActive(const std::string& session_id);
  enum class SlashDispatchStatus : uint8_t {
    NotSlashOrPassThrough = 0,
    Handled = 1,
    Rejected = 2,
  };
  SlashDispatchStatus dispatchSlashCommandForSession(const std::string& target_sid,
                                                     bool is_main_composer,
                                                     bool use_complementary,
                                                     std::string& in_out_trimmed,
                                                     std::vector<std::wstring>& in_out_attachments,
                                                     std::function<void(bool)> on_done);
  void deliverBackgroundSessionMessage(const std::string& sid,
                                       std::string message,
                                       std::vector<std::wstring> attachments,
                                       std::function<void(bool)> on_done,
                                       bool use_complementary = false);
  void dispatchBackgroundGoalCommand(const std::string& sid,
                                     const std::filesystem::path& target_log,
                                     const std::string& target_cwd,
                                     const std::string& target_preset,
                                     const std::string& args,
                                     const std::string& raw_input,
                                     std::vector<std::wstring> attachments,
                                     std::function<void(bool)> on_done);
  bool checkVisionImagesForSession(std::string_view session_id,
                                   const std::vector<std::wstring>& attachments);
  bool validateImageBatchForSession(std::string_view session_id,
                                    const std::vector<std::wstring>& existing_atts,
                                    const std::vector<std::wstring>& candidate_imgs);
  void clearSessionDraftOnly(const std::string& sid);
  void consumeSessionDraftAndAttachments(const std::string& sid);
  static std::vector<compat::SessionEvent> makeCommandAuditEvents(compat::SessionSeq start_seq,
                                                                  int64_t ts_ms,
                                                                  const std::string& cmd_id,
                                                                  const std::string& name,
                                                                  const std::string& args,
                                                                  const std::string& raw_input,
                                                                  bool ok,
                                                                  const std::string& result_text);
  // 轻维护通道：在 sessionStrandFor(sid) 内串行写事件，冷会话直写后释放租约（零 LRU 淘汰冲击）
  void mutateSessionOnStrand(
      std::string session_id,
      std::filesystem::path log_path,
      std::function<bool(const std::shared_ptr<agent::AgentLoop>&)> live_fn,
      std::function<std::vector<compat::SessionEvent>(const compat::SessionHeader&, compat::SessionSeq)> cold_events_builder,
      std::function<void(bool)> on_done = {},
      std::function<void(bool, compat::SessionSeq)> on_cold_persisted = {});
  // 重维护通道：在 sessionStrandFor(sid) 内按历史基线权限选项挂载已有会话（专供冷会话 /compact 与 Dock 后台派发）
  Result<std::shared_ptr<agent::AgentLoop>> attachExistingAgentOnStrand(
      const std::string& session_id,
      const std::filesystem::path& log_path,
      const std::string& cwd_utf8,
      const std::string& preset,
      const llm::ModelSelection& sel,
      const compat::NativeUiConfig& cfg);
  void recordCommandAuditAsync(std::string session_id,
                               std::filesystem::path log_path,
                               std::string cmd_id,
                               std::string name,
                               std::string args,
                               std::string raw_input,
                               bool ok,
                               std::string result_text);
  void updateSidebarPendingInteractionBadges();
  std::vector<llm::ContentBlock> encodeAttachmentBlocks(const std::vector<std::wstring>& paths,
                                                        const llm::ModelSelection& sel) const;
  bool tryEnqueueRunningTurn(std::string text,
                             agent::InboxTarget target,
                             std::vector<std::wstring> attachments = {});
  void resolveActiveWorld();
  void bindDockRemotePtySpawner();
  void notifyWorkspaceAddedInGroupIfPending(const std::string& workspace_id,
                                            const std::string& path,
                                            const std::string& path_key);
  void revealPluginSidebarGroupForWorkspace(const std::string& workspace_id, const std::string& path_key);

  std::filesystem::path dsh_home_;
  std::shared_ptr<EventBus> bus_;
  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<compat::SessionStore> session_store_;
  std::shared_ptr<compat::WorkspaceStore> workspace_store_;
  std::shared_ptr<compat::CredentialStore> cred_store_;
  std::shared_ptr<compat::ConfigStore> config_store_;
  std::shared_ptr<compat::AttachmentStore> att_store_;

  ThreadPool pool_;
  std::shared_ptr<SerialStrand> persist_strand_;
  std::mutex session_strands_mu_;
  std::unordered_map<std::string, std::weak_ptr<SerialStrand>> session_strands_;
  std::unordered_map<std::string, std::weak_ptr<SerialStrand>> goal_strands_;
  std::mutex post_turn_refresh_mu_;
  std::stop_source app_stop_;
  std::atomic<bool> shut_down_{false};
  std::shared_ptr<std::atomic<bool>> ui_alive_ = std::make_shared<std::atomic<bool>>(true);

  std::shared_ptr<InteractionGate> interaction_gate_;
  std::shared_ptr<AccountController> account_ctrl_;
  std::shared_ptr<llm::ProviderRegistry> providers_;
  std::shared_ptr<agent::IExecutionWorld> world_;
  std::shared_ptr<exec::WorldRegistry> world_registry_;
  std::shared_ptr<agent::ToolRegistry> tools_;
  std::shared_ptr<agent::SlashCommandRegistry> slash_commands_;
  std::shared_ptr<agent::SessionManager> session_mgr_;
  std::shared_ptr<agent::SessionTurnPump> turn_pump_;
  std::shared_ptr<agent::ScheduleService> schedule_service_;
  struct ArchivedSessionSet {
    mutable std::mutex mu;
    std::unordered_set<std::string> ids;
  };
  std::shared_ptr<ArchivedSessionSet> archived_sessions_sync_ = std::make_shared<ArchivedSessionSet>();
  std::vector<ScheduledItemView> scheduled_items_view_;
  std::string selected_schedule_id_;
  bool schedule_manual_create_open_ = false;
  std::vector<std::string> recent_schedule_tzs_;
  std::shared_ptr<ScheduleDraftStore> schedule_draft_store_;

  mutable std::mutex win_token_mu_;
  el::WindowPostToken win_token_;
  // 窗口绑定前（启动预热阶段）到达的 UI 回调暂存队列，bindWindow 时一次性冲刷到主窗消息循环
  std::vector<std::pair<el::Slot, el::PostScope>> pre_bind_ui_queue_;
  std::atomic<bool> initial_load_started_{false};
  std::optional<el::State<uint64_t>> ui_rev_state_;
  std::optional<el::State<uint64_t>> chat_stream_rev_state_;
  bool transient_theme_override_ = false;
  bool last_system_reduce_motion_ = false;
  compat::NativeUiConfig config_;
  DockWorkbenchState dock_state_;
  std::shared_ptr<plugin::PluginManager> plugin_mgr_;
  std::unique_ptr<UiPluginHost> ui_plugin_host_;
  std::shared_ptr<ConnectorsController> connectors_ctrl_;
  Subscription title_updated_sub_;
  Subscription schedules_changed_sub_;
  Subscription session_disposed_sub_;
  Subscription session_created_sub_;
  Subscription bg_turn_state_sub_;
  Subscription subagent_lifecycle_sub_;

  bool sidebar_open_ = true;
  bool sidebar_search_open_ = false;
  bool dock_focused_ = false;
  bool settings_open_ = false;
  MainPage active_page_ = MainPage::Chat;
  std::string active_plugin_page_id_;
  std::string pending_focus_plugin_id_;
  ConversationTab conversation_tab_ = ConversationTab::Chat;
  SettingsSection settings_section_ = SettingsSection::General;
  SessionFilterMode session_filter_mode_ = SessionFilterMode::Active;
  SessionGroupMode session_group_mode_ = SessionGroupMode::ByWorkspace;
  SessionOrderMode session_order_mode_ = SessionOrderMode::Updated;
  bool sidebar_searching_ = false;
  bool sidebar_search_remote_has_more_ = false;
  uint64_t sidebar_search_rev_ = 1;
  void bumpSidebarSearchRev() noexcept { ++sidebar_search_rev_; }
  void openWorkspaceModal(const std::string& workspace_key, SidebarModalKind kind);
  void ensureKnownWorkspace(const std::string& workspace_key);
  void applyArchiveSessions(const std::vector<std::string>& target_ids);
  uint64_t sidebar_toast_seq_ = 0;
  std::optional<SidebarToastNotice> sidebar_toast_;
  SidebarActionModal sidebar_action_modal_;
  std::optional<std::string> staged_preset_id_;
  bool staged_preset_introduce_ = false;
  std::optional<bool> staged_team_mode_;
  std::optional<std::string> pending_team_disable_session_id_;
  bool hero_worktree_enabled_ = false;
  bool hero_worktree_busy_ = false;
  std::string hero_worktree_origin_ws_;
  std::string hero_worktree_repo_root_;
  std::string hero_worktree_slug_;
  std::string hero_worktree_branch_;
  std::string hero_worktree_path_;
  std::string resolveSessionOriginForId(std::string_view sid) const;
  std::optional<std::string> resolveHeaderPresetForId(std::string_view sid) const;
  std::string active_session_preset_id_ = "standard";
  std::string active_session_origin_;
  std::optional<std::string> active_session_recorded_preset_;
  bool active_session_preset_selectable_ = true;
  std::vector<std::string> active_side_conversation_ids_;
  std::unordered_set<std::string> yielded_preset_notice_sessions_;
  std::unordered_set<std::string> preserved_question_call_ids_;
  std::unordered_set<std::string> notified_sidechat_parents_;
  bool refreshing_plugins_ = false;
  int external_plugin_install_inflight_ = 0;
  bool composer_drop_hovered_ = false;
  bool mcp_import_modal_open_ = false;
  bool mcp_import_busy_ = false;
  bool mcp_import_risk_open_ = false;
  std::function<void()> mcp_import_risk_close_cb_;
  std::string active_session_permission_mode_;
  std::optional<std::string> staged_permission_mode_;
  std::unordered_map<std::string, std::string> pending_session_permission_overrides_;
  std::optional<llm::ModelSelection> staged_model_selection_;
  std::optional<llm::ModelSelection> active_session_model_selection_;
  std::unordered_map<std::string, llm::ModelSelection> pending_session_model_overrides_;
  std::unordered_map<std::string, bool> pending_session_plan_overrides_;
  bool plan_mode_ = false;
  bool loading_sessions_ = true;
  bool loading_active_session_ = false;
  bool session_load_skeleton_visible_ = false;
  std::unordered_map<std::string, SessionScrollMemory> session_scroll_memory_;

  compat::WorkspaceSnapshot workspace_snapshot_;
  std::vector<SessionListRow> sessions_;
  std::vector<compat::WorkspaceRecord> known_workspaces_;
  std::vector<WorkspaceGroup> workspace_groups_;
  std::vector<ChatDisplayItem> active_items_;
  std::unordered_map<uint64_t, bool> collapsed_groups_;
  std::unordered_map<uint64_t, bool> user_collapsed_overrides_;
  std::unordered_map<std::string, std::unordered_set<std::string>> cleared_settled_jobs_;
  std::unique_ptr<MarkdownImageCache> md_image_cache_;
  std::vector<TurnNavItem> active_turn_nav_;
  std::vector<TodoItemView> active_todos_;
  std::optional<agent::GoalRecord> active_goal_;
  std::vector<TrajectoryRow> trajectory_rows_;
  std::vector<SubagentSpawnRecord> active_spawned_subagents_;
  SubagentCatalogStore subagent_catalog_store_;
  mutable std::string subagent_catalog_root_;
  mutable uint64_t subagent_catalog_fp_ = 0;
  mutable int64_t subagent_catalog_built_ms_ = 0;
  bool subagent_catalog_refreshing_ = false;
  bool subagent_catalog_refresh_scheduled_ = false;
  uint64_t subagent_catalog_generation_ = 0;
  std::shared_ptr<std::atomic<int>> subagent_catalog_workers_ = std::make_shared<std::atomic<int>>(0);
  SubagentLineageView active_subagent_lineage_;
  agent::TeamProjection active_team_projection_;
  std::string active_session_id_;
  const SessionListRow* resolveLocateTargetSession() const noexcept;
  void expandWorkspacePathForSession(const std::string& session_id);
  std::string rename_target_session_id_;
  std::string reveal_session_id_;
  std::string reveal_flash_session_id_;
  double reveal_flash_start_ms_ = -1.0;
  std::filesystem::path active_log_path_;
  std::wstring active_session_title_ = L"新会话";
  std::wstring active_workspace_w_;
  bool local_file_poll_armed_ = false;
  std::wstring composer_draft_;
  std::wstring sidebar_filter_;
  std::wstring trajectory_filter_;
  std::wstring schedule_filter_status_ = L"active";
  std::wstring schedule_search_query_;
  std::vector<std::string> managed_cred_refs_;
  std::vector<std::wstring> pending_attachments_;
  std::vector<el::ui::SelectOption> model_select_options_;
  std::vector<el::ui::SelectOption> effort_select_options_;
  TurnStatsView last_turn_stats_;
  SessionStatsSummary session_stats_;
  SessionStatsTable session_stats_table_;
  std::string stats_loaded_sid_;
  uint64_t stats_loaded_gen_ = 0;
  uint64_t stats_load_gen_ = 0;
  bool stats_loading_ = false;
  ContextMeterView context_meter_;

  static constexpr int kDefaultHistoryWindowTurns = 8;
  static constexpr size_t kSessionIndexCacheCapacity = 6;
  static constexpr size_t kCachedTailViewCapacity = 4;
  int active_turn_count_ = 0;
  int active_step_count_ = 0;
  int active_history_window_turns_ = kDefaultHistoryWindowTurns;
  int active_unloaded_turn_count_ = 0;
  int active_loaded_from_turn_ = 1;
  bool loading_older_turns_ = false;
  bool last_switch_was_instant_ = false;
  int active_max_human_turn_ = 0;
  std::unordered_map<std::string, int> active_feedback_by_msg_id_;
  std::unordered_map<std::string, CompactionShadowSeed> active_compaction_shadows_;
  std::vector<std::pair<std::string, nlohmann::json>> active_plugin_records_;
  std::shared_ptr<compat::SessionLogIndex> active_session_index_;
  mutable std::mutex session_index_cache_mu_;
  mutable std::deque<std::shared_ptr<compat::SessionLogIndex>> session_index_cache_;
  std::deque<CachedTailViewEntry> cached_tail_views_;
  uint64_t deferred_heap_trim_gen_ = 0;
  uint64_t session_switch_trim_counter_ = 0;
  int64_t total_session_tokens_ = 0;
  int cache_hit_percent_ = 0;
  int64_t session_duration_ms_ = 0;
  int64_t active_turn_start_ms_ = 0;
  uint64_t active_continuable_error_seq_ = 0;  // 末轮可原地续跑的 turn/end 序号（0 表示不可续跑）
  std::atomic<uint64_t> projection_epoch_{0};
  uint64_t applied_projection_epoch_ = 0;
  uint64_t chat_view_generation_ = 1;
  uint64_t session_switch_seq_ = 1;
  uint64_t navigation_intent_seq_ = 1;  // 同步导航意图序号（在切会话/新建/切页入口即递增，供异步分支防抢占）
  uint64_t composer_focus_request_seq_ = 0;
  int composer_caret_pos_ = -1;
  uint64_t composer_caret_seq_ = 0;
  int composer_caret_target_ = -1;
  uint64_t user_submit_seq_ = 0;
  uint64_t sidebar_search_gen_ = 0;
  std::stop_source sidebar_search_stop_;
  uint64_t trajectory_focus_rev_ = 0;
  uint64_t trajectory_load_gen_ = 0;
  bool trajectory_loading_ = false;
  std::string focused_trajectory_call_id_;

  // 活跃轮次增量投影的冻结历史前缀快照（Turns 1..N-1 保持不可变，续跑期仅增量投影当前轮尾部事件）
  struct LiveTurnPrefixSnapshot {
    bool valid = false;
    std::string session_id;
    size_t item_count = 0;
    size_t nav_count = 0;
    int turn_count = 0;
    int step_count = 0;
    SessionStatsSummary stats;
    int64_t duration_ms = 0;
  };
  LiveTurnPrefixSnapshot live_turn_prefix_;
  uint64_t focused_trajectory_seq_ = 0;
  int preview_turn_override_ = 0;
  std::string initial_models_editor_;
  bool rename_modal_open_ = false;
  bool quit_confirm_open_ = false;
  bool quit_confirm_active_tasks_ = false;
  bool quit_confirm_scheduled_tasks_ = false;
  std::function<void()> quit_confirm_callback_;
  QuotaNoticeState quota_notice_;
  std::unordered_map<std::string, SendErrorNotice> send_error_notices_;
  bool shortcuts_modal_open_ = false;
  bool shortcut_recording_ = false;
  SshWorkspaceModalState ssh_modal_;
  std::unordered_map<std::string, SshConnectionTestUiState> ssh_test_states_;
  bool ssh_forward_busy_ = false;
  std::wstring ssh_forward_error_;

  struct SessionDraftState {
    std::wstring draft;
    std::vector<std::wstring> attachments;
    std::optional<PendingQuoteChip> quote_chip;
  };
  void saveCurrentSessionDraft();
  void restoreSessionDraft(std::string_view session_id);
  void loadPersistedUiState();
  void persistUiPrefsJsonAsync();
  void dispatchPromptTurn(std::string prompt,
                          std::vector<std::wstring> attached_paths,
                          bool use_complementary = false,
                          std::optional<std::string> seed_goal_objective = std::nullopt,
                          bool is_continuation = false);
  void dispatchContinuationTurn();
  void dispatchQueuedSequenceFromIdle(QueuedPromptItem first,
                                      std::vector<QueuedPromptItem> rest);

  utf::IncrementalWStringBuffer streaming_text_;
  utf::IncrementalWStringBuffer streaming_reasoning_;
  uint64_t viewport_stream_epoch_ = 0;
  size_t viewport_synced_text_bytes_ = 0;
  size_t viewport_synced_reasoning_bytes_ = 0;
  std::vector<QueuedPromptItem> queued_prompts_;
  std::unordered_map<std::string, SessionDraftState> session_drafts_;
  std::optional<PendingQuoteChip> pending_quote_chip_;
  bool inspector_crosshair_active_ = false;
  uint64_t focused_chat_node_id_ = 0;
  uint64_t focused_chat_node_rev_ = 0;
  bool focused_chat_node_instant_ = false;
  std::optional<PendingFeedbackModal> pending_feedback_modal_;
  int64_t last_esc_stop_ms_ = 0;
  std::string last_esc_session_id_;
  int last_esc_turn_count_ = -1;
  void syncLiveProjectionPrefs();
  void applyCurrentThemeToUi();
  void scanCrashDumpsOnStartup();
  void initUpdater();
  void openUpdateReadyOrActiveDialog(const std::string& version, uint64_t generation);
  void openUpdateFailureDialog(const update::UpdateSnapshot& snap);

  std::unique_ptr<update::UpdateCoordinator> updater_;
  update::UpdateSnapshot update_snapshot_;
  UpdateDialogState update_dialog_;
  std::string initial_update_config_error_detail_;
  struct StrandUpdateFields {
    bool active = false;
    std::string channel;
    bool unlocked = false;
  };
  std::shared_ptr<StrandUpdateFields> strand_update_fields_ = std::make_shared<StrandUpdateFields>();
  bool update_install_locked_ = false;
  std::shared_ptr<std::atomic<bool>> fork_in_flight_ = std::make_shared<std::atomic<bool>>(false);
  uint64_t update_prompt_check_seq_ = 0;
  uint64_t update_prompt_check_token_ = 0;
  bool update_prompt_after_download_ = false;
  bool pending_ready_prompt_ = false;
  std::optional<update::PendingUpdateHandoff> pending_update_handoff_;
  std::function<void()> update_focus_handler_;
  std::function<void()> update_quit_handler_;
  std::function<bool()> update_window_visible_handler_;

  std::atomic<int> pending_config_saves_{0};

  int crash_dump_count_ = 0;
  bool crash_banner_dismissed_ = false;

  mutable std::mutex proj_prefs_mu_;
  LiveProjectionPrefs live_proj_prefs_;
  mutable std::mutex active_runs_mu_;
  std::unordered_map<std::string, std::shared_ptr<SessionRunState>> active_runs_;
  std::unique_ptr<CuaPipController> cua_pip_;
  ComposerCommandPopup composer_cmd_popup_ = ComposerCommandPopup::None;
  std::string composer_cmd_popup_target_sid_;
  bool composer_cmd_popup_is_main_ = true;
  size_t composer_popup_tok_start_ = std::wstring::npos;
  size_t composer_popup_tok_end_ = 0;
  std::wstring composer_popup_tok_snapshot_;
  struct SkillsCacheEntry {
    std::wstring workspace_w;
    uint64_t dyn_rev = 0;
    uint64_t chat_gen = 0;
    bool remote = false;
    int64_t cached_ms = 0;
    std::vector<SlashCommandUiItem> items;
  };
  mutable std::unordered_map<std::string, SkillsCacheEntry> skills_cache_;
  mutable std::unordered_map<std::string, bool> subagent_continuable_cache_;
  std::unordered_map<std::string, PlanReviewUiState> plan_review_ui_states_;
  bool session_panel_pinned_ = true;  // 会话面板默认固定停靠
  bool session_panel_overlay_open_ = false;
  std::vector<std::string> session_panel_section_order_;
  bool action_card_notice_dismissed_ = false;
  bool voice_onboarding_seen_ = false;
  bool voice_onboarding_modal_open_ = false;
  bool live_reasoning_open_ = false;
  std::wstring active_session_load_error_;
  std::unordered_map<std::string, QuestionWizardDraft> question_wizard_drafts_;
  std::string active_environment_id_;
  std::string active_environment_cwd_;
  float last_window_width_ = 1440.f;
  // 外部插件宿主事件防抖与分组内新建工作区上下文
  bool workspace_initial_scan_done_ = false;
  uint64_t ws_event_debounce_gen_ = 0;
  std::string pending_add_target_mode_;
  std::string pending_add_target_group_;
  // 仅保留当前会话被移出展示窗口的提问，供输入框上下键回溯。
  std::vector<std::pair<int, std::wstring>> earlier_prompts_;
  std::chrono::steady_clock::time_point last_forge_focus_refresh_{};
  std::optional<plugin::CuaEnvStatus> last_cua_env_status_;
};

// 清理 $DSH_HOME/tmp-attachments 下超过 24 小时的临时剪贴板图片（供后台启动线程与控制器共用）
void sweepStaleClipboardAttachmentsIn(const std::filesystem::path& dsh_home);

}  // namespace dsh::ui
