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

// 清理搜索查询：剔除 NUL 并限制最大 UTF-16 长度（对齐原版 WorkspaceBrowser.tsx sanitizeSearchQuery）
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
    if (normalizeWorkspacePathKey(ws.path) != workspace_key) continue;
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
  // 对齐原版：插件中心入口固定常驻，不可取消固定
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
  sidebar_action_modal_ = {};
  notifyUiChanged();
}

void AppController::copyTextWithToast(std::wstring_view text, std::wstring toast_msg) {
  el::platform().setClipboardText(text);
  showSidebarToast(std::move(toast_msg), ToastTone::Success);
}

bool AppController::isSessionRunningLive(const std::string& session_id) const noexcept {
  if (isSessionActivelyExecuting(session_id)) return true;
  for (const auto& r : sessions_) {
    if (r.id == session_id) return r.running_subagents > 0;
  }
  return false;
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
  }
  // 裁剪首尾空白后判断是否触发全文检索（纯空白不触发磁盘扫描；非 ASCII 支持单字，ASCII 至少 2 字符）
  size_t b = 0;
  while (b < sidebar_filter_.size() && std::iswspace(sidebar_filter_[b])) ++b;
  size_t e = sidebar_filter_.size();
  while (e > b && std::iswspace(sidebar_filter_[e - 1])) --e;
  const std::wstring_view trimmed(sidebar_filter_.data() + b, e - b);
  const bool has_non_ascii = std::any_of(trimmed.begin(), trimmed.end(),
                                         [](wchar_t ch) { return ch >= 0x80; });
  sidebar_searching_ = (trimmed.size() >= 2) || (!trimmed.empty() && has_non_ascii);
  notifyUiChanged();

  if (sidebar_searching_) {
    // 250ms 防抖后再派发全量日志内容检索，避免连续击键堆积无效磁盘 I/O
    auto self = shared_from_this();
    std::wstring query_copy(trimmed);
    el::postDelayed(kSearchDebounceSec, [self, gen, query_copy = std::move(query_copy)]() mutable {
      if (self->shut_down_.load(std::memory_order_acquire) || self->sidebar_search_gen_ != gen) return;
      self->runSessionContentSearchAsync(gen, std::move(query_copy));
    });
  }
}

void AppController::runSessionContentSearchAsync(uint64_t search_gen, std::wstring query_w) {
  std::vector<std::pair<std::string, std::filesystem::path>> candidates;
  for (const auto& r : sessions_) {
    if (compat::isHiddenChildOrigin(r.origin) || r.blank || r.log_path.empty()) continue;
    if (session_filter_mode_ == SessionFilterMode::Active && r.archived) continue;
    if (session_filter_mode_ == SessionFilterMode::Archived && !r.archived) continue;
    candidates.emplace_back(r.id, r.log_path);
  }
  if (candidates.empty()) {
    sidebar_searching_ = false;
    sidebar_search_remote_has_more_ = false;
    ++sidebar_search_rev_;
    notifyUiChanged();
    return;
  }

  auto self = shared_from_this();
  searchSessionContentsAsync(
      pool_, session_store_, std::move(query_w), std::move(candidates), sidebar_search_stop_.get_token(),
      [self, search_gen](std::vector<std::pair<std::string, std::wstring>> batch) {
        self->postUi([self, search_gen, batch = std::move(batch)]() mutable {
          if (self->sidebar_search_gen_ != search_gen || batch.empty()) return;
          std::unordered_map<std::string, std::wstring> map_snips;
          map_snips.reserve(batch.size());
          for (auto& [sid, wsnip] : batch) map_snips.emplace(std::move(sid), std::move(wsnip));
          for (auto& r : self->sessions_) {
            if (auto it = map_snips.find(r.id); it != map_snips.end()) {
              r.search_snippet = std::move(it->second);
            }
          }
          ++self->sidebar_search_rev_;
        }, el::PostScope::Recompose);
      },
      [self, search_gen](bool has_more) {
        self->postUi([self, search_gen, has_more]() {
          if (self->sidebar_search_gen_ == search_gen) {
            self->sidebar_searching_ = false;
            self->sidebar_search_remote_has_more_ = has_more;
            ++self->sidebar_search_rev_;
          }
        }, el::PostScope::Recompose);
      },
      kSidebarSearchResultLimit);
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
  // 已归档会话不可打开：保留搜索视图并弹出原版提示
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
    if (g.key == workspace_key) {
      sidebar_action_modal_.kind = kind;
      sidebar_action_modal_.target_id = g.workspace_id;
      sidebar_action_modal_.target_key = g.key;
      sidebar_action_modal_.current_name = g.name;
      sidebar_action_modal_.detail = formatAbbreviatedPath(g.path);
      notifyUiChanged();
      return;
    }
  }
}

void AppController::ensureKnownWorkspace(const std::string& workspace_key) {
  for (const auto& rec : known_workspaces_) {
    if (normalizeWorkspacePathKey(rec.path) == workspace_key) return;
  }
  for (const auto& g : workspace_groups_) {
    if (g.key == workspace_key && !g.path.empty()) {
      compat::WorkspaceRecord rec;
      rec.id = "ws-" + crypto::randomUuidV4().substr(0, 12);
      rec.path = g.path;
      rec.title = utf::wideToUtf8(g.name);
      rec.created_at_ms = g.created_ms > 0 ? g.created_ms : nowEpochMs();
      rec.updated_at_ms = nowEpochMs();
      known_workspaces_.push_back(rec);
      workspace_snapshot_.initialized = true;
      workspace_snapshot_.workspace_ids.push_back(rec.id);
      workspace_snapshot_.workspaces[rec.id] = rec;
      return;
    }
  }
}

void AppController::openRenameWorkspaceModal(const std::string& workspace_key) {
  openWorkspaceModal(workspace_key, SidebarModalKind::RenameWorkspace);
}

void AppController::confirmRenameWorkspace(std::wstring new_name) {
  const std::string key = sidebar_action_modal_.target_key;
  const std::string ws_id = sidebar_action_modal_.target_id;
  sidebar_action_modal_ = {};
  while (!new_name.empty() && std::iswspace(new_name.front())) new_name.erase(new_name.begin());
  while (!new_name.empty() && std::iswspace(new_name.back())) new_name.pop_back();
  if (key.empty() || new_name.empty()) {
    notifyUiChanged();
    return;
  }

  ensureKnownWorkspace(key);
  const std::string title_utf8 = utf::wideToUtf8(new_name);
  bool found = false;
  for (auto& rec : known_workspaces_) {
    if ((!ws_id.empty() && rec.id == ws_id) || normalizeWorkspacePathKey(rec.path) == key) {
      rec.title = title_utf8;
      rec.updated_at_ms = nowEpochMs();
      workspace_snapshot_.workspaces[rec.id] = rec;
      found = true;
      break;
    }
  }
  if (found) {
    // 同步刷新归属会话的工作区显示名，使侧栏搜索立即支持按新工作区名命中
    for (auto& r : sessions_) {
      if (!r.cwd.empty() && normalizeWorkspacePathKey(r.cwd) == key) {
        r.workspace_label = new_name;
      }
    }
    bumpSidebarSearchRev();
    rebuildWorkspaceGroups(known_workspaces_);
    persistWorkspaceSnapshotAsync();
    showSidebarToast(std::wstring(tr(L"工作区名称已更新", L"Workspace renamed")), ToastTone::Success);
  } else {
    notifyUiChanged();
  }
}

void AppController::openDeleteWorkspaceModal(const std::string& workspace_key) {
  openWorkspaceModal(workspace_key, SidebarModalKind::DeleteWorkspace);
}

void AppController::confirmDeleteWorkspace() {
  const std::string key = sidebar_action_modal_.target_key;
  const std::string ws_id = sidebar_action_modal_.target_id;
  sidebar_action_modal_ = {};
  if (key.empty()) {
    notifyUiChanged();
    return;
  }

  std::string removed_id = ws_id;
  known_workspaces_.erase(
      std::remove_if(known_workspaces_.begin(), known_workspaces_.end(),
                     [&](const compat::WorkspaceRecord& rec) {
                       const bool match = (!ws_id.empty() && rec.id == ws_id) ||
                                          normalizeWorkspacePathKey(rec.path) == key;
                       if (match && removed_id.empty()) removed_id = rec.id;
                       return match;
                     }),
      known_workspaces_.end());
  if (!removed_id.empty()) {
    auto& ids = workspace_snapshot_.workspace_ids;
    ids.erase(std::remove(ids.begin(), ids.end(), removed_id), ids.end());
    workspace_snapshot_.workspaces.erase(removed_id);
    if (workspace_snapshot_.default_workspace_id == removed_id) {
      workspace_snapshot_.default_workspace_id =
          ids.empty() ? std::nullopt : std::optional<std::string>(ids.front());
    }
  }

  // 对齐原版：移除工作区记录但保留目录文件与会话历史，其会话归入「未分组」而非归档，并同步刷新搜索工作区名
  workspace_snapshot_.initialized = true;
  config_.workspace_expanded.erase(key);
  config_.manual_session_orders.erase(key);
  for (auto& r : sessions_) {
    if (!r.cwd.empty() && normalizeWorkspacePathKey(r.cwd) == key) {
      r.workspace_label = formatWorkspaceDisplayLabel(r.cwd);
    }
  }
  bumpSidebarSearchRev();
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  persistConfigAsync();
  showSidebarToast(std::wstring(tr(L"已删除工作区", L"Workspace removed")), ToastTone::Neutral);
}

void AppController::reorderWorkspace(const std::string& src_key,
                                     const std::string& target_key,
                                     bool insert_after) {
  if (src_key.empty() || target_key.empty() || src_key == target_key) return;
  ensureKnownWorkspace(src_key);
  ensureKnownWorkspace(target_key);

  auto findIdx = [&](const std::string& k) -> size_t {
    for (size_t i = 0; i < known_workspaces_.size(); ++i) {
      if (normalizeWorkspacePathKey(known_workspaces_[i].path) == k) return i;
    }
    return std::string::npos;
  };
  const size_t src_i = findIdx(src_key);
  const size_t dst_i = findIdx(target_key);
  if (src_i == std::string::npos || dst_i == std::string::npos || src_i == dst_i) return;

  auto moved = std::move(known_workspaces_[src_i]);
  known_workspaces_.erase(known_workspaces_.begin() + static_cast<std::ptrdiff_t>(src_i));
  size_t insert_pos = findIdx(target_key);
  if (insert_pos == std::string::npos) return;
  if (insert_after) ++insert_pos;
  known_workspaces_.insert(known_workspaces_.begin() + static_cast<std::ptrdiff_t>(insert_pos),
                           std::move(moved));

  workspace_snapshot_.workspace_ids.clear();
  for (const auto& rec : known_workspaces_) {
    if (!rec.id.empty()) workspace_snapshot_.workspace_ids.push_back(rec.id);
  }
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  notifyUiChanged();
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
  // 对齐原版：空白占位行不可拖动且始终稳居首行；仅允许在同置顶分区内拖拽排序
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
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenDirectory;
  opt.multiple = false;
  opt.title = L"添加工作区文件夹";
  opt.initialDir = active_workspace_w_;
  auto chosen = el::ui::showFileDialog(opt);
  if (!chosen.empty()) {
    addWorkspaceFolder(utf::wideToUtf8(chosen.front()));
  }
}

void AppController::switchActiveWorkspace(const std::string& path) {
  if (path.empty()) return;
  active_workspace_w_ = utf::utf8ToWide(path);
  resolveActiveWorld();
  refreshWorkspaceFiles();
  notifyUiChanged();
}

void AppController::attachSessionToWorkspace(const std::string& session_id,
                                             const std::string& cwd,
                                             std::string_view insert_before_session_id) {
  if (session_id.empty() || cwd.empty()) return;
  const std::string key = normalizeWorkspacePathKey(cwd);
  bool updated = false;
  const int64_t now_ms = nowEpochMs();
  for (auto& rec : known_workspaces_) {
    if (normalizeWorkspacePathKey(rec.path) != key) continue;
    auto& sids = rec.session_ids;
    if (std::find(sids.begin(), sids.end(), session_id) == sids.end()) {
      auto insert_pos = sids.begin();
      if (!insert_before_session_id.empty()) {
        if (auto src_it = std::find(sids.begin(), sids.end(), insert_before_session_id); src_it != sids.end()) {
          insert_pos = src_it;
        }
      }
      sids.insert(insert_pos, session_id);
      rec.updated_at_ms = now_ms;
      rec.updated_at_iso = compat::formatIso8601Utc(now_ms);
      if (auto it = workspace_snapshot_.workspaces.find(rec.id); it != workspace_snapshot_.workspaces.end()) {
        it->second.session_ids = sids;
        it->second.updated_at_ms = rec.updated_at_ms;
        it->second.updated_at_iso = rec.updated_at_iso;
      }
      updated = true;
    }
    break;
  }
  if (updated) persistWorkspaceSnapshotAsync();
}

void AppController::addWorkspaceFolder(std::string path) {
  if (path.empty()) return;
  const std::string key = normalizeWorkspacePathKey(path);
  std::string ws_id;
  bool exists = false;
  for (const auto& rec : known_workspaces_) {
    if (normalizeWorkspacePathKey(rec.path) == key) {
      exists = true;
      ws_id = rec.id;
      break;
    }
  }
  if (!exists) {
    compat::WorkspaceRecord rec;
    rec.id = "ws-" + crypto::randomUuidV4().substr(0, 12);
    ws_id = rec.id;
    rec.path = path;
    rec.title = utf::wideToUtf8(formatWorkspaceDisplayLabel(path));
    if (rec.title.empty()) rec.title = path;
    rec.created_at_ms = nowEpochMs();
    rec.updated_at_ms = rec.created_at_ms;
    known_workspaces_.insert(known_workspaces_.begin(), rec);
    workspace_snapshot_.initialized = true;
    workspace_snapshot_.default_workspace_id = rec.id;
    workspace_snapshot_.workspace_ids.insert(workspace_snapshot_.workspace_ids.begin(), rec.id);
    workspace_snapshot_.workspaces[rec.id] = rec;
    persistWorkspaceSnapshotAsync();
  }
  rebuildWorkspaceGroups(known_workspaces_);
  for (auto& g : workspace_groups_) {
    if (g.key == key) {
      g.expanded = true;
      config_.workspace_expanded[key] = true;
    }
  }
  persistConfigAsync();
  notifyWorkspaceAddedInGroupIfPending(ws_id, path, key);
  createNewSessionInWorkspace(path);
  notifyUiChanged();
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

  auto& arch = workspace_snapshot_.archived_session_ids;
  std::unordered_set<std::string> existing_arch(arch.begin(), arch.end());
  for (const auto& sid : target_ids) {
    if (existing_arch.insert(sid).second) arch.push_back(sid);
  }
  {
    std::lock_guard<std::mutex> lk(archived_sessions_sync_->mu);
    for (const auto& sid : target_ids) archived_sessions_sync_->ids.insert(sid);
  }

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
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  if (unread_pruned) persistConfigAsync();
}

void AppController::archiveAllSessionsInWorkspace(const std::string& workspace_key) {
  const bool strict_known = workspace_snapshot_.initialized || !known_workspaces_.empty();
  const auto target_ids =
      collectUnarchivedSessionsInWorkspace(workspace_key, strict_known, known_workspaces_, sessions_);
  if (target_ids.empty()) return;

  // 活跃态原子校验：存在运行中或有活跃定时任务的会话时整组拒绝归档（6000ms 提示时长对齐原版）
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
        r.running_subagents = 0;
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
      r.pinned = !r.pinned;
      now_pinned = r.pinned;
      found = true;
      break;
    }
  }
  if (!found) return;
  auto& pins = workspace_snapshot_.pinned_session_ids;
  pins.erase(std::remove(pins.begin(), pins.end(), session_id), pins.end());
  if (now_pinned) pins.push_back(session_id);

  std::stable_sort(sessions_.begin(), sessions_.end(), [](const SessionListRow& a, const SessionListRow& b) {
    if (a.blank != b.blank) return a.blank > b.blank;
    if (a.pinned != b.pinned) return a.pinned > b.pinned;
    return a.modified_ms > b.modified_ms;
  });
  bumpSidebarSearchRev();
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  notifyUiChanged();
}

void AppController::setSessionArchived(const std::string& session_id, bool archived, bool silent) {
  if (archived) {
    applyArchiveSessions({session_id});
  } else {
    for (auto& r : sessions_) {
      if (r.id == session_id) {
        r.archived = false;
        break;
      }
    }
    auto& arch = workspace_snapshot_.archived_session_ids;
    arch.erase(std::remove(arch.begin(), arch.end(), session_id), arch.end());
    {
      std::lock_guard<std::mutex> lk(archived_sessions_sync_->mu);
      archived_sessions_sync_->ids.erase(session_id);
    }
    bumpSidebarSearchRev();
    rebuildWorkspaceGroups(known_workspaces_);
    persistWorkspaceSnapshotAsync();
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

}  // namespace dsh::ui
