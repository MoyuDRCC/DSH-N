#include "plugin/host_api_dispatcher.h"

#include "compat/locks.h"
#include "compat/paths.h"
#include "plugin/services/ui_contribution_store.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <fstream>
#include <mutex>
#include <sstream>

namespace dsh::plugin {

namespace {

using proto::rpc::JsonRpcErrorException;

std::mutex& kvMutex() {
  static std::mutex mu;
  return mu;
}

nlohmann::json readKvStoreLocked(const std::filesystem::path& file) {
  std::ifstream in(compat::toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) return nlohmann::json::object();
  std::ostringstream ss;
  ss << in.rdbuf();
  try {
    auto j = nlohmann::json::parse(ss.str());
    return j.is_object() ? j : nlohmann::json::object();
  } catch (...) {
    return nlohmann::json::object();
  }
}

void requireAnyCap(const std::unordered_set<std::string>& caps,
                   std::initializer_list<std::string_view> accepted,
                   std::string_view primary_label) {
  for (auto c : accepted) {
    if (HostApiDispatcher::hasCapability(caps, c)) return;
  }
  throw JsonRpcErrorException(-32003, "Missing capability: " + std::string(primary_label));
}

std::string strParam(const nlohmann::json& params, const char* k, std::string_view fallback = {}) {
  if (!params.is_object()) return std::string(fallback);
  auto it = params.find(k);
  return (it != params.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

}  // namespace

nlohmann::json HostApiDispatcher::dispatchRequest(const Context& ctx,
                                                  std::string_view method,
                                                  const nlohmann::json& params,
                                                  std::stop_token stop) {
  // 1) storage_kv：不依赖桌面 UI，无头 CLI 与桌面端通用（严格限定在插件专属 data_dir/kv.json）
  if (method == "dsh/host/kv_get" || method == "dsh/host/kv_set" ||
      method == "dsh/host/kv_delete" || method == "dsh/host/kv_keys") {
    requireAnyCap(ctx.capabilities, {"storage_kv"}, "storage_kv");
    if (ctx.data_dir.empty()) {
      throw JsonRpcErrorException(-32001, "Plugin data directory unavailable");
    }
    const std::filesystem::path kv_file = ctx.data_dir / "kv.json";
    std::scoped_lock lk(kvMutex());
    auto store = readKvStoreLocked(kv_file);
    if (method == "dsh/host/kv_keys") {
      nlohmann::json keys = nlohmann::json::array();
      for (auto it = store.begin(); it != store.end(); ++it) keys.push_back(it.key());
      return {{"keys", std::move(keys)}};
    }
    const std::string key = strParam(params, "key");
    if (key.empty() || key.size() > 256) {
      throw JsonRpcErrorException::invalidParams("key is required (<=256 chars)");
    }
    if (method == "dsh/host/kv_get") {
      auto it = store.find(key);
      return {{"found", it != store.end()}, {"value", it != store.end() ? *it : nlohmann::json(nullptr)}};
    }
    if (method == "dsh/host/kv_delete") {
      const bool removed = store.erase(key) > 0;
      if (removed) {
        std::error_code ec;
        std::filesystem::create_directories(ctx.data_dir, ec);
        auto wr = compat::writeFileAtomic(kv_file, store.dump(2) + "\n", false);
        if (!wr) throw JsonRpcErrorException::internalError(wr.error().message);
      }
      return {{"ok", true}, {"removed", removed}};
    }
    // kv_set
    if (!params.is_object() || !params.contains("value")) {
      throw JsonRpcErrorException::invalidParams("value is required");
    }
    store[key] = params["value"];
    const std::string dumped = store.dump(2) + "\n";
    if (dumped.size() > 4u * 1024u * 1024u) {
      throw JsonRpcErrorException(-32004, "Plugin KV store exceeded 4MB quota");
    }
    std::error_code ec;
    std::filesystem::create_directories(ctx.data_dir, ec);
    auto wr = compat::writeFileAtomic(kv_file, dumped, false);
    if (!wr) throw JsonRpcErrorException::internalError(wr.error().message);
    return {{"ok", true}};
  }

  // 2) 会话命名空间自定义事件写入（无头/桌面通用）
  if (method == "dsh/host/emit_plugin_event") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    const std::string ev_name = strParam(params, "eventName");
    if (sid.empty() || ev_name.empty()) {
      throw JsonRpcErrorException::invalidParams("sessionId and eventName are required");
    }
    if (!ctx.session_mgr) {
      throw JsonRpcErrorException(-32001, "SessionManager unavailable");
    }
    auto live = ctx.session_mgr->findLiveSession(sid);
    if (!live) {
      throw JsonRpcErrorException(-32002, "Session is not live-attached: " + sid);
    }
    nlohmann::json data = (params.is_object() && params.contains("data")) ? params["data"] : nlohmann::json::object();
    auto r = live->appendPluginEvent(ctx.plugin_id, ev_name, std::move(data));
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }

  auto host_actions = ctx.services ? ctx.services->get<ExternalPluginHostActions>() : nullptr;
  if (!host_actions) {
    throw JsonRpcErrorException(-32001, "Desktop host actions unavailable");
  }

  // 3) host_sessions（兼容既有 host_navigation 对 open_session 的授权）
  if (method == "dsh/host/open_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions", "host_navigation"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    auto r = host_actions->openSession(sid);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/list_sessions") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    auto r = host_actions->listSessions(params.is_object() ? params : nlohmann::json::object());
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return r.value();
  }
  if (method == "dsh/host/get_active_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    auto r = host_actions->getActiveSession();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return r.value();
  }
  if (method == "dsh/host/create_session" || method == "dsh/host/create_session_in_workspace") {
    requireAnyCap(ctx.capabilities, {"host_sessions", "host_workspaces"}, "host_sessions");
    const std::string ws = strParam(params, "workspacePath", strParam(params, "path"));
    auto r = host_actions->createSessionInWorkspace(ws);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/archive_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    const bool archived = params.is_object() ? params.value("archived", true) : true;
    auto r = host_actions->archiveSession(sid, archived);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/pin_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    const bool pinned = params.is_object() ? params.value("pinned", true) : true;
    auto r = host_actions->pinSession(sid, pinned);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/rename_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    const std::string title = strParam(params, "title");
    if (sid.empty() || title.empty()) throw JsonRpcErrorException::invalidParams("sessionId and title are required");
    auto r = host_actions->renameSession(sid, title);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }

  // 4) host_ui（兼容既有 host_navigation 与 host_save_file）
  if (method == "dsh/host/open_file") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_navigation"}, "host_ui");
    const std::string p = strParam(params, "path");
    const size_t line = params.is_object() ? params.value("line", size_t{0}) : 0;
    if (p.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->openFile(p, line);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/save_file") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_save_file"}, "host_ui");
    const std::string fname = strParam(params, "defaultName", "export.txt");
    const std::string mime = strParam(params, "mimeType", "text/plain");
    const std::string content = strParam(params, "content");
    auto r = host_actions->saveFileWithDialog(fname, mime, content);
    if (!r) return {{"cancelled", r.error().domain == ErrorDomain::Cancelled}, {"error", r.error().message}};
    return {{"ok", true}, {"path", r.value()}};
  }
  if (method == "dsh/host/ui/show_quick_pick") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->showQuickPick(ctx.plugin_id, params.is_object() ? params : nlohmann::json::object(), stop);
    if (!r) {
      if (r.error().code == "MODAL_BUSY") throw JsonRpcErrorException(-32010, r.error().message);
      return {{"cancelled", true}, {"error", r.error().message}};
    }
    return r.value();
  }
  if (method == "dsh/host/ui/show_form_modal") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->showFormModal(ctx.plugin_id, params.is_object() ? params : nlohmann::json::object(), stop);
    if (!r) {
      if (r.error().code == "MODAL_BUSY") throw JsonRpcErrorException(-32010, r.error().message);
      return {{"cancelled", true}, {"error", r.error().message}};
    }
    return r.value();
  }
  if (method == "dsh/host/ui/show_confirm") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->showConfirm(ctx.plugin_id, params.is_object() ? params : nlohmann::json::object(), stop);
    if (!r) {
      if (r.error().code == "MODAL_BUSY") throw JsonRpcErrorException(-32010, r.error().message);
      return {{"confirmed", false}, {"cancelled", true}, {"error", r.error().message}};
    }
    return r.value();
  }
  if (method == "dsh/host/ui/navigate_page") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_navigation"}, "host_ui");
    const std::string pid = strParam(params, "pageId");
    if (pid.empty()) throw JsonRpcErrorException::invalidParams("pageId is required");
    auto r = host_actions->navigatePage(pid);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/ui/open_dock_tab") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_navigation"}, "host_ui");
    const std::string kind = strParam(params, "kind");
    const std::string title = strParam(params, "title");
    if (kind.empty()) throw JsonRpcErrorException::invalidParams("kind is required");
    auto r = host_actions->openDockTab(kind, title);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/ui/open_overlay") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    const std::string oid = strParam(params, "overlayId", "default");
    auto r = host_actions->openOverlay(ctx.plugin_id, oid);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/ui/open_external") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    const std::string url = strParam(params, "url");
    if (url.empty()) throw JsonRpcErrorException::invalidParams("url is required");
    auto r = host_actions->openExternal(url);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }

  // 5) host_workspaces
  if (method == "dsh/host/list_workspaces") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    auto r = host_actions->listWorkspaces();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return r.value();
  }
  if (method == "dsh/host/add_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string kind = strParam(params, "kind", "local");
    const std::string mode_id = strParam(params, "targetModeId");
    const std::string grp_id = strParam(params, "targetGroupId");
    auto r = host_actions->addWorkspace(kind, mode_id, grp_id, stop);
    if (!r) return {{"cancelled", r.error().domain == ErrorDomain::Cancelled}, {"error", r.error().message}};
    return r.value();
  }
  if (method == "dsh/host/rename_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string target = strParam(params, "workspaceKey", strParam(params, "workspaceId"));
    const std::string name = strParam(params, "name");
    if (target.empty() || name.empty()) {
      throw JsonRpcErrorException::invalidParams("workspaceKey/workspaceId and name are required");
    }
    auto r = host_actions->renameWorkspace(target, name);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/remove_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string target = strParam(params, "workspaceKey", strParam(params, "workspaceId"));
    if (target.empty()) throw JsonRpcErrorException::invalidParams("workspaceKey or workspaceId is required");
    auto r = host_actions->removeWorkspace(target);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/reorder_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string src = strParam(params, "srcKey");
    const std::string dst = strParam(params, "dstKey");
    const bool after = params.is_object() ? params.value("insertAfter", false) : false;
    if (src.empty() || dst.empty()) throw JsonRpcErrorException::invalidParams("srcKey and dstKey are required");
    auto r = host_actions->reorderWorkspace(src, dst, after);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/reveal_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string path = strParam(params, "path");
    if (path.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->revealWorkspace(path);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/open_workspace_in_app") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string app_id = strParam(params, "appId", "explorer");
    const std::string path = strParam(params, "path");
    if (path.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->openWorkspaceInApp(app_id, path);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }

  throw JsonRpcErrorException::methodNotFound("Unsupported host method: " + std::string(method));
}

void HostApiDispatcher::dispatchNotification(const Context& ctx,
                                             std::string_view method,
                                             const nlohmann::json& params) {
  if (method == "notifications/dsh/toast") {
    if (auto host_actions = ctx.services ? ctx.services->get<ExternalPluginHostActions>() : nullptr) {
      const std::string msg = strParam(params, "message");
      const std::string tone = strParam(params, "tone", "info");
      const std::string act_lbl = strParam(params, "actionLabel");
      const std::string act_id = strParam(params, "actionId");
      nlohmann::json act_payload = (params.is_object() && params.contains("actionPayload"))
                                       ? params["actionPayload"]
                                       : nlohmann::json::object();
      if (!msg.empty()) {
        host_actions->showToast(msg, tone, act_lbl, act_id.empty() ? std::string_view{} : std::string_view(ctx.plugin_id),
                                act_id, act_payload);
      }
    }
    return;
  }

  if (method == "notifications/dsh/ui_event" && ctx.bus && params.is_object()) {
    const std::string topic = strParam(params, "topic");
    if (!topic.empty()) {
      ctx.bus->publish(PluginUiEventNotice{
          ctx.plugin_id, topic, params.contains("payload") ? params["payload"] : nlohmann::json::object()});
    }
    return;
  }

  if (method == "notifications/dsh/contribution_changed" && params.is_object()) {
    if (!hasCapability(ctx.capabilities, "ui_contributions")) return;
    if (auto store = ctx.services ? ctx.services->get<UiContributionStore>() : nullptr) {
      store->applyContributionPayload(ctx.plugin_id, params);
    }
    if (ctx.bus) {
      ctx.bus->publish(PluginContributionChangedEvent{ctx.plugin_id});
    }
  }
}

}  // namespace dsh::plugin
