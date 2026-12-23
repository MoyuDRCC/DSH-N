#include "plugin/script_plugin_runtime.h"

#include "base/log.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/ptc/qjs_value_bridge.h"
#include "plugin/host_api_dispatcher.h"
#include "proto/mcp_client.h"
#include "proto/rpc/jsonrpc_peer.h"
#include "quickjs.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include "plugin/script_plugin_runtime_internal.h"

namespace dsh::plugin {

void ScriptPluginRuntime::emitSubscribedInitialSnapshots() {
  if (spec_.subscribe_events.empty() || !deps_.services) return;
  auto host_actions = deps_.services->get<ExternalPluginHostActions>();
  if (!host_actions) return;
  const bool allow_all = spec_.subscribe_events.contains("*");
  constexpr const char* kSnapshotTopics[] = {
      "workspaces_changed",
      "active_session_changed",
      "active_page_changed",
      "session_lifecycle",
  };
  for (const char* topic : kSnapshotTopics) {
    if (!allow_all && !spec_.subscribe_events.contains(topic)) continue;
    if (auto snap = host_actions->getHostEventSnapshot(topic); snap.has_value()) {
      notifyHostEvent(topic, *snap);
    }
  }
}

Result<nlohmann::json> ScriptPluginRuntime::invokeUiMethod(std::string_view method,
                                                           const nlohmann::json& params,
                                                           std::stop_token stop) {
  if (stopping_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPED", "Script plugin stopped");
  }
  auto req = std::make_shared<PendingRequest>();
  postActorTask([req, m = std::string(method), params](ActorImpl& a) {
    auto it = a.ui_handlers.find(m);
    if (it == a.ui_handlers.end()) {
      req->complete(Error::make(ErrorDomain::Internal, "UI_METHOD_NOT_FOUND", "Unknown UI method: " + m));
      return;
    }
    a.callAsyncCapableHandler(it->second, params, req, kDefaultTickLimitMs);
  });
  return awaitActorRequest(req, stop, kDefaultRequestTimeoutMs);
}

Result<std::string> ScriptPluginRuntime::callTool(std::string_view tool_name,
                                                  const nlohmann::json& arguments,
                                                  std::stop_token stop) {
  if (stopping_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPED", "Script plugin stopped");
  }
  auto req = std::make_shared<PendingRequest>();
  postActorTask([req, name = std::string(tool_name), arguments](ActorImpl& a) {
    auto it = a.tool_handlers.find(name);
    if (it == a.tool_handlers.end()) {
      req->complete(Error::make(ErrorDomain::Internal, "TOOL_NOT_FOUND", "Unknown script tool: " + name));
      return;
    }
    a.callAsyncCapableHandler(it->second, arguments, req, kDefaultTickLimitMs);
  });
  auto r = awaitActorRequest(req, stop, kDefaultRequestTimeoutMs);
  if (!r) return r.error();
  return r->is_string() ? r->get<std::string>() : r->dump(2);
}

Result<nlohmann::json> ScriptPluginRuntime::invokeHook(std::string_view hook_name,
                                                       const nlohmann::json& payload,
                                                       std::stop_token stop,
                                                       int64_t timeout_ms) {
  if (stopping_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPED", "Script plugin stopped");
  }
  auto req = std::make_shared<PendingRequest>();
  const std::string hk = canonicalHookName(hook_name);
  const int64_t tick_ms = std::min<int64_t>(kDefaultTickLimitMs, std::max<int64_t>(100, timeout_ms));
  postActorTask([req, hk, payload, tick_ms](ActorImpl& a) {
    auto it = a.hook_handlers.find(hk);
    if (it == a.hook_handlers.end()) {
      req->complete(Result<nlohmann::json>(nlohmann::json::object()));
      return;
    }
    a.callAsyncCapableHandler(it->second, payload, req, tick_ms);
  });
  return awaitActorRequest(req, stop, timeout_ms);
}

Result<nlohmann::json> ScriptPluginRuntime::invokeCommand(std::string_view command_name,
                                                          const nlohmann::json& args_payload,
                                                          std::stop_token stop) {
  if (stopping_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPED", "Script plugin stopped");
  }
  auto req = std::make_shared<PendingRequest>();
  postActorTask([req, cmd = std::string(command_name), args_payload](ActorImpl& a) {
    auto it = a.command_handlers.find(cmd);
    if (it == a.command_handlers.end()) {
      req->complete(Error::make(ErrorDomain::Internal, "COMMAND_NOT_FOUND", "Unknown script command: " + cmd));
      return;
    }
    a.callAsyncCapableHandler(it->second, args_payload, req, kDefaultTickLimitMs);
  });
  return awaitActorRequest(req, stop, kDefaultRequestTimeoutMs);
}

Result<nlohmann::json> ScriptPluginRuntime::dispatchStoreAction(std::string_view seat_id,
                                                                std::string_view action,
                                                                const nlohmann::json& payload,
                                                                std::stop_token stop) {
  if (stopping_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPED", "Script plugin stopped");
  }
  auto req = std::make_shared<PendingRequest>();
  postActorTask([req, seat = std::string(seat_id), action = std::string(action), payload](ActorImpl& a) {
    JSValue fn = JS_GetPropertyStr(a.ctx, a.dsh_obj, "__dispatchStore");
    if (!JS_IsFunction(a.ctx, fn)) {
      JS_FreeValue(a.ctx, fn);
      req->complete(Error::make(ErrorDomain::Internal, "STORE_DISPATCH_UNAVAILABLE", "Store dispatch hook missing"));
      return;
    }
    a.callAsyncCapableHandler(fn, {{"seat", seat}, {"action", action}, {"payload", payload}}, req,
                              kDefaultTickLimitMs);
    JS_FreeValue(a.ctx, fn);
  });
  return awaitActorRequest(req, stop, kDefaultRequestTimeoutMs);
}

void ScriptPluginRuntime::notifyUiContext(bool dark_theme, bool english) {
  postActorTask([dark_theme, english](ActorImpl& a) {
    const char* theme = dark_theme ? "dark" : "light";
    const char* lang = english ? "en" : "zh";
    JS_SetPropertyStr(a.ctx, a.dsh_obj, "theme", JS_NewString(a.ctx, theme));
    JS_SetPropertyStr(a.ctx, a.dsh_obj, "lang", JS_NewString(a.ctx, lang));
    a.fireEvent("ui_context", {exec::jsonToJs(a.ctx, {{"theme", theme}, {"lang", lang}})});
  });
}

void ScriptPluginRuntime::notifySlotAction(std::string_view slot,
                                           std::string_view action,
                                           const nlohmann::json& payload) {
  postActorTask([s = std::string(slot), act = std::string(action), payload](ActorImpl& a) {
    a.fireEvent("slot_action", {JS_NewStringLen(a.ctx, s.data(), s.size()),
                                JS_NewStringLen(a.ctx, act.data(), act.size()),
                                exec::jsonToJs(a.ctx, payload)});
  });
}

void ScriptPluginRuntime::notifyHostEvent(std::string_view topic, const nlohmann::json& payload) {
  std::string t(topic);
  postActorTask([t = std::move(t), payload](ActorImpl& a) {
    a.fireEvent("host_event", {JS_NewStringLen(a.ctx, t.data(), t.size()), exec::jsonToJs(a.ctx, payload)});
  });
}

void ScriptPluginRuntime::notifySessionEvent(const std::string& session_id,
                                             const std::string& cwd,
                                             const compat::SessionEvent& ev) {
  nlohmann::json ev_json = compat::SessionStore::serializeEvent(ev);
  postActorTask([session_id, cwd, ev_json = std::move(ev_json)](ActorImpl& a) {
    a.fireEvent("session_event", {JS_NewStringLen(a.ctx, session_id.data(), session_id.size()),
                                  JS_NewStringLen(a.ctx, cwd.data(), cwd.size()),
                                  exec::jsonToJs(a.ctx, ev_json)});
  });
}

bool ScriptPluginRuntime::notifyConfigChanged(const nlohmann::json& new_config) {
  if (stopping_.load(std::memory_order_acquire)) return false;
  postActorTask([new_config](ActorImpl& a) {
    JS_SetPropertyStr(a.ctx, a.dsh_obj, "config", exec::jsonToJs(a.ctx, new_config));
    a.fireEvent("config_changed", {exec::jsonToJs(a.ctx, new_config)});
  });
  return true;
}

void ScriptPluginRuntime::unregisterMountedTools() {
  std::vector<std::string> names;
  {
    std::scoped_lock lk(tools_mu_);
    names.swap(mounted_tool_names_);
  }
  if (deps_.tools) {
    for (const auto& n : names) deps_.tools->unregisterTool(n);
  }
}

void ScriptPluginRuntime::shutdown() {
  if (stopping_.exchange(true, std::memory_order_acq_rel)) return;
  runtime_stop_src_.request_stop();
  {
    std::scoped_lock lk(queue_mu_);
    queue_.clear();
  }
  queue_cv_.notify_all();
  if (actor_thread_.joinable() && actor_thread_.get_id() != std::this_thread::get_id()) {
    actor_thread_.join();
  }
  unregisterMountedTools();
  HostApiDispatcher::clearSlotsForPlugin(spec_.plugin_id);
  owned_pool_.reset();
}

}  // namespace dsh::plugin
