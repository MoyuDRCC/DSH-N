#include "ui/state/app_controller.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "plugin/plugin_types.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/state/session_log_ops.h"

#include <algorithm>
#include <cwctype>
#include <unordered_map>

namespace dsh::ui {
namespace {

std::string collapsedKey(std::string_view full_mode_id, std::string_view group_id) {
  std::string out;
  out.reserve(full_mode_id.size() + 1 + group_id.size());
  out.append(full_mode_id);
  out.push_back(':');
  out.append(group_id);
  return out;
}

// 从 full_mode_id ("plugin:<plugin_id>:<mode_id>") 拆出插件 ID 与模式 ID
bool parsePluginModeId(std::string_view full_mode_id, std::string& plugin_id, std::string& mode_id) {
  if (!full_mode_id.starts_with("plugin:")) return false;
  const std::string_view rest = full_mode_id.substr(7);
  const size_t sep = rest.find(':');
  if (sep == std::string_view::npos || sep == 0 || sep + 1 >= rest.size()) return false;
  plugin_id.assign(rest.substr(0, sep));
  mode_id.assign(rest.substr(sep + 1));
  return true;
}

}  // namespace

// ---- 外部插件侧栏分组偏好（纯 DSH-N 原生配置持久化，绝不触碰原版 cordis.patch.yml） ----

std::string AppController::activePluginGroupModeId() const {
  if (!config_.sidebar_group_by.starts_with("plugin:") || !ui_plugin_host_) return {};
  auto store = ui_plugin_host_->uiContributions();
  if (!store) return {};
  if (store->findSidebarGroupMode(config_.sidebar_group_by).has_value()) {
    return config_.sidebar_group_by;
  }
  return {};
}

void AppController::setPluginSidebarGroupMode(std::string full_mode_id) {
  if (full_mode_id.empty()) return;
  config_.sidebar_group_by = std::move(full_mode_id);
  // 插件分组模式底层统一使用平铺工作区基线，分组桶内目录嵌套由侧栏分组视图独立计算
  session_group_mode_ = SessionGroupMode::ByWorkspace;
  rebuildWorkspaceGroups(known_workspaces_);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setSidebarGroupView(std::string view) {
  const std::string norm = (view == "drill") ? "drill" : "tree";
  if (config_.sidebar_group_view == norm) return;
  config_.sidebar_group_view = norm;
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setSidebarGroupNested(bool nested) {
  if (config_.sidebar_group_nested == nested) return;
  config_.sidebar_group_nested = nested;
  notifyUiChanged();
  persistConfigAsync();
}

std::string AppController::sidebarGroupDrillId(std::string_view full_mode_id) const {
  auto it = config_.sidebar_group_drill.find(std::string(full_mode_id));
  return (it != config_.sidebar_group_drill.end()) ? it->second : std::string{};
}

void AppController::setSidebarGroupDrillId(std::string_view full_mode_id, std::string group_id) {
  if (full_mode_id.empty()) return;
  const std::string key(full_mode_id);
  if (group_id.empty()) {
    if (config_.sidebar_group_drill.erase(key) == 0) return;
  } else {
    auto it = config_.sidebar_group_drill.find(key);
    if (it != config_.sidebar_group_drill.end() && it->second == group_id) return;
    config_.sidebar_group_drill[key] = std::move(group_id);
  }
  notifyUiChanged();
  persistConfigAsync();
}

bool AppController::isSidebarGroupCollapsed(std::string_view full_mode_id, std::string_view group_id) const {
  auto it = config_.sidebar_group_collapsed.find(collapsedKey(full_mode_id, group_id));
  return (it != config_.sidebar_group_collapsed.end()) ? it->second : false;
}

void AppController::toggleSidebarGroupCollapsed(std::string_view full_mode_id, std::string_view group_id) {
  setSidebarGroupCollapsed(full_mode_id, group_id, !isSidebarGroupCollapsed(full_mode_id, group_id));
}

void AppController::setSidebarGroupCollapsed(std::string_view full_mode_id,
                                             std::string_view group_id,
                                             bool collapsed) {
  if (full_mode_id.empty() || group_id.empty()) return;
  const std::string key = collapsedKey(full_mode_id, group_id);
  auto it = config_.sidebar_group_collapsed.find(key);
  if (it != config_.sidebar_group_collapsed.end() && it->second == collapsed) return;
  config_.sidebar_group_collapsed[key] = collapsed;
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setAllSidebarGroupsCollapsed(std::string_view full_mode_id,
                                                 const std::vector<std::string>& group_ids,
                                                 bool collapsed) {
  if (full_mode_id.empty()) return;
  bool changed = false;
  for (const auto& gid : group_ids) {
    if (gid.empty()) continue;
    const std::string key = collapsedKey(full_mode_id, gid);
    auto it = config_.sidebar_group_collapsed.find(key);
    if (it == config_.sidebar_group_collapsed.end() || it->second != collapsed) {
      config_.sidebar_group_collapsed[key] = collapsed;
      changed = true;
    }
  }
  if (changed) {
    notifyUiChanged();
    persistConfigAsync();
  }
}

void AppController::revealPluginSidebarGroupForWorkspace(const std::string& workspace_id,
                                                         const std::string& path_key) {
  const std::string mode_id = activePluginGroupModeId();
  if (mode_id.empty() || !ui_plugin_host_) return;
  auto store = ui_plugin_host_->uiContributions();
  if (!store) return;
  auto snap = store->findSidebarGroupMode(mode_id);
  if (!snap.has_value()) return;

  std::string gid = plugin::UiContributionStore::resolveWorkspaceGroup(*snap, workspace_id, path_key);
  if (gid.empty()) gid = "__unassigned__";

  if (config_.sidebar_group_view == "drill" && snap->supports_drill) {
    setSidebarGroupDrillId(mode_id, gid);
  } else {
    setSidebarGroupCollapsed(mode_id, gid, false);
  }
}

// ---- 插件增强 Toast（支持可点击操作链接，例如撤销删除分类） ----

void AppController::showPluginToast(std::wstring message,
                                    ToastTone tone,
                                    std::wstring action_label,
                                    std::string action_plugin_id,
                                    std::string action_id,
                                    nlohmann::json action_payload,
                                    int duration_ms) {
  SidebarToastNotice notice;
  notice.id = ++sidebar_toast_seq_;
  notice.message = std::move(message);
  notice.tone = tone;
  notice.action_label = std::move(action_label);
  notice.action_plugin_id = std::move(action_plugin_id);
  notice.action_id = std::move(action_id);
  notice.action_payload = std::move(action_payload);
  const int64_t ttl_ms = (duration_ms > 0)
                             ? static_cast<int64_t>(duration_ms)
                             : (!notice.action_label.empty() ? 5500 : 3000);
  notice.expires_ms = nowEpochMs() + ttl_ms;
  sidebar_toast_ = std::move(notice);
  notifyUiChanged();
}

// ---- 宿主只读快照与工作区/会话直调接口（供 ExternalPluginHostActionsImpl 委托） ----

nlohmann::json AppController::buildWorkspacesJsonSnapshot() const {
  struct WsAgg {
    int total = 0;
    int active = 0;
    int archived = 0;
    int running = 0;
    int unread = 0;
    int pending = 0;
    int failed = 0;
  };
  std::unordered_map<std::string, WsAgg> agg_by_key;
  std::unordered_map<std::string, std::string> sid_to_ws_key;
  for (const auto& ws : known_workspaces_) {
    if (ws.path.empty()) continue;
    const std::string key = normalizeWorkspacePathKey(ws.path);
    for (const auto& sid : ws.session_ids) {
      sid_to_ws_key.emplace(sid, key);
    }
  }
  for (const auto& r : sessions_) {
    if (compat::isHiddenChildOrigin(r.origin)) continue;
    if (r.blank && r.id != active_session_id_) continue;
    std::string key;
    if (auto it = sid_to_ws_key.find(r.id); it != sid_to_ws_key.end()) {
      key = it->second;
    } else if (!r.cwd.empty()) {
      key = normalizeWorkspacePathKey(r.cwd);
    } else {
      continue;
    }
    auto& a = agg_by_key[key];
    ++a.total;
    if (r.archived) {
      ++a.archived;
    } else {
      ++a.active;
      if (isSessionRunningLive(r.id)) ++a.running;
      if (r.unread) ++a.unread;
      if (!r.pending_interaction.empty() ||
          (r.id == active_session_id_ &&
           (pendingApproval().has_value() || pendingUserQuestion().has_value() || pendingPlanReview().has_value()))) {
        ++a.pending;
      }
      if (r.failed) ++a.failed;
    }
  }

  nlohmann::json arr = nlohmann::json::array();
  std::unordered_set<std::string> seen_keys;
  for (const auto& ws : known_workspaces_) {
    if (ws.path.empty()) continue;
    const std::string key = normalizeWorkspacePathKey(ws.path);
    if (!seen_keys.insert(key).second) continue;
    std::string disp = ws.title;
    if (disp.empty()) {
      disp = utf::wideToUtf8(formatWorkspaceDisplayLabel(ws.path));
      if (disp.empty()) disp = ws.path;
    }
    const auto a = agg_by_key[key];
    arr.push_back({
        {"id", ws.id},
        {"path", ws.path},
        {"pathKey", key},
        {"name", disp},
        {"isRemote", ws.path.starts_with("ssh://")},
        {"sessionCount", a.total},
        {"activeCount", a.active},
        {"archivedCount", a.archived},
        {"runningCount", a.running},
        {"unreadCount", a.unread},
        {"pendingCount", a.pending},
        {"failedCount", a.failed},
        {"createdAtMs", ws.created_at_ms},
        {"updatedAtMs", ws.updated_at_ms},
    });
  }

  const std::string active_ws = utf::wideToUtf8(active_workspace_w_);
  return nlohmann::json{
      {"workspaces", std::move(arr)},
      {"workspaceSnapshotReady", workspace_initial_scan_done_},
      {"activeWorkspacePath", active_ws},
      {"activeWorkspaceKey", active_ws.empty() ? std::string{} : normalizeWorkspacePathKey(active_ws)},
  };
}

nlohmann::json AppController::buildSessionsJsonSnapshot(const nlohmann::json& filter) const {
  std::string ws_key;
  bool include_archived = false;
  size_t limit = 200;
  if (filter.is_object()) {
    if (auto it = filter.find("workspaceKey"); it != filter.end() && it->is_string()) {
      ws_key = it->get<std::string>();
    } else if (auto pit = filter.find("workspacePath"); pit != filter.end() && pit->is_string()) {
      const std::string p = pit->get<std::string>();
      if (!p.empty()) ws_key = normalizeWorkspacePathKey(p);
    }
    if (auto it = filter.find("includeArchived"); it != filter.end() && it->is_boolean()) {
      include_archived = it->get<bool>();
    }
    if (auto it = filter.find("limit"); it != filter.end() && it->is_number_integer()) {
      limit = static_cast<size_t>(std::clamp<int64_t>(it->get<int64_t>(), 1, 1000));
    }
  }

  nlohmann::json arr = nlohmann::json::array();
  for (const auto& r : sessions_) {
    if (arr.size() >= limit) break;
    if (compat::isHiddenChildOrigin(r.origin)) continue;
    if (r.blank && r.id != active_session_id_) continue;
    if (!include_archived && r.archived) continue;
    const std::string rkey = r.cwd.empty() ? std::string{} : normalizeWorkspacePathKey(r.cwd);
    if (!ws_key.empty() && rkey != ws_key) continue;
    arr.push_back({
        {"id", r.id},
        {"title", utf::wideToUtf8(r.title)},
        {"cwd", r.cwd},
        {"workspaceKey", rkey},
        {"pinned", r.pinned},
        {"archived", r.archived},
        {"unread", r.unread},
        {"failed", r.failed},
        {"running", isSessionRunningLive(r.id)},
        {"pendingInteraction", r.pending_interaction},
        {"createdAtMs", r.created_ms},
        {"modifiedAtMs", r.modified_ms},
        {"preset", r.agent_preset},
    });
  }
  return nlohmann::json{
      {"sessions", std::move(arr)},
      {"activeSessionId", active_session_id_},
  };
}

nlohmann::json AppController::buildActiveSessionJson() const {
  const std::string ws = utf::wideToUtf8(active_workspace_w_);
  return nlohmann::json{
      {"sessionId", active_session_id_},
      {"title", utf::wideToUtf8(active_session_title_)},
      {"cwd", ws},
      {"workspaceKey", ws.empty() ? std::string{} : normalizeWorkspacePathKey(ws)},
      {"preset", active_session_preset_id_},
      {"running", isAgentRunning()},
  };
}

nlohmann::json AppController::buildActivePageJson() const {
  std::string page = "chat";
  if (active_page_ == MainPage::Plugins) page = "plugins";
  else if (active_page_ == MainPage::Schedules) page = "schedules";
  else if (active_page_ == MainPage::PluginPage) page = "plugin_page";
  return nlohmann::json{
      {"page", std::move(page)},
      {"pluginPageId", active_plugin_page_id_},
  };
}

void AppController::openSshWorkspaceModalForGroup(std::string mode_id, std::string group_id) {
  pending_add_target_mode_ = std::move(mode_id);
  pending_add_target_group_ = std::move(group_id);
  openSshWorkspaceModal();
}

nlohmann::json AppController::pickAndAddWorkspaceFolderForGroup(std::string mode_id, std::string group_id) {
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenDirectory;
  opt.multiple = false;
  opt.title = isEnglish() ? L"Add Workspace Folder" : L"添加工作区文件夹";
  opt.initialDir = active_workspace_w_;
  auto chosen = el::ui::showFileDialog(opt);
  if (chosen.empty() || chosen.front().empty()) {
    return nlohmann::json{{"cancelled", true}};
  }
  pending_add_target_mode_ = std::move(mode_id);
  pending_add_target_group_ = std::move(group_id);
  const std::string path = utf::wideToUtf8(chosen.front());
  addWorkspaceFolder(path);
  const std::string key = normalizeWorkspacePathKey(path);
  std::string ws_id;
  for (const auto& rec : known_workspaces_) {
    if (normalizeWorkspacePathKey(rec.path) == key) {
      ws_id = rec.id;
      break;
    }
  }
  return nlohmann::json{
      {"ok", true},
      {"cancelled", false},
      {"workspaceId", ws_id},
      {"path", path},
      {"pathKey", key},
  };
}

void AppController::notifyWorkspaceAddedInGroupIfPending(const std::string& workspace_id,
                                                         const std::string& path,
                                                         const std::string& path_key) {
  if (pending_add_target_mode_.empty()) return;
  const std::string full_mode = std::move(pending_add_target_mode_);
  const std::string group_id = std::move(pending_add_target_group_);
  pending_add_target_mode_.clear();
  pending_add_target_group_.clear();
  if (!ui_plugin_host_) return;

  std::string plugin_id, mode_id;
  if (!parsePluginModeId(full_mode, plugin_id, mode_id)) return;
  ui_plugin_host_->dispatchSlotAction(plugin_id, "sidebar.workspace_groups", "workspace_added_in_group",
                                      nlohmann::json{
                                          {"modeId", mode_id},
                                          {"groupId", group_id},
                                          {"workspaceId", workspace_id},
                                          {"path", path},
                                          {"pathKey", path_key},
                                      });
}

void AppController::renameWorkspaceDirect(const std::string& key_or_id, std::wstring new_name) {
  while (!new_name.empty() && std::iswspace(new_name.front())) new_name.erase(new_name.begin());
  while (!new_name.empty() && std::iswspace(new_name.back())) new_name.pop_back();
  if (key_or_id.empty() || new_name.empty()) return;

  const std::string norm_key = normalizeWorkspacePathKey(key_or_id);
  const std::string title_utf8 = utf::wideToUtf8(new_name);
  bool found = false;
  std::string matched_key = norm_key;
  for (auto& rec : known_workspaces_) {
    if (rec.id == key_or_id || normalizeWorkspacePathKey(rec.path) == norm_key) {
      rec.title = title_utf8;
      rec.updated_at_ms = nowEpochMs();
      workspace_snapshot_.workspaces[rec.id] = rec;
      matched_key = normalizeWorkspacePathKey(rec.path);
      found = true;
      break;
    }
  }
  if (found) {
    for (auto& r : sessions_) {
      if (!r.cwd.empty() && normalizeWorkspacePathKey(r.cwd) == matched_key) {
        r.workspace_label = new_name;
      }
    }
    bumpSidebarSearchRev();
    rebuildWorkspaceGroups(known_workspaces_);
    persistWorkspaceSnapshotAsync();
    notifyUiChanged();
  }
}

void AppController::removeWorkspaceDirect(const std::string& key_or_id) {
  if (key_or_id.empty()) return;
  const std::string norm_key = normalizeWorkspacePathKey(key_or_id);
  std::string removed_id;
  std::string removed_key = norm_key;
  const size_t before = known_workspaces_.size();
  known_workspaces_.erase(
      std::remove_if(known_workspaces_.begin(), known_workspaces_.end(),
                     [&](const compat::WorkspaceRecord& rec) {
                       const std::string rk = normalizeWorkspacePathKey(rec.path);
                       const bool match = (rec.id == key_or_id || rk == norm_key);
                       if (match) {
                         if (removed_id.empty()) removed_id = rec.id;
                         removed_key = rk;
                       }
                       return match;
                     }),
      known_workspaces_.end());
  if (known_workspaces_.size() == before) return;

  if (!removed_id.empty()) {
    auto& ids = workspace_snapshot_.workspace_ids;
    ids.erase(std::remove(ids.begin(), ids.end(), removed_id), ids.end());
    workspace_snapshot_.workspaces.erase(removed_id);
    if (workspace_snapshot_.default_workspace_id == removed_id) {
      workspace_snapshot_.default_workspace_id =
          ids.empty() ? std::nullopt : std::optional<std::string>(ids.front());
    }
  }
  workspace_snapshot_.initialized = true;
  config_.workspace_expanded.erase(removed_key);
  config_.manual_session_orders.erase(removed_key);
  // 归属会话移回未分组后同步恢复默认目录展示名并刷新侧栏搜索索引
  for (auto& r : sessions_) {
    if (!r.cwd.empty() && normalizeWorkspacePathKey(r.cwd) == removed_key) {
      r.workspace_label = formatWorkspaceDisplayLabel(r.cwd);
    }
  }
  bumpSidebarSearchRev();
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  persistConfigAsync();
  notifyUiChanged();
}

void AppController::setSessionPinnedDirect(const std::string& session_id, bool pinned) {
  if (session_id.empty()) return;
  for (const auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.pinned != pinned) togglePinSession(session_id);
      return;
    }
  }
}

// ---- 120ms 防抖宿主事件发布（向订阅插件推送 workspaces_changed / active_session_changed / active_page_changed） ----

void AppController::schedulePublishWorkspacesEvent() {
  if (!bus_ || shut_down_.load(std::memory_order_acquire)) return;
  const uint64_t gen = ++ws_event_debounce_gen_;
  std::weak_ptr<AppController> weak = weak_from_this();
  el::postDelayed(0.12, [weak, gen]() {
    if (auto self = weak.lock()) {
      if (self->shut_down_.load(std::memory_order_acquire) || self->ws_event_debounce_gen_ != gen) return;
      self->publishHostEvent("workspaces_changed", self->buildWorkspacesJsonSnapshot());
      self->publishHostEvent("session_lifecycle",
                             self->buildSessionsJsonSnapshot({{"includeArchived", false}, {"limit", 200}}));
    }
  });
}

void AppController::publishHostEvent(std::string topic, nlohmann::json data) {
  if (!bus_ || topic.empty() || shut_down_.load(std::memory_order_acquire)) return;
  bus_->publish(plugin::PluginHostEventNotice{std::move(topic), std::move(data)});
}

}  // namespace dsh::ui
