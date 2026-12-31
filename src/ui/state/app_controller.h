#pragma once

#include "account/deepseek_account.h"
#include "agent/multi/schedule_service.h"
#include "agent/workspace/workspace_registry.h"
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
#include "ui/state/auxiliary_ui_types.h"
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
struct PromptLiveSettings;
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

// Chat/Legacy 设置保存错误：DefaultProtected 表示当前 Chat 为默认模式时拒绝关闭，SaveFailed 表示最新保存失败
enum class ChatModeError : uint8_t { None, DefaultProtected, SaveFailed };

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
  // 投影层本地化回调：后台投影线程与 UI 共用同一词典解析。
  TrFn projectionTr() const {
    return [this](const wchar_t* zh, const wchar_t* en) {
      return I18nCatalog::shared().translateCopy(zh, en);
    };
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
  // 当前选中的 settings.section 条目 id（设置导航的插件/内置 React 分区）。
  const std::string& activePluginSettingsSection() const noexcept { return settings_plugin_section_; }
  void setPluginSettingsSection(std::string section_id) { settings_plugin_section_ = std::move(section_id); }
  // 插件工作区跨页面保留的标签页、选中条目键与搜索词；标签页与选中键增量持久化于 DSH-N 专属 ui_chat_state.json。
  const std::string& pluginWorkspaceTab() const noexcept { return plugin_workspace_tab_; }
  void setPluginWorkspaceTab(std::string tab);
  const std::string& pluginWorkspaceSelection() const noexcept { return plugin_workspace_selection_; }
  void setPluginWorkspaceSelection(std::string key);
  const std::wstring& pluginWorkspaceSearch() const noexcept { return plugin_workspace_search_; }
  void setPluginWorkspaceSearch(std::wstring search) { plugin_workspace_search_ = std::move(search); }
  // 插件管理左侧导航宽度（对齐上游 228–320px，拖动松手后持久化到 ui_chat_state.json）
  float pluginWorkspaceSidebarWidth() const noexcept { return plugin_workspace_sidebar_width_; }
  void setPluginWorkspaceSidebarWidth(float width, bool persist = true);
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
  // 非空表示 WorkspaceRegistry 打开/加载失败，UI 启动已被拒绝，所有 workspace 读写均不服务。
  const std::string& workspaceRegistryError() const noexcept { return workspace_registry_startup_error_; }

  const std::filesystem::path& dshHome() const noexcept { return dsh_home_; }
  const compat::NativeUiConfig& config() const noexcept { return config_; }
  ChatModeError chatModeError() const noexcept { return chat_mode_error_; }
  ChatModeError legacySaveError() const noexcept { return legacy_save_error_; }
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
  // 从会话面板卡片打开指定 PR/MR 的评审页签（无 URL 时回到 Forge 工作区页）。
  void openForgeChangeRequestReview(const std::string& url, const std::wstring& title);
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
  // 本地安装包/目录升级与回滚（对应上游 registry 更新的本地包等价路径）。
  void updatePluginFromPathAsync(std::filesystem::path src_path,
                                 std::function<void(Result<plugin::PluginUpdateInfo>)> on_done = {});
  void rollbackPluginAsync(std::string plugin_id,
                           std::function<void(Result<plugin::PluginUpdateInfo>)> on_done = {});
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

  // 辅助模型设置：Host 快照（共享行 + 各任务行 + 目录 + 自动预览）、单行 revision 写入与重载。
  // 页面只渲染本插件声明的任务；Models 页只使用共享行。
  AuxiliaryUiSnapshot auxiliaryUiSnapshot() const;
  AuxiliaryWriteOutcome saveAuxiliaryRow(std::string_view ns,
                                         const compat::AuxiliaryRowEdit& edit,
                                         std::string_view expected_revision);
  void saveAuxiliaryRowAsync(std::string ns,
                             compat::AuxiliaryRowEdit edit,
                             std::string expected_revision,
                             std::function<void(AuxiliaryWriteOutcome)> on_done);
  std::string reloadAuxiliary();
  void bumpAuxiliaryUiVersion() noexcept { auxiliary_ui_version_.fetch_add(1, std::memory_order_acq_rel); }

  // 线程安全实时投影配置快照（供后台流式回调在设置变更后即时生效）
  struct LiveProjectionPrefs {
    std::string step_display_mode = "standard";
    std::string step_collapse_timing = "after_turn";
    std::string folded_replies = "all";
    bool english = false;
    std::string language;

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
  // 按 settings.section id 打开设置：内置分区 id 或已注册的插件分区；未知 id 打开默认分区。
  void openSettingsById(const std::string& section_id);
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
  // 凭据文档被重置后记录一条待确认的欢迎页提示；状态持久化到 ui_chat_state.json，用户确认后清除。
  void announceCredentialsReset();
  bool welcomeNoticePending() const noexcept { return welcome_notice_ == "credentials-reset"; }
  void acknowledgeWelcomeNotice();
  std::wstring welcomeNoticeMessage() const;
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
  Result<nlohmann::json> buildSessionsJsonSnapshot(const nlohmann::json& filter = nlohmann::json::object()) const;
  nlohmann::json buildActiveSessionJson() const;
  nlohmann::json buildActivePageJson() const;
  void openSshWorkspaceModalForGroup(std::string mode_id, std::string group_id);
  nlohmann::json pickAndAddWorkspaceFolderForGroup(std::string mode_id, std::string group_id);
  Result<std::string> addWorkspaceFolderChecked(std::string path, bool accept_installation_directory = false);
  Result<void> renameWorkspaceDirect(const std::string& key_or_id, std::wstring new_name);
  Result<void> removeWorkspaceDirect(const std::string& key_or_id);
  Result<nlohmann::json> updateWorkspaceEnvironment(const nlohmann::json& params);
  Result<nlohmann::json> checkWorkspaceResources(const nlohmann::json& params) const;
  Result<void> setSessionPinnedDirect(const std::string& session_id, bool pinned);
  void schedulePublishWorkspacesEvent();
  void publishHostEvent(std::string topic, nlohmann::json data);
  void closeSidebarActionModal();
  void reloadAgentPresets();
  void setDefaultAgentPreset(std::string preset_id);
  void setLegacyPresetsEnabled(bool enabled);
  void setChatModeEnabled(bool enabled);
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
  void addWorkspaceFolder(std::string path, bool accept_installation_directory = false);
  bool needsInstallationConfirmation(const std::string& path) const;
  void confirmInstallationDirectory();
  void chooseAgainInstallationDirectory();
  void openEditWorkspaceModal(const std::string& workspace_ref);
  Result<void> saveWorkspaceEdit(const std::string& workspace_id, std::wstring new_name,
                                 const std::vector<std::string>& folder_paths,
                                 bool accept_installation_directory = false);
  std::vector<std::string> unavailableWorkspaceFolders(const std::vector<std::string>& folder_paths) const;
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
  Result<void> reorderWorkspace(const std::string& src_key, const std::string& target_key, bool insert_after);
  void reorderSession(const std::string& scope_key,
                      const std::string& src_id,
                      const std::string& target_id,
                      bool insert_after);
  void switchActiveWorkspace(const std::string& path);
  void selectSession(const std::string& session_id);
  void createNewSession();
  void createNewSessionInWorkspace(const std::string& workspace_path);
  void createNewSessionInWorkspaceById(const std::string& workspace_id);
  Result<void> createSessionInWorkspaceChecked(const std::string& workspace_ref);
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
  void openSessionInDock(std::string_view session_id, std::wstring title = {}, el::dock::PaneId pane = {},
                         el::dock::OpenMode open_mode = el::dock::OpenMode::Foreground);
  // 标签首次挂载/renderTab 时按需物化重型内容（文件控制器与异步加载、浏览器 WebView、终端模型）
  void ensureDockTabMaterialized(const el::dock::DockTab& tab);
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
  void requestDeleteSession(const std::string& session_id);
  void confirmDeleteSession();
  void removeDeletedSessionRows(const std::vector<std::string>& session_ids);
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
  // 会话面板变更请求卡片：>3 折叠与单卡展开状态按会话记忆，面板隐藏后仍保留。
  bool forgeCardsUnfolded(const std::string& session_id) const;
  void setForgeCardsUnfolded(const std::string& session_id, bool unfolded);
  bool forgeCardExpanded(const std::string& session_id, const std::string& key, bool default_value) const;
  void setForgeCardExpanded(const std::string& session_id, const std::string& key, bool expanded);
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

#include "ui/state/app_controller_inline.h"
};

// 清理 $DSH_HOME/tmp-attachments 下超过 24 小时的临时剪贴板图片（供后台启动线程与控制器共用）
void sweepStaleClipboardAttachmentsIn(const std::filesystem::path& dsh_home);

}  // namespace dsh::ui
