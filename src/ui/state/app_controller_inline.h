#pragma once

// 由 app_controller.h 在 AppController 类体内包含的成员声明与内联实现片段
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
  void resolveApproval(bool approved, std::string reason = {}, bool always_allow = false);
  void resolveUserQuestion(bool cancelled, std::vector<std::vector<std::string>> answers = {});
  bool holdUserQuestionDeadline();
  void resolveSshTofuQuestion(bool trust);
  bool canRetryLastTurn() const noexcept;
  void retryLastTurn();
  // 空闲且收件箱有未消费的下一条/下几步排队消息时，可由主按钮直接恢复队列（不插入新消息）
  bool canResumeQueuedTurn() const noexcept;
  void resumeQueuedTurn();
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
  void handleConfigSaveResult(bool ok,
                              uint64_t generation,
                              std::optional<bool> chat_enabled_snapshot,
                              std::optional<bool> legacy_snapshot);
  void persistWorkspaceSnapshotAsync();
  void refreshWorkspaceStateFromRegistry();
  Result<std::string> resolveWorkspaceRef(const std::string& ref) const;
  void attachSessionToWorkspaceById(const std::string& session_id, const std::string& workspace_id,
                                    std::string_view insert_before_session_id = {});
  bool defaultTeamModeEnabled() const noexcept;
  void applyTeamDefaultPreference(bool enabled);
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
  std::shared_ptr<agent::WorkspaceRegistry> workspace_registry_;
  std::string workspace_registry_startup_error_;
  dsh::Subscription workspace_registry_sub_;
  std::string active_workspace_id_;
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
  std::shared_ptr<agent::PromptLiveSettings> prompt_live_settings_;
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
  Subscription plugin_state_changed_sub_;
  Subscription workspace_session_deleted_sub_;

  bool sidebar_open_ = true;
  bool sidebar_search_open_ = false;
  bool dock_focused_ = false;
  bool settings_open_ = false;
  MainPage active_page_ = MainPage::Chat;
  std::string active_plugin_page_id_;
  std::string pending_focus_plugin_id_;
  std::string plugin_workspace_tab_ = "installed";
  std::string plugin_workspace_selection_;
  std::wstring plugin_workspace_search_;
  float plugin_workspace_sidebar_width_ = 228.f;
  ConversationTab conversation_tab_ = ConversationTab::Chat;
  SettingsSection settings_section_ = SettingsSection::General;
  std::string settings_plugin_section_;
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
  std::atomic<uint64_t> auxiliary_ui_version_{1};
  std::atomic<int> auxiliary_write_pending_{0};
  bool auxiliary_config_resave_needed_ = false;
  uint64_t persist_generation_ = 0;
  uint64_t last_saved_generation_ = 0;
  std::optional<bool> last_saved_chat_enabled_;
  std::optional<bool> last_saved_legacy_enabled_;
  ChatModeError chat_mode_error_ = ChatModeError::None;
  ChatModeError legacy_save_error_ = ChatModeError::None;
  bool active_has_turn_start_ = false;
  bool active_has_request_header_ = false;
  std::string shared_reload_error_;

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
  // 等待用户在欢迎页确认的凭据重置提示；空串表示无待确认提示。
  std::string welcome_notice_;
  bool live_reasoning_open_ = false;
  std::wstring active_session_load_error_;
  std::unordered_map<std::string, QuestionWizardDraft> question_wizard_drafts_;
  std::string active_environment_id_;
  std::string active_environment_cwd_;
  // 环境目录资源检查：UI 渲染只读缓存，实际 stat 放到后台线程，避免在渲染路径持锁扫盘。
  std::string environment_resources_key_;
  std::vector<bool> environment_resources_available_;
  bool environment_resources_check_in_flight_ = false;
  uint64_t environment_resources_check_gen_ = 0;
  std::vector<std::string> collectActiveEnvironmentDirPaths();
  void startEnvironmentResourcesCheck(const std::vector<std::string>& paths, const std::string& key);
  void refreshEnvironmentResourcesCheck();
  // 会话面板变更请求卡片：按 URL 记忆展开/折叠，按会话记忆 >3 的列表展开；首次出现时按 URL 拉取完整快照。
  std::unordered_map<std::string, std::unordered_map<std::string, bool>> forge_card_expanded_by_session_;
  std::unordered_set<std::string> forge_cards_unfolded_;
  std::unordered_set<std::string> forge_requested_urls_;
  // 面板最近一次触发变更请求刷新的会话/工作区上下文；仅在切换时刷新，避免渲染循环发起网络请求。
  std::string session_panel_forge_context_;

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
