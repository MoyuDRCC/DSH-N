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

// ---- 外部插件侧栏分组偏好（纯 DSH-N 原生配置持久化，不触碰 cordis.patch.yml） ----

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

void AppController::refreshWorkspaceStateFromRegistry() {
  if (!workspace_registry_ || !workspace_registry_->isOpen()) return;
  workspace_snapshot_ = workspace_registry_->compatSnapshot();
  known_workspaces_.clear();
  for (const auto& id : workspace_snapshot_.workspace_ids) {
    if (auto it = workspace_snapshot_.workspaces.find(id); it != workspace_snapshot_.workspaces.end())
      known_workspaces_.push_back(it->second);
  }
  if (known_workspaces_.empty()) {
    for (const auto& [_, rec] : workspace_snapshot_.workspaces) known_workspaces_.push_back(rec);
  }
  {
    std::lock_guard<std::mutex> lk(archived_sessions_sync_->mu);
    archived_sessions_sync_->ids.clear();
    for (const auto& id : workspace_snapshot_.archived_session_ids) archived_sessions_sync_->ids.insert(id);
  }
  bumpSidebarSearchRev();
  rebuildWorkspaceGroups(known_workspaces_);
  notifyUiChanged();
}

Result<std::string> AppController::resolveWorkspaceRef(const std::string& ref) const {
  if (!workspace_registry_ || !workspace_registry_->isOpen())
    return Error::make(ErrorDomain::Format, "WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  if (ref.empty()) return Error::make(ErrorDomain::Format, "workspace-not-found", "workspace reference is empty");
  auto snap = workspace_registry_->snapshot();
  if (snap->workspaces.contains(ref)) return ref;
  const std::string key = normalizeWorkspacePathKey(ref);
  std::vector<std::string> matches;
  for (const auto& id : snap->ordered_workspace_ids) {
    auto wit = snap->workspaces.find(id);
    if (wit == snap->workspaces.end()) continue;
    auto eit = snap->environments.find(wit->second.default_environment_id);
    if (eit == snap->environments.end() || eit->second.resources.empty()) continue;
    if (normalizeWorkspacePathKey(eit->second.resources.front().path) == key) matches.push_back(id);
  }
  if (matches.size() == 1) return matches.front();
  if (matches.empty()) return Error::make(ErrorDomain::Format, "workspace-not-found", "workspace not found: '" + ref + "'");
  std::string ids; for (const auto& id : matches) { if (!ids.empty()) ids += ", "; ids += id; }
  return Error::make(ErrorDomain::Format, "workspace/ambiguous-path",
      "workspace path/key '" + ref + "' matches multiple workspaces (" + ids + "); pass workspaceId");
}

Result<nlohmann::json> AppController::updateWorkspaceEnvironment(const nlohmann::json& params) {
  if (!workspace_registry_ || !workspace_registry_->isOpen())
    return Error::make(ErrorDomain::Format, "WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  if (!params.is_object()) return Error::make(ErrorDomain::Format, "invalid-params", "params must be an object");
  std::string env_id;
  if (params.contains("environmentId") && params["environmentId"].is_string()) env_id = params["environmentId"].get<std::string>();
  else if (params.contains("envId") && params["envId"].is_string()) env_id = params["envId"].get<std::string>();
  if (env_id.empty()) {
    std::string ws_ref;
    if (params.contains("workspaceId") && params["workspaceId"].is_string()) ws_ref = params["workspaceId"].get<std::string>();
    else if (params.contains("workspaceKey") && params["workspaceKey"].is_string()) ws_ref = params["workspaceKey"].get<std::string>();
    if (ws_ref.empty()) return Error::make(ErrorDomain::Format, "invalid-params", "environmentId or workspaceId is required");
    auto resolved = resolveWorkspaceRef(ws_ref); if (!resolved) return resolved.error();
    auto snap = workspace_registry_->snapshot();
    auto wit = snap->workspaces.find(resolved.value());
    if (wit == snap->workspaces.end()) return Error::make(ErrorDomain::Format, "workspace-not-found", "workspace not found");
    env_id = wit->second.default_environment_id;
  }
  std::vector<agent::DirectoryResource> resources;
  if (params.contains("resources") && params["resources"].is_array()) {
    for (const auto& item : params["resources"]) {
      if (item.is_string()) resources.push_back(agent::DirectoryResource{"dir", item.get<std::string>()});
      else if (item.is_object()) {
        std::string kind = "dir", path;
        if (item.contains("kind") && item["kind"].is_string()) kind = item["kind"].get<std::string>();
        if (item.contains("path") && item["path"].is_string()) path = item["path"].get<std::string>();
        resources.push_back(agent::DirectoryResource{std::move(kind), std::move(path)});
      } else return Error::make(ErrorDomain::Format, "environment-resources-invalid", "invalid directory resource item");
    }
  }
  const bool accept_installation_directory =
      params.contains("acceptInstallationDirectory") && params["acceptInstallationDirectory"].is_boolean() &&
      params["acceptInstallationDirectory"].get<bool>();
  auto updated = workspace_registry_->updateEnvironment(env_id, std::move(resources), accept_installation_directory);
  if (!updated) return updated.error();
  refreshWorkspaceStateFromRegistry();
  nlohmann::json res = nlohmann::json::array();
  for (const auto& r : updated.value().resources) res.push_back({{"kind", r.kind}, {"path", r.path}});
  nlohmann::json env = {{"id", updated.value().id}, {"resources", res},
      {"createdAt", updated.value().created_at_iso}, {"updatedAt", updated.value().updated_at_iso}};
  nlohmann::json ws_id = nlohmann::json(nullptr);
  for (const auto& [id, w] : workspace_registry_->snapshot()->workspaces) if (w.default_environment_id == env_id) { ws_id = id; break; }
  env["workspaceId"] = ws_id;
  return nlohmann::json{{"ok", true}, {"environmentId", env_id}, {"environment", env}, {"resources", std::move(res)}};
}

Result<nlohmann::json> AppController::checkWorkspaceResources(const nlohmann::json& params) const {
  if (!workspace_registry_ || !workspace_registry_->isOpen())
    return Error::make(ErrorDomain::Format, "WORKSPACE_REGISTRY_NOT_OPENED", "workspace registry is not opened");
  std::vector<agent::DirectoryResource> resources;
  auto snap = workspace_registry_->snapshot();
  if (params.is_object() && params.contains("resources") && params["resources"].is_array()) {
    for (const auto& item : params["resources"]) {
      if (item.is_string()) resources.push_back(agent::DirectoryResource{"dir", item.get<std::string>()});
      else if (item.is_object()) {
        std::string kind = "dir", path;
        if (item.contains("kind") && item["kind"].is_string()) kind = item["kind"].get<std::string>();
        if (item.contains("path") && item["path"].is_string()) path = item["path"].get<std::string>();
        resources.push_back(agent::DirectoryResource{std::move(kind), std::move(path)});
      } else return Error::make(ErrorDomain::Format, "invalid-params", "invalid directory resource item");
    }
  } else if (params.is_object()) {
    std::string env_id;
    if (params.contains("environmentId") && params["environmentId"].is_string()) env_id = params["environmentId"].get<std::string>();
    else if (params.contains("envId") && params["envId"].is_string()) env_id = params["envId"].get<std::string>();
    if (env_id.empty()) {
      std::string ws_ref;
      if (params.contains("workspaceId") && params["workspaceId"].is_string()) ws_ref = params["workspaceId"].get<std::string>();
      else if (params.contains("workspaceKey") && params["workspaceKey"].is_string()) ws_ref = params["workspaceKey"].get<std::string>();
      if (ws_ref.empty()) return Error::make(ErrorDomain::Format, "invalid-params", "resources, environmentId or workspaceId is required");
      auto resolved = resolveWorkspaceRef(ws_ref); if (!resolved) return resolved.error();
      auto wit = snap->workspaces.find(resolved.value());
      if (wit == snap->workspaces.end()) return Error::make(ErrorDomain::Format, "workspace-not-found", "workspace not found");
      env_id = wit->second.default_environment_id;
    }
    auto eit = snap->environments.find(env_id);
    if (eit == snap->environments.end()) return Error::make(ErrorDomain::Format, "environment-not-found", "environment not found: " + env_id);
    for (const auto& r : eit->second.resources) resources.push_back(agent::DirectoryResource{r.kind, r.path});
  } else return Error::make(ErrorDomain::Format, "invalid-params", "params must be an object");
  auto checked = workspace_registry_->checkResources(resources);
  if (!checked) return checked.error();
  nlohmann::json items = nlohmann::json::array();
  for (const auto& item : checked.value().items) items.push_back({{"path", item.path}, {"local", item.local}, {"available", item.available}});
  return nlohmann::json{{"ok", true}, {"items", std::move(items)}, {"unavailable", checked.value().unavailable},
                        {"insideInstallationDirectory", checked.value().inside_installation_directory}};
}

nlohmann::json AppController::buildWorkspacesJsonSnapshot() const {
  struct WsAgg { int total = 0, active = 0, archived = 0, running = 0, unread = 0, pending = 0, failed = 0; };
  std::unordered_map<std::string, WsAgg> agg_by_ws;
  std::unordered_map<std::string, std::string> sid_to_ws;
  for (const auto& ws : known_workspaces_) for (const auto& sid : ws.session_ids) sid_to_ws.emplace(sid, ws.id);
  for (const auto& r : sessions_) {
    if (compat::isHiddenChildOrigin(r.origin)) continue;
    if (r.blank && r.id != active_session_id_) continue;
    auto owner = sid_to_ws.find(r.id);
    if (owner == sid_to_ws.end()) continue;  // 归属只认 sessionIds；无归属会话不按 cwd 猜组
    auto& a = agg_by_ws[owner->second];
    ++a.total;
    if (r.archived) { ++a.archived; } else {
      ++a.active;
      if (isSessionRunningLive(r.id)) ++a.running;
      if (r.unread) ++a.unread;
      if (!r.pending_interaction.empty() || (r.id == active_session_id_ &&
          (pendingApproval().has_value() || pendingUserQuestion().has_value()))) ++a.pending;
      if (r.failed) ++a.failed;
    }
  }
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& ws : known_workspaces_) {
    if (ws.id.empty()) continue;
    const std::string key = ws.path.empty() ? std::string{} : normalizeWorkspacePathKey(ws.path);
    std::string disp = ws.title;
    if (disp.empty()) { disp = utf::wideToUtf8(formatWorkspaceDisplayLabel(ws.path)); if (disp.empty()) disp = ws.path; }
    const WsAgg a = agg_by_ws[ws.id];
    nlohmann::json environments = nlohmann::json::array();
    nlohmann::json unavailable = nlohmann::json::array();
    auto eit = workspace_snapshot_.environments.find(ws.default_environment_id);
    if (eit != workspace_snapshot_.environments.end()) {
      nlohmann::json resources = nlohmann::json::array();
      std::vector<agent::DirectoryResource> reqs;
      for (const auto& res : eit->second.resources) {
        resources.push_back({{"kind", res.kind}, {"path", res.path}});
        reqs.push_back(agent::DirectoryResource{res.kind, res.path});
      }
      if (workspace_registry_) {
        if (auto check = workspace_registry_->checkResources(reqs); check) for (const auto& p : check.value().unavailable) unavailable.push_back(p);
      }
      environments.push_back({{"id", eit->second.id}, {"workspaceId", ws.id}, {"resources", std::move(resources)},
          {"createdAt", eit->second.created_at_iso}, {"updatedAt", eit->second.updated_at_iso}});
    }
    arr.push_back({
        {"id", ws.id}, {"workspaceId", ws.id}, {"path", ws.path}, {"pathKey", key}, {"name", disp},
        {"defaultEnvironmentId", ws.default_environment_id}, {"environments", std::move(environments)},
        {"unavailableDirectories", std::move(unavailable)},
        {"isRemote", ws.path.starts_with("ssh://")},
        {"sessionCount", a.total}, {"activeCount", a.active}, {"archivedCount", a.archived},
        {"runningCount", a.running}, {"unreadCount", a.unread}, {"pendingCount", a.pending}, {"failedCount", a.failed},
        {"createdAtMs", ws.created_at_ms}, {"updatedAtMs", ws.updated_at_ms},
    });
  }
  const std::string active_ws = utf::wideToUtf8(active_workspace_w_);
  return nlohmann::json{
      {"workspaces", std::move(arr)}, {"workspaceSnapshotReady", workspace_initial_scan_done_},
      {"activeWorkspacePath", active_ws}, {"activeWorkspaceId", active_workspace_id_},
      {"activeWorkspaceKey", active_ws.empty() ? std::string{} : normalizeWorkspacePathKey(active_ws)},
  };
}


Result<nlohmann::json> AppController::buildSessionsJsonSnapshot(const nlohmann::json& filter) const {
  std::string ws_id_filter, ws_key_filter;
  bool include_archived = false; size_t limit = 200;
  if (filter.is_object()) {
    if (auto it = filter.find("workspaceId"); it != filter.end() && it->is_string()) ws_id_filter = it->get<std::string>();
    if (auto it = filter.find("workspaceKey"); it != filter.end() && it->is_string()) ws_key_filter = it->get<std::string>();
    else if (auto pit = filter.find("workspacePath"); pit != filter.end() && pit->is_string()) {
      const std::string p = pit->get<std::string>(); if (!p.empty()) ws_key_filter = normalizeWorkspacePathKey(p);
    }
    if (ws_id_filter.empty() && !ws_key_filter.empty()) {
      auto resolved = resolveWorkspaceRef(ws_key_filter); if (!resolved) return resolved.error();
      ws_id_filter = resolved.value();
    }
    if (auto it = filter.find("includeArchived"); it != filter.end() && it->is_boolean()) include_archived = it->get<bool>();
    if (auto it = filter.find("limit"); it != filter.end() && it->is_number_integer())
      limit = static_cast<size_t>(std::clamp<int64_t>(it->get<int64_t>(), 1, 1000));
  }
  std::unordered_map<std::string, std::string> sid_to_ws;
  for (const auto& ws : known_workspaces_) for (const auto& sid : ws.session_ids) sid_to_ws.emplace(sid, ws.id);
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& r : sessions_) {
    if (arr.size() >= limit) break;
    if (compat::isHiddenChildOrigin(r.origin)) continue;
    if (r.blank && r.id != active_session_id_) continue;
    if (!include_archived && r.archived) continue;
    auto owner = sid_to_ws.find(r.id);
    const std::string ws_id = owner == sid_to_ws.end() ? std::string{} : owner->second;
    if (!ws_id_filter.empty() && ws_id != ws_id_filter) continue;
    const std::string rkey = r.cwd.empty() ? std::string{} : normalizeWorkspacePathKey(r.cwd);
    arr.push_back({
        {"id", r.id}, {"title", utf::wideToUtf8(r.title)}, {"cwd", r.cwd},
        {"workspaceId", ws_id}, {"workspaceKey", rkey},
        {"pinned", r.pinned}, {"archived", r.archived}, {"unread", r.unread}, {"failed", r.failed},
        {"running", isSessionRunningLive(r.id)}, {"pendingInteraction", r.pending_interaction},
        {"createdAtMs", r.created_ms}, {"modifiedAtMs", r.modified_ms}, {"preset", r.agent_preset},
    });
  }
  return nlohmann::json{{"sessions", std::move(arr)}, {"activeSessionId", active_session_id_}};
}

nlohmann::json AppController::buildActiveSessionJson() const {
  const std::string ws = utf::wideToUtf8(active_workspace_w_);
  auto owned = workspace_registry_ ? workspace_registry_->resolveBySession(active_session_id_) : std::nullopt;
  return nlohmann::json{
      {"sessionId", active_session_id_},
      {"workspaceId", owned ? owned->id : std::string{}},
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
  return nlohmann::json{{"page", std::move(page)}, {"pluginPageId", active_plugin_page_id_}};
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
  if (needsInstallationConfirmation(path)) {
    SidebarActionModal modal;
    modal.kind = SidebarModalKind::ConfirmInstallationDirectory;
    modal.target_path = path;
    modal.target_id = pending_add_target_mode_;
    modal.target_key = pending_add_target_group_;
    modal.detail = formatAbbreviatedPath(path);
    sidebar_action_modal_ = std::move(modal);
    notifyUiChanged();
    return nlohmann::json{{"ok", false}, {"cancelled", false}, {"pendingConfirmation", true}};
  }
  auto added = addWorkspaceFolderChecked(path);
  if (!added) return nlohmann::json{{"ok", false}, {"cancelled", false}, {"error", added.error().message}};
  const std::string ws_id = added.value();
  auto owned = workspace_registry_->resolveByPath(path);
  const std::string main_path = owned ? mainDirectoryOf(*workspace_registry_->environment(owned->default_environment_id)) : path;
  const std::string key = normalizeWorkspacePathKey(main_path);
  createNewSessionInWorkspaceById(ws_id);
  return nlohmann::json{
      {"ok", true}, {"cancelled", false}, {"workspaceId", ws_id}, {"path", main_path}, {"pathKey", key},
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

Result<void> AppController::renameWorkspaceDirect(const std::string& key_or_id, std::wstring new_name) {
  while (!new_name.empty() && std::iswspace(new_name.front())) new_name.erase(new_name.begin());
  while (!new_name.empty() && std::iswspace(new_name.back())) new_name.pop_back();
  if (key_or_id.empty() || new_name.empty()) return Error::make(ErrorDomain::Format, "workspace/invalid-name", "workspace id and name are required");
  auto target = resolveWorkspaceRef(key_or_id);
  if (!target) return target.error();
  auto renamed = workspace_registry_->rename(target.value(), utf::wideToUtf8(new_name));
  if (!renamed) return renamed.error();
  refreshWorkspaceStateFromRegistry();
  bumpSidebarSearchRev();
  notifyUiChanged();
  return Result<void>::success();
}

Result<void> AppController::removeWorkspaceDirect(const std::string& key_or_id) {
  if (key_or_id.empty()) return Error::make(ErrorDomain::Format, "workspace-not-found", "workspace reference is empty");
  auto target = resolveWorkspaceRef(key_or_id);
  if (!target) return target.error();
  auto snap = workspace_registry_->snapshot();
  auto wit = snap->workspaces.find(target.value());
  std::string removed_key;
  if (wit != snap->workspaces.end()) {
    auto eit = snap->environments.find(wit->second.default_environment_id);
    if (eit != snap->environments.end() && !eit->second.resources.empty()) removed_key = normalizeWorkspacePathKey(eit->second.resources.front().path);
  }
  auto removed = workspace_registry_->remove(target.value());
  if (!removed) return removed.error();
  config_.workspace_expanded.erase(target.value());
  config_.manual_session_orders.erase(target.value());
  if (!removed_key.empty()) { config_.workspace_expanded.erase(removed_key); config_.manual_session_orders.erase(removed_key); }
  refreshWorkspaceStateFromRegistry();
  persistConfigAsync();
  bumpSidebarSearchRev();
  notifyUiChanged();
  return Result<void>::success();
}

Result<void> AppController::setSessionPinnedDirect(const std::string& session_id, bool pinned) {
  if (session_id.empty()) return Result<void>::success();
  auto it = std::find_if(sessions_.begin(), sessions_.end(), [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end() || it->pinned == pinned) return Result<void>::success();
  auto result = workspace_registry_->setSessionPinned(session_id, pinned);
  if (!result) return result.error();  // archived 会话 pin 必须显式失败，不自动解档、不伪造 UI 状态。
  for (auto& r : sessions_) { if (r.id == session_id) { r.pinned = pinned; break; } }
  std::stable_sort(sessions_.begin(), sessions_.end(), [](const SessionListRow& a, const SessionListRow& b) {
    if (a.blank != b.blank) return a.blank > b.blank;
    if (a.pinned != b.pinned) return a.pinned > b.pinned;
    return a.modified_ms > b.modified_ms;
  });
  bumpSidebarSearchRev();
  refreshWorkspaceStateFromRegistry();
  return Result<void>::success();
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
      if (auto sessions = self->buildSessionsJsonSnapshot({{"includeArchived", false}, {"limit", 200}}); sessions)
        self->publishHostEvent("session_lifecycle", sessions.value());
    }
  });
}

void AppController::publishHostEvent(std::string topic, nlohmann::json data) {
  if (!bus_ || topic.empty() || shut_down_.load(std::memory_order_acquire)) return;
  bus_->publish(plugin::PluginHostEventNotice{std::move(topic), std::move(data)});
}

}  // namespace dsh::ui
