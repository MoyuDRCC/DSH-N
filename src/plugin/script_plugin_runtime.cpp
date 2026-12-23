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

ScriptPluginRuntime::ScriptPluginRuntime(LaunchSpec spec, HostDeps deps)
    : spec_(std::move(spec)), deps_(std::move(deps)) {
  if (!deps_.pool) {
    owned_pool_ = std::make_unique<ThreadPool>(2);
  }
}

ScriptPluginRuntime::~ScriptPluginRuntime() {
  shutdown();
}

void ScriptPluginRuntime::appendLog(std::string_view level, std::string_view text) {
  std::scoped_lock lk(log_mu_);
  log_ring_.push_back('[');
  log_ring_.append(level);
  log_ring_.append("] ");
  log_ring_.append(text);
  if (log_ring_.empty() || log_ring_.back() != '\n') log_ring_.push_back('\n');
  if (log_ring_.size() > kMaxLogRingBytes) {
    log_ring_.erase(0, log_ring_.size() - kMaxLogRingBytes);
  }
}

std::string ScriptPluginRuntime::recentLogs() const {
  std::scoped_lock lk(log_mu_);
  return log_ring_;
}

void ScriptPluginRuntime::postActorTask(std::function<void(ActorImpl&)> fn) {
  if (stopping_.load(std::memory_order_acquire)) return;
  {
    std::scoped_lock lk(queue_mu_);
    if (stopping_.load(std::memory_order_acquire)) return;
    queue_.push_back(std::move(fn));
  }
  queue_cv_.notify_one();
}

Result<nlohmann::json> ScriptPluginRuntime::awaitActorRequest(const std::shared_ptr<PendingRequest>& req,
                                                              std::stop_token stop,
                                                              int64_t timeout_ms) {
  std::stop_callback cb(stop, [req]() {
    req->complete(Error::make(ErrorDomain::Cancelled, "CANCELLED", "Request cancelled"));
  });
  std::stop_callback rt_cb(runtime_stop_src_.get_token(), [req]() {
    req->complete(Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPED", "Script plugin stopped"));
  });

  std::unique_lock lk(req->mu);
  const bool finished = req->cv.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(50, timeout_ms)),
                                         [&req]() { return req->done; });
  if (!finished) {
    return Error::make(ErrorDomain::Internal, "SCRIPT_TIMEOUT", "Script plugin call timed out");
  }
  return req->result;
}

Result<void> ScriptPluginRuntime::start(std::stop_token stop) {
  if (started_.exchange(true, std::memory_order_acq_rel)) return Result<void>::success();
  auto init_req = std::make_shared<PendingRequest>();
  actor_thread_ = std::thread([this, init_req]() { actorThreadMain(init_req); });

  auto r = awaitActorRequest(init_req, stop, 5'000);
  if (!r) {
    shutdown();
    return r.error();
  }
  emitSubscribedInitialSnapshots();
  return Result<void>::success();
}

void ScriptPluginRuntime::actorThreadMain(std::shared_ptr<PendingRequest> init_req) {
  ActorImpl actor;
  actor.owner = this;
  actor.rt = JS_NewRuntime();
  if (!actor.rt) {
    init_req->complete(Error::make(ErrorDomain::Internal, "QJS_INIT_FAILED", "Failed to create JSRuntime"));
    return;
  }
  JS_SetMemoryLimit(actor.rt, kMemoryLimitBytes);
  JS_SetMaxStackSize(actor.rt, kMaxStackBytes);
  JS_SetInterruptHandler(actor.rt, &ActorImpl::onInterrupt, &actor);

  actor.ctx = JS_NewContext(actor.rt);
  if (!actor.ctx) {
    JS_FreeRuntime(actor.rt);
    init_req->complete(Error::make(ErrorDomain::Internal, "QJS_CTX_FAILED", "Failed to create JSContext"));
    return;
  }
  JS_SetContextOpaque(actor.ctx, &actor);

  const std::string source = readScriptFileUtf8(spec_.entry_path);
  if (source.empty()) {
    JS_FreeContext(actor.ctx);
    JS_FreeRuntime(actor.rt);
    init_req->complete(Error::make(ErrorDomain::Io, "SCRIPT_ENTRY_EMPTY",
                                   "Cannot read script entry: " + utf::wideToUtf8(spec_.entry_path.wstring())));
    return;
  }

  if (!actor.installGlobals()) {
    actor.cleanupAllJsValues();
    JS_FreeContext(actor.ctx);
    JS_FreeRuntime(actor.rt);
    init_req->complete(Error::make(ErrorDomain::Internal, "QJS_BOOTSTRAP_FAILED", "Failed to install dsh globals"));
    return;
  }

  // 加载并执行插件入口脚本（受 1000ms 死循环中断保护）
  {
    ActorImpl::TickGuard guard(actor, kDefaultTickLimitMs);
    const std::string filename = utf::wideToUtf8(spec_.entry_path.filename().wstring());
    JSValue val = JS_Eval(actor.ctx, source.data(), source.size(), filename.c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(val)) {
      JSValue exc = JS_GetException(actor.ctx);
      const std::string detail = exec::formatJsException(actor.ctx, exc);
      appendLog("ERROR", "Entry eval failed: " + detail);
      JS_FreeValue(actor.ctx, exc);
      actor.cleanupAllJsValues();
      JS_FreeContext(actor.ctx);
      JS_FreeRuntime(actor.rt);
      init_req->complete(Error::make(ErrorDomain::Internal, "SCRIPT_LOAD_FAILED", detail));
      return;
    }
    JS_FreeValue(actor.ctx, val);
  }
  actor.drainMicrotasks();
  init_req->complete(Result<nlohmann::json>(nlohmann::json::object()));

  // Actor 主事件循环：同时驱动外部调用队列与 setTimeout 定时器
  while (!stopping_.load(std::memory_order_acquire)) {
    std::function<void(ActorImpl&)> task;
    {
      std::unique_lock lk(queue_mu_);
      if (queue_.empty() && !stopping_.load(std::memory_order_acquire)) {
        if (!actor.timers.empty()) {
          auto earliest = actor.timers.front().fire_at;
          for (const auto& t : actor.timers) {
            if (t.fire_at < earliest) earliest = t.fire_at;
          }
          queue_cv_.wait_until(lk, earliest, [this]() {
            return !queue_.empty() || stopping_.load(std::memory_order_acquire);
          });
        } else {
          queue_cv_.wait(lk, [this]() {
            return !queue_.empty() || stopping_.load(std::memory_order_acquire);
          });
        }
      }
      if (!queue_.empty()) {
        task = std::move(queue_.front());
        queue_.pop_front();
      }
    }
    if (stopping_.load(std::memory_order_acquire)) break;
    if (task) task(actor);
    if (!stopping_.load(std::memory_order_acquire)) actor.fireDueTimers();
  }

  // 优雅退出：在严格 300ms 限时内触发 shutdown 监听并彻底释放全部 JS 持久引用后再销毁 Runtime
  actor.in_shutdown_hook = true;
  if (auto it = actor.event_listeners.find("shutdown"); it != actor.event_listeners.end() && !it->second.empty()) {
    ActorImpl::TickGuard guard(actor, 300);
    for (auto& f : it->second) {
      JSValue r = JS_Call(actor.ctx, f, JS_UNDEFINED, 0, nullptr);
      if (JS_IsException(r)) {
        JSValue exc = JS_GetException(actor.ctx);
        actor.logException("event:shutdown", exc);
        JS_FreeValue(actor.ctx, exc);
      } else {
        JS_FreeValue(actor.ctx, r);
      }
    }
  }
  actor.in_shutdown_hook = false;
  actor.cleanupAllJsValues();
  JS_RunGC(actor.rt);
  JS_FreeContext(actor.ctx);
  JS_FreeRuntime(actor.rt);
}


}  // namespace dsh::plugin
