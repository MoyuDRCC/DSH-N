#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/model/sidebar_search_index.h"
#include "ui/state/session_log_ops.h"
#include "ui/views/schedules/schedule_format.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>

namespace dsh::ui {

namespace {

constexpr size_t kSearchQueryMaxCodeUnits = 500;
constexpr double kSearchDebounceSec = 0.25;

// 清理搜索查询：剔除 NUL 并限制最大 UTF-16 长度
std::wstring sanitizeSearchQuery(std::wstring raw) {
  raw.erase(std::remove(raw.begin(), raw.end(), L'\0'), raw.end());
  if (raw.size() > kSearchQueryMaxCodeUnits) {
    size_t end = kSearchQueryMaxCodeUnits;
    if (raw[end - 1] >= 0xD800 && raw[end - 1] <= 0xDBFF) --end;
    raw.resize(end);
  }
  return raw;
}

// 解析工作区内全部未归档的非空白主会话（不受当前归档筛选模式限制）
std::vector<std::string> collectUnarchivedSessionsInWorkspace(
    const std::string& workspace_key,
    bool strict_known,
    const std::vector<compat::WorkspaceRecord>& known_workspaces,
    const std::vector<SessionListRow>& sessions) {
  std::vector<std::string> target_ids;
  if (workspace_key.empty()) return target_ids;
  if (workspace_key == "__ungrouped__") {
    std::unordered_set<std::string> owned;
    if (strict_known) {
      for (const auto& ws : known_workspaces) {
        owned.insert(ws.session_ids.begin(), ws.session_ids.end());
      }
    }
    for (const auto& r : sessions) {
      if (compat::isHiddenChildOrigin(r.origin) || r.blank || r.archived) continue;
      if (strict_known ? !owned.contains(r.id) : r.cwd.empty()) target_ids.push_back(r.id);
    }
    return target_ids;
  }
  for (const auto& ws : known_workspaces) {
    if (ws.id != workspace_key && normalizeWorkspacePathKey(ws.path) != workspace_key) continue;
    std::unordered_set<std::string> owned(ws.session_ids.begin(), ws.session_ids.end());
    for (const auto& r : sessions) {
      if (!compat::isHiddenChildOrigin(r.origin) && !r.blank && !r.archived && owned.contains(r.id)) {
        target_ids.push_back(r.id);
      }
    }
    return target_ids;
  }
  for (const auto& r : sessions) {
    if (compat::isHiddenChildOrigin(r.origin) || r.blank || r.archived || r.cwd.empty()) continue;
    if (normalizeWorkspacePathKey(r.cwd) == workspace_key) target_ids.push_back(r.id);
  }
  return target_ids;
}

}  // namespace

std::wstring AppController::formatRelativeAge(int64_t modified_ms, int64_t now_ms) const {
  return formatRelativeAgeText(modified_ms, isEnglish(), now_ms);
}

std::wstring AppController::formatAbsoluteDateTime(int64_t epoch_ms) const {
  return formatAbsoluteDateTimeText(epoch_ms, isEnglish());
}

std::wstring AppController::formatAbbreviatedPath(std::string_view path_utf8) const {
  return formatAbbreviatedPathText(path_utf8);
}

void AppController::toggleSidebar() { setSidebarOpen(!sidebar_open_); }

void AppController::setSidebarOpen(bool open) {
  if (sidebar_open_ == open) return;
  sidebar_open_ = open;
  notifyUiChanged();
}

void AppController::toggleSidebarSearch() {
  setSidebarSearchOpen(!sidebar_search_open_);
}

void AppController::setSidebarSearchOpen(bool open) {
  if (sidebar_search_open_ == open) return;
  sidebar_search_open_ = open;
  if (!sidebar_search_open_) {
    setSidebarFilter({});
    return;
  }
  notifyUiChanged();
}

void AppController::setSidebarWidth(float width, bool persist) {
  config_.sidebar_width = std::clamp(width, 264.f, 420.f);
  notifyUiChanged();
  if (persist && !splitterLiveDraggingFlag()) persistConfigAsync();
}

void AppController::setSessionFilterMode(SessionFilterMode mode) {
  session_filter_mode_ = mode;
  ++sidebar_search_rev_;
  rebuildWorkspaceGroups(known_workspaces_);
  if (!sidebar_filter_.empty()) {
    setSidebarFilter(sidebar_filter_);
    return;
  }
  notifyUiChanged();
}

void AppController::setSessionGroupMode(SessionGroupMode mode) {
  session_group_mode_ = mode;
  if (mode == SessionGroupMode::WorkspaceTree) config_.sidebar_group_by = "workspace-tree";
  else if (mode == SessionGroupMode::Flat) config_.sidebar_group_by = "flat";
  else config_.sidebar_group_by = "workspace";
  rebuildWorkspaceGroups(known_workspaces_);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setSessionOrderMode(SessionOrderMode mode) {
  session_order_mode_ = mode;
  config_.sidebar_order_by = (mode == SessionOrderMode::Manual) ? "manual" : "updated";
  rebuildWorkspaceGroups(known_workspaces_);
  notifyUiChanged();
  persistConfigAsync();
}

bool AppController::isSidebarPanelPinned(std::string_view panel_id, bool default_pinned) const noexcept {
  // 插件中心入口固定常驻，不可取消固定
  if (panel_id == "plugins") return true;
  if (default_pinned) {
    return std::find(config_.unpinned_sidebar_panels.begin(),
                     config_.unpinned_sidebar_panels.end(),
                     panel_id) == config_.unpinned_sidebar_panels.end();
  }
  return std::find(config_.pinned_sidebar_panels.begin(),
                   config_.pinned_sidebar_panels.end(),
                   panel_id) != config_.pinned_sidebar_panels.end();
}

void AppController::setSidebarPanelPinned(std::string panel_id, bool pinned) {
  if (panel_id.empty() || panel_id == "plugins") return;
  auto& unpinned = config_.unpinned_sidebar_panels;
  auto& pinned_list = config_.pinned_sidebar_panels;
  unpinned.erase(std::remove(unpinned.begin(), unpinned.end(), panel_id), unpinned.end());
  pinned_list.erase(std::remove(pinned_list.begin(), pinned_list.end(), panel_id), pinned_list.end());
  if (pinned) pinned_list.push_back(std::move(panel_id));
  else unpinned.push_back(std::move(panel_id));
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::showSidebarToast(std::wstring message,
                                     ToastTone tone,
                                     std::string undo_archive_session_id,
                                     bool show_filter_archived,
                                     int duration_ms) {
  SidebarToastNotice notice;
  notice.id = ++sidebar_toast_seq_;
  notice.message = std::move(message);
  notice.tone = tone;
  notice.undo_archive_session_id = std::move(undo_archive_session_id);
  notice.show_filter_archived = show_filter_archived;
  const int64_t ttl_ms = (duration_ms > 0)
                             ? static_cast<int64_t>(duration_ms)
                             : ((!notice.undo_archive_session_id.empty() || notice.show_filter_archived) ? 6000 : 3000);
  notice.expires_ms = nowEpochMs() + ttl_ms;
  sidebar_toast_ = std::move(notice);
  notifyUiChanged();
}

void AppController::showActionToast(std::wstring message,
                                    ToastTone tone,
                                    std::wstring action_label,
                                    std::function<void()> on_action,
                                    int duration_ms) {
  SidebarToastNotice notice;
  notice.id = ++sidebar_toast_seq_;
  notice.message = std::move(message);
  notice.tone = tone;
  notice.action_label = std::move(action_label);
  notice.action_callback = std::move(on_action);
  const int64_t ttl_ms = (duration_ms > 0) ? static_cast<int64_t>(duration_ms)
                                           : static_cast<int64_t>(computeToastHoldMs(notice.message.size()));
  notice.expires_ms = nowEpochMs() + ttl_ms;
  sidebar_toast_ = std::move(notice);
  notifyUiChanged();
}

void AppController::dismissSidebarToast() {
  if (!sidebar_toast_.has_value()) return;
  sidebar_toast_.reset();
  notifyUiChanged();
}

void AppController::closeSidebarActionModal() {
  if (sidebar_action_modal_.kind == SidebarModalKind::None) return;
  // 取消安装目录确认时丢弃待加入的分组上下文，避免下次普通添加误触发分组通知。
  if (sidebar_action_modal_.kind == SidebarModalKind::ConfirmInstallationDirectory) {
    pending_add_target_mode_.clear();
    pending_add_target_group_.clear();
  }
  sidebar_action_modal_ = {};
  notifyUiChanged();
}

void AppController::copyTextWithToast(std::wstring_view text, std::wstring toast_msg) {
  el::platform().setClipboardText(text);
  showSidebarToast(std::move(toast_msg), ToastTone::Success);
}

bool AppController::isSessionRunningLive(const std::string& session_id) const noexcept {
  if (isSessionActivelyExecuting(session_id)) return true;
  return subagent_catalog_store_.runningCount(session_id) > 0;
}

void AppController::setSidebarFilter(std::wstring text) {
  sidebar_filter_ = sanitizeSearchQuery(std::move(text));
  const uint64_t gen = ++sidebar_search_gen_;
  ++sidebar_search_rev_;
  sidebar_search_stop_.request_stop();
  sidebar_search_stop_ = std::stop_source{};
  sidebar_search_remote_has_more_ = false;
  for (auto& r : sessions_) {
    r.search_snippet.clear();
    r.search_highlights.clear();
    r.search_rank = -1;
  }
  // 上游 session-search 接受任意非空查询；裁剪首尾空白仅用于跳过纯空白输入。
  size_t b = 0;
  while (b < sidebar_filter_.size() && std::iswspace(sidebar_filter_[b])) ++b;
  size_t e = sidebar_filter_.size();
  while (e > b && std::iswspace(sidebar_filter_[e - 1])) --e;
  const std::wstring_view trimmed(sidebar_filter_.data() + b, e - b);
  sidebar_searching_ = !trimmed.empty();
  notifyUiChanged();

  if (sidebar_searching_) {
    // 250ms 防抖后通过 sessionSearch provider 流式检索。
    auto self = shared_from_this();
    std::wstring query_copy(trimmed);
    el::postDelayed(kSearchDebounceSec, [self, gen, query_copy = std::move(query_copy)]() mutable {
      if (self->shut_down_.load(std::memory_order_acquire) || self->sidebar_search_gen_ != gen) return;
      self->runSessionContentSearchAsync(gen, std::move(query_copy));
    });
  }
}

void AppController::runSessionContentSearchAsync(uint64_t search_gen, std::wstring query_w) {
  std::vector<std::string> include_ids;
  for (const auto& r : sessions_) {
    if (compat::isHiddenChildOrigin(r.origin) || r.blank || r.log_path.empty()) continue;
    if (session_filter_mode_ == SessionFilterMode::Active && r.archived) continue;
    if (session_filter_mode_ == SessionFilterMode::Archived && !r.archived) continue;
    include_ids.push_back(r.id);
  }
  if (include_ids.empty()) {
    sidebar_searching_ = false;
    sidebar_search_remote_has_more_ = false;
    ++sidebar_search_rev_;
    notifyUiChanged();
    return;
  }
  auto service = compat::sessionSearchServiceForStore(session_store_);
  if (!service || !service->capabilities().enabled) {
    sidebar_searching_ = false;
    sidebar_search_remote_has_more_ = false;
    ++sidebar_search_rev_;
    notifyUiChanged();
    return;
  }
  compat::SessionSearchQuery request;
  request.query = utf::wideToUtf8(query_w);
  request.include_session_ids = std::move(include_ids);
  request.limit = kSidebarSearchResultLimit;
  auto self = shared_from_this();
  streamSessionSearchAsync(
      pool_, std::move(service), std::move(request), sidebar_search_stop_.get_token(),
      [self, search_gen](std::vector<compat::SessionSearchSessionHit> items) {
        self->postUi([self, search_gen, items = std::move(items)]() mutable {
          if (self->sidebar_search_gen_ != search_gen) return;
          // 每个 matches 帧是当前索引切片上的最新 ranked 列表，整体替换远程命中与高亮。
          for (auto& r : self->sessions_) {
            r.search_snippet.clear();
            r.search_highlights.clear();
            r.search_rank = -1;
          }
          for (size_t i = 0; i < items.size(); ++i) {
            auto it = std::find_if(self->sessions_.begin(), self->sessions_.end(),
                                   [&](const SessionListRow& r) { return r.id == items[i].session_id; });
            if (it == self->sessions_.end()) continue;
            it->search_rank = static_cast<int>(i);
            it->search_snippet = utf::utf8ToWide(items[i].match.snippet);
            it->search_highlights.reserve(items[i].match.highlights.size());
            for (const auto& span : items[i].match.highlights) {
              it->search_highlights.emplace_back(span.start, span.end);
            }
          }
          ++self->sidebar_search_rev_;
        }, el::PostScope::Recompose);
      },
      [self, search_gen](bool has_more, bool complete) {
        (void)complete;
        self->postUi([self, search_gen, has_more]() {
          if (self->sidebar_search_gen_ != search_gen) return;
          self->sidebar_searching_ = false;
          self->sidebar_search_remote_has_more_ = has_more;
          ++self->sidebar_search_rev_;
        }, el::PostScope::Recompose);
      },
      [self, search_gen](std::string message) {
        (void)message;
        self->postUi([self, search_gen]() {
          if (self->sidebar_search_gen_ != search_gen) return;
          self->sidebar_searching_ = false;
          self->sidebar_search_remote_has_more_ = false;
          for (auto& r : self->sessions_) {
            r.search_snippet.clear();
            r.search_highlights.clear();
            r.search_rank = -1;
          }
          ++self->sidebar_search_rev_;
        }, el::PostScope::Recompose);
      });
}
void AppController::toggleWorkspaceGroup(const std::string& key) {
  for (auto& g : workspace_groups_) {
    if (g.key == key) {
      g.expanded = !g.expanded;
      config_.workspace_expanded[key] = g.expanded;
      break;
    }
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setWorkspaceGroupExpanded(const std::string& key, bool expanded) {
  if (key.empty()) return;
  bool changed = false;
  auto eit = config_.workspace_expanded.find(key);
  if (eit == config_.workspace_expanded.end() || eit->second != expanded) {
    config_.workspace_expanded[key] = expanded;
    changed = true;
  }
  for (auto& g : workspace_groups_) {
    if (g.key == key && g.expanded != expanded) {
      g.expanded = expanded;
      changed = true;
      break;
    }
  }
  if (changed) {
    notifyUiChanged();
    persistConfigAsync();
  }
}

const SessionListRow* AppController::resolveLocateTargetSession() const noexcept {
  if (active_session_id_.empty()) return nullptr;
  std::string_view cur = active_session_id_;
  for (int depth = 0; depth < 16 && !cur.empty(); ++depth) {
    auto it = std::find_if(sessions_.begin(), sessions_.end(),
                           [&](const SessionListRow& r) { return r.id == cur; });
    if (it == sessions_.end()) return nullptr;
    // 与侧边栏可见规则一致：跳过隐藏子会话，沿父会话链向上解析至可见主会话
    if (!compat::isHiddenChildOrigin(it->origin)) {
      return (!it->blank || it->id == active_session_id_) ? &(*it) : nullptr;
    }
    cur = it->parent_session_id;
  }
  return nullptr;
}

bool AppController::canLocateActiveSession() const noexcept {
  return resolveLocateTargetSession() != nullptr;
}

void AppController::expandWorkspacePathForSession(const std::string& session_id) {
  if (session_group_mode_ == SessionGroupMode::Flat) return;

  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end()) return;

  // 查找目标会话所属工作区及其全部祖先目录，仅对实际折叠的分组展开并持久化
  std::string target_group_key;
  std::string target_ws_id;
  std::unordered_map<std::string, std::string> parent_map;
  std::unordered_map<std::string, bool> expanded_map;
  for (const auto& g : workspace_groups_) {
    parent_map[g.key] = g.parent_key;
    expanded_map[g.key] = g.expanded;
    if (target_group_key.empty()) {
      for (size_t idx : g.session_indices) {
        if (sessions_[idx].id == session_id) {
          target_group_key = g.key;
          target_ws_id = g.workspace_id;
          break;
        }
      }
    }
  }
  if (target_group_key.empty()) {
    const std::string cwd_key = it->cwd.empty() ? std::string("__ungrouped__") : normalizeWorkspacePathKey(it->cwd);
    target_group_key = parent_map.contains(cwd_key) ? cwd_key : std::string("__ungrouped__");
  }

  // 若当前启用外部插件侧栏分组模式，同步展开或钻入对应分组（确保「定位当前会话」准确命中）
  revealPluginSidebarGroupForWorkspace(target_ws_id, target_group_key);

  bool expanded_any = false;
  std::string cur = target_group_key;
  while (!cur.empty()) {
    const auto xit = expanded_map.find(cur);
    if (xit == expanded_map.end() || !xit->second) {
      config_.workspace_expanded[cur] = true;
      expanded_any = true;
    }
    auto pit = parent_map.find(cur);
    if (pit == parent_map.end()) break;
    cur = pit->second;
  }
  if (expanded_any) {
    rebuildWorkspaceGroups(known_workspaces_);
    persistConfigAsync();
  }
}

void AppController::locateActiveSession() {
  const SessionListRow* target = resolveLocateTargetSession();
  if (!target) return;
  const std::string target_id = target->id;
  const bool target_archived = target->archived;

  // 若当前归档筛选隐藏了目标会话，自动放宽筛选使其进入列表
  bool filter_changed = false;
  if (target_archived && session_filter_mode_ == SessionFilterMode::Active) {
    session_filter_mode_ = SessionFilterMode::All;
    filter_changed = true;
  } else if (!target_archived && session_filter_mode_ == SessionFilterMode::Archived) {
    session_filter_mode_ = SessionFilterMode::Active;
    filter_changed = true;
  }
  if (filter_changed) {
    rebuildWorkspaceGroups(known_workspaces_);
  }

  expandWorkspacePathForSession(target_id);
  if (!sidebar_open_) sidebar_open_ = true;
  if (sidebar_search_open_) setSidebarSearchOpen(false);
  if (active_page_ != MainPage::Chat) active_page_ = MainPage::Chat;

  reveal_session_id_ = target_id;
  notifyUiChanged();
}

void AppController::revealAndSelectSession(const std::string& session_id) {
  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end()) return;
  // 已归档会话不可打开：保留搜索视图并弹出提示
  if (it->archived) {
    selectSession(session_id);
    return;
  }

  expandWorkspacePathForSession(session_id);
  reveal_session_id_ = session_id;
  setSidebarSearchOpen(false);
  selectSession(session_id);
}

void AppController::acknowledgeSessionReveal(const std::string& session_id) {
  if (reveal_session_id_ == session_id) {
    reveal_session_id_.clear();
    // 在目标行真正挂载并开始滚动定位时启动高亮脉冲，避免侧栏展开过渡期间消耗动画时长
    reveal_flash_session_id_ = session_id;
    reveal_flash_start_ms_ = el::animationNowMs();
  }
}

float AppController::revealFlashProgress(const std::string& session_id, double now_ms) const noexcept {
  if (reveal_flash_start_ms_ < 0.0 || reveal_flash_session_id_ != session_id || el::isReducedMotion()) {
    return 0.f;
  }
  constexpr double kFlashDurationMs = 800.0;
  const double elapsed = now_ms - reveal_flash_start_ms_;
  if (elapsed < 0.0 || elapsed >= kFlashDurationMs) return 0.f;
  const float inv = 1.f - static_cast<float>(elapsed / kFlashDurationMs);
  return inv * inv;
}

void AppController::openWorkspaceModal(const std::string& workspace_key, SidebarModalKind kind) {
  for (const auto& g : workspace_groups_) {
    if (g.key == workspace_key || (!g.workspace_id.empty() && g.workspace_id == workspace_key)) {
      SidebarActionModal modal;
      modal.kind = kind;
      modal.target_id = g.workspace_id;
      modal.target_key = g.key;
      modal.current_name = g.name;
      modal.detail = formatAbbreviatedPath(g.path);
      if (kind == SidebarModalKind::EditWorkspace && workspace_registry_ && workspace_registry_->isOpen()) {
        auto snap = workspace_registry_->snapshot();
        auto wit = snap->workspaces.find(g.workspace_id);
        if (wit != snap->workspaces.end()) {
          modal.environment_id = wit->second.default_environment_id;
          auto eit = snap->environments.find(modal.environment_id);
          bool has_ssh_resource = false;
          if (eit != snap->environments.end()) {
            std::vector<agent::DirectoryResource> checks;
            for (const auto& res : eit->second.resources) {
              if (res.kind != "dir") continue;
              if (res.path.rfind("ssh://", 0) == 0) has_ssh_resource = true;
              modal.directories.push_back(SidebarDirectoryEntry{res.path, true});
              checks.push_back(agent::DirectoryResource{res.kind, res.path});
            }
            auto checked = workspace_registry_->checkResources(checks);
            if (checked) {
              for (size_t i = 0; i < checked.value().items.size() && i < modal.directories.size(); ++i)
                modal.directories[i].available = checked.value().items[i].available;
            }
          }
          modal.folders_editable = !has_ssh_resource && g.path.rfind("ssh://", 0) != 0;
        }
      }
      sidebar_action_modal_ = std::move(modal);
      notifyUiChanged();
      return;
    }
  }
}

void AppController::ensureKnownWorkspace(const std::string&) {
  // 兼容旧调用点：工作区只能由 Registry::create 创建，不再按 cwd 自行建 id 或补写快照。
}

void AppController::openEditWorkspaceModal(const std::string& workspace_ref) {
  openWorkspaceModal(workspace_ref, SidebarModalKind::EditWorkspace);
}

Result<void> AppController::saveWorkspaceEdit(const std::string& workspace_id, std::wstring new_name,
                                              const std::vector<std::string>& folder_paths,
                                              bool accept_installation_directory) {
  while (!new_name.empty() && std::iswspace(new_name.front())) new_name.erase(new_name.begin());
  while (!new_name.empty() && std::iswspace(new_name.back())) new_name.pop_back();
  if (!workspace_registry_ || !workspace_registry_->isOpen())
    return Error::make(ErrorDomain::Format, "WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  if (workspace_id.empty() || new_name.empty())
    return Error::make(ErrorDomain::Format, "workspace/invalid-name", "workspace id and name are required");
  auto snap = workspace_registry_->snapshot();
  auto wit = snap->workspaces.find(workspace_id);
  if (wit == snap->workspaces.end())
    return Error::make(ErrorDomain::Format, "workspace-not-found", "workspace '" + workspace_id + "' not found");
  // 先校验并写入目录列表：安装目录守卫拒绝时，工作区名称与目录均保持原样。
  std::vector<agent::DirectoryResource> previous_resources;
  bool environment_changed = false;
  if (!folder_paths.empty()) {
    bool same = false;
    auto eit = snap->environments.find(wit->second.default_environment_id);
    if (eit != snap->environments.end()) {
      same = eit->second.resources.size() == folder_paths.size();
      for (size_t i = 0; same && i < folder_paths.size(); ++i)
        same = eit->second.resources[i].kind == "dir" && eit->second.resources[i].path == folder_paths[i];
      for (const auto& res : eit->second.resources)
        previous_resources.push_back(agent::DirectoryResource{res.kind, res.path});
    }
    if (!same) {
      std::vector<agent::DirectoryResource> resources;
      resources.reserve(folder_paths.size());
      for (const auto& path : folder_paths) resources.push_back(agent::DirectoryResource{"dir", path});
      auto updated = workspace_registry_->updateEnvironment(wit->second.default_environment_id, std::move(resources),
                                                           accept_installation_directory);
      if (!updated) return updated.error();
      environment_changed = true;
    }
  }
  const std::string title_utf8 = utf::wideToUtf8(new_name);
  if (title_utf8 != wit->second.title) {
    auto renamed = workspace_registry_->rename(workspace_id, title_utf8);
    if (!renamed) {
      // 改名失败时回滚已提交的目录列表，避免“目录已改、标题未改”的部分提交。
      if (environment_changed) {
        auto restored = workspace_registry_->updateEnvironment(wit->second.default_environment_id,
                                                               previous_resources, true);
        if (!restored) {
          Error err = renamed.error();
          err.message += "; failed to restore previous folders: " + restored.error().message;
          return err;
        }
      }
      return renamed.error();
    }
  }
  refreshWorkspaceStateFromRegistry();
  bumpSidebarSearchRev();
  showSidebarToast(std::wstring(tr(L"工作区已更新", L"Workspace updated")), ToastTone::Success);
  return Result<void>::success();
}

std::vector<std::string> AppController::unavailableWorkspaceFolders(const std::vector<std::string>& folder_paths) const {
  if (!workspace_registry_ || !workspace_registry_->isOpen()) return {};
  std::vector<agent::DirectoryResource> resources;
  resources.reserve(folder_paths.size());
  for (const auto& path : folder_paths) resources.push_back(agent::DirectoryResource{"dir", path});
  auto checked = workspace_registry_->checkResources(resources);
  return checked ? checked.value().unavailable : std::vector<std::string>{};
}

void AppController::openDeleteWorkspaceModal(const std::string& workspace_key) {
  openWorkspaceModal(workspace_key, SidebarModalKind::DeleteWorkspace);
}

void AppController::confirmDeleteWorkspace() {
  const std::string key = sidebar_action_modal_.target_key;
  const std::string ws_id = sidebar_action_modal_.target_id;
  sidebar_action_modal_ = {};
  if (key.empty() && ws_id.empty()) { notifyUiChanged(); return; }
  auto target = ws_id.empty() ? resolveWorkspaceRef(key) : Result<std::string>(ws_id);
  if (!target) { showSidebarToast(utf::utf8ToWide(target.error().message), ToastTone::Warning); notifyUiChanged(); return; }
  auto removed = workspace_registry_->remove(target.value());
  if (!removed) { showSidebarToast(utf::utf8ToWide(removed.error().message), ToastTone::Warning); notifyUiChanged(); return; }
  config_.workspace_expanded.erase(target.value());
  config_.manual_session_orders.erase(target.value());
  refreshWorkspaceStateFromRegistry();
  bumpSidebarSearchRev();
  persistConfigAsync();
  showSidebarToast(std::wstring(tr(L"已删除工作区", L"Workspace removed")), ToastTone::Neutral);
}

Result<void> AppController::reorderWorkspace(const std::string& src_key,
                                             const std::string& target_key,
                                             bool insert_after) {
  if (src_key.empty() || target_key.empty()) return Result<void>::success();
  auto src = resolveWorkspaceRef(src_key); if (!src) return src.error();
  auto dst = resolveWorkspaceRef(target_key); if (!dst) return dst.error();
  if (src.value() == dst.value()) return Result<void>::success();
  auto snap = workspace_registry_->snapshot();
  std::string before; bool append = false;
  if (!insert_after) {
    before = dst.value();
  } else {
    auto it = std::find(snap->ordered_workspace_ids.begin(), snap->ordered_workspace_ids.end(), dst.value());
    if (it == snap->ordered_workspace_ids.end()) return Result<void>::success();
    for (++it; it != snap->ordered_workspace_ids.end(); ++it) { if (*it != src.value()) { before = *it; break; } }
    if (before.empty()) append = true;
  }
  auto reordered = workspace_registry_->reorder(src.value(), append ? std::nullopt : std::optional<std::string>(before));
  if (!reordered) return reordered.error();
  refreshWorkspaceStateFromRegistry();
  notifyUiChanged();
  return Result<void>::success();
}

void AppController::reorderSession(const std::string& scope_key,
                                   const std::string& src_id,
                                   const std::string& target_id,
                                   bool insert_after) {
  if (scope_key.empty() || src_id.empty() || target_id.empty() || src_id == target_id) return;
  const WorkspaceGroup* grp = nullptr;
  for (const auto& g : workspace_groups_) {
    if (g.key == scope_key) {
      grp = &g;
      break;
    }
  }
  if (!grp) return;

  bool src_pinned = false;
  bool dst_pinned = false;
  bool src_blank = false;
  bool dst_blank = false;
  bool found_src = false;
  bool found_dst = false;
  std::vector<std::string> order;
  order.reserve(grp->session_indices.size());
  for (size_t idx : grp->session_indices) {
    const auto& r = sessions_[idx];
    order.push_back(r.id);
    if (r.id == src_id) {
      src_pinned = r.pinned;
      src_blank = r.blank;
      found_src = true;
    }
    if (r.id == target_id) {
      dst_pinned = r.pinned;
      dst_blank = r.blank;
      found_dst = true;
    }
  }
  // 空白占位行不可拖动且始终稳居首行；仅允许在同置顶分区内拖拽排序
  if (!found_src || !found_dst || src_blank || src_pinned != dst_pinned) return;
  if (dst_blank) insert_after = true;

  order.erase(std::remove(order.begin(), order.end(), src_id), order.end());
  auto dit = std::find(order.begin(), order.end(), target_id);
  if (dit == order.end()) return;
  if (insert_after) ++dit;
  order.insert(dit, src_id);

  config_.manual_session_orders[scope_key] = std::move(order);
  session_order_mode_ = SessionOrderMode::Manual;
  config_.sidebar_order_by = "manual";
  rebuildWorkspaceGroups(known_workspaces_);
  persistConfigAsync();
  notifyUiChanged();
}

void AppController::placeForkedSessionInManualOrders(const std::string& child_id,
                                                     const std::string& source_id) {
  if (child_id.empty() || source_id.empty() || child_id == source_id) return;
  bool changed = false;
  // 仅在已有手动排序表中将分支紧邻插到源会话正上方，不擅自改变用户的排序模式
  for (auto& [_, order] : config_.manual_session_orders) {
    if (std::find(order.begin(), order.end(), child_id) != order.end()) continue;
    auto it = std::find(order.begin(), order.end(), source_id);
    if (it != order.end()) {
      order.insert(it, child_id);
      changed = true;
    }
  }
  if (changed) persistConfigAsync();
}

void AppController::pickAndAddWorkspaceFolder() {
  // 普通添加不携带分组上下文，避免残留的分组目标误触发插件通知。
  pending_add_target_mode_.clear();
  pending_add_target_group_.clear();
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenDirectory;
  opt.multiple = false;
  opt.title = L"添加工作区文件夹";
  opt.initialDir = active_workspace_w_;
  auto chosen = el::ui::showFileDialog(opt);
  if (chosen.empty()) return;
  const std::string path = utf::wideToUtf8(chosen.front());
  if (needsInstallationConfirmation(path)) {
    SidebarActionModal modal;
    modal.kind = SidebarModalKind::ConfirmInstallationDirectory;
    modal.target_path = path;
    modal.detail = formatAbbreviatedPath(path);
    sidebar_action_modal_ = std::move(modal);
    notifyUiChanged();
    return;
  }
  addWorkspaceFolder(path);
}

bool AppController::needsInstallationConfirmation(const std::string& path) const {
  if (path.empty() || !workspace_registry_ || !workspace_registry_->isOpen()) return false;
  auto checked = workspace_registry_->checkResources({agent::DirectoryResource{"dir", path}});
  return checked && !checked.value().inside_installation_directory.empty();
}

void AppController::confirmInstallationDirectory() {
  const std::string path = sidebar_action_modal_.target_path;
  const std::string mode_id = sidebar_action_modal_.target_id;
  const std::string group_id = sidebar_action_modal_.target_key;
  sidebar_action_modal_ = {};
  pending_add_target_mode_.clear();
  pending_add_target_group_.clear();
  if (path.empty()) { notifyUiChanged(); return; }
  if (!mode_id.empty()) {
    pending_add_target_mode_ = mode_id;
    pending_add_target_group_ = group_id;
  }
  auto added = addWorkspaceFolderChecked(path, true);
  if (!added) {
    // 添加失败后丢弃待加入的分组上下文，避免之后普通添加误触发分组通知。
    pending_add_target_mode_.clear();
    pending_add_target_group_.clear();
    showSidebarToast(utf::utf8ToWide(added.error().message), ToastTone::Warning);
    notifyUiChanged();
    return;
  }
  createNewSessionInWorkspaceById(added.value());
}

void AppController::chooseAgainInstallationDirectory() {
  const std::string mode_id = sidebar_action_modal_.target_id;
  const std::string group_id = sidebar_action_modal_.target_key;
  sidebar_action_modal_ = {};
  if (!mode_id.empty()) (void)pickAndAddWorkspaceFolderForGroup(mode_id, group_id);
  else pickAndAddWorkspaceFolder();
}

void AppController::switchActiveWorkspace(const std::string& path) {
  if (path.empty()) return;
  auto resolved = resolveWorkspaceRef(path);
  active_workspace_id_ = resolved ? resolved.value() : std::string{};
  active_workspace_w_ = utf::utf8ToWide(path);
  resolveActiveWorld();
  refreshWorkspaceFiles();
  notifyUiChanged();
}

void AppController::attachSessionToWorkspaceById(const std::string& session_id, const std::string& workspace_id,
                                              std::string_view insert_before_session_id) {
  if (session_id.empty() || workspace_id.empty()) return;
  auto attached = workspace_registry_->attachSession(workspace_id, session_id,
      insert_before_session_id.empty() ? std::nullopt : std::optional<std::string>(std::string(insert_before_session_id)));
  if (!attached) {
    if (attached.error().code == "session-owned")
      showSidebarToast(std::wstring(tr(L"该会话已属于另一个工作区，未更改归属", L"This session already belongs to another workspace; ownership unchanged")), ToastTone::Warning);
    else
      showSidebarToast(utf::utf8ToWide(attached.error().message), ToastTone::Warning);
    return;
  }
  refreshWorkspaceStateFromRegistry();
}

void AppController::attachSessionToWorkspace(const std::string& session_id,
                                             const std::string& cwd_or_workspace_id,
                                             std::string_view insert_before_session_id) {
  auto id = resolveWorkspaceRef(cwd_or_workspace_id);
  if (!id) return;  // 仅唯一匹配的旧 path/key 可兼容；同目录多 ws 歧义不猜、不归属。
  attachSessionToWorkspaceById(session_id, id.value(), insert_before_session_id);
}

Result<std::string> AppController::addWorkspaceFolderChecked(std::string path, bool accept_installation_directory) {
  if (path.empty()) return Error::make(ErrorDomain::Format, "workspace/invalid-path", "workspace path is empty");
  auto created = workspace_registry_->create(path, std::nullopt, accept_installation_directory);
  if (!created) return created.error();
  const std::string ws_id = created.value().id;
  const std::string main_path = mainDirectoryOf(*workspace_registry_->environment(created.value().default_environment_id));
  const std::string key = normalizeWorkspacePathKey(main_path);
  refreshWorkspaceStateFromRegistry();
  config_.workspace_expanded[ws_id] = true;
  config_.workspace_expanded[key] = true;
  persistConfigAsync();
  notifyWorkspaceAddedInGroupIfPending(ws_id, main_path, key);
  notifyUiChanged();
  return ws_id;
}

void AppController::addWorkspaceFolder(std::string path, bool accept_installation_directory) {
  auto added = addWorkspaceFolderChecked(std::move(path), accept_installation_directory);
  if (!added) { showSidebarToast(utf::utf8ToWide(added.error().message), ToastTone::Warning); return; }
  createNewSessionInWorkspaceById(added.value());
}

bool AppController::isActiveSessionBlank() const noexcept {
  if (active_session_id_.empty()) return true;
  for (const auto& r : sessions_) {
    if (r.id == active_session_id_) return r.blank;
  }
  return false;
}

void AppController::applyArchiveSessions(const std::vector<std::string>& target_ids) {
  if (target_ids.empty()) return;
  auto archived = workspace_registry_->setSessionsArchived(target_ids, true);
  if (!archived) { showSidebarToast(utf::utf8ToWide(archived.error().message), ToastTone::Warning); return; }
  std::unordered_set<std::string> target_set(target_ids.begin(), target_ids.end());
  for (auto& r : sessions_) {
    if (target_set.contains(r.id)) {
      r.archived = true;
      r.unread = false;
    }
  }
  auto& unread_ids = config_.unread_session_ids;
  const size_t prev_unread_n = unread_ids.size();
  unread_ids.erase(
      std::remove_if(unread_ids.begin(), unread_ids.end(),
                     [&](const std::string& id) { return target_set.contains(id); }),
      unread_ids.end());
  const bool unread_pruned = (unread_ids.size() != prev_unread_n);

  bool active_archived = false;
  for (const auto& sid : target_ids) {
    if (dock_state_.closeSessionTab(sid) && !dock_state_.isExpanded()) {
      dock_focused_ = false;
    }
    if (active_session_id_ == sid) active_archived = true;
  }
  if (active_archived) {
    createNewSession();
  }

  bumpSidebarSearchRev();
  refreshWorkspaceStateFromRegistry();
  if (unread_pruned) persistConfigAsync();
}

void AppController::archiveAllSessionsInWorkspace(const std::string& workspace_key) {
  const bool strict_known = workspace_snapshot_.initialized || !known_workspaces_.empty();
  std::string archive_scope = (workspace_key == "__ungrouped__") ? workspace_key : std::string{};
  if (workspace_key != "__ungrouped__") { auto ref = resolveWorkspaceRef(workspace_key); if (ref) archive_scope = ref.value(); }
  if (archive_scope.empty()) { showSidebarToast(std::wstring(tr(L"工作区引用不唯一或不存在", L"Workspace reference is missing or ambiguous")), ToastTone::Warning); return; }
  const auto target_ids =
      collectUnarchivedSessionsInWorkspace(archive_scope, strict_known, known_workspaces_, sessions_);
  if (target_ids.empty()) return;

  // 活跃态原子校验：存在运行中或有活跃定时任务的会话时整组拒绝归档（提示时长 6000ms）
  size_t active_count = 0;
  for (const auto& sid : target_ids) {
    const bool has_sched = schedule_service_ && !schedule_service_->activeTasksForSession(sid).empty();
    if (isSessionRunningLive(sid) || has_sched) ++active_count;
  }
  if (active_count > 0) {
    const std::wstring msg = isEnglish()
        ? (std::to_wstring(active_count) +
           (active_count == 1 ? L" active session in this workspace is still running"
                              : L" active sessions in this workspace are still running"))
        : (L"该工作区有 " + std::to_wstring(active_count) + L" 个会话正在运行，请先停止后再归档");
    showSidebarToast(msg, ToastTone::Warning, {}, false, 6000);
    return;
  }

  applyArchiveSessions(target_ids);
  const bool show_filter_link = (session_filter_mode_ == SessionFilterMode::Active);
  std::wstring toast_msg = isEnglish()
      ? (L"Archived " + std::to_wstring(target_ids.size()) +
         (target_ids.size() == 1 ? L" session" : L" sessions") +
         (show_filter_link ? L". " : L""))
      : (L"已归档 " + std::to_wstring(target_ids.size()) + L" 个会话" +
         (show_filter_link ? L"，可" : L""));
  showSidebarToast(std::move(toast_msg), ToastTone::Neutral, {}, show_filter_link, 6000);
  notifyUiChanged();
}

void AppController::setSessionUnread(const std::string& session_id, bool unread, bool persist) {
  if (session_id.empty()) return;
  for (auto& r : sessions_) {
    if (r.id == session_id) {
      r.unread = unread;
      break;
    }
  }
  auto& ids = config_.unread_session_ids;
  const auto it = std::find(ids.begin(), ids.end(), session_id);
  bool cfg_changed = false;
  if (unread) {
    if (it == ids.end()) {
      ids.push_back(session_id);
      cfg_changed = true;
    }
  } else if (it != ids.end()) {
    ids.erase(it);
    cfg_changed = true;
  }
  if (persist && cfg_changed) {
    persistConfigAsync();
  }
}

void AppController::toggleSessionUnread(const std::string& session_id) {
  bool next_unread = true;
  bool found = false;
  for (const auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.blank || r.archived || compat::isHiddenChildOrigin(r.origin)) return;
      next_unread = !r.unread;
      found = true;
      break;
    }
  }
  if (!found) return;
  setSessionUnread(session_id, next_unread);
  notifyUiChanged();
}

void AppController::copySessionId(const std::string& session_id) {
  if (session_id.empty()) return;
  copyTextWithToast(utf::utf8ToWide(session_id),
                    std::wstring(tr(L"已复制 Session ID", L"Session ID copied")));
}

void AppController::requestArchiveSession(const std::string& session_id) {
  if (session_id.empty()) return;
  for (const auto& r : sessions_) {
    if (r.id == session_id && r.blank) return;
  }
  const bool running = isSessionRunningLive(session_id);
  std::vector<std::wstring> active_sched_titles;
  if (schedule_service_) {
    for (const auto& t : schedule_service_->activeTasksForSession(session_id)) {
      active_sched_titles.push_back(utf::utf8ToWide(!t.title.empty() ? t.title : t.prompt));
    }
  }
  if (running || !active_sched_titles.empty()) {
    std::wstring title = utf::utf8ToWide(session_id);
    for (const auto& r : sessions_) {
      if (r.id == session_id) {
        title = r.title;
        break;
      }
    }
    sidebar_action_modal_.kind = SidebarModalKind::ConfirmStopArchive;
    sidebar_action_modal_.target_id = session_id;
    sidebar_action_modal_.target_key.clear();
    sidebar_action_modal_.current_name = std::move(title);
    sidebar_action_modal_.has_running = running;
    sidebar_action_modal_.active_schedule_titles = std::move(active_sched_titles);
    sidebar_action_modal_.detail.clear();
    notifyUiChanged();
    return;
  }
  setSessionArchived(session_id, true);
}

void AppController::confirmStopAndArchiveSession() {
  const std::string sid = sidebar_action_modal_.target_id;
  const bool had_running = sidebar_action_modal_.has_running;
  const bool had_schedules = !sidebar_action_modal_.active_schedule_titles.empty();
  sidebar_action_modal_ = {};
  if (sid.empty()) {
    notifyUiChanged();
    return;
  }
  if (had_running) {
    stopSessionById(sid, "archived by user");
    for (auto& r : sessions_) {
      if (r.id == sid) {
        r.running_bg = false;
        r.pending_interaction.clear();
        break;
      }
    }
  }
  if (had_schedules && schedule_service_) {
    const auto active_for_sid = schedule_service_->activeTasksForSession(sid);
    (void)schedule_service_->stopSessionTasks(sid);
    for (const auto& t : active_for_sid) {
      (void)dock_state_.closeScheduleTaskTab(t.id);
      if (selected_schedule_id_ == t.id) selected_schedule_id_.clear();
      if (schedule_draft_store_) schedule_draft_store_->erase(t.id);
    }
    syncScheduledItemsFromService();
  }
  setSessionArchived(sid, true);
  if (sidebar_toast_.has_value() && sidebar_toast_->undo_archive_session_id == sid) {
    sidebar_toast_->message =
        std::wstring(tr(L"已停止并归档，可", L"Stopped and archived. "));
    notifyUiChanged();
  }
}

void AppController::undoArchiveSession(const std::string& session_id) {
  dismissSidebarToast();
  setSessionArchived(session_id, false);
}

void AppController::togglePinSession(const std::string& session_id) {
  bool found = false;
  bool now_pinned = false;
  for (auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.blank) return;
      now_pinned = !r.pinned;
      found = true;
      break;
    }
  }
  if (!found) return;
  auto pinned = workspace_registry_->setSessionPinned(session_id, now_pinned);
  if (!pinned) { showSidebarToast(utf::utf8ToWide(pinned.error().message), ToastTone::Warning); notifyUiChanged(); return; }
  for (auto& r : sessions_) { if (r.id == session_id) { r.pinned = now_pinned; break; } }
  std::stable_sort(sessions_.begin(), sessions_.end(), [](const SessionListRow& a, const SessionListRow& b) {
    if (a.blank != b.blank) return a.blank > b.blank;
    if (a.pinned != b.pinned) return a.pinned > b.pinned;
    return a.modified_ms > b.modified_ms;
  });
  bumpSidebarSearchRev();
  refreshWorkspaceStateFromRegistry();
}

void AppController::setSessionArchived(const std::string& session_id, bool archived, bool silent) {
  if (archived) {
    applyArchiveSessions({session_id});
  } else {
    auto unarchived = workspace_registry_->setSessionsArchived({session_id}, false);
    if (!unarchived) { showSidebarToast(utf::utf8ToWide(unarchived.error().message), ToastTone::Warning); notifyUiChanged(); return; }
    for (auto& r : sessions_) {
      if (r.id == session_id) {
        r.archived = false;
        break;
      }
    }
    bumpSidebarSearchRev();
    refreshWorkspaceStateFromRegistry();
  }
  if (!silent) {
    if (archived) {
      showSidebarToast(std::wstring(tr(L"会话已归档，可", L"Session archived. ")),
                       ToastTone::Neutral, session_id, session_filter_mode_ == SessionFilterMode::Active);
    } else {
      showSidebarToast(std::wstring(tr(L"已取消归档", L"Session unarchived")), ToastTone::Neutral);
    }
  }
  notifyUiChanged();
}

void AppController::requestDeleteSession(const std::string& session_id) {
  if (session_id.empty()) return;
  std::wstring title = utf::utf8ToWide(session_id);
  bool found = false;
  for (const auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.blank) return;
      title = r.title;
      found = true;
      break;
    }
  }
  if (!found) return;
  std::vector<std::wstring> active_sched_titles;
  if (schedule_service_) {
    for (const auto& t : schedule_service_->activeTasksForSession(session_id)) {
      active_sched_titles.push_back(utf::utf8ToWide(!t.title.empty() ? t.title : t.prompt));
    }
  }
  SidebarActionModal modal;
  modal.kind = SidebarModalKind::ConfirmDeleteSession;
  modal.target_id = session_id;
  modal.current_name = std::move(title);
  modal.has_running = isSessionRunningLive(session_id);
  modal.active_schedule_titles = std::move(active_sched_titles);
  sidebar_action_modal_ = std::move(modal);
  notifyUiChanged();
}

void AppController::confirmDeleteSession() {
  const std::string sid = sidebar_action_modal_.target_id;
  sidebar_action_modal_ = {};
  if (sid.empty()) {
    notifyUiChanged();
    return;
  }
  if (!workspace_registry_) {
    showSidebarToast(std::wstring(tr(L"会话存储不可用", L"Session store unavailable")), ToastTone::Warning);
    notifyUiChanged();
    return;
  }
  std::vector<std::string> schedule_ids;
  if (schedule_service_) {
    for (const auto& t : schedule_service_->activeTasksForSession(sid)) schedule_ids.push_back(t.id);
  }
  // 先请求停止前台运行，删除编排在后台等待写占用释放后移走历史。
  stopSessionById(sid, "deleted by user");
  auto self = shared_from_this();
  auto registry = workspace_registry_;
  pool_.post([self, registry, sid, schedule_ids = std::move(schedule_ids)]() mutable {
    auto res = registry->deleteSession(sid);
    std::vector<std::string> gone;
    std::string err;
    if (res) {
      gone = std::move(res.value());
    } else {
      err = res.error().message;
    }
    self->postUi([self, gone = std::move(gone), err = std::move(err),
                  schedule_ids = std::move(schedule_ids)]() mutable {
      if (self->shut_down_.load(std::memory_order_acquire)) return;
      if (!gone.empty()) self->removeDeletedSessionRows(gone);
      for (const auto& tid : schedule_ids) {
        (void)self->dock_state_.closeScheduleTaskTab(tid);
        if (self->selected_schedule_id_ == tid) self->selected_schedule_id_.clear();
        if (self->schedule_draft_store_) self->schedule_draft_store_->erase(tid);
      }
      self->syncScheduledItemsFromService();
      self->refreshWorkspaceStateFromRegistry();
      self->bumpSidebarSearchRev();
      if (!err.empty()) {
        self->showSidebarToast(utf::utf8ToWide(err), ToastTone::Warning);
      } else {
        self->showSidebarToast(std::wstring(self->tr(L"已永久删除会话", L"Session permanently deleted")),
                               ToastTone::Success);
      }
      self->notifyUiChanged();
    }, el::PostScope::Recompose);
  });
}

void AppController::removeDeletedSessionRows(const std::vector<std::string>& session_ids) {
  if (session_ids.empty()) return;
  std::unordered_set<std::string> dead(session_ids.begin(), session_ids.end());
  // 若被删的是当前活跃会话，先移除行并复用新建会话路径重置主区；被删草稿随后丢弃。
  const bool active_deleted = dead.contains(active_session_id_);
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (dead.contains(it->id)) it = sessions_.erase(it);
    else ++it;
  }
  {
    std::lock_guard<std::mutex> lk(archived_sessions_sync_->mu);
    for (const auto& id : session_ids) archived_sessions_sync_->ids.erase(id);
  }
  bool config_changed = false;
  config_changed |= active_deleted;
  for (const auto& id : session_ids) {
    (void)dock_state_.closeSessionTab(id);
    send_error_notices_.erase(id);
    session_drafts_.erase(id);
    forge_card_expanded_by_session_.erase(id);
    forge_cards_unfolded_.erase(id);
    std::erase_if(forge_requested_urls_, [&](const std::string& k) { return k.starts_with(id + "|"); });
    if (reveal_session_id_ == id) reveal_session_id_.clear();
    if (reveal_flash_session_id_ == id) {
      reveal_flash_session_id_.clear();
      reveal_flash_start_ms_ = -1.0;
    }
    auto& unread = config_.unread_session_ids;
    const auto before = unread.size();
    unread.erase(std::remove(unread.begin(), unread.end(), id), unread.end());
    if (unread.size() != before) config_changed = true;
  }
  if (active_deleted) {
    createNewSession();
    for (const auto& id : session_ids) session_drafts_.erase(id);
  }
  if (config_changed) {
    persistConfigAsync();
    persistUiPrefsJsonAsync();
  }
  refreshWorkspaceStateFromRegistry();
  bumpSidebarSearchRev();
  notifyUiChanged();
}

}  // namespace dsh::ui
