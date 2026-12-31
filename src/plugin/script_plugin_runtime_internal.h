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

namespace dsh::plugin {

namespace script_plugin_runtime_detail {

inline constexpr size_t kMaxLogRingBytes = 64u * 1024u;
inline constexpr size_t kMaxPendingHostCalls = 128u;
inline constexpr size_t kMaxActiveTimers = 256u;

// 统一将标准点分钩子名与文档简写别名归一，确保脚本侧与清单侧任意写法均能命中
inline std::string canonicalHookName(std::string_view name) {
  if (name == "before_step" || name == "step.prepare") return "step.prepare";
  if (name == "before_tool" || name == "tool.pre_execute") return "tool.pre_execute";
  if (name == "after_tool" || name == "tool.post_execute") return "tool.post_execute";
  if (name == "turn_stopping" || name == "turn.stopping") return "turn.stopping";
  if (name == "session_bootstrap" || name == "session.bootstrap") return "session.bootstrap";
  return std::string(name);
}

inline std::string readScriptFileUtf8(const std::filesystem::path& p) {
  std::ifstream in(compat::toNativeLongPath(p), std::ios::binary);
  if (!in.is_open()) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// 宿主调用异常 → JS Error：保留 message，并把 JSON-RPC data.code/data.details 映射为 code/details 属性
struct HostCallError {
  std::string message;
  std::string code;
  nlohmann::json details;
  bool has_details = false;
};

inline HostCallError captureHostCallError(const proto::rpc::JsonRpcErrorException& ex) {
  HostCallError out;
  out.message = ex.what();
  if (ex.data().is_object()) {
    if (ex.data().contains("code") && ex.data()["code"].is_string())
      out.code = ex.data()["code"].get<std::string>();
    if (ex.data().contains("details")) {
      out.details = ex.data()["details"];
      out.has_details = true;
    }
  }
  return out;
}

inline HostCallError captureHostCallError(const std::exception& ex) {
  HostCallError out;
  out.message = ex.what();
  return out;
}

inline JSValue newHostCallError(JSContext* ctx, const HostCallError& e) {
  JSValue err = JS_NewError(ctx);
  JS_SetPropertyStr(ctx, err, "message", JS_NewStringLen(ctx, e.message.data(), e.message.size()));
  JS_SetPropertyStr(ctx, err, "code", JS_NewStringLen(ctx, e.code.data(), e.code.size()));
  if (e.has_details) JS_SetPropertyStr(ctx, err, "details", exec::jsonToJs(ctx, e.details));
  return err;
}

// 注入到 QuickJS 全局的 dsh.* 便捷封装与 console 转发（所有 Host 调用均为异步 Promise）
inline constexpr const char* kScriptBootstrapJs = R"JS(
(function() {
  const g = globalThis, h = g.dsh.host, c = (m, p) => h.call(m, p || {});
  h.kvGet = (key) => c('dsh/host/kv_get', { key });
  h.kvSet = (key, value) => c('dsh/host/kv_set', { key, value });
  h.kvDelete = (key) => c('dsh/host/kv_delete', { key });
  h.kvKeys = () => c('dsh/host/kv_keys');
  h.showQuickPick = (spec) => c('dsh/host/ui/show_quick_pick', spec);
  h.showFormModal = (spec) => c('dsh/host/ui/show_form_modal', spec);
  h.showConfirm = (spec) => c('dsh/host/ui/show_confirm', spec);
  h.navigatePage = (pageId) => c('dsh/host/ui/navigate_page', { pageId });
  h.openDockTab = (kind, title) => c('dsh/host/ui/open_dock_tab', { kind, title: title || '' });
  h.openOverlay = (overlayId) => c('dsh/host/ui/open_overlay', { overlayId: overlayId || 'default' });
  h.openExternal = (url) => c('dsh/host/ui/open_external', { url });
  h.openFile = (path, line) => c('dsh/host/open_file', { path, line: line || 0 });
  h.saveFile = (defaultName, mimeType, content) => c('dsh/host/save_file', { defaultName, mimeType, content });
  h.listWorkspaces = () => c('dsh/host/list_workspaces');
  h.addWorkspace = (kind, opts) => c('dsh/host/add_workspace', Object.assign({ kind: kind || 'local' }, opts || {}));
  h.renameWorkspace = (workspaceKey, name) => c('dsh/host/rename_workspace', { workspaceKey, name });
  h.removeWorkspace = (workspaceKey) => c('dsh/host/remove_workspace', { workspaceKey });
  h.reorderWorkspace = (srcKey, dstKey, insertAfter) => c('dsh/host/reorder_workspace', { srcKey, dstKey, insertAfter: !!insertAfter });
  h.revealWorkspace = (path) => c('dsh/host/reveal_workspace', { path });
  h.openWorkspaceInApp = (appId, path) => c('dsh/host/open_workspace_in_app', { appId, path });
  h.updateWorkspaceEnvironment = (params) => c('dsh/host/update_workspace_environment', params);
  h.checkWorkspaceResources = (params) => c('dsh/host/check_workspace_resources', params);
  // 与上游 Client 一致：问 Host 一次，按调用方传入的原始 path 精确匹配
  h.insideInstallationDirectory = (path) =>
    c('dsh/host/check_workspace_resources', { resources: [{ kind: 'dir', path }] })
      .then((r) => (r.insideInstallationDirectory || []).includes(path));
  h.listSessions = (filter) => c('dsh/host/list_sessions', filter);
  h.getActiveSession = () => c('dsh/host/get_active_session');
  h.openSession = (sessionId) => c('dsh/host/open_session', { sessionId });
  h.createSession = (workspacePath) => c('dsh/host/create_session', { workspacePath });
  h.archiveSession = (sessionId, archived) => c('dsh/host/archive_session', { sessionId, archived: archived !== false });
  h.pinSession = (sessionId, pinned) => c('dsh/host/pin_session', { sessionId, pinned: pinned !== false });
  h.renameSession = (sessionId, title) => c('dsh/host/rename_session', { sessionId, title });
  h.emitPluginEvent = (sessionId, eventName, data) => c('dsh/host/emit_plugin_event', { sessionId, eventName, data: data || {} });
  h.getSessionEvents = (sessionId, opts) => c('dsh/host/get_session_events', Object.assign({ sessionId }, opts || {}));
  h.getHostEventSnapshot = (topic) => c('dsh/host/get_host_event_snapshot', { topic });
  h.listDeclaredSlots = () => c('dsh/host/slots/declarations');
  h.getTheme = () => c('dsh/host/ui/get_theme');
  h.getLocale = () => c('dsh/host/ui/get_locale');
  h.openSettings = (section) => (section === undefined || section === null)
    ? c('dsh/host/ui/open_settings', {})
    : c('dsh/host/ui/open_settings', { section: section });
  h.searchSessions = (query) => c('dsh/host/session/search', { query });
  h.clipboard = {
    readText: () => c('dsh/host/clipboard/read_text').then((r) => r.text),
    writeText: (text) => c('dsh/host/clipboard/write_text', { text: String(text) }),
  };
  // JSON 线上的二进制为 base64；QuickJS 无 atob，这里手写解码以返回 Uint8Array。
  const decodeBase64 = (input) => {
    const abc = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
    const s = String(input == null ? '' : input).replace(/[^A-Za-z0-9+/]/g, '');
    const out = new Uint8Array(Math.floor(s.length * 3 / 4));
    let o = 0;
    for (let i = 0; i < s.length; i += 4) {
      const n = (abc.indexOf(s[i]) << 18) |
        ((i + 1 < s.length ? abc.indexOf(s[i + 1]) : 0) << 12) |
        ((i + 2 < s.length ? abc.indexOf(s[i + 2]) : 0) << 6) |
        (i + 3 < s.length ? abc.indexOf(s[i + 3]) : 0);
      if (o < out.length) out[o++] = (n >> 16) & 255;
      if (o < out.length) out[o++] = (n >> 8) & 255;
      if (o < out.length) out[o++] = n & 255;
    }
    return out;
  };
  h.workspaceFiles = {
    scopeOf: (sessionId) => c('dsh/host/workspace_files/scopeOf', { sessionId }),
    list: (sessionId, location) => c('dsh/host/workspace_files/list', { sessionId, location }),
    stat: (sessionId, location) => c('dsh/host/workspace_files/stat', { sessionId, location }),
    read: (sessionId, location, opts) => c('dsh/host/workspace_files/read', Object.assign({ sessionId, location }, opts || {})),
    readBytes: (sessionId, location, opts) => c('dsh/host/workspace_files/readBytes', Object.assign({ sessionId, location }, opts || {}))
      .then((r) => {
        const out = Object.assign({}, r);
        out.data = decodeBase64(r.data);
        delete out.dataEncoding;
        return out;
      }),
    search: (sessionId, location, request) => c('dsh/host/workspace_files/search', Object.assign({ sessionId, location }, request || {})),
  };

  // Store seat 的 DSH-N 对应实现：state 为纯 JSON；actions 是草稿式变更函数 (draft, payload)。
  // 动作在插件自己的 QuickJS 运行时内执行，随后经 dsh/host/slots/store_sync 回投宿主槽位注册表并投影到条目字段。
  const seats = new Map();
  let nextSeat = 1;
  const dispatchSeat = function(seatId, name, payload) {
    const rec = seats.get(Number(seatId));
    if (!rec) throw new Error('Unknown store seat: ' + seatId);
    const fn = rec.actions && rec.actions[name];
    if (typeof fn !== 'function') throw new Error('Unknown store action: ' + name);
    const draft = JSON.parse(JSON.stringify(rec.state || {}));
    fn(draft, payload === undefined ? null : payload);
    rec.state = draft;
    return c('dsh/host/slots/store_sync', { seat: Number(seatId), state: draft });
  };
  class StoreSeat {
    constructor(id) {
      this.seatId = id;
      // 供原生注册表保存 store seat 的 action 名，Surface 才能声明/使用对应 Store seat
      this.actions = Object.keys((seats.get(id) || {}).actions || {});
    }
    get state() { const r = seats.get(this.seatId); return r ? JSON.parse(JSON.stringify(r.state)) : {}; }
    dispatch(name, payload) { return dispatchSeat(this.seatId, name, payload); }
  }
  g.dsh.slots.defineStore = function(def) {
    const d = def || {};
    const seed = typeof d.init === 'function' ? d.init() : (d.init !== undefined ? d.init : {});
    const id = nextSeat++;
    seats.set(id, { state: JSON.parse(JSON.stringify(seed === undefined ? {} : seed)), actions: d.actions || {} });
    return new StoreSeat(id);
  };
  // Surface 的 storeAction 回传入口：bootstrapped StoreSeat 动作仍在插件自己的 QuickJS 运行时执行
  g.dsh.__dispatchStore = function(args) {
    const a = args || {};
    return dispatchSeat(a.seat, a.action, a.payload === undefined ? null : a.payload);
  };
  // inject 语义：工厂可返回 disposer 或 disposer 迭代器（逆序撤销），返回的 disposer 幂等。
  // DSH-N 的原生槽位启动即全部声明，因此未知 name 立即抛普通 Error（不再静默挂起等待）。
  const releaseInject = function(rec) {
    const ds = rec.disposers;
    rec.disposers = [];
    for (let i = ds.length - 1; i >= 0; --i) {
      try { ds[i](); } catch (e) { g.dsh.log('ERROR', 'slots.inject disposer failed: ' + e); }
    }
  };
  const runInject = function(rec) {
    if (rec.stopped) return;
    let res = rec.factory();
    const ds = [];
    if (typeof res === 'function') {
      ds.push(res);
    } else if (res && typeof res !== 'string' && typeof res[Symbol.iterator] === 'function') {
      try {
        for (const d of res) { if (typeof d === 'function') ds.push(d); }
      } catch (e) {
        rec.disposers = ds;
        releaseInject(rec);
        rec.stopped = true;
        throw e;
      }
    }
    rec.disposers = ds;
  };
  g.dsh.slots.inject = function(name, factory) {
    if (typeof name !== 'string' || !name) throw new TypeError('dsh.slots.inject(name, factory) requires a slot name');
    if (typeof factory !== 'function') throw new TypeError('dsh.slots.inject(name, factory) requires a factory function');
    if (!g.dsh.slots.isDeclared(name)) throw new Error('dsh.slots.inject: slot "' + name + '" is not declared');
    const rec = { name, factory, stopped: false, disposers: [] };
    runInject(rec);
    let disposed = false;
    return function() {
      if (disposed) return;
      disposed = true;
      rec.stopped = true;
      releaseInject(rec);
    };
  };

  g.console = { log: (...a) => g.dsh.log('INFO', ...a), info: (...a) => g.dsh.log('INFO', ...a), warn: (...a) => g.dsh.log('WARN', ...a), error: (...a) => g.dsh.log('ERROR', ...a) };
})();
)JS";

// 将脚本插件通过 dsh.tools.add 注册的工具挂载到宿主 ToolRegistry
class ScriptMcpToolAdapter final : public agent::ITool {
public:
  ScriptMcpToolAdapter(std::weak_ptr<ScriptPluginRuntime> runtime,
                       std::string remote_name,
                       bool read_only,
                       llm::ToolSchema schema)
      : runtime_(std::move(runtime)),
        remote_name_(std::move(remote_name)),
        read_only_(read_only),
        schema_(std::move(schema)) {}

  llm::ToolSchema schema() const override { return schema_; }
  bool isMutating() const noexcept override { return !read_only_; }
  int64_t defaultTimeoutMs() const noexcept override { return 35'000; }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto rt = runtime_.lock();
    if (!rt) return {"Script plugin runtime has stopped", true, std::nullopt};
    auto r = rt->callTool(remote_name_, args, ctx.stop);
    if (!r) return {r.error().message, true, std::nullopt};
    return {r.value(), false, std::nullopt};
  }

private:
  std::weak_ptr<ScriptPluginRuntime> runtime_;
  std::string remote_name_;
  bool read_only_ = false;
  llm::ToolSchema schema_;
};

}  // namespace script_plugin_runtime_detail

using namespace script_plugin_runtime_detail;

struct ScriptPluginRuntime::ActorImpl {
  ScriptPluginRuntime* owner = nullptr;
  JSRuntime* rt = nullptr;
  JSContext* ctx = nullptr;
  JSValue dsh_obj = JS_UNDEFINED;

  // 单次脚本执行的时间片看门狗（由 JS_SetInterruptHandler 检测并硬中断死循环）
  std::atomic<bool> tick_active{false};
  std::atomic<int64_t> tick_deadline_ns{0};
  bool in_shutdown_hook = false;

  struct PendingHostCall {
    JSValue resolve_fn = JS_UNDEFINED;
    JSValue reject_fn = JS_UNDEFINED;
  };
  struct ActiveTimer {
    uint64_t id = 0;
    std::chrono::steady_clock::time_point fire_at;
    JSValue callback = JS_UNDEFINED;
  };

  uint64_t next_host_call_id = 1;
  uint64_t next_request_id = 1;
  uint64_t next_timer_id = 1;

  std::unordered_map<uint64_t, PendingHostCall> pending_host_calls;
  std::unordered_map<uint64_t, std::shared_ptr<PendingRequest>> pending_requests;
  std::vector<ActiveTimer> timers;

  std::unordered_map<std::string, JSValue> ui_handlers;
  std::unordered_map<std::string, JSValue> tool_handlers;
  std::unordered_map<std::string, JSValue> hook_handlers;
  std::unordered_map<std::string, JSValue> command_handlers;
  std::unordered_map<std::string, std::vector<JSValue>> event_listeners;

  struct TickGuard {
    ActorImpl& self;
    TickGuard(ActorImpl& s, int64_t limit_ms) : self(s) {
      const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(50, limit_ms));
      self.tick_deadline_ns.store(dl.time_since_epoch().count(), std::memory_order_release);
      self.tick_active.store(true, std::memory_order_release);
      if (self.rt) JS_UpdateStackTop(self.rt);
    }
    ~TickGuard() { self.tick_active.store(false, std::memory_order_release); }
  };

  static int onInterrupt(JSContext* /*ctx*/, void* opaque) {
    auto* self = static_cast<ActorImpl*>(opaque);
    if (!self || !self->owner) return 0;
    if (self->owner->stopping_.load(std::memory_order_acquire) && !self->in_shutdown_hook) return 1;
    if (self->tick_active.load(std::memory_order_acquire)) {
      const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
      if (now_ns > self->tick_deadline_ns.load(std::memory_order_acquire)) return 1;
    }
    return 0;
  }

  HostApiDispatcher::Context makeHostContext() const {
    return HostApiDispatcher::Context{
        owner->spec_.plugin_id,
        owner->spec_.data_dir,
        owner->spec_.capabilities,
        owner->deps_.bus,
        owner->deps_.services,
        owner->deps_.session_mgr,
    };
  }

  void logException(std::string_view where, JSValueConst exc) {
    const std::string detail = exec::formatJsException(ctx, exc);
    owner->appendLog("ERROR", std::string(where) + ": " + detail);
  }

  void drainMicrotasks(int64_t limit_ms = ScriptPluginRuntime::kDefaultTickLimitMs) {
    if (!rt || !ctx) return;
    TickGuard guard(*this, limit_ms);
    bool oom = false;
    (void)exec::drainPendingJsJobs(
        rt, ctx,
        [this]() {
          if (owner->stopping_.load(std::memory_order_acquire)) return true;
          const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
          return now_ns > tick_deadline_ns.load(std::memory_order_acquire);
        },
        oom);
    if (oom) {
      owner->appendLog("ERROR", "QuickJS runtime exceeded 32MB memory limit during microtask execution");
    }
  }

  // ---- JS Promise 结算桥接（用于支持 async UI/Tool/Hook/Command 回调） ----
  static JSValue jsOnRequestFulfilled(JSContext* ctx,
                                      JSValueConst /*this_val*/,
                                      int argc,
                                      JSValueConst* argv,
                                      int /*magic*/,
                                      JSValue* func_data) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self) return JS_UNDEFINED;
    int64_t req_id = 0;
    JS_ToInt64(ctx, &req_id, func_data[0]);
    auto it = self->pending_requests.find(static_cast<uint64_t>(req_id));
    if (it == self->pending_requests.end()) return JS_UNDEFINED;
    auto req = std::move(it->second);
    self->pending_requests.erase(it);

    nlohmann::json out = nlohmann::json::object();
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
      std::string err;
      if (!exec::jsToJson(ctx, argv[0], out, err, false)) {
        req->complete(Error::make(ErrorDomain::Format, "SCRIPT_RESULT_INVALID", err));
        return JS_UNDEFINED;
      }
    }
    req->complete(Result<nlohmann::json>(std::move(out)));
    return JS_UNDEFINED;
  }

  static JSValue jsOnRequestRejected(JSContext* ctx,
                                     JSValueConst /*this_val*/,
                                     int argc,
                                     JSValueConst* argv,
                                     int /*magic*/,
                                     JSValue* func_data) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self) return JS_UNDEFINED;
    int64_t req_id = 0;
    JS_ToInt64(ctx, &req_id, func_data[0]);
    auto it = self->pending_requests.find(static_cast<uint64_t>(req_id));
    if (it == self->pending_requests.end()) return JS_UNDEFINED;
    auto req = std::move(it->second);
    self->pending_requests.erase(it);

    const std::string msg =
        (argc >= 1) ? exec::formatJsException(ctx, argv[0]) : std::string("Promise rejected");
    self->owner->appendLog("ERROR", "Async handler rejected: " + msg);
    req->complete(Error::make(ErrorDomain::Internal, "SCRIPT_REJECTED", msg));
    return JS_UNDEFINED;
  }

  // 统一调用可能同步返回或返回 Promise 的脚本处理器
  void callAsyncCapableHandler(JSValueConst fn,
                               const nlohmann::json& arg_json,
                               const std::shared_ptr<PendingRequest>& req,
                               int64_t tick_limit_ms) {
    TickGuard guard(*this, tick_limit_ms);
    JSValue arg = exec::jsonToJs(ctx, arg_json);
    JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, arg);
    if (JS_IsException(ret)) {
      JSValue exc = JS_GetException(ctx);
      const std::string detail = exec::formatJsException(ctx, exc);
      owner->appendLog("ERROR", detail);
      JS_FreeValue(ctx, exc);
      req->complete(Error::make(ErrorDomain::Internal, "SCRIPT_EXCEPTION", detail));
      return;
    }

    // 检查返回值是否为 Promise/Thenable；若是则挂载原生 .then 回调并立即归还 Actor 循环
    bool attached_then = false;
    if (JS_IsObject(ret)) {
      JSValue then_fn = JS_GetPropertyStr(ctx, ret, "then");
      if (JS_IsFunction(ctx, then_fn)) {
        const uint64_t rid = next_request_id++;
        pending_requests[rid] = req;
        JSValue id_val = JS_NewInt64(ctx, static_cast<int64_t>(rid));
        JSValue on_ok = JS_NewCFunctionData(ctx, &jsOnRequestFulfilled, 1, 0, 1, &id_val);
        JSValue on_err = JS_NewCFunctionData(ctx, &jsOnRequestRejected, 1, 0, 1, &id_val);
        JS_FreeValue(ctx, id_val);
        JSValue args[2] = {on_ok, on_err};
        JSValue then_res = JS_Call(ctx, then_fn, ret, 2, args);
        JS_FreeValue(ctx, on_ok);
        JS_FreeValue(ctx, on_err);
        if (JS_IsException(then_res)) {
          JSValue exc = JS_GetException(ctx);
          const std::string detail = exec::formatJsException(ctx, exc);
          JS_FreeValue(ctx, exc);
          pending_requests.erase(rid);
          req->complete(Error::make(ErrorDomain::Internal, "SCRIPT_PROMISE_ERROR", detail));
        } else {
          JS_FreeValue(ctx, then_res);
          attached_then = true;
        }
      }
      JS_FreeValue(ctx, then_fn);
    }

    if (!attached_then) {
      nlohmann::json out = nlohmann::json::object();
      if (!JS_IsUndefined(ret)) {
        std::string err;
        if (!exec::jsToJson(ctx, ret, out, err, false)) {
          JS_FreeValue(ctx, ret);
          req->complete(Error::make(ErrorDomain::Format, "SCRIPT_RESULT_INVALID", err));
          return;
        }
      }
      JS_FreeValue(ctx, ret);
      req->complete(Result<nlohmann::json>(std::move(out)));
    } else {
      JS_FreeValue(ctx, ret);
    }
    drainMicrotasks(tick_limit_ms);
  }

  // ---- 原生 C 绑定函数（挂载至全局 dsh.*） ----
  static JSValue jsLog(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self) return JS_UNDEFINED;
    std::string level = "INFO";
    int start = 0;
    if (argc >= 1 && JS_IsString(argv[0])) {
      const std::string first = exec::jsToStdString(ctx, argv[0]);
      if (first == "INFO" || first == "WARN" || first == "ERROR") {
        level = first;
        start = 1;
      }
    }
    std::string line;
    for (int i = start; i < argc; ++i) {
      if (i > start) line.push_back(' ');
      if (JS_IsString(argv[i])) {
        line += exec::jsToStdString(ctx, argv[i]);
      } else {
        JSValue s = JS_JSONStringify(ctx, argv[i], JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(s) && JS_IsString(s)) {
          line += exec::jsToStdString(ctx, s);
        } else {
          if (JS_IsException(s)) JS_FreeValue(ctx, JS_GetException(ctx));
          line += exec::jsToStdString(ctx, argv[i]);
        }
        JS_FreeValue(ctx, s);
      }
    }
    self->owner->appendLog(level, line);
    return JS_UNDEFINED;
  }

  static JSValue jsHostCall(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || !self->owner) return JS_ThrowInternalError(ctx, "Runtime unavailable");
    if (argc < 1 || !JS_IsString(argv[0])) {
      return JS_ThrowTypeError(ctx, "dsh.host.call(method, params) requires string method");
    }
    if (self->pending_host_calls.size() >= kMaxPendingHostCalls) {
      return JS_ThrowRangeError(ctx, "Too many concurrent pending host calls");
    }
    const std::string method = exec::jsToStdString(ctx, argv[0]);
    nlohmann::json params = nlohmann::json::object();
    if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
      std::string err;
      if (!exec::jsToJson(ctx, argv[1], params, err, false)) {
        return JS_ThrowTypeError(ctx, "Invalid host call params: %s", err.c_str());
      }
    }

    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) return promise;

    auto host_ctx = self->makeHostContext();
    auto stop_tok = self->owner->runtime_stop_src_.get_token();

    // storage_kv（kv_get/kv_set/kv_delete/kv_keys）与动态槽位注册（dsh/host/slots/*）都是宿主状态操作：
    // 在插件 Actor 线程按 FIFO 同步执行，避免线程池乱序导致旧 kvSet 覆盖新状态、store_sync 倒序或注销后重建。
    if (method.starts_with("dsh/host/kv_") || method.starts_with("dsh/host/slots/")) {
      bool ok = false;
      nlohmann::json res = nlohmann::json::object();
      HostCallError err;
      try {
        res = HostApiDispatcher::dispatchRequest(host_ctx, method, params, stop_tok);
        ok = true;
      } catch (const proto::rpc::JsonRpcErrorException& ex) {
        err = captureHostCallError(ex);
      } catch (const std::exception& ex) {
        err = captureHostCallError(ex);
      }
      bool oom = false;
      if (ok) {
        (void)exec::settleJsPromise(ctx, resolving[0], exec::jsonToJs(ctx, res), oom);
      } else {
        (void)exec::settleJsPromise(ctx, resolving[1], newHostCallError(ctx, err), oom);
      }
      JS_FreeValue(ctx, resolving[0]);
      JS_FreeValue(ctx, resolving[1]);
      return promise;
    }

    const uint64_t call_id = self->next_host_call_id++;
    self->pending_host_calls[call_id] = PendingHostCall{resolving[0], resolving[1]};

    auto weak_owner = self->owner->weak_from_this();
    ThreadPool* pool = self->owner->deps_.pool ? self->owner->deps_.pool : self->owner->owned_pool_.get();

    pool->post([weak_owner, call_id, host_ctx = std::move(host_ctx), method, params = std::move(params),
                stop_tok]() mutable {
      bool ok = false;
      nlohmann::json res = nlohmann::json::object();
      HostCallError err;
      try {
        res = HostApiDispatcher::dispatchRequest(host_ctx, method, params, stop_tok);
        ok = true;
      } catch (const proto::rpc::JsonRpcErrorException& ex) {
        err = captureHostCallError(ex);
      } catch (const std::exception& ex) {
        err = captureHostCallError(ex);
      }
      auto rt_owner = weak_owner.lock();
      if (!rt_owner || rt_owner->stopping_.load(std::memory_order_acquire)) return;
      rt_owner->postActorTask([call_id, ok, res = std::move(res), err = std::move(err)](ActorImpl& a) {
        auto it = a.pending_host_calls.find(call_id);
        if (it == a.pending_host_calls.end()) return;
        PendingHostCall call = it->second;
        a.pending_host_calls.erase(it);
        bool oom = false;
        {
          TickGuard guard(a, ScriptPluginRuntime::kDefaultTickLimitMs);
          if (ok) {
            JSValue val = exec::jsonToJs(a.ctx, res);
            (void)exec::settleJsPromise(a.ctx, call.resolve_fn, val, oom);
          } else {
            (void)exec::settleJsPromise(a.ctx, call.reject_fn, newHostCallError(a.ctx, err), oom);
          }
          JS_FreeValue(a.ctx, call.resolve_fn);
          JS_FreeValue(a.ctx, call.reject_fn);
        }
        a.drainMicrotasks();
      });
    });

    return promise;
  }

  static JSValue jsHostToast(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    nlohmann::json p = {{"message", exec::jsToStdString(ctx, argv[0])}, {"tone", "info"}};
    if (argc >= 2 && JS_IsString(argv[1])) p["tone"] = exec::jsToStdString(ctx, argv[1]);
    if (argc >= 3 && JS_IsObject(argv[2])) {
      nlohmann::json opts;
      std::string err;
      if (exec::jsToJson(ctx, argv[2], opts, err, false) && opts.is_object()) {
        for (auto it = opts.begin(); it != opts.end(); ++it) p[it.key()] = it.value();
      }
    }
    try {
      HostApiDispatcher::dispatchNotification(self->makeHostContext(), "notifications/dsh/toast", p);
    } catch (const std::exception& ex) {
      return JS_ThrowInternalError(ctx, "dsh.host.toast failed: %s", ex.what());
    }
    return JS_UNDEFINED;
  }

  static JSValue jsHostEmitUiEvent(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    nlohmann::json payload = nlohmann::json::object();
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
      std::string err;
      (void)exec::jsToJson(ctx, argv[1], payload, err, false);
    }
    try {
      HostApiDispatcher::dispatchNotification(
          self->makeHostContext(), "notifications/dsh/ui_event",
          {{"topic", exec::jsToStdString(ctx, argv[0])}, {"payload", std::move(payload)}});
    } catch (const std::exception& ex) {
      return JS_ThrowInternalError(ctx, "dsh.host.emitUiEvent failed: %s", ex.what());
    }
    return JS_UNDEFINED;
  }

  static JSValue jsSlotsContribute(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 1 || !JS_IsObject(argv[0])) {
      return JS_ThrowTypeError(ctx, "dsh.slots.contribute(payload) requires an object");
    }
    nlohmann::json payload;
    std::string err;
    if (!exec::jsToJson(ctx, argv[0], payload, err, false)) {
      return JS_ThrowTypeError(ctx, "Invalid slot contribution: %s", err.c_str());
    }
    try {
      HostApiDispatcher::dispatchNotification(
          self->makeHostContext(), "notifications/dsh/contribution_changed", payload);
    } catch (const std::exception& ex) {
      return JS_ThrowInternalError(ctx, "dsh.slots.contribute failed: %s", ex.what());
    }
    return JS_UNDEFINED;
  }

  // dsh.slots.register(options)：SlotCore.register 语义的同步原生绑定，返回幂等 disposer。
  // options.store 若是 defineStore 返回的 StoreSeat（自有属性只有 seatId），这里补上当前 state。
  static JSValue jsSlotsRegister(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || !self->owner) return JS_ThrowInternalError(ctx, "Runtime unavailable");
    if (argc < 1 || !JS_IsObject(argv[0]) || JS_IsNull(argv[0])) {
      return JS_ThrowTypeError(ctx, "dsh.slots.register(options) requires an options object");
    }
    nlohmann::json params = nlohmann::json::object();
    std::string err;
    if (!exec::jsToJson(ctx, argv[0], params, err, false) || !params.is_object()) {
      return JS_ThrowTypeError(ctx, "Invalid slot registration: %s", err.c_str());
    }
    // 第二个参数是组件；.dshn 脚本插件用相对 web_root 的 ESM 模块路径投放 React 组件
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
      if (!JS_IsString(argv[1])) {
        return JS_ThrowTypeError(
            ctx, "dsh.slots.register(options, component) requires a component module path string for script plugins");
      }
      params["component"] = exec::jsToStdString(ctx, argv[1]);
    }
    JSValue store_val = JS_GetPropertyStr(ctx, argv[0], "store");
    if (JS_IsException(store_val)) {
      JS_FreeValue(ctx, JS_GetException(ctx));
      store_val = JS_UNDEFINED;
    }
    if (JS_IsObject(store_val) && !JS_IsNull(store_val) && params.contains("store") && params["store"].is_object()) {
      JSValue state_val = JS_GetPropertyStr(ctx, store_val, "state");
      nlohmann::json state = nlohmann::json::object();
      std::string state_err;
      if (JS_IsException(state_val)) {
        // 取走并报告挂起异常，避免它污染后续 QuickJS 调用
        JSValue exc = JS_GetException(ctx);
        const std::string detail = exec::formatJsException(ctx, exc);
        JS_FreeValue(ctx, exc);
        JS_FreeValue(ctx, state_val);
        JS_FreeValue(ctx, store_val);
        return JS_ThrowPlainError(ctx, "dsh.slots.register failed: store.state getter threw: %s", detail.c_str());
      }
      if (!exec::jsToJson(ctx, state_val, state, state_err, false)) {
        state = nlohmann::json::object();
      }
      JS_FreeValue(ctx, state_val);
      params["store"]["state"] = std::move(state);
    }
    JS_FreeValue(ctx, store_val);

    try {
      const nlohmann::json res = HostApiDispatcher::registerSlot(self->makeHostContext(), params);
      const uint64_t rid = res.value("id", uint64_t{0});
      JSValue rid_val = JS_NewInt64(ctx, static_cast<int64_t>(rid));
      JSValue disposer = JS_NewCFunctionData(ctx, &ActorImpl::jsSlotsDispose, 0, 0, 1, &rid_val);
      JS_FreeValue(ctx, rid_val);
      return disposer;
    } catch (const std::exception& ex) {
      // quickjs-ng 将 InternalError 标记为不可捕获；注册冲突/校验失败必须是脚本可 try/catch 的普通 Error（register 抛 Error）
      return JS_ThrowPlainError(ctx, "dsh.slots.register failed: %s", ex.what());
    }
  }

  static JSValue jsSlotsDispose(JSContext* ctx,
                                JSValueConst,
                                int /*argc*/,
                                JSValueConst* /*argv*/,
                                int /*magic*/,
                                JSValue* func_data) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    int64_t rid = 0;
    JS_ToInt64(ctx, &rid, func_data[0]);
    if (!self || !self->owner || rid <= 0) return JS_UNDEFINED;
    try {
      (void)HostApiDispatcher::unregisterSlot(self->makeHostContext(), static_cast<uint64_t>(rid));
    } catch (const std::exception& ex) {
      self->owner->appendLog("ERROR", std::string("dsh.slots disposer failed: ") + ex.what());
    }
    return JS_UNDEFINED;
  }

  static JSValue jsSlotsOnAction(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 1 || !JS_IsFunction(ctx, argv[0])) {
      return JS_ThrowTypeError(ctx, "dsh.slots.onAction(fn) requires a function");
    }
    self->event_listeners["slot_action"].push_back(JS_DupValue(ctx, argv[0]));
    return JS_UNDEFINED;
  }

  static JSValue jsSlotsIsDeclared(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    const std::string name = exec::jsToStdString(ctx, argv[0]);
    return JS_NewBool(ctx, HostApiDispatcher::isSlotDeclared(name));
  }

  static JSValue registerNamedHandler(JSContext* ctx,
                                      int argc,
                                      JSValueConst* argv,
                                      std::unordered_map<std::string, JSValue>& map,
                                      bool canonicalize_hook,
                                      const char* sig) {
    if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
      return JS_ThrowTypeError(ctx, "%s requires (string, function)", sig);
    }
    std::string key = exec::jsToStdString(ctx, argv[0]);
    if (canonicalize_hook) key = canonicalHookName(key);
    if (auto it = map.find(key); it != map.end()) JS_FreeValue(ctx, it->second);
    map[std::move(key)] = JS_DupValue(ctx, argv[1]);
    return JS_UNDEFINED;
  }

  static JSValue jsUiHandle(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    return self ? registerNamedHandler(ctx, argc, argv, self->ui_handlers, false, "dsh.ui.handle") : JS_UNDEFINED;
  }

  static JSValue jsToolsAdd(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 2 || !JS_IsObject(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
      return JS_ThrowTypeError(ctx, "dsh.tools.add(def, fn) requires (object, function)");
    }
    nlohmann::json def;
    std::string err;
    if (!exec::jsToJson(ctx, argv[0], def, err, false) || !def.is_object()) {
      return JS_ThrowTypeError(ctx, "Invalid tool definition: %s", err.c_str());
    }
    auto strField = [&](const char* key) -> std::string {
      auto it = def.find(key);
      return (it != def.end() && it->is_string()) ? it->get<std::string>() : std::string{};
    };
    const std::string name = strField("name");
    if (name.empty()) return JS_ThrowTypeError(ctx, "Tool definition requires non-empty name");
    const std::string desc = strField("description");
    bool read_only = false;
    if (auto it = def.find("readOnly"); it != def.end() && it->is_boolean()) {
      read_only = it->get<bool>();
    } else if (auto it2 = def.find("read_only"); it2 != def.end() && it2->is_boolean()) {
      read_only = it2->get<bool>();
    }
    nlohmann::json schema = (def.contains("inputSchema") && def["inputSchema"].is_object())
                                ? def["inputSchema"]
                                : nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}};

    try {
      if (auto it = self->tool_handlers.find(name); it != self->tool_handlers.end()) {
        JS_FreeValue(ctx, it->second);
      }
      self->tool_handlers[name] = JS_DupValue(ctx, argv[1]);

      // 实时注册至宿主 ToolRegistry，并在卸载时统一注销
      const std::string qname = proto::McpClient::formatQualifiedToolName(self->owner->spec_.plugin_id, name);
      const bool disabled = self->owner->spec_.disabled_tools.contains(qname);
      if (self->owner->deps_.record_component) {
        self->owner->deps_.record_component({"tool", qname, desc, !disabled, true});
      }
      if (!disabled && self->owner->deps_.tools) {
        auto adapter = std::make_shared<ScriptMcpToolAdapter>(
            self->owner->weak_from_this(), name, read_only, llm::ToolSchema{qname, desc, std::move(schema)});
        self->owner->deps_.tools->registerTool(std::move(adapter));
        std::scoped_lock lk(self->owner->tools_mu_);
        if (std::find(self->owner->mounted_tool_names_.begin(), self->owner->mounted_tool_names_.end(), qname) ==
            self->owner->mounted_tool_names_.end()) {
          self->owner->mounted_tool_names_.push_back(qname);
        }
      }
    } catch (const std::exception& ex) {
      return JS_ThrowInternalError(ctx, "dsh.tools.add failed: %s", ex.what());
    }
    return JS_UNDEFINED;
  }

  static JSValue jsHooksAdd(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    return self ? registerNamedHandler(ctx, argc, argv, self->hook_handlers, true, "dsh.hooks.add") : JS_UNDEFINED;
  }

  static JSValue jsCommandsAdd(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    return self ? registerNamedHandler(ctx, argc, argv, self->command_handlers, false, "dsh.commands.add") : JS_UNDEFINED;
  }

  static JSValue jsOnEvent(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 2 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
      return JS_ThrowTypeError(ctx, "dsh.on(event, fn) requires (string, function)");
    }
    const std::string ev = exec::jsToStdString(ctx, argv[0]);
    self->event_listeners[ev].push_back(JS_DupValue(ctx, argv[1]));
    return JS_UNDEFINED;
  }

  static JSValue jsSetTimeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 1 || !JS_IsFunction(ctx, argv[0])) {
      return JS_ThrowTypeError(ctx, "setTimeout(fn, ms) requires a function");
    }
    if (self->timers.size() >= kMaxActiveTimers) {
      return JS_ThrowRangeError(ctx, "Too many active timers");
    }
    int64_t delay_ms = 0;
    if (argc >= 2) (void)JS_ToInt64(ctx, &delay_ms, argv[1]);
    delay_ms = std::clamp<int64_t>(delay_ms, 0, 3'600'000);
    const uint64_t tid = self->next_timer_id++;
    self->timers.push_back(
        ActiveTimer{tid, std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms),
                    JS_DupValue(ctx, argv[0])});
    return JS_NewInt64(ctx, static_cast<int64_t>(tid));
  }

  static JSValue jsClearTimeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* self = static_cast<ActorImpl*>(JS_GetContextOpaque(ctx));
    if (!self || argc < 1) return JS_UNDEFINED;
    int64_t tid = 0;
    if (JS_ToInt64(ctx, &tid, argv[0]) != 0) return JS_UNDEFINED;
    for (auto it = self->timers.begin(); it != self->timers.end(); ++it) {
      if (it->id == static_cast<uint64_t>(tid)) {
        JS_FreeValue(ctx, it->callback);
        self->timers.erase(it);
        break;
      }
    }
    return JS_UNDEFINED;
  }

  bool installGlobals() {
    JSValue global = JS_GetGlobalObject(ctx);
    dsh_obj = JS_NewObject(ctx);

    JS_SetPropertyStr(ctx, dsh_obj, "pluginId",
                      JS_NewStringLen(ctx, owner->spec_.plugin_id.data(), owner->spec_.plugin_id.size()));
    JS_SetPropertyStr(ctx, dsh_obj, "config", exec::jsonToJs(ctx, owner->spec_.initial_config));
    JS_SetPropertyStr(ctx, dsh_obj, "theme", JS_NewString(ctx, owner->spec_.dark_theme ? "dark" : "light"));
    JS_SetPropertyStr(ctx, dsh_obj, "lang", JS_NewString(ctx, owner->spec_.english ? "en" : "zh"));
    JS_SetPropertyStr(ctx, dsh_obj, "log", JS_NewCFunction(ctx, &jsLog, "log", 1));
    JS_SetPropertyStr(ctx, dsh_obj, "on", JS_NewCFunction(ctx, &jsOnEvent, "on", 2));

    JSValue host_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, host_obj, "call", JS_NewCFunction(ctx, &jsHostCall, "call", 2));
    JS_SetPropertyStr(ctx, host_obj, "toast", JS_NewCFunction(ctx, &jsHostToast, "toast", 3));
    JS_SetPropertyStr(ctx, host_obj, "emitUiEvent", JS_NewCFunction(ctx, &jsHostEmitUiEvent, "emitUiEvent", 2));
    JS_SetPropertyStr(ctx, dsh_obj, "host", host_obj);

    JSValue slots_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slots_obj, "contribute", JS_NewCFunction(ctx, &jsSlotsContribute, "contribute", 1));
    JS_SetPropertyStr(ctx, slots_obj, "register", JS_NewCFunction(ctx, &jsSlotsRegister, "register", 1));
    JS_SetPropertyStr(ctx, slots_obj, "onAction", JS_NewCFunction(ctx, &jsSlotsOnAction, "onAction", 1));
    JS_SetPropertyStr(ctx, slots_obj, "isDeclared", JS_NewCFunction(ctx, &jsSlotsIsDeclared, "isDeclared", 1));
    JS_SetPropertyStr(ctx, dsh_obj, "slots", slots_obj);

    JSValue ui_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ui_obj, "handle", JS_NewCFunction(ctx, &jsUiHandle, "handle", 2));
    JS_SetPropertyStr(ctx, dsh_obj, "ui", ui_obj);

    JSValue tools_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, tools_obj, "add", JS_NewCFunction(ctx, &jsToolsAdd, "add", 2));
    JS_SetPropertyStr(ctx, dsh_obj, "tools", tools_obj);

    JSValue hooks_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, hooks_obj, "add", JS_NewCFunction(ctx, &jsHooksAdd, "add", 2));
    JS_SetPropertyStr(ctx, dsh_obj, "hooks", hooks_obj);

    JSValue cmds_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, cmds_obj, "add", JS_NewCFunction(ctx, &jsCommandsAdd, "add", 2));
    JS_SetPropertyStr(ctx, dsh_obj, "commands", cmds_obj);

    JS_SetPropertyStr(ctx, global, "dsh", JS_DupValue(ctx, dsh_obj));
    JS_SetPropertyStr(ctx, global, "setTimeout", JS_NewCFunction(ctx, &jsSetTimeout, "setTimeout", 2));
    JS_SetPropertyStr(ctx, global, "clearTimeout", JS_NewCFunction(ctx, &jsClearTimeout, "clearTimeout", 1));
    JS_FreeValue(ctx, global);

    JSValue boot = JS_Eval(ctx, kScriptBootstrapJs, std::strlen(kScriptBootstrapJs), "<dsh-bootstrap>",
                           JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(boot)) {
      JSValue exc = JS_GetException(ctx);
      logException("bootstrap", exc);
      JS_FreeValue(ctx, exc);
      return false;
    }
    JS_FreeValue(ctx, boot);
    return true;
  }

  void fireEvent(const std::string& name, std::vector<JSValue> owned_args) {
    auto it = event_listeners.find(name);
    if (it == event_listeners.end() || it->second.empty()) {
      for (auto& a : owned_args) JS_FreeValue(ctx, a);
      return;
    }
    std::vector<JSValue> fns;
    fns.reserve(it->second.size());
    for (auto& f : it->second) fns.push_back(JS_DupValue(ctx, f));
    {
      TickGuard guard(*this, ScriptPluginRuntime::kDefaultTickLimitMs);
      for (auto& f : fns) {
        JSValue r = JS_Call(ctx, f, JS_UNDEFINED, static_cast<int>(owned_args.size()),
                            owned_args.empty() ? nullptr : owned_args.data());
        if (JS_IsException(r)) {
          JSValue exc = JS_GetException(ctx);
          logException("event:" + name, exc);
          JS_FreeValue(ctx, exc);
        } else {
          JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, f);
      }
      for (auto& a : owned_args) JS_FreeValue(ctx, a);
    }
    drainMicrotasks();
  }

  void fireDueTimers() {
    if (timers.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    std::vector<JSValue> due;
    for (auto it = timers.begin(); it != timers.end();) {
      if (it->fire_at <= now) {
        due.push_back(it->callback);
        it = timers.erase(it);
      } else {
        ++it;
      }
    }
    if (due.empty()) return;
    {
      TickGuard guard(*this, ScriptPluginRuntime::kDefaultTickLimitMs);
      for (auto& fn : due) {
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 0, nullptr);
        if (JS_IsException(r)) {
          JSValue exc = JS_GetException(ctx);
          logException("timer", exc);
          JS_FreeValue(ctx, exc);
        } else {
          JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, fn);
      }
    }
    drainMicrotasks();
  }

  void cleanupAllJsValues() {
    auto freeMap = [this](auto& m) {
      for (auto& [_, v] : m) JS_FreeValue(ctx, v);
      m.clear();
    };
    for (auto& [_, req] : pending_requests) {
      req->complete(Error::make(ErrorDomain::Cancelled, "PLUGIN_SHUTDOWN", "Script plugin runtime stopped"));
    }
    pending_requests.clear();
    for (auto& [_, hc] : pending_host_calls) {
      JS_FreeValue(ctx, hc.resolve_fn);
      JS_FreeValue(ctx, hc.reject_fn);
    }
    pending_host_calls.clear();
    for (auto& t : timers) JS_FreeValue(ctx, t.callback);
    timers.clear();
    freeMap(ui_handlers);
    freeMap(tool_handlers);
    freeMap(hook_handlers);
    freeMap(command_handlers);
    for (auto& [_, vec] : event_listeners) {
      for (auto& v : vec) JS_FreeValue(ctx, v);
    }
    event_listeners.clear();
    if (!JS_IsUndefined(dsh_obj)) {
      JS_FreeValue(ctx, dsh_obj);
      dsh_obj = JS_UNDEFINED;
    }
  }
};

}  // namespace dsh::plugin
