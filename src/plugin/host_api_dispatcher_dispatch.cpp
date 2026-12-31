#include "plugin/host_api_dispatcher.h"

#include "compat/locks.h"
#include "compat/paths.h"
#include "plugin/services/host_query_service.h"
#include "plugin/services/ssh_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "plugin/host_api_dispatcher_internal.h"

namespace dsh::plugin {

using namespace host_api_dispatcher_detail;

namespace {
// 工作区宿主方法统一失败形状：-32002 + data.code，守卫错误附带 details.path
[[noreturn]] void throwHostWorkspaceError(const Error& e) {
  nlohmann::json data = {{"code", e.code}};
  if (e.path) data["details"] = {{"path", *e.path}};
  throw JsonRpcErrorException(-32002, e.message, std::move(data));
}
}  // namespace

nlohmann::json HostApiDispatcher::dispatchRequest(const Context& ctx,
                                                  std::string_view method,
                                                  const nlohmann::json& params,
                                                  std::stop_token stop) {
  // 0) 动态槽位注册 / 注销 / store 同步 / 自省（不依赖桌面 host actions，无头环境同样可用）
  if (method == "dsh/host/slots/register") return registerSlot(ctx, params);
  if (method == "dsh/host/slots/unregister") {
    const uint64_t id = uintParam(params, "id", 0);
    if (id == 0) throw JsonRpcErrorException::invalidParams("id is required");
    return unregisterSlot(ctx, id);
  }
  if (method == "dsh/host/slots/store_sync") {
    return syncSlotStore(ctx, uintParam(params, "seat", 0), params.is_object() && params.contains("state") ? params["state"] : nlohmann::json::object());
  }
  if (method == "dsh/host/slots/list") return listSlots(ctx);
  if (method == "dsh/host/slots/declarations") {
    requireAnyCap(ctx.capabilities, {"ui_contributions"}, "ui_contributions");
    return listDeclaredSlots();
  }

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

  // 2b) 只读会话事件读取（headless 可用）：不依赖桌面 host actions
  if (method == "dsh/host/get_session_events") {
    requireAnyCap(ctx.capabilities, {"session_events", "host_sessions"}, "session_events");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    // afterSeq 可选游标，默认 -1（从头包含 seq=0 的事件；DSH-N 的 seq 从 0 起，0 是合法事件号）。
    int64_t after_seq = -1;
    if (params.is_object() && params.contains("afterSeq")) {
      const auto& a = params["afterSeq"];
      if (a.is_number_unsigned()) {
        const uint64_t v = a.get<uint64_t>();
        if (v > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          throw JsonRpcErrorException::invalidParams("afterSeq is out of range");
        }
        after_seq = static_cast<int64_t>(v);
      } else if (a.is_number_integer()) {
        after_seq = a.get<int64_t>();
      } else {
        throw JsonRpcErrorException::invalidParams("afterSeq must be an integer");
      }
      if (after_seq < -1) throw JsonRpcErrorException::invalidParams("afterSeq must be >= -1");
    }
    int limit = 100;
    if (!strictIntParam(params, "limit", limit) || limit <= 0 || limit > 500) {
      throw JsonRpcErrorException::invalidParams("limit must be an integer in 1..500");
    }
    if (!ctx.session_mgr) throw JsonRpcErrorException(-32001, "SessionManager unavailable");
    auto events = ctx.session_mgr->readKnownSessionEventsChecked(sid);
    if (!events) throw JsonRpcErrorException(-32002, events.error().message);
    nlohmann::json arr = nlohmann::json::array();
    size_t matched = 0;
    for (const auto& ev : events.value()) {
      if (after_seq >= 0 && ev.seq <= static_cast<uint64_t>(after_seq)) continue;
      ++matched;
      if (static_cast<int>(arr.size()) >= limit) continue;
      arr.push_back(compat::SessionStore::serializeEvent(ev));
    }
    return {{"sessionId", sid},
            {"events", std::move(arr)},
            {"hasMore", matched > static_cast<size_t>(limit)}};
  }

  // 2c) workspaceFiles 只读文件接口与 session.search（headless 也可用，不依赖桌面 host actions）
  if (method.starts_with("dsh/host/workspace_files/") || method.starts_with("dsh/host/workspaceFiles/")) {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string action(method.substr(method.rfind('/') + 1));
    host_query::WorkspaceFilesContext files_ctx;
    files_ctx.sessions = ctx.session_mgr;
    if (ctx.services) {
      if (auto ssh = ctx.services->get<SshPluginService>(); ssh) {
        files_ctx.ssh_hosts = ssh->host_store;
        files_ctx.ssh_pool = ssh->session_pool;
      }
    }
    return host_query::workspaceFiles(files_ctx, action, params);
  }
  if (method == "dsh/host/session/search") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    return host_query::searchSessions(ctx.session_mgr, params);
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
    const std::string ws = strParam(params, "workspaceId",
        strParam(params, "workspaceKey", strParam(params, "workspacePath", strParam(params, "path"))));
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
  if (method == "dsh/host/get_host_event_snapshot") {
    requireAnyCap(ctx.capabilities, {"host_sessions", "host_workspaces"}, "host_sessions");
    const std::string topic = strParam(params, "topic");
    if (topic.empty()) throw JsonRpcErrorException::invalidParams("topic is required");
    auto snap = host_actions->getHostEventSnapshot(topic);
    if (!snap) return {{"found", false}, {"topic", topic}};
    return {{"found", true}, {"topic", topic}, {"snapshot", *snap}};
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
  if (method == "dsh/host/ui/get_theme") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->getUiContext();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    const bool dark = r.value().value("darkTheme", false);
    const std::string id = dark ? "dark" : "light";
    const std::string preference = r.value().value("themePreference", id);
    const uint64_t revision = r.value().value("revision", uint64_t{0});
    return {{"preference", preference.empty() ? id : preference},
            {"active", {{"id", id}, {"colorScheme", id}}},
            {"revision", revision}};
  }
  if (method == "dsh/host/ui/get_locale") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->getUiContext();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    const std::string language = r.value().value("language", std::string());
    std::string active = language.empty() ? (r.value().value("english", false) ? "en" : "zh") : language;
    if (const auto sep = active.find_first_of("-_"); sep != std::string::npos) active.resize(sep);
    nlohmann::json locales = nlohmann::json::array();
    for (const char* id : {"zh", "en", "ja", "es", "fr", "de", "ru", "pt"}) locales.push_back({{"id", id}});
    const uint64_t revision = r.value().value("revision", uint64_t{0});
    return {{"active", active},
            {"preference", language.empty() ? active : language},
            {"locales", std::move(locales)},
            {"revision", revision}};
  }
  if (method == "dsh/host/ui/open_settings") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    // 无参或 section 为 null 时打开 General；显式传入非字符串参数按参数错误拒绝
    Result<void> r = Result<void>::success();
    std::string section;
    if (params.is_object() && params.contains("section") && !params["section"].is_null()) {
      if (!params["section"].is_string()) {
        throw JsonRpcErrorException::invalidParams("openSettings section must be a string");
      }
      section = params["section"].get<std::string>();
      r = host_actions->openSettingsSection(section);
    } else {
      r = host_actions->openSettings();
    }
    if (!r) {
      throw JsonRpcErrorException(-32002, r.error().message,
                                  nlohmann::json{{"code", r.error().code}, {"section", section}});
    }
    return {{"ok", true}};
  }
  // 设置导航服务：按 settings.section id 打开，省略时由宿主打开默认分区，未知非空 id 返回结构化错误。
  // DSH-N 没有上游的 settings/describe Remote 权限，设置导航沿用设置入口的 host_ui 能力门。
  if (method == "dsh/host/settings/open") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    const std::string section = strParam(params, "section");
    auto r = host_actions->openSettingsSection(section);
    if (!r) {
      throw JsonRpcErrorException(-32002, r.error().message,
                                  nlohmann::json{{"code", r.error().code}, {"section", section}});
    }
    return {{"ok", true}};
  }
  if (method == "dsh/host/clipboard/read_text") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->readClipboardText();
    if (!r) throw JsonRpcErrorException(-32002, r.error().message);
    return {{"text", r.value()}};
  }
  if (method == "dsh/host/clipboard/write_text") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    if (!params.is_object() || !params.contains("text") || !params["text"].is_string()) {
      throw JsonRpcErrorException::invalidParams("text is required");
    }
    auto r = host_actions->writeClipboardText(params["text"].get<std::string>());
    if (!r) throw JsonRpcErrorException(-32002, r.error().message);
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
    const std::string target = strParam(params, "workspaceId", strParam(params, "workspaceKey"));
    const std::string name = strParam(params, "name");
    if (target.empty() || name.empty()) {
      throw JsonRpcErrorException::invalidParams("workspaceKey/workspaceId and name are required");
    }
    auto r = host_actions->renameWorkspace(target, name);
    if (!r) throwHostWorkspaceError(r.error());
    return {{"ok", true}};
  }
  if (method == "dsh/host/remove_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string target = strParam(params, "workspaceId", strParam(params, "workspaceKey"));
    if (target.empty()) throw JsonRpcErrorException::invalidParams("workspaceKey or workspaceId is required");
    auto r = host_actions->removeWorkspace(target);
    if (!r) throwHostWorkspaceError(r.error());
    return {{"ok", true}};
  }
  if (method == "dsh/host/update_workspace_environment") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    auto r = host_actions->updateWorkspaceEnvironment(params.is_object() ? params : nlohmann::json::object());
    if (!r) throwHostWorkspaceError(r.error());
    return r.value();
  }
  if (method == "dsh/host/check_workspace_resources") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    auto r = host_actions->checkWorkspaceResources(params.is_object() ? params : nlohmann::json::object());
    if (!r) throwHostWorkspaceError(r.error());
    return r.value();
  }
  if (method == "dsh/host/reorder_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string src = strParam(params, "srcWorkspaceId",
        strParam(params, "workspaceId", strParam(params, "srcKey", strParam(params, "workspaceKey"))));
    const std::string dst = strParam(params, "dstWorkspaceId",
        strParam(params, "targetWorkspaceId", strParam(params, "dstKey", strParam(params, "targetKey"))));
    const bool after = params.is_object() ? params.value("insertAfter", false) : false;
    if (src.empty() || dst.empty()) throw JsonRpcErrorException::invalidParams("srcKey/dstKey or workspace ids are required");
    auto r = host_actions->reorderWorkspace(src, dst, after);
    if (!r) throwHostWorkspaceError(r.error());
    return {{"ok", true}};
  }
  if (method == "dsh/host/reveal_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string path = strParam(params, "path");
    if (path.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->revealWorkspace(path);
    if (!r) throwHostWorkspaceError(r.error());
    return {{"ok", true}};
  }
  if (method == "dsh/host/open_workspace_in_app") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string app_id = strParam(params, "appId", "explorer");
    const std::string path = strParam(params, "path");
    if (path.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->openWorkspaceInApp(app_id, path);
    if (!r) throwHostWorkspaceError(r.error());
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
