// AppController 右侧多标签工作台（Dock）领域动作委托
#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/session_manager.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/runtime/persistent_shell.h"
#include "plugin/services/forge_service.h"
#include "plugin/services/session_ext_services.h"
#include "ui/plugin_ui/ui_plugin_host.h"

#include <chrono>
#include <filesystem>
#include <thread>

namespace dsh::ui {

void AppController::setFileTreeFilter(std::wstring text, el::dock::PaneId pane_id) {
  dock_state_.setFileTreeFilter(pane_id, std::move(text));
  notifyUiChanged();
}

void AppController::toggleFilesSearch(el::dock::PaneId pane_id) {
  dock_state_.toggleFilesSearch(pane_id);
  notifyUiChanged();
}

void AppController::setFilesSearchOpen(bool open, el::dock::PaneId pane_id) {
  dock_state_.setFilesSearchOpen(pane_id, open);
  notifyUiChanged();
}

void AppController::setPaneNavigatorOpen(el::dock::PaneId pane_id, bool open) {
  dock_state_.setPaneNavigatorOpen(pane_id, open);
  notifyUiChanged();
}

void AppController::setPaneNavigatorWidth(el::dock::PaneId pane_id, float width, bool persist) {
  dock_state_.setPaneNavigatorWidth(pane_id, width);
  if (persist && !splitterLiveDraggingFlag()) dock_state_.persistCurrentSessionLayout();
  notifyUiChanged();
}

void AppController::toggleShowHiddenFiles() {
  dock_state_.toggleShowHiddenFiles();
  notifyUiChanged();
}

void AppController::setRespectGitignore(bool respect) {
  dock_state_.setRespectGitignore(respect);
  notifyUiChanged();
}

void AppController::addFileExclusionRule(std::wstring pattern) {
  dock_state_.addExclusionRule(std::move(pattern));
  notifyUiChanged();
}

void AppController::toggleFileExclusionRule(size_t index) {
  dock_state_.toggleExclusionRule(index);
  notifyUiChanged();
}

void AppController::removeFileExclusionRule(size_t index) {
  dock_state_.removeExclusionRule(index);
  notifyUiChanged();
}

void AppController::setGuideCardPinned(std::wstring card_id, bool pinned) {
  dock_state_.setGuideCardPinned(card_id, pinned);
  notifyUiChanged();
}

void AppController::handleDockLayoutChanged() {
  dock_state_.handleLayoutChanged();
  if (!dock_state_.isExpanded()) dock_focused_ = false;
  notifyUiChanged();
}

void AppController::persistDockLayout() {
  dock_state_.persistCurrentSessionLayout();
}

void AppController::pollLocalOpenFilesExternalChanges() {
  if (!dock_state_.hasLocalOpenFiles()) return;
  if (dock_state_.pollLocalOpenFilesExternalChanges(world_.get())) {
    notifyUiChanged();
  }
}

namespace {

// 轻量 1s 后台轮询循环（无自引用捕获，随 AppController 释放自动终止）
void scheduleNextLocalFilePoll(std::weak_ptr<AppController> weak) {
  el::postDelayed(1.0, [weak = std::move(weak)]() mutable {
    auto self = weak.lock();
    if (!self) return;
    self->pollLocalOpenFilesExternalChanges();
    scheduleNextLocalFilePoll(std::move(weak));
  });
}

}  // namespace

void AppController::ensureLocalFilePollLoop() {
  if (local_file_poll_armed_) return;
  local_file_poll_armed_ = true;
  scheduleNextLocalFilePoll(weak_from_this());
}

void AppController::setPreferredShell(std::wstring shell_kind) {
  dock_state_.setPreferredShell(std::move(shell_kind));
  notifyUiChanged();
}

void AppController::openGuideInDockPane(el::dock::PaneId pane_id) {
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openGuideInPane(pane_id);
  notifyUiChanged();
}

void AppController::openFilesInDock(el::dock::PaneId pane_id, el::dock::TabId replace_tab) {
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openFilesTab(pane_id, replace_tab);
  refreshWorkspaceFiles();
  notifyUiChanged();
}

void AppController::openTerminalInDock(std::wstring shell_kind, el::dock::PaneId pane_id, el::dock::TabId replace_tab) {
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openTerminalTab(active_workspace_w_, makeSafePostUi(), std::move(shell_kind), pane_id, replace_tab);
  notifyUiChanged();
}

void AppController::openBrowserInDock(std::wstring initial_url, el::dock::PaneId pane_id, el::dock::TabId replace_tab) {
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openBrowserTab(std::move(initial_url), pane_id, replace_tab);
  notifyUiChanged();
}

void AppController::openPluginDockTab(std::wstring_view kind,
                                      std::wstring_view title,
                                      el::dock::PaneId pane_id,
                                      el::dock::TabId replace_tab) {
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  if (kind == L"guide") {
    dock_state_.openGuideInPane(pane_id);
  } else if (kind == L"files") {
    dock_state_.openFilesTab(pane_id, replace_tab);
    refreshWorkspaceFiles();
  } else if (kind == L"terminal") {
    dock_state_.openTerminalTab(active_workspace_w_, makeSafePostUi(), {}, pane_id, replace_tab);
  } else if (kind == L"browser") {
    dock_state_.openBrowserTab({}, pane_id, replace_tab);
  } else {
    dock_state_.openPluginTab(kind, title, pane_id, replace_tab);
  }
  notifyUiChanged();
}

void AppController::openForgeReviewTab(std::string pr_url,
                                       std::wstring title,
                                       el::dock::PaneId pane_id) {
  while (!pr_url.empty() && std::isspace(static_cast<unsigned char>(pr_url.front()))) pr_url.erase(pr_url.begin());
  while (!pr_url.empty() && std::isspace(static_cast<unsigned char>(pr_url.back()))) pr_url.pop_back();
  if (pr_url.empty()) return;
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openForgeReviewTab(utf::utf8ToWide(pr_url), std::move(title), pane_id);
  if (plugin_mgr_) {
    if (auto fsvc = plugin_mgr_->services().get<plugin::ForgeService>()) {
      fsvc->requestInspectUrl(active_session_id_, pr_url);
    }
  }
  notifyUiChanged();
}

void AppController::openScheduleTaskInDock(const std::string& task_id, el::dock::PaneId pane_id) {
  if (task_id.empty()) return;
  std::wstring title = std::wstring(tr(L"自动化任务", L"Automation"));
  if (const auto* item = findScheduledItem(task_id)) {
    if (!item->title.empty()) title = item->title;
    else if (!item->prompt.empty()) title = item->prompt;
  }
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openScheduleTaskTab(task_id, std::move(title), pane_id);
  notifyUiChanged();
}

void AppController::splitDockPane(el::dock::PaneId pane_id) {
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.splitPaneWithGuide(pane_id);
  notifyUiChanged();
}

void AppController::handleDockTabClosed(const el::dock::DockTab& tab) {
  std::string closed_side_sid;
  std::string closed_agent_tid;
  if (tab.kind == L"session" && !tab.contentId.empty()) {
    const std::wstring_view raw = tab.contentId.starts_with(L"session:")
                                      ? std::wstring_view(tab.contentId).substr(8)
                                      : std::wstring_view(tab.contentId);
    closed_side_sid = utf::wideToUtf8(raw);
  } else if (tab.kind == L"terminal" && !tab.contentId.empty()) {
    if (const auto* st = dock_state_.findTerminal(tab.contentId); st && !st->agent_term_id.empty()) {
      closed_agent_tid = st->agent_term_id;
    }
  }
  dock_state_.handleTabClosed(tab);
  if (!closed_agent_tid.empty()) {
    // 插件停用后服务句柄不可用时直接回退关闭底层持久 Shell，防止 ConPTY 孤儿进程泄漏
    if (auto svc = plugin_mgr_ ? plugin_mgr_->services().get<plugin::PersistentTerminalService>() : nullptr) {
      svc->closeFromUi(closed_agent_tid);
    } else {
      (void)exec::PersistentShellManager::shared().closeSession(closed_agent_tid);
    }
  }
  if (!closed_side_sid.empty()) {
    archiveUnusedSidechatIfClosed(closed_side_sid);
  }
  if (!dock_state_.isExpanded()) dock_focused_ = false;
  notifyUiChanged();
}

void AppController::closeActiveDockTab() {
  std::string closing_side_sid;
  std::string closing_agent_tid;
  if (auto dm = dock_state_.dockModel()) {
    if (const auto* pane = dm->findPane(dm->state().focusedPane); pane && pane->activeTab.valid()) {
      if (const auto* t = dm->findTab(pane->activeTab)) {
        if (t->kind == L"session" && !t->contentId.empty()) {
          const std::wstring_view raw = t->contentId.starts_with(L"session:")
                                            ? std::wstring_view(t->contentId).substr(8)
                                            : std::wstring_view(t->contentId);
          closing_side_sid = utf::wideToUtf8(raw);
        } else if (t->kind == L"terminal" && !t->contentId.empty()) {
          if (const auto* st = dock_state_.findTerminal(t->contentId); st && !st->agent_term_id.empty()) {
            closing_agent_tid = st->agent_term_id;
          }
        }
      }
    }
  }
  if (isDockVisibleOnCurrentPage() && dock_state_.closeActiveTab()) {
    if (!closing_agent_tid.empty()) {
      if (auto svc = plugin_mgr_ ? plugin_mgr_->services().get<plugin::PersistentTerminalService>() : nullptr) {
        svc->closeFromUi(closing_agent_tid);
      } else {
        (void)exec::PersistentShellManager::shared().closeSession(closing_agent_tid);
      }
    }
    if (!closing_side_sid.empty()) archiveUnusedSidechatIfClosed(closing_side_sid);
    if (!dock_state_.isExpanded()) dock_focused_ = false;
    notifyUiChanged();
  }
}

void AppController::refreshActiveDockTab() {
  if (!isDockVisibleOnCurrentPage()) return;
  auto dm = dock_state_.dockModel();
  if (!dm) return;
  const el::dock::DockPane* pane = dm->findPane(dm->state().focusedPane);
  if (!pane || !pane->activeTab.valid()) return;
  const el::dock::DockTab* tab = dm->findTab(pane->activeTab);
  if (!tab) return;
  if (tab->kind == L"files") {
    refreshWorkspaceFiles();
  } else if (tab->kind == L"file") {
    reloadOpenFileInDock(tab->contentId);
  } else if (tab->kind == L"browser") {
    if (auto* b = dock_state_.findBrowser(tab->contentId); b && b->controller) {
      b->controller->reload();
    }
  } else if (tab->kind == L"forge" && plugin_mgr_) {
    if (auto fsvc = plugin_mgr_->services().get<plugin::ForgeService>()) {
      fsvc->requestRefresh(active_session_id_, utf::wideToUtf8(active_workspace_w_));
    }
  } else if (tab->kind == L"forge-review" && plugin_mgr_) {
    if (auto fsvc = plugin_mgr_->services().get<plugin::ForgeService>()) {
      fsvc->requestRefresh(active_session_id_, utf::wideToUtf8(tab->contentId));
    }
  }
}

bool AppController::canFindInActiveDockFile() const noexcept {
  if (!isDockVisibleOnCurrentPage()) return false;
  auto dm = dock_state_.dockModel();
  if (!dm) return false;
  const el::dock::DockPane* pane = dm->findPane(dm->state().focusedPane);
  if (!pane || !pane->activeTab.valid()) return false;
  const el::dock::DockTab* tab = dm->findTab(pane->activeTab);
  if (!tab || tab->kind != L"file") return false;
  const OpenFileTab* ft = dock_state_.findOpenFile(tab->contentId);
  if (!ft || !ft->controller || !ft->has_content || ft->loading ||
      ft->load_failure != FileLoadFailureKind::None) {
    return false;
  }
  if (ft->preview_kind == FilePreviewKind::Code) return true;
  if (ft->preview_kind == FilePreviewKind::Markdown || ft->preview_kind == FilePreviewKind::Html ||
      ft->preview_kind == FilePreviewKind::Spreadsheet) {
    return !ft->preview_mode && !ft->binary_spreadsheet;
  }
  return false;
}

void AppController::openFindInActiveDockFile() {
  if (!canFindInActiveDockFile()) return;
  auto dm = dock_state_.dockModel();
  if (!dm) return;
  const el::dock::DockPane* pane = dm->findPane(dm->state().focusedPane);
  if (!pane || !pane->activeTab.valid()) return;
  const el::dock::DockTab* tab = dm->findTab(pane->activeTab);
  if (!tab || tab->kind != L"file") return;
  if (const OpenFileTab* ft = dock_state_.findOpenFile(tab->contentId); ft && ft->controller) {
    ft->controller->openSearch(false);
    notifyUiChanged();
  }
}

void AppController::toggleDirExpanded(const std::wstring& rel_dir) {
  dock_state_.toggleDirExpanded(rel_dir);
  notifyUiChanged();
}

void AppController::openWorkspaceFileInDock(std::wstring_view rel_or_abs_path,
                                            size_t flash_line,
                                            el::dock::PaneId preferred_pane,
                                            el::dock::TabId replace_tab) {
  std::weak_ptr<AppController> weak_self = shared_from_this();
  dock_state_.openWorkspaceFileAsync(
      pool_, world_, rel_or_abs_path, flash_line, preferred_pane, makeSafePostUi(),
      [weak_self](Result<void> res) {
        auto self = weak_self.lock();
        if (!self) return;
        if (!res) {
          self->status_banner_ = std::wstring(self->tr(L"打开文件失败: ", L"Failed to open file: ")) +
                                 utf::utf8ToWide(res.error().message);
        } else {
          self->active_page_ = MainPage::Chat;
          self->dock_state_.setExpanded(true);
          self->dock_focused_ = true;
        }
        self->notifyUiChanged();
      },
      replace_tab);
}

void AppController::reloadOpenFileInDock(std::wstring_view content_id) {
  std::weak_ptr<AppController> weak_self = shared_from_this();
  dock_state_.reloadOpenFileAsync(
      pool_, world_, content_id, makeSafePostUi(),
      [weak_self](Result<void> res) {
        auto self = weak_self.lock();
        if (!self) return;
        (void)res;
        self->notifyUiChanged();
      });
  notifyUiChanged();
}

void AppController::toggleOpenFilePreviewMode(std::wstring_view content_id) {
  dock_state_.toggleOpenFilePreviewMode(content_id);
  notifyUiChanged();
}

void AppController::setOpenFilePreviewMode(std::wstring_view content_id, bool preview_mode) {
  dock_state_.setOpenFilePreviewMode(content_id, preview_mode);
  notifyUiChanged();
}

void AppController::toggleOpenFileWordWrap(std::wstring_view content_id) {
  dock_state_.toggleOpenFileWordWrap(content_id);
  notifyUiChanged();
}

void AppController::openConfigFileInDock() {
  auto res = dock_state_.openConfigFile(dsh_home_, *config_store_, config_);
  if (!res) {
    const std::wstring err = std::wstring(tr(L"无法打开配置文件: ", L"Could not open configuration file: ")) +
                             utf::utf8ToWide(res.error().message);
    status_banner_ = err;
    showSidebarToast(err, ToastTone::Warning);
  } else {
    settings_open_ = false;
    active_page_ = MainPage::Chat;
    dock_state_.setExpanded(true);
    dock_focused_ = true;
  }
  notifyUiChanged();
}

void AppController::updateOpenFileContent(std::wstring_view content_id, std::wstring new_content) {
  if (dock_state_.updateOpenFileContent(content_id, std::move(new_content))) {
    notifyUiChanged();
  }
}

void AppController::saveOpenFile(std::wstring_view content_id) {
  std::weak_ptr<AppController> weak_self = shared_from_this();
  dock_state_.saveOpenFileAsync(
      pool_, world_, content_id, makeSafePostUi(),
      [weak_self](Result<void> res) {
        auto self = weak_self.lock();
        if (!self) return;
        self->status_banner_ =
            res ? std::wstring(self->tr(L"文件已保存", L"File saved"))
                : (std::wstring(self->tr(L"保存失败: ", L"Failed to save file: ")) +
                   utf::utf8ToWide(res.error().message));
        self->notifyUiChanged();
      });
}

void AppController::refreshWorkspaceFiles() {
  dock_state_.refreshWorkspaceFilesAsync(pool_, world_, app_stop_.get_token(), makeSafePostUi());
}

void AppController::ensureTerminalStarted(std::wstring_view content_id) {
  dock_state_.ensureTerminalStarted(content_id, active_workspace_w_, makeSafePostUi());
}

void AppController::restartTerminal(std::wstring_view content_id) {
  if (auto* st = dock_state_.findTerminal(content_id); st && !st->agent_term_id.empty()) {
    const std::string old_tid = std::move(st->agent_term_id);
    st->agent_term_id.clear();
    st->agent_owner_session_id.clear();
    st->agent_display_name.clear();
    st->agent_user_controlled = false;
    st->agent_released = false;
    st->shell_kind = dock_state_.preferredShell();
    if (auto svc = plugin_mgr_ ? plugin_mgr_->services().get<plugin::PersistentTerminalService>() : nullptr) {
      svc->closeFromUi(old_tid);
    } else {
      (void)exec::PersistentShellManager::shared().closeSession(old_tid);
    }
  }
  dock_state_.restartTerminal(content_id, makeSafePostUi());
  notifyUiChanged();
}

void AppController::setBrowserDraft(std::wstring_view content_id, std::wstring draft) {
  dock_state_.setBrowserDraft(content_id, std::move(draft));
  notifyUiChanged();
}

void AppController::setBrowserAddressFocused(std::wstring_view content_id, bool focused) {
  dock_state_.setBrowserAddressFocused(content_id, focused);
}

void AppController::navigateBrowser(std::wstring_view content_id, std::wstring raw_url) {
  auto isBlankW = [](std::wstring_view s) {
    for (wchar_t ch : s) {
      if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') return false;
    }
    return true;
  };
  if (isBlankW(raw_url)) return;
  // 跨重启恢复的移动端页签首次通过地址栏导航时，先同步移动端 CDP 仿真再发请求
  if (auto* b = dock_state_.findBrowser(content_id);
      b && b->viewport.active() && b->viewport.mobile && b->viewport_cdp_mode == ViewportCdpUaMode::None) {
    b->needs_restore = false;
    b->loading = true;
    b->url = raw_url;
    b->draft_url = raw_url;
    const std::wstring cid(content_id);
    const std::wstring target_url = raw_url;
    const uint64_t expected_gen = b->viewport_apply_gen + 1;
    std::weak_ptr<AppController> weak_self = weak_from_this();
    applyBrowserViewportOnUi(*this, *b, b->viewport, false,
                             [weak_self, cid, target_url, expected_gen](bool) {
                               if (auto self = weak_self.lock()) {
                                 // 仅当视口代数与目标 URL 均未被后续操作取代时才触发导航
                                 if (const auto* cur = self->dock_state_.findBrowser(cid);
                                     cur && cur->viewport_apply_gen == expected_gen && cur->url == target_url) {
                                   self->dock_state_.navigateBrowser(cid, target_url);
                                   self->notifyUiChanged();
                                 }
                               }
                             });
    notifyUiChanged();
    return;
  }
  dock_state_.navigateBrowser(content_id, std::move(raw_url));
  notifyUiChanged();
}

void AppController::restoreBrowserTab(std::wstring_view content_id) {
  if (auto* b = dock_state_.findBrowser(content_id);
      b && b->needs_restore && b->viewport.active() && b->viewport.mobile) {
    // 立即清掉 needs_restore 与置 loading，防止冷启动期双击重复排队 CDP 与导航
    b->needs_restore = false;
    b->loading = true;
    const std::wstring cid(content_id);
    const std::wstring url = b->url;
    const uint64_t expected_gen = b->viewport_apply_gen + 1;
    std::weak_ptr<AppController> weak_self = weak_from_this();
    applyBrowserViewportOnUi(*this, *b, b->viewport, false, [weak_self, cid, url, expected_gen](bool) {
      if (auto self = weak_self.lock()) {
        // 若 CDP 飞行期间用户改了网址或切换了视口模式，避免旧恢复回调覆盖最新状态
        if (const auto* cur = self->dock_state_.findBrowser(cid);
            cur && cur->viewport_apply_gen == expected_gen && cur->url == url) {
          self->dock_state_.navigateBrowser(cid, url);
          self->notifyUiChanged();
        }
      }
    });
    notifyUiChanged();
    return;
  }
  dock_state_.restoreBrowserTab(content_id);
  notifyUiChanged();
}

void AppController::setBrowserViewport(std::wstring_view content_id,
                                       const plugin::BrowserViewportSpec& spec,
                                       bool reload_on_mobile_change) {
  if (auto* b = dock_state_.findBrowser(content_id)) {
    applyBrowserViewportOnUi(*this, *b, spec, reload_on_mobile_change);
    notifyUiChanged();
  }
}

void AppController::updateBrowserMeta(std::wstring_view content_id, const std::wstring* url, const std::wstring* title,
                                      const bool* can_back, const bool* can_forward, const bool* loading) {
  dock_state_.updateBrowserMeta(content_id, url, title, can_back, can_forward, loading);
  notifyUiChanged();
}

void AppController::openExternalPath(std::wstring_view path_or_url) {
  DockWorkbenchState::openExternal(path_or_url);
}

void AppController::openSessionInDock(std::string_view session_id,
                                      std::wstring title,
                                      el::dock::PaneId pane) {
  if (session_id.empty()) return;
  if (title.empty()) {
    for (const auto& s : sessions_) {
      if (s.id == session_id) {
        title = s.title;
        break;
      }
    }
  }
  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openSessionTab(session_id, std::move(title), pane);
  notifyUiChanged();
}

void AppController::openChatLinkInFloat(std::wstring_view url, std::wstring_view base_dir) {
  openChatLink(url, base_dir);
  if (dock_state_.floatActiveTab()) {
    notifyUiChanged();
  }
}

Result<std::vector<compat::SessionEvent>> AppController::loadSessionEventsSnapshot(
    std::string_view session_id) const {
  if (session_id.empty()) {
    return Error::make(ErrorDomain::Format, "EMPTY_SESSION_ID", "Session id is empty");
  }
  // 优先从持久化磁盘日志读取完整原始事件（含 stream 与历史 PTC 遥测），避免受内存精简策略影响
  std::filesystem::path log_path;
  if (session_id == active_session_id_ && !active_log_path_.empty()) {
    log_path = active_log_path_;
  } else {
    for (const auto& s : sessions_) {
      if (s.id == session_id) {
        log_path = s.log_path;
        break;
      }
    }
  }
  std::shared_ptr<agent::AgentLoop> live;
  if (log_path.empty()) {
    live = findLiveAgentFor(session_id);
    if (live && !live->logPath().empty()) log_path = live->logPath();
  }
  if (!log_path.empty() && session_store_) {
    auto loaded = session_store_->readSession(log_path);
    if (loaded) return std::move(loaded.value().events);
    return loaded.error();
  }
  if (live) {
    return live->tryEventsSnapshot();
  }
  return Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND", "Session log path not found");
}

void AppController::loadSessionEventsSnapshotAsync(
    std::string session_id,
    std::function<void(Result<std::vector<compat::SessionEvent>>)> on_done) {
  if (!on_done) return;
  if (session_id.empty()) {
    on_done(Error::make(ErrorDomain::Format, "EMPTY_SESSION_ID", "Session id is empty"));
    return;
  }
  std::filesystem::path log_path;
  if (session_id == active_session_id_ && !active_log_path_.empty()) {
    log_path = active_log_path_;
  } else {
    for (const auto& s : sessions_) {
      if (s.id == session_id) {
        log_path = s.log_path;
        break;
      }
    }
  }
  std::shared_ptr<agent::AgentLoop> live;
  if (log_path.empty()) {
    live = findLiveAgentFor(session_id);
    if (live && !live->logPath().empty()) log_path = live->logPath();
  }
  if (!log_path.empty() && session_store_) {
    auto self = shared_from_this();
    pool_.submit([self, log_path, cb = std::move(on_done)]() mutable {
      auto loaded = self->session_store_->readSession(log_path);
      Result<std::vector<compat::SessionEvent>> res =
          loaded ? Result<std::vector<compat::SessionEvent>>(std::move(loaded.value().events))
                 : Result<std::vector<compat::SessionEvent>>(loaded.error());
      self->postUi([cb = std::move(cb), res = std::move(res)]() mutable {
        cb(std::move(res));
      }, el::PostScope::Recompose);
    });
    return;
  }
  if (live) {
    // 投递到后台线程池执行快照读取，避免在 UI 线程同步扫描磁盘或重入回调
    auto self = shared_from_this();
    pool_.submit([self, live = std::move(live), cb = std::move(on_done)]() mutable {
      auto res = live->tryEventsSnapshot();
      self->postUi([cb = std::move(cb), res = std::move(res)]() mutable {
        cb(std::move(res));
      }, el::PostScope::Recompose);
    });
    return;
  }
  on_done(Error::make(ErrorDomain::Io, "SESSION_NOT_FOUND", "Session log path not found"));
}

void AppController::sendFollowUpToSession(std::string_view session_id,
                                          std::string message,
                                          std::function<void(bool)> on_done) {
  if (update_install_locked_) {
    if (on_done) on_done(false);
    return;
  }
  if (session_id.empty() || message.empty()) return;
  if (session_id == active_session_id_) {
    dispatchPromptTurn(std::move(message), {}, false);
    if (on_done) on_done(true);
    return;
  }
  const std::string sid(session_id);
  auto self = shared_from_this();
  pool_.submit([self, sid, msg = std::move(message), cb = std::move(on_done)]() mutable {
    bool ok = false;
    if (self->turn_pump_) {
      auto r = self->turn_pump_->wakeSession(
          sid, std::move(msg), {{"kind", "dock_followup"}}, agent::InboxTarget::NextTurn);
      ok = static_cast<bool>(r);
    }
    self->postUi([self, ok, cb = std::move(cb)]() mutable {
      self->showSidebarToast(
          ok ? std::wstring(self->tr(L"已向该会话发送跟进消息", L"Follow-up sent to session"))
             : std::wstring(self->tr(L"无法向目标会话投递消息", L"Failed to deliver message to session")),
          ok ? ToastTone::Success : ToastTone::Warning);
      if (cb) cb(ok);
    }, el::PostScope::Recompose);
  });
}

void AppController::bindLiveBackgroundSessionIfActive(const std::string& session_id) {
  if (session_id.empty() || active_session_id_ != session_id || !session_mgr_) return;

  // 若该会话已有活跃运行槽（前台发起或已绑定后台泵），直接同步视口状态，严禁重复订阅流
  if (auto existing = findRunState(session_id)) {
    bool running = false;
    {
      std::scoped_lock rlk(existing->mu);
      running = existing->running;
    }
    if (running) {
      syncActiveViewportFromRun(existing);
      return;
    }
  }

  auto live = session_mgr_->findLiveSession(session_id);
  if (!live || !live->isActivelyRunning()) {
    return;
  }

  // 为纯后台泵（SessionTurnPump）拉起的会话建立统一观测槽，复用同一套单流订阅与节流投影
  auto run = std::make_shared<SessionRunState>();
  run->session_id = session_id;
  run->log_path = active_log_path_.empty() ? live->logPath() : active_log_path_;
  run->workspace_utf8 = utf::wideToUtf8(active_workspace_w_);
  run->running = true;
  run->is_foreground_driver = false;
  run->primary_enqueued = true;
  run->started_at_ms = nowEpochMs();
  run->status_banner = std::wstring(tr(L"正在执行后台轮次…", L"Running background turn…"));
  {
    std::scoped_lock lk(active_runs_mu_);
    auto [it, inserted] = active_runs_.emplace(session_id, run);
    if (!inserted) {
      run = it->second;
    }
  }

  attachRunStreamObserver(run, live, /*use_incremental_tail=*/false, 0, false);
  syncActiveViewportFromRun(run);
}

// ---- DockWorkbenchState Agent 持久终端真实交互页签接入 ----

TerminalTabState* DockWorkbenchState::openAgentTerminalTab(
    std::string_view owner_session_id,
    std::string_view term_id,
    std::wstring title,
    std::wstring working_dir,
    std::function<void(std::string_view bytes)> on_user_input,
    bool* out_newly_opened) {
  if (out_newly_opened) *out_newly_opened = false;
  if (term_id.empty()) return nullptr;

  const std::wstring cid = utf::utf8ToWide(term_id);
  const std::string key = owner_session_id.empty() ? current_session_key_ : std::string(owner_session_id);
  auto surf = ensureSessionSurface(key);
  auto model = surf ? surf->model : nullptr;
  if (!model) return nullptr;

  if (auto* existing = findTerminal(cid)) {
    if (const auto tid = model->findContentTab(L"terminal", cid); tid.valid()) {
      model->activateTab(tid);
    }
    return existing;
  }

  auto st = std::make_unique<TerminalTabState>();
  st->content_id = cid;
  st->agent_term_id = std::string(term_id);
  st->agent_owner_session_id = key;
  st->agent_display_name = title;
  st->shell_kind = L"agent";
  st->working_dir = std::move(working_dir);
  st->started = true;
  st->exited = false;
  st->agent_user_controlled = false;
  st->agent_released = false;

  // PersistentShell 输出统一为 \n 换行，开启 convertEol 以保证真终端行首对齐
  el::terminal::TerminalOptions opt;
  opt.convertEol = true;
  st->model = std::make_shared<el::terminal::TerminalModel>(opt);

  std::weak_ptr<bool> weak_alive = alive_token_;
  st->model->setOnData([this, weak_alive, cid, on_input = std::move(on_user_input)](std::string_view bytes) {
    if (weak_alive.expired() || bytes.empty()) return;
    auto* cur = findTerminal(cid);
    if (!cur || cur->exited) return;
    // 用户在关联的 Agent 终端页签内直接键入时，自动接管控制权并把原始按键转发至底层 PTY
    if (!cur->agent_released && !cur->agent_user_controlled) {
      cur->agent_user_controlled = true;
      el::requestCompose();
    }
    if (on_input) on_input(bytes);
  });

  TerminalTabState* raw = st.get();
  terminals_[cid] = std::move(st);

  constexpr el::Color kAgentTerminalIconColor{0xFF3B82F6u};
  const std::wstring tab_title = title.empty() ? cid : title;
  el::dock::TabId replace_tid;
  if (const auto* focused = model->findPane(model->state().focusedPane)) {
    if (const auto* tab = model->findTab(focused->activeTab); tab && tab->kind == L"guide") {
      replace_tid = tab->id;
    }
  }
  el::dock::TabId tid =
      replace_tid.valid()
          ? model->replaceTab(replace_tid, L"terminal", cid, tab_title, L"terminal",
                              kAgentTerminalIconColor, true, true)
          : model->openContent(L"terminal", cid, tab_title, L"terminal", true, true, {}, true,
                               kAgentTerminalIconColor);
  model->activateTab(tid);

  if (key == current_session_key_) {
    syncClosableStates();
    persistCurrentSessionLayout();
  } else if (surf) {
    saveSessionSurfaceToDisk(key, *surf);
  }
  if (out_newly_opened) *out_newly_opened = true;
  return raw;
}

void DockWorkbenchState::appendAgentTerminalOutput(std::string_view term_id, std::string_view chunk) {
  if (term_id.empty() || chunk.empty()) return;
  auto* st = findTerminal(utf::utf8ToWide(term_id));
  if (!st || !st->model) return;
  st->model->write(chunk);
  el::requestRedraw();
}

void DockWorkbenchState::updateAgentTerminalState(std::string_view term_id,
                                                  bool user_controlled,
                                                  bool alive,
                                                  int exit_code) {
  if (term_id.empty()) return;
  auto* st = findTerminal(utf::utf8ToWide(term_id));
  if (!st) return;
  if (!st->agent_released) {
    st->agent_user_controlled = user_controlled;
  }
  if (!alive && !st->exited) {
    st->exited = true;
    st->exit_code = exit_code;
    if (st->model) {
      st->model->write("\r\n[Process exited with code " + std::to_string(exit_code) + "]\r\n");
    }
  }
  el::requestCompose();
}

void DockWorkbenchState::markAgentTerminalReleased(std::string_view term_id) {
  if (term_id.empty()) return;
  auto* st = findTerminal(utf::utf8ToWide(term_id));
  if (!st) return;
  st->agent_released = true;
  st->agent_user_controlled = true;
  el::requestCompose();
}

void DockWorkbenchState::closeAgentTerminalTab(std::string_view term_id) {
  if (term_id.empty()) return;
  const std::wstring cid = utf::utf8ToWide(term_id);
  if (const auto* st = findTerminal(cid); st && st->agent_released) return;

  for (auto& [sid_key, surf] : session_surfaces_) {
    if (!surf || !surf->model) continue;
    if (const auto tid = surf->model->findContentTab(L"terminal", cid); tid.valid()) {
      surf->model->closeTab(tid);
      if (countDockedTabs(*surf->model) == 0) {
        surf->expanded = false;
        surf->fullscreen = false;
      }
      if (sid_key == current_session_key_) {
        syncClosableStates();
        persistCurrentSessionLayout();
      } else {
        saveSessionSurfaceToDisk(sid_key, *surf);
      }
    }
  }
  if (!isContentReferencedInAnySession(L"terminal", cid)) {
    terminals_.erase(cid);
  }
  el::requestCompose();
}

std::shared_ptr<el::dock::DockModel> DockWorkbenchState::findSessionDockModel(std::string_view session_id) const {
  if (session_id.empty() || session_id == current_session_key_) return dock_model_;
  if (auto it = session_surfaces_.find(std::string(session_id)); it != session_surfaces_.end() && it->second) {
    return it->second->model;
  }
  // 未命中的非当前会话返回空指针，严禁回退至当前会话 Dock 导致跨会话终端泄漏
  return nullptr;
}

}  // namespace dsh::ui
