#pragma once

#include "agent/execution_world.h"
#include "agent/managed_process.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/config_store.h"
#include "el/dock/model.h"
#include "el/docx/document.h"
#include "el/pdf/document.h"
#include "el/pptx/presentation.h"
#include "el/spreadsheet/workbook.h"
#include "el/terminal/model.h"
#include "el/terminal/pty.h"
#include "plugin/services/browser_service.h"
#include "el/ui.h"
#include "ui/model/view_types.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

struct BrowserVisualState;

enum class FilePreviewKind : uint8_t {
  Code = 0,
  Html = 1,
  Markdown = 2,
  Image = 3,
  Pdf = 4,
  Spreadsheet = 5,
  UnsupportedBinary = 6,
  OfficePdf = 7,
  WordDoc = 8,
  Presentation = 9,
};

// 文件读取/元数据失败分类
enum class FileLoadFailureKind : uint8_t {
  None = 0,
  NotFound = 1,
  NotRegularFile = 2,
  NotText = 3,
  TooLarge = 4,
  Unavailable = 5,
};

struct OpenFileTab {
  std::wstring path;
  std::wstring local_preview_path;
  std::wstring file_url;
  std::wstring language;
  std::wstring content;
  FilePreviewKind preview_kind = FilePreviewKind::Code;
  bool binary_spreadsheet = false;
  bool preview_mode = true;
  bool word_wrap = true;
  bool auto_refresh = true;
  bool read_only = false;
  bool truncated = false;
  uint64_t total_bytes = 0;
  bool dirty = false;
  bool loading = false;
  bool reload_in_flight = false;
  bool has_content = false;
  double loading_started_ms = 0.0;  // 进入加载态的单调时间戳（用于 100ms 延迟显现加载环，消除小文件闪烁）
  uint64_t load_seq = 0;            // 异步加载代数，屏蔽乱序过期回调覆盖新状态
  uint64_t reload_rev = 0;
  // 读取失败态（无内容时展示居中空态）与元数据失败态（已有内容时在路径栏上方展示横幅）
  FileLoadFailureKind load_failure = FileLoadFailureKind::None;
  std::wstring load_failure_msg;
  uint64_t load_failure_limit_bytes = 0;
  FileLoadFailureKind meta_failure = FileLoadFailureKind::None;
  std::wstring meta_failure_msg;
  bool is_remote = false;
  // 远端文件所属执行主机（profile id）；资源键按 ssh://<hostId><path> 分区，本地文件为空。
  std::string host_id;
  // 磁盘外部变更侦测快照（本地文件打开/重载/保存时刷新）
  int64_t disk_mtime_ns = 0;
  uint64_t disk_size = 0;
  bool externally_modified = false;
  std::shared_ptr<el::ui::CodeEditorController> controller;
  std::shared_ptr<el::ui::WebViewController> webview_ctrl;
  std::shared_ptr<el::pdf::PdfDocument> pdf_doc;
  std::shared_ptr<el::spreadsheet::Workbook> workbook;
  std::shared_ptr<el::docx::Document> word_doc;
  std::shared_ptr<el::pptx::Presentation> ppt_doc;
  std::wstring office_pdf_error;

  bool isReadOnly() const noexcept {
    return read_only || truncated || !has_content || load_failure != FileLoadFailureKind::None ||
           binary_spreadsheet ||
           preview_kind == FilePreviewKind::UnsupportedBinary ||
           preview_kind == FilePreviewKind::OfficePdf ||
           preview_kind == FilePreviewKind::WordDoc ||
           preview_kind == FilePreviewKind::Presentation ||
           preview_kind == FilePreviewKind::Pdf ||
           preview_kind == FilePreviewKind::Image;
  }
};

// 浏览器页签当前已下发到 WebView2 的 CDP 移动端仿真模式（区分 Phone 与 Tablet UA）
enum class ViewportCdpUaMode : uint8_t {
  None = 0,
  Phone = 1,
  Tablet = 2,
};

// 虚拟视口舞台留白边距（单一数据源，供 NativeWebView、持久化恢复与视觉覆盖层共用）
inline constexpr float kBrowserViewportStagePadding = 14.f;

// 将 DSH-N 视口规格转换为 elcpp 虚拟视口参数
inline el::WebViewVirtualViewport toElVirtualViewport(const plugin::BrowserViewportSpec& spec) noexcept {
  el::WebViewVirtualViewport out{};
  if (spec.active()) {
    out.width = spec.width;
    out.height = spec.height;
    out.stagePadding = kBrowserViewportStagePadding;
  }
  return out;
}

// 按视口规格判定对应的 CDP 移动端 UA 档位（宽与高均 >= 600 视为平板，否则视为手机）
inline ViewportCdpUaMode resolveViewportCdpMode(const plugin::BrowserViewportSpec& spec) noexcept {
  if (!spec.active() || !spec.mobile) return ViewportCdpUaMode::None;
  return (spec.width >= 600 && spec.height >= 600) ? ViewportCdpUaMode::Tablet : ViewportCdpUaMode::Phone;
}

struct BrowserTabState {
  std::wstring tab_key;
  std::string owner_session_id;
  std::wstring url;
  std::wstring draft_url;
  std::wstring title;
  std::wstring load_error;
  bool can_go_back = false;
  bool can_go_forward = false;
  bool loading = false;
  bool address_focused = false;
  bool persistent_callbacks_bound = false;
  bool needs_restore = false;  // 跨重启恢复的浏览器页签，等待用户点击恢复加载
  plugin::BrowserViewportSpec viewport;          // 虚拟视口仿真参数（默认 responsive 自适应）
  ViewportCdpUaMode viewport_cdp_mode = ViewportCdpUaMode::None;  // 已下发到 CDP 的移动端仿真档位
  uint64_t viewport_apply_gen = 0;               // 视口变更代数，屏蔽乱序过期 CDP 回调
  std::shared_ptr<el::ui::WebViewController> controller;
  std::shared_ptr<BrowserVisualState> visual_state;
};

struct TerminalTabState {
  std::wstring content_id;
  std::wstring shell_kind;   // L"powershell" / L"cmd" / L"bash" / L"ssh:<host_id>"
  std::wstring working_dir;
  std::string ssh_host_id;
  std::string ssh_remote_dir;
  // 非空表示绑定到 PersistentTerminalService 管理的 Agent 持久终端
  std::string agent_term_id;
  std::string agent_owner_session_id;
  std::wstring agent_display_name;
  bool agent_user_controlled = false;
  bool agent_released = false;  // 用户接管态被 terminal_close 释放，转为普通用户终端继续运行
  uint64_t spawn_gen = 0;
  bool started = false;
  bool exited = false;
  bool killed = false;
  bool restored_missing = false;  // 跨重启恢复后原终端进程已不存在
  int exit_code = 0;
  std::shared_ptr<el::terminal::TerminalModel> model;
  std::unique_ptr<el::terminal::PtyProcess> pty;
  std::unique_ptr<agent::IWorldPtySession> remote_pty;
};

// 按窗格独立持有的文件导航状态
struct PaneNavigatorState {
  bool open = false;
  float width = 260.f;  // 默认文件导航栏宽度 260px
  bool search_bar_open = false;
  std::wstring search_query;
};

// 工作区文件搜索过滤排除规则
struct FileExclusionRule {
  std::wstring pattern;
  bool enabled = true;
};

// 按会话独立持有的右侧面板表面状态
struct SubagentTabMeta {
  std::string parent_session_id;
  std::string mode;
  bool empty() const noexcept { return parent_session_id.empty() && mode.empty(); }
};

struct SessionDockSurface {
  std::shared_ptr<el::dock::DockModel> model;
  bool expanded = false;
  bool fullscreen = false;
  std::unordered_map<uint64_t, PaneNavigatorState> pane_nav;
  std::unordered_map<std::string, SubagentTabMeta> subagent_tabs;  // 子代理 session 页签资源元数据
  // 标签打开方式（运行期导航元数据，按 TabId.v 记录，不写入 DockModel JSON）
  std::unordered_map<uint64_t, el::dock::OpenMode> tab_open_modes;
};

// 右侧工作台领域状态机（按会话独立布局与持久化、本地与远程 SFTP 文件树及预览、本地与 SSH 交互终端、内置浏览器）
class DockWorkbenchState {
public:
  using PostUiFn = std::function<void(el::Slot, el::PostScope)>;
  using RemotePtySpawnerFn = std::function<void(
      std::string host_id,
      std::string remote_dir,
      int cols,
      int rows,
      agent::IWorldPtySession::DataCallback on_data,
      agent::IWorldPtySession::ExitCallback on_exit,
      std::function<void(Result<std::unique_ptr<agent::IWorldPtySession>>)> on_opened)>;

  DockWorkbenchState();
  ~DockWorkbenchState();

  DockWorkbenchState(const DockWorkbenchState&) = delete;
  DockWorkbenchState& operator=(const DockWorkbenchState&) = delete;

  void setCacheRoot(std::filesystem::path cache_root) { cache_root_ = std::move(cache_root); }
  void setStorageRoot(std::filesystem::path storage_root) { storage_root_ = std::move(storage_root); }
  void setRemotePtySpawner(RemotePtySpawnerFn fn) { remote_pty_spawner_ = std::move(fn); }

  void initDefaultTabs();
  void setEnglish(bool english);
  void switchSession(const std::string& session_id, std::wstring_view workspace_root = {});
  std::vector<std::wstring> takePendingAsyncRestoreFiles();
  bool hasLocalOpenFiles() const noexcept;
  void bindDraftSession(const std::string& new_session_id);
  void resetToNewDraftSession();
  void closeAllTerminals();

  // 当前会话右侧栏展开与全屏态（按会话独立保存并持久化）
  bool isExpanded() const noexcept { return current_surface_ ? current_surface_->expanded : false; }
  bool isFullscreen() const noexcept { return current_surface_ ? current_surface_->fullscreen : false; }
  bool hasFloatingPanes() const noexcept { return dock_model_ && !dock_model_->state().floats.empty(); }
  void setExpanded(bool expanded);
  void setFullscreen(bool fullscreen);
  void handleLayoutChanged();
  void persistCurrentSessionLayout() const;
  void persistSessionLayout(std::string_view session_id) const;

  // 重复揭示已显示标签时的 600ms 窗格闪烁信号
  el::dock::PaneId flashPaneId() const noexcept { return flash_pane_id_; }
  uint64_t flashSerial() const noexcept { return flash_serial_; }
  void triggerPaneFlash(el::dock::PaneId pane_id);

  // 「开始」引导页卡片钉选管理（files 固定不可取消）
  bool isGuideCardPinned(std::wstring_view card_id) const;
  void setGuideCardPinned(const std::wstring& card_id, bool pinned);

  const std::shared_ptr<el::dock::DockModel>& dockModel() const noexcept { return dock_model_; }

  // 按窗格独立的文件导航与搜索状态
  PaneNavigatorState& paneNavigator(el::dock::PaneId pane_id);
  const PaneNavigatorState& paneNavigator(el::dock::PaneId pane_id) const;
  bool paneNavigatorOpen(el::dock::PaneId pane_id = {}) const;
  void setPaneNavigatorOpen(el::dock::PaneId pane_id, bool open);
  float paneNavigatorWidth(el::dock::PaneId pane_id) const;
  void setPaneNavigatorWidth(el::dock::PaneId pane_id, float width);
  bool isFilesSearchOpen(el::dock::PaneId pane_id = {}) const;
  void setFilesSearchOpen(el::dock::PaneId pane_id, bool open);
  void toggleFilesSearch(el::dock::PaneId pane_id = {});
  const std::wstring& fileTreeFilter(el::dock::PaneId pane_id = {}) const;
  void setFileTreeFilter(el::dock::PaneId pane_id, std::wstring text);

  // 工作区文件树与排除规则
  bool showHiddenFiles() const noexcept { return show_hidden_files_; }
  bool respectGitignore() const noexcept { return respect_gitignore_; }
  const std::vector<FileExclusionRule>& exclusionRules() const noexcept { return exclusion_rules_; }
  void toggleShowHiddenFiles();
  void setRespectGitignore(bool respect);
  void addExclusionRule(std::wstring pattern);
  void toggleExclusionRule(size_t index);
  void removeExclusionRule(size_t index);

  std::vector<FileTreeRow> buildVisibleFileTreeRows(std::wstring_view query,
                                                    size_t* out_match_count = nullptr,
                                                    bool* out_hidden_left_out = nullptr,
                                                    bool* out_excluded_left_out = nullptr) const;
  const std::vector<FileTreeRow>& visibleFileTreeRows() const noexcept { return file_tree_rows_; }
  const std::vector<std::string>& workspaceFilesUtf8() const noexcept { return workspace_files_cache_; }
  const std::vector<std::wstring>& workspaceFilesWide() const noexcept { return workspace_files_w_; }
  uint64_t workspaceFilesVersion() const noexcept { return file_scan_gen_; }
  std::wstring resolveWorkspaceFileMention(std::wstring_view token) const;
  void revealWorkspaceDirInFilesTab(std::wstring_view rel_dir);

  // 终端与浏览器偏好及查询
  const std::wstring& preferredShell() const noexcept { return preferred_shell_; }
  void setPreferredShell(std::wstring shell_kind);
  const std::vector<std::pair<std::string, std::wstring>>& discoverAvailableShells() const;

  const OpenFileTab* findOpenFile(std::wstring_view content_id) const;
  OpenFileTab* findOpenFileMut(std::wstring_view content_id);
  TerminalTabState* findTerminal(std::wstring_view content_id);
  const TerminalTabState* findTerminal(std::wstring_view content_id) const;
  BrowserTabState* findBrowser(std::wstring_view content_id);
  const BrowserTabState* findBrowser(std::wstring_view content_id) const;
  const CompactionPreviewTab* findCompactionPreview(std::wstring_view content_id) const;
  const TurnDiffReviewTab* findTurnDiffReview(std::wstring_view content_id) const;
  TurnDiffReviewTab* findTurnDiffReviewMut(std::wstring_view content_id);

  // 本地已打开文件外部修改与删除检测（自动刷新生效或状态变化时返回 true）
  bool pollLocalOpenFilesExternalChanges(agent::IExecutionWorld* world = nullptr);

  // 文件树操作
  void toggleDirExpanded(const std::wstring& rel_dir);
  void setDefaultExpandedDir(const std::wstring& rel_dir, bool expanded = true);
  void rebuildFileTreeRows();

  // 标签生命周期
  bool canAddTabInPane(el::dock::PaneId pane_id) const;
  el::dock::TabId openGuideInPane(el::dock::PaneId pane_id = {});
  el::dock::TabId openFilesTab(el::dock::PaneId preferred_pane = {}, el::dock::TabId replace_tab = {});
  el::dock::TabId openTerminalTab(const std::wstring& working_dir,
                                  PostUiFn post_ui,
                                  std::wstring shell_kind = {},
                                  el::dock::PaneId preferred_pane = {},
                                  el::dock::TabId replace_tab = {});
  el::dock::TabId openBrowserTab(std::wstring initial_url = {},
                                 el::dock::PaneId preferred_pane = {},
                                 el::dock::TabId replace_tab = {});
  el::dock::TabId openPluginTab(std::wstring_view kind,
                                std::wstring_view title = {},
                                el::dock::PaneId preferred_pane = {},
                                el::dock::TabId replace_tab = {});
  // 打开独立 PR / MR 评审页签（支持多个不同 URL 在右侧栏并排打开）
  el::dock::TabId openForgeReviewTab(std::wstring_view pr_url,
                                     std::wstring title = {},
                                     el::dock::PaneId preferred_pane = {});
  el::dock::TabId openSessionTab(std::string_view session_id,
                                 std::wstring title,
                                 el::dock::PaneId preferred_pane = {},
                                 SubagentTabMeta subagent_meta = {},
                                 el::dock::OpenMode open_mode = el::dock::OpenMode::Foreground);
  // 查询当前会话标签的运行期打开方式（未记录时返回 Foreground）
  el::dock::OpenMode tabOpenMode(el::dock::TabId tab_id) const;
  // 首次挂载/renderTab 前确保标签重型状态物化；返回 true 表示文件仍需异步重载回填
  bool ensureTabMaterialized(const el::dock::DockTab& tab);
  // 子代理会话优先在新窗格打开；已有页签则聚焦，无法再分屏时复用当前窗格。
  el::dock::TabId openSubagentChatTab(std::string_view session_id,
                                       std::wstring title,
                                       SubagentTabMeta subagent_meta = {});
  // 当前会话右侧栏中，某个 session 页签携带的子代理资源元数据（无则返回 nullptr）。
  const SubagentTabMeta* findSubagentTabMeta(std::string_view session_id) const;
  el::dock::TabId openScheduleTaskTab(std::string_view task_id,
                                      std::wstring title,
                                      el::dock::PaneId preferred_pane = {});
  bool closeScheduleTaskTab(std::string_view task_id);
  void updateScheduleTaskTabTitle(std::string_view task_id, std::wstring title);
  bool floatActiveTab();
  el::dock::TabId openCompactionPreviewTab(CompactionPreviewTab data,
                                           el::dock::PaneId preferred_pane = {});
  el::dock::TabId openTurnDiffReviewTab(TurnDiffReviewTab data,
                                        el::dock::PaneId preferred_pane = {});
  el::dock::TabId splitPaneWithGuide(el::dock::PaneId target_pane = {});

  void handleTabClosed(const el::dock::DockTab& tab);
  bool closeSessionTab(std::string_view session_id);
  bool closeActiveTab();
  void syncClosableStates();
  void rememberSubagentTabMeta(std::string_view session_id, const SubagentTabMeta& meta);

  // 文件打开、预览切换与保存（支持 replace_tab 原地替换当前预览页）
  void openWorkspaceFileAsync(ThreadPool& pool,
                              std::shared_ptr<agent::IExecutionWorld> world,
                              std::wstring_view rel_or_abs_path,
                              size_t flash_line,
                              el::dock::PaneId preferred_pane,
                              PostUiFn post_ui,
                              std::function<void(Result<void>)> on_done,
                              el::dock::TabId replace_tab = {});
  void reloadOpenFileAsync(ThreadPool& pool,
                           std::shared_ptr<agent::IExecutionWorld> world,
                           std::wstring_view content_id,
                           PostUiFn post_ui,
                           std::function<void(Result<void>)> on_done);
  Result<void> openConfigFile(const std::filesystem::path& dsh_home,
                              compat::ConfigStore& cfg_store,
                              const compat::NativeUiConfig& current_cfg);
  void toggleOpenFilePreviewMode(std::wstring_view content_id);
  void setOpenFilePreviewMode(std::wstring_view content_id, bool preview_mode);
  void toggleOpenFileWordWrap(std::wstring_view content_id);

  bool updateOpenFileContent(std::wstring_view content_id, std::wstring new_content);
  void saveOpenFileAsync(ThreadPool& pool,
                         std::shared_ptr<agent::IExecutionWorld> world,
                         std::wstring_view content_id,
                         PostUiFn post_ui,
                         std::function<void(Result<void>)> on_done);

  // 终端与浏览器实例控制
  void ensureTerminalStarted(std::wstring_view content_id, const std::wstring& fallback_dir, PostUiFn post_ui);
  void restartTerminal(std::wstring_view content_id, PostUiFn post_ui);
  void clearTerminal(const std::wstring& tab_id);
  void killTerminal(const std::wstring& tab_id);
  // Agent 持久终端页签接入与实时状态同步（实现于 app_controller_dock.cpp）
  TerminalTabState* openAgentTerminalTab(std::string_view owner_session_id,
                                         std::string_view term_id,
                                         std::wstring title,
                                         std::wstring working_dir,
                                         std::function<void(std::string_view bytes)> on_user_input,
                                         bool* out_newly_opened = nullptr);
  void appendAgentTerminalOutput(std::string_view term_id, std::string_view chunk);
  void updateAgentTerminalState(std::string_view term_id, bool user_controlled, bool alive, int exit_code);
  void markAgentTerminalReleased(std::string_view term_id);
  void closeAgentTerminalTab(std::string_view term_id);
  std::shared_ptr<el::dock::DockModel> findSessionDockModel(std::string_view session_id) const;
  void setBrowserDraft(std::wstring_view content_id, std::wstring draft);
  void setBrowserAddressFocused(std::wstring_view content_id, bool focused);
  void navigateBrowser(std::wstring_view content_id, std::wstring raw_url);
  void restoreBrowserTab(std::wstring_view content_id);
  void updateBrowserMeta(std::wstring_view content_id,
                         const std::wstring* url,
                         const std::wstring* title,
                         const bool* can_back,
                         const bool* can_forward,
                         const bool* loading);

  // 按会话隔离的内置浏览器管理
  struct SessionBrowserRef {
    std::wstring content_id;
    bool active = false;
    BrowserTabState* state = nullptr;
  };
  std::vector<SessionBrowserRef> listSessionBrowsers(std::string_view session_id);
  BrowserTabState* ensureSessionBrowser(std::string_view session_id,
                                        std::wstring_view preferred_content_id,
                                        bool create_new,
                                        std::wstring initial_url,
                                        bool* out_newly_opened = nullptr);
  BrowserTabState* openPopupSessionBrowser(std::string_view session_id,
                                           std::wstring_view opener_content_id,
                                           std::wstring initial_url);
  BrowserTabState* selectSessionBrowser(std::string_view session_id, std::wstring_view content_id);
  bool closeSessionBrowser(std::string_view session_id, std::wstring_view content_id);
  void disposeSessionBrowsers(std::string_view session_id);
  void closeAllBrowsers();
  const std::string& currentSessionKey() const noexcept { return current_session_key_; }

  // 后台扫描本地或远程 SFTP 工作区文件树
  void refreshWorkspaceFilesAsync(ThreadPool& pool,
                                  std::shared_ptr<agent::IExecutionWorld> world,
                                  std::stop_token stop,
                                  PostUiFn post_ui);

  static void openExternal(std::wstring_view path_or_url);

private:
  std::shared_ptr<el::dock::DockModel> createEmptySessionModel();
  std::shared_ptr<SessionDockSurface> createFreshSessionSurface();
  std::shared_ptr<SessionDockSurface> ensureSessionSurface(std::string_view session_id);
  std::shared_ptr<el::dock::DockModel> ensureSessionModel(std::string_view session_id);
  void ensureDockedPaneSeededIfExpanded(SessionDockSurface& surf);
  size_t countDockedTabs(const el::dock::DockModel& model) const;
  bool isTabCurrentlyVisible(const el::dock::DockModel& model, el::dock::TabId tid) const;
  void flashIfAlreadyVisible(const el::dock::DockModel& model, el::dock::TabId tid);
  std::filesystem::path sessionLayoutFilePath(std::string_view session_id) const;
  bool tryLoadSessionSurfaceFromDisk(std::string_view session_id, SessionDockSurface& out_surf);
  void saveSessionSurfaceToDisk(std::string_view session_id, const SessionDockSurface& surf) const;
  void schedulePersistSessionLayout(std::string_view session_id) const;
  void flushPendingLayoutSaves() const;
  void hydrateRestoredTabs(const std::string& session_id, el::dock::DockModel& model, bool surface_expanded);
  // 按需物化恢复的单个文件页签数据；返回 true 表示远端/重型文档需后续异步重载
  bool materializeRestoredFileIfNeeded(const std::wstring& content_id);

  void spawnPtyForTerminal(TerminalTabState& st, PostUiFn post_ui);
  void closeTerminalHandles(TerminalTabState& st);
  el::dock::TabId findActiveGuideInPane(el::dock::PaneId pane_id) const;
  bool isContentReferencedInAnySession(std::wstring_view kind, std::wstring_view content_id) const;
  std::wstring builtinTitle(std::wstring_view zh, std::wstring_view en) const;
  void syncBuiltinTitlesInModel(el::dock::DockModel& model);
  void rebuildWorkspaceLookupIndex();
  void activateLoadedFileTab(const std::wstring& key,
                             const std::wstring& title,
                             std::optional<OpenFileTab> fresh_tab,
                             size_t flash_line,
                             el::dock::PaneId preferred_pane,
                             el::dock::TabId replace_tab = {});
  void updateFileTabInSession(const std::string& session_key,
                              const std::wstring& prelim_key,
                              const std::wstring& final_key,
                              const std::wstring& title,
                              OpenFileTab fresh_tab,
                              size_t flash_line);
  el::dock::PaneId resolveEffectivePaneId(el::dock::PaneId pane_id) const;
  bool matchesExclusionRules(std::wstring_view rel_path) const;

  std::filesystem::path cache_root_;
  std::filesystem::path storage_root_;
  std::wstring active_workspace_root_;
  std::vector<std::wstring> pending_async_restore_files_;
  std::shared_ptr<bool> alive_token_ = std::make_shared<bool>(true);
  RemotePtySpawnerFn remote_pty_spawner_;
  std::shared_ptr<SessionDockSurface> current_surface_;
  std::shared_ptr<el::dock::DockModel> dock_model_;
  std::unordered_map<std::string, std::shared_ptr<SessionDockSurface>> session_surfaces_;
  std::string current_session_key_ = "__draft__";
  bool english_ = false;

  el::dock::PaneId flash_pane_id_{};
  uint64_t flash_serial_ = 0;

  std::unordered_map<std::wstring, OpenFileTab> open_files_;
  std::unordered_map<std::wstring, std::unique_ptr<TerminalTabState>> terminals_;
  std::unordered_map<std::wstring, BrowserTabState> browsers_;
  std::unordered_map<std::wstring, CompactionPreviewTab> compaction_tabs_;
  std::unordered_map<std::wstring, TurnDiffReviewTab> diff_review_tabs_;
  std::unordered_set<std::wstring> unpinned_guide_cards_;

  std::wstring preferred_shell_ = L"powershell";
  uint64_t next_instance_id_ = 1;
  uint64_t file_load_seq_ = 0;
  uint64_t file_scan_gen_ = 0;
  mutable std::unordered_set<std::string> dirty_layout_sessions_;
  mutable bool persist_flush_scheduled_ = false;

  bool show_hidden_files_ = false;
  bool respect_gitignore_ = true;
  std::vector<FileExclusionRule> exclusion_rules_ = {
      {L"node_modules", true},
      {L".git", true},
      {L"dist", true},
      {L"build", true},
  };
  PaneNavigatorState fallback_nav_;
  std::unordered_map<std::wstring, bool> expanded_dirs_;
  std::vector<FileTreeRow> file_tree_rows_;
  std::vector<std::string> workspace_files_cache_;
  std::vector<std::wstring> workspace_files_w_;
  std::unordered_map<std::wstring, std::wstring> ws_exact_index_;
  std::unordered_map<std::wstring, std::wstring> ws_basename_index_;
};

}  // namespace dsh::ui
