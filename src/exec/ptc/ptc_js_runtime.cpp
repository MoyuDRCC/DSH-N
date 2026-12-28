#include "exec/ptc/ptc_js_runtime.h"

#include "exec/ptc/qjs_ts_compiler.h"
#include "exec/ptc/qjs_value_bridge.h"
#include "quickjs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::exec {

namespace {

constexpr size_t kPtcMemoryLimitBytes = 64u * 1024u * 1024u;
constexpr size_t kPtcStackLimitBytes = 2u * 1024u * 1024u;
constexpr size_t kPtcGcThresholdBytes = 4u * 1024u * 1024u;
constexpr size_t kMaxSessionEnvs = 16;
constexpr size_t kMaxPendingWaveCalls = 256;

std::atomic<size_t> g_live_ptc_runtime_bytes{0};

struct PendingToolCall {
  std::string tool_name;
  nlohmann::json args = nlohmann::json::object();
  JSValue resolve_fn = JS_UNDEFINED;
  JSValue reject_fn = JS_UNDEFINED;
};

struct PtcRunContext {
  agent::IPtcHostBridge* bridge = nullptr;
  std::stop_token stop;
  std::chrono::steady_clock::time_point deadline;
  std::vector<PendingToolCall> pending_calls;
  std::string latched_abort_code;
  std::string latched_abort_msg;
  bool oom_tripped = false;

  const char* pollAbort() {
    if (!latched_abort_msg.empty()) return latched_abort_msg.c_str();
    if (stop.stop_requested()) {
      latched_abort_code = "ABORTED";
      latched_abort_msg = "Error: tool call aborted";
      return latched_abort_msg.c_str();
    }
    if (std::chrono::steady_clock::now() > deadline) {
      latched_abort_code = "CODE_RUN_TIMEOUT";
      latched_abort_msg = "CODE_RUN_TIMEOUT: run_code exceeded its execution timeout";
      return latched_abort_msg.c_str();
    }
    if (bridge) {
      std::string br = bridge->abortReason();
      if (!br.empty()) {
        if (br.starts_with("ABORTED")) latched_abort_code = "ABORTED";
        else if (br.starts_with("CODE_RUN_TIMEOUT")) latched_abort_code = "CODE_RUN_TIMEOUT";
        else latched_abort_code = "CODE_RUN_FAILED";
        latched_abort_msg = std::move(br);
        return latched_abort_msg.c_str();
      }
    }
    return nullptr;
  }

  void freePendingCallbacks(JSContext* ctx) {
    for (auto& c : pending_calls) {
      JS_FreeValue(ctx, c.resolve_fn);
      JS_FreeValue(ctx, c.reject_fn);
    }
    pending_calls.clear();
  }
};

// QuickJS 字节码回边硬中断回调：返回非零触发不可被 JS try/catch 捕获的 InternalError
int onPtcJsInterrupt(JSContext* /*ctx*/, void* opaque) {
  auto* run_ctx = static_cast<PtcRunContext*>(opaque);
  if (!run_ctx) return 0;
  return run_ctx->pollAbort() != nullptr ? 1 : 0;
}

JSValue hostInvokeJs(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
  auto* run_ctx = static_cast<PtcRunContext*>(JS_GetContextOpaque(ctx));
  if (!run_ctx || !run_ctx->bridge) {
    return JS_ThrowInternalError(ctx, "PTC host context unavailable");
  }
  if (const char* ab = run_ctx->pollAbort(); ab != nullptr) {
    return JS_ThrowInternalError(ctx, "%s", ab);
  }
  if (argc < 1 || !JS_IsString(argv[0])) {
    return JS_ThrowTypeError(ctx, "tools.<name> requires a tool name");
  }
  if (run_ctx->pending_calls.size() >= kMaxPendingWaveCalls) {
    run_ctx->latched_abort_code = "CODE_RUN_FAILED";
    run_ctx->latched_abort_msg =
        "CODE_RUN_FAILED: too many unawaited pending tool calls in a single tick (" +
        std::to_string(kMaxPendingWaveCalls) + " limit)";
    return JS_ThrowInternalError(ctx, "%s", run_ctx->latched_abort_msg.c_str());
  }

  const std::string tool_name = jsToStdString(ctx, argv[0]);
  nlohmann::json args_json = nlohmann::json::object();
  std::string arg_err;
  bool arg_ok = true;
  if (argc >= 2 && !JS_IsUndefined(argv[1])) {
    if (!JS_IsObject(argv[1]) || JS_IsArray(argv[1]) || JS_IsFunction(ctx, argv[1])) {
      arg_ok = false;
      arg_err = "tool arguments must be a plain JSON object (e.g. `{}`)";
    } else {
      arg_ok = jsToJson(ctx, argv[1], args_json, arg_err, /*strict_lossless=*/true);
    }
  }

  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) return promise;

  if (!arg_ok) {
    JSValue err_obj = makeJsToolCallError(ctx, tool_name, "Invalid arguments: " + arg_err);
    const bool settled = settleJsPromise(ctx, resolving[1], err_obj, run_ctx->oom_tripped);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    if (!settled) {
      JS_FreeValue(ctx, promise);
      return JS_ThrowInternalError(ctx, "Failed to reject tool promise");
    }
    return promise;
  }

  run_ctx->pending_calls.push_back(PendingToolCall{
      tool_name,
      std::move(args_json),
      resolving[0],
      resolving[1],
  });
  return promise;
}

JSValue hostInspectTextJs(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
  auto* run_ctx = static_cast<PtcRunContext*>(JS_GetContextOpaque(ctx));
  if (!run_ctx || !run_ctx->bridge || argc < 1) return JS_UNDEFINED;
  const std::string text = jsToStdString(ctx, argv[0]);
  run_ctx->bridge->recordInspectText(text);
  return JS_UNDEFINED;
}

JSValue hostInspectImageJs(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
  auto* run_ctx = static_cast<PtcRunContext*>(JS_GetContextOpaque(ctx));
  if (!run_ctx || !run_ctx->bridge || argc < 1) return JS_UNDEFINED;
  const std::string id = jsToStdString(ctx, argv[0]);
  const std::string mime = (argc >= 2 && JS_IsString(argv[1])) ? jsToStdString(ctx, argv[1]) : "image/png";
  if (!id.empty()) run_ctx->bridge->recordInspectImage(id, mime);
  return JS_UNDEFINED;
}

JSValue hostPrintJs(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
  auto* run_ctx = static_cast<PtcRunContext*>(JS_GetContextOpaque(ctx));
  if (!run_ctx || !run_ctx->bridge || argc < 1) return JS_UNDEFINED;
  const std::string text = jsToStdString(ctx, argv[0]);
  run_ctx->bridge->recordPrintOutput(text);
  return JS_UNDEFINED;
}

// 单个 Agent owner 专属的常驻 QuickJS 环境（每个常驻环境独立 JSRuntime，避免跨 owner 锁竞争）
struct SessionJsEnv {
  std::string session_id;   // 所属会话（state-lost 通知按会话 id 投递）
  std::string owner_key;    // 常驻环境键：Agent owner token
  JSRuntime* rt = nullptr;
  JSContext* ctx = nullptr;
  std::vector<std::pair<std::string, std::string>> bindings;  // (name, kind)
  std::unordered_set<std::string> installed_facades;
  // 当前会话可见的宿主 ES 模块；QuickJS 只从该白名单解析动态 import，不访问文件系统
  std::unordered_map<std::string, std::string> host_modules;
  uint64_t lru_tick = 0;
  size_t last_malloc_bytes = 0;
  bool busy = false;
  bool pending_dispose = false;
  bool pending_dispose_silent = false;
  bool has_state = false;

  ~SessionJsEnv() {
    if (last_malloc_bytes > 0) {
      g_live_ptc_runtime_bytes.fetch_sub(
          std::min(last_malloc_bytes, g_live_ptc_runtime_bytes.load(std::memory_order_relaxed)),
          std::memory_order_relaxed);
      last_malloc_bytes = 0;
    }
    if (rt) JS_UpdateStackTop(rt);
    if (ctx) {
      JS_FreeContext(ctx);
      ctx = nullptr;
    }
    if (rt) {
      JS_FreeRuntime(rt);
      rt = nullptr;
    }
  }

  void refreshMemoryMetric() {
    if (!rt) return;
    JSMemoryUsage usage{};
    JS_ComputeMemoryUsage(rt, &usage);
    const size_t cur = usage.malloc_size > 0 ? static_cast<size_t>(usage.malloc_size) : 0u;
    if (cur >= last_malloc_bytes) {
      g_live_ptc_runtime_bytes.fetch_add(cur - last_malloc_bytes, std::memory_order_relaxed);
    } else {
      const size_t diff = last_malloc_bytes - cur;
      g_live_ptc_runtime_bytes.fetch_sub(
          std::min(diff, g_live_ptc_runtime_bytes.load(std::memory_order_relaxed)),
          std::memory_order_relaxed);
    }
    last_malloc_bytes = cur;
  }
};

// 宿主模块只按完整 specifier 精确匹配；不做路径归一化，也不允许读取任意文件
char* normalizePtcHostModule(JSContext* ctx, const char* /*base*/, const char* module_name, void* /*opaque*/) {
  return js_strdup(ctx, module_name ? module_name : "");
}

JSModuleDef* loadPtcHostModule(JSContext* ctx, const char* module_name, void* opaque) {
  auto* env = static_cast<SessionJsEnv*>(opaque);
  if (!env) {
    JS_ThrowReferenceError(ctx, "could not load module '%s'", module_name ? module_name : "");
    return nullptr;
  }
  const auto it = env->host_modules.find(module_name ? module_name : "");
  if (it == env->host_modules.end()) {
    JS_ThrowReferenceError(ctx, "could not load module '%s'", module_name ? module_name : "");
    return nullptr;
  }
  JSValue module = JS_Eval(ctx, it->second.c_str(), it->second.size(), module_name,
                           JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
  if (JS_IsException(module)) return nullptr;
  auto* def = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(module));
  JS_FreeValue(ctx, module);
  return def;
}

std::shared_ptr<SessionJsEnv> createFreshSessionEnv(std::string& err_out) {
  auto env = std::make_shared<SessionJsEnv>();
  env->rt = JS_NewRuntime();
  if (!env->rt) {
    err_out = "Failed to create QuickJS runtime";
    return nullptr;
  }
  JS_SetMemoryLimit(env->rt, kPtcMemoryLimitBytes);
  JS_SetMaxStackSize(env->rt, kPtcStackLimitBytes);
  JS_UpdateStackTop(env->rt);

  env->ctx = JS_NewContext(env->rt);
  if (!env->ctx) {
    err_out = "Failed to create QuickJS context";
    return nullptr;
  }
  JS_SetModuleLoaderFunc(env->rt, &normalizePtcHostModule, &loadPtcHostModule, env.get());

  JSValue global = JS_GetGlobalObject(env->ctx);
  JSValue host_obj = JS_NewObject(env->ctx);
  JS_SetPropertyStr(env->ctx, host_obj, "invoke", JS_NewCFunction(env->ctx, &hostInvokeJs, "invoke", 2));
  JS_SetPropertyStr(env->ctx, host_obj, "inspectText", JS_NewCFunction(env->ctx, &hostInspectTextJs, "inspectText", 1));
  JS_SetPropertyStr(env->ctx, host_obj, "inspectImage", JS_NewCFunction(env->ctx, &hostInspectImageJs, "inspectImage", 2));
  JS_SetPropertyStr(env->ctx, host_obj, "print", JS_NewCFunction(env->ctx, &hostPrintJs, "print", 1));
  JS_SetPropertyStr(env->ctx, global, "__ptc_host", host_obj);
  JS_FreeValue(env->ctx, global);

  if (!installPtcJsBootstrap(env->ctx)) {
    JSValue exc = JS_GetException(env->ctx);
    err_out = "Failed to initialize PTC JS bootstrap: " + formatJsException(env->ctx, exc);
    JS_FreeValue(env->ctx, exc);
    return nullptr;
  }
  env->refreshMemoryMetric();
  return env;
}

// 执行结束后将 capture 数组中已完成初始化的顶层变量回写至 __ptc_vars 并立即释放当次闭包
void harvestScopedReplBindings(JSContext* ctx,
                               JSValueConst capture_arr,
                               std::vector<std::pair<std::string, std::string>>& bindings) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue vars_obj = JS_GetPropertyStr(ctx, global, "__ptc_vars");
  JS_FreeValue(ctx, global);
  if (!JS_IsObject(vars_obj)) {
    JS_FreeValue(ctx, vars_obj);
    return;
  }

  std::unordered_map<std::string, std::string> prev_kinds;
  for (const auto& [k, v] : bindings) prev_kinds[k] = v;

  JSValue len_v = JS_GetPropertyStr(ctx, capture_arr, "length");
  int64_t len = 0;
  const bool ok_len = !JS_IsException(len_v) && JS_ToInt64(ctx, &len, len_v) == 0 && len > 0;
  JS_FreeValue(ctx, len_v);

  std::vector<std::pair<std::string, std::string>> next_bindings;
  std::unordered_set<std::string> seen;

  if (ok_len) {
    next_bindings.reserve(static_cast<size_t>(len));
    for (int64_t i = 0; i < len; ++i) {
      JSValue entry = JS_GetPropertyUint32(ctx, capture_arr, static_cast<uint32_t>(i));
      if (!JS_IsArray(entry)) {
        JS_FreeValue(ctx, entry);
        continue;
      }
      JSValue name_v = JS_GetPropertyUint32(ctx, entry, 0);
      JSValue kind_v = JS_GetPropertyUint32(ctx, entry, 1);
      JSValue getter_v = JS_GetPropertyUint32(ctx, entry, 2);
      const std::string name = jsToStdString(ctx, name_v);
      const std::string kind = jsToStdString(ctx, kind_v);
      JS_FreeValue(ctx, name_v);
      JS_FreeValue(ctx, kind_v);

      if (!name.empty() && JS_IsFunction(ctx, getter_v)) {
        JSValue val = JS_Call(ctx, getter_v, JS_UNDEFINED, 0, nullptr);
        if (!JS_IsException(val)) {
          // JS_SetPropertyStr 接管 val 所有权
          (void)JS_SetPropertyStr(ctx, vars_obj, name.c_str(), val);
          if (seen.insert(name).second) {
            next_bindings.emplace_back(name, kind.empty() ? "let" : kind);
          }
        } else {
          // 尚未初始化（TDZ）的新声明不覆盖旧值；若旧值已存在则予以保留
          JSValue exc = JS_GetException(ctx);
          JS_FreeValue(ctx, exc);
          if (auto pit = prev_kinds.find(name); pit != prev_kinds.end() && seen.insert(name).second) {
            next_bindings.emplace_back(name, pit->second);
          }
        }
      }
      JS_FreeValue(ctx, getter_v);
      JS_FreeValue(ctx, entry);
    }
  }

  // 保留此前已存在于 __ptc_vars 且本次未覆盖的变量记录
  for (const auto& [k, v] : bindings) {
    if (seen.insert(k).second) next_bindings.emplace_back(k, v);
  }
  bindings = std::move(next_bindings);

  // 立刻清空 capture_arr，断开对当次函数词法环境的闭包引用，防止大对象滞留
  (void)JS_SetPropertyStr(ctx, capture_arr, "length", JS_NewInt32(ctx, 0));
  JS_FreeValue(ctx, vars_obj);
}

class QuickJsPtcRuntime final : public agent::IPtcRuntime {
public:
  std::string_view language() const noexcept override { return "typescript"; }

  void setStateLostCallback(std::function<void(std::string_view session_id)> cb) override {
    std::scoped_lock lk(state_mu_);
    on_state_lost_ = std::move(cb);
  }

  bool consumeStateLost(std::string_view session_id) override {
    if (session_id.empty()) return false;
    std::scoped_lock lk(state_mu_);
    return state_lost_sessions_.erase(std::string(session_id)) > 0;
  }

  void disposeSession(std::string_view session_id) override {
    std::vector<std::string> keys;
    {
      std::scoped_lock lk(state_mu_);
      for (const auto& [key, env] : sessions_) {
        if (env && env->session_id == session_id) keys.push_back(key);
      }
    }
    for (const auto& key : keys) disposeOwnerInternal(key, true);
  }

  void releaseOwner(std::string_view owner_key) override {
    if (owner_key.empty()) return;
    disposeOwnerInternal(owner_key, true);
  }

  agent::PtcProgramResult runProgram(const agent::PtcProgramRequest& req,
                                     agent::IPtcHostBridge& bridge,
                                     std::stop_token stop) override {
    const std::string owner_key = req.state_owner.empty() ? req.session_id : req.state_owner;
    if (req.reset_session_state && !owner_key.empty()) {
      disposeOwnerInternal(owner_key, false);
    }

    // 1) 获取会话独占环境（VM 构造移至锁外执行）；空 session_id 或同会话嵌套重入时改用一次性临时环境，避免死锁
    std::shared_ptr<SessionJsEnv> env;
    bool ephemeral = req.session_id.empty() || owner_key.empty() || req.ephemeral;
    std::string init_err;
    if (!ephemeral) {
      std::scoped_lock lk(state_mu_);
      auto it = sessions_.find(owner_key);
      if (it != sessions_.end()) {
        if (it->second->busy) {
          ephemeral = true;
        } else {
          env = it->second;
          env->busy = true;
          env->lru_tick = ++lru_clock_;
        }
      }
    }
    if (!env) {
      auto fresh = createFreshSessionEnv(init_err);
      if (!fresh) {
        return {false, "CODE_RUN_FAILED", "CODE_RUN_FAILED: " + init_err};
      }
      if (!ephemeral) {
        std::shared_ptr<SessionJsEnv> discarded;
        {
          std::scoped_lock lk(state_mu_);
          fresh->session_id = req.session_id;
          fresh->owner_key = owner_key;
          auto [it, inserted] = sessions_.emplace(owner_key, fresh);
          if (inserted) {
            env = fresh;
            env->busy = true;
            env->lru_tick = ++lru_clock_;
          } else if (!it->second->busy) {
            env = it->second;
            env->busy = true;
            env->lru_tick = ++lru_clock_;
            discarded = std::move(fresh);
          } else {
            ephemeral = true;
            env = std::move(fresh);
          }
        }
        discarded.reset();
      } else {
        env = std::move(fresh);
      }
    }

    // 2) 编译 TypeScript 为 Scoped REPL JS 包装函数（不污染会话环境）
    // 会话 JS 环境会被复用：host_modules 必须按本次请求重建白名单，不能让旧请求/已卸载工具的模块残留。
    env->host_modules.clear();
    for (const auto& m : req.host_modules) {
      if (!m.specifier.empty() && !m.source.empty()) env->host_modules[m.specifier] = m.source;
    }
    const TsCompileResult compiled =
        QjsTsCompiler::instance().compilePtcScopedRepl(req.code, env->bindings);
    if (!compiled.ok) {
      releaseEnvAfterRun(owner_key, env, ephemeral, /*invalidate=*/false);
      return {false, "CODE_RUN_FAILED", "CODE_RUN_FAILED:\n" + compiled.error};
    }

    // 3) 刷新当前工作线程栈基址并挂载中断句柄与运行上下文
    JSRuntime* rt = env->rt;
    JSContext* ctx = env->ctx;
    JS_UpdateStackTop(rt);

    PtcRunContext run_ctx;
    run_ctx.bridge = &bridge;
    run_ctx.stop = stop;
    run_ctx.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(req.timeout_ms);

    JS_SetContextOpaque(ctx, &run_ctx);
    JS_SetInterruptHandler(rt, &onPtcJsInterrupt, &run_ctx);

    agent::PtcProgramResult res;
    bool hard_aborted = false;
    bool invalidate_env = false;

    JSValue factory = JS_UNDEFINED;
    JSValue async_fn = JS_UNDEFINED;
    JSValue main_promise = JS_UNDEFINED;
    JSValue capture_arr = JS_UNDEFINED;

    auto classifyException = [&](JSValueConst exc) {
      if (run_ctx.oom_tripped || isJsOomException(ctx, exc)) {
        run_ctx.oom_tripped = true;
        res.ok = false;
        res.error_code = "CODE_RUN_MEMORY_LIMIT";
        res.error_detail = "CODE_RUN_MEMORY_LIMIT: run_code exceeded the 64 MB VM memory limit. "
                           "Filter or stream smaller batches instead of holding raw files in RAM.";
        invalidate_env = true;
        return;
      }
      if (!run_ctx.latched_abort_msg.empty()) {
        res.ok = false;
        res.error_code = run_ctx.latched_abort_code;
        res.error_detail = run_ctx.latched_abort_msg;
        hard_aborted = true;
        return;
      }
      if (const char* ab = run_ctx.pollAbort(); ab != nullptr) {
        res.ok = false;
        res.error_code = run_ctx.latched_abort_code;
        res.error_detail = run_ctx.latched_abort_msg;
        hard_aborted = true;
        return;
      }
      res.ok = false;
      res.error_code = "CODE_RUN_FAILED";
      res.error_detail = "CODE_RUN_FAILED:\n" + formatJsException(ctx, exc, /*line_offset=*/1);
    };

    // 按需一次性安装活跃工具声明的 PTC JS 门面（如 globalThis.cua）
    for (const auto& [fname, fjs] : req.facade_bootstraps) {
      if (fname.empty() || fjs.empty() || env->installed_facades.contains(fname)) continue;
      const std::string tag = "<facade:" + fname + ">";
      JSValue rv = JS_Eval(ctx, fjs.data(), fjs.size(), tag.c_str(), JS_EVAL_TYPE_GLOBAL);
      if (JS_IsException(rv)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
      } else {
        JS_FreeValue(ctx, rv);
        env->installed_facades.insert(fname);
      }
    }

    factory = JS_Eval(ctx, compiled.code.data(), compiled.code.size(), "<run_code>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(factory)) {
      JSValue exc = JS_GetException(ctx);
      classifyException(exc);
      JS_FreeValue(ctx, exc);
    } else {
      JSValue global = JS_GetGlobalObject(ctx);
      JSValue vars_obj = JS_GetPropertyStr(ctx, global, "__ptc_vars");
      JS_FreeValue(ctx, global);
      capture_arr = JS_NewArray(ctx);
      if (JS_IsException(vars_obj) || JS_IsException(capture_arr)) {
        JSValue exc = JS_GetException(ctx);
        classifyException(exc);
        JS_FreeValue(ctx, exc);
        JS_FreeValue(ctx, vars_obj);
      } else {
        JSValue fargs[2] = {vars_obj, capture_arr};
        async_fn = JS_Call(ctx, factory, JS_UNDEFINED, 2, fargs);
        JS_FreeValue(ctx, vars_obj);

        if (JS_IsException(async_fn) || !JS_IsFunction(ctx, async_fn)) {
          JSValue exc = JS_GetException(ctx);
          classifyException(exc);
          JS_FreeValue(ctx, exc);
        } else {
          main_promise = JS_Call(ctx, async_fn, JS_UNDEFINED, 0, nullptr);
          if (JS_IsException(main_promise)) {
            JSValue exc = JS_GetException(ctx);
            classifyException(exc);
            JS_FreeValue(ctx, exc);
          } else {
            // 4) 异步微任务 + 同 tick 工具并发波次事件循环
            while (JS_PromiseState(ctx, main_promise) == JS_PROMISE_PENDING) {
              if (!drainPendingJsJobs(rt, ctx, [&]() { return run_ctx.pollAbort() != nullptr; }, run_ctx.oom_tripped)) {
                hard_aborted = true;
                break;
              }
              if (JS_PromiseState(ctx, main_promise) != JS_PROMISE_PENDING) {
                break;
              }
              if (!run_ctx.pending_calls.empty()) {
                auto wave = std::move(run_ctx.pending_calls);
                run_ctx.pending_calls.clear();

                std::vector<agent::PtcSubCallSpec> specs;
                specs.reserve(wave.size());
                for (const auto& item : wave) {
                  specs.push_back({item.tool_name, item.args});
                }

                // 在不持有任何会话锁的情况下派发给受控并发波次调度器
                auto outcomes = bridge.invokeParallel(specs);

                // 配额熔断、取消或超时立即硬跳出，绝不通过 reject 恢复 JS catch 分支
                if (run_ctx.pollAbort() != nullptr) {
                  for (auto& item : wave) {
                    JS_FreeValue(ctx, item.resolve_fn);
                    JS_FreeValue(ctx, item.reject_fn);
                  }
                  hard_aborted = true;
                  break;
                }

                for (size_t i = 0; i < wave.size(); ++i) {
                  auto& item = wave[i];
                  if (!hard_aborted && !run_ctx.oom_tripped) {
                    const bool has_out = i < outcomes.size();
                    if (has_out && outcomes[i].ok) {
                      JSValue wrapped = wrapPtcToolSuccessValue(ctx, outcomes[i]);
                      if (!settleJsPromise(ctx, item.resolve_fn, wrapped, run_ctx.oom_tripped)) {
                        hard_aborted = true;
                      }
                    } else {
                      const std::string err_msg = has_out ? outcomes[i].output : "Subcall returned no outcome";
                      JSValue err_obj = makeJsToolCallError(ctx, item.tool_name, err_msg);
                      if (!settleJsPromise(ctx, item.reject_fn, err_obj, run_ctx.oom_tripped)) {
                        hard_aborted = true;
                      }
                    }
                  }
                  JS_FreeValue(ctx, item.resolve_fn);
                  JS_FreeValue(ctx, item.reject_fn);
                }
                if (hard_aborted || run_ctx.oom_tripped) break;
                continue;
              }

              // 微任务与待办工具调用均为空但顶层 Promise 仍挂起，说明存在永不兑现的 Promise
              res.ok = false;
              res.error_code = "CODE_RUN_FAILED";
              res.error_detail =
                  "CODE_RUN_FAILED: Top-level program did not settle (dangling unresolved Promise)";
              invalidate_env = true;
              break;
            }

            if (hard_aborted || run_ctx.oom_tripped) {
              if (run_ctx.oom_tripped) {
                res.ok = false;
                res.error_code = "CODE_RUN_MEMORY_LIMIT";
                res.error_detail = "CODE_RUN_MEMORY_LIMIT: run_code exceeded the 64 MB VM memory limit. "
                                   "Filter or stream smaller batches instead of holding raw files in RAM.";
              } else {
                (void)run_ctx.pollAbort();
                res.ok = false;
                res.error_code = run_ctx.latched_abort_code.empty() ? "CODE_RUN_FAILED" : run_ctx.latched_abort_code;
                res.error_detail = run_ctx.latched_abort_msg.empty() ? "Program aborted" : run_ctx.latched_abort_msg;
              }
              invalidate_env = true;
            } else if (!invalidate_env) {
              const JSPromiseStateEnum st = JS_PromiseState(ctx, main_promise);
              if (st == JS_PROMISE_FULFILLED) {
                res.ok = true;
              } else if (st == JS_PROMISE_REJECTED) {
                JSValue reason = JS_PromiseResult(ctx, main_promise);
                classifyException(reason);
                JS_FreeValue(ctx, reason);
              }
            }
          }
        }
      }
    }

    // 5) 清理未结算回调、回写顶层变量并释放当次执行对象
    run_ctx.freePendingCallbacks(ctx);
    if (!hard_aborted && !run_ctx.oom_tripped && !invalidate_env && JS_IsArray(capture_arr)) {
      harvestScopedReplBindings(ctx, capture_arr, env->bindings);
      if (!env->bindings.empty()) env->has_state = true;
    }

    JS_FreeValue(ctx, main_promise);
    JS_FreeValue(ctx, async_fn);
    JS_FreeValue(ctx, capture_arr);
    JS_FreeValue(ctx, factory);

    JS_SetInterruptHandler(rt, nullptr, nullptr);
    JS_SetContextOpaque(ctx, nullptr);

    if (!invalidate_env && !ephemeral) {
      JSMemoryUsage usage{};
      JS_ComputeMemoryUsage(rt, &usage);
      if (usage.malloc_size > static_cast<int64_t>(kPtcGcThresholdBytes)) {
        JS_RunGC(rt);
      }
      env->refreshMemoryMetric();
    }

    releaseEnvAfterRun(owner_key, env, ephemeral, invalidate_env || hard_aborted || run_ctx.oom_tripped);
    res.ephemeral = ephemeral;
    return res;
  }

private:
  void releaseEnvAfterRun(const std::string& owner_key,
                          const std::shared_ptr<SessionJsEnv>& env,
                          bool ephemeral,
                          bool invalidate) {
    if (ephemeral) return;

    std::vector<std::shared_ptr<SessionJsEnv>> to_destroy;
    std::vector<std::string> lost_ids;
    std::function<void(std::string_view)> cb;
    {
      std::scoped_lock lk(state_mu_);
      env->busy = false;
      cb = on_state_lost_;

      if (invalidate || env->pending_dispose) {
        auto it = sessions_.find(owner_key);
        if (it != sessions_.end() && it->second == env) {
          const bool notify_loss = env->has_state && !env->pending_dispose_silent;
          to_destroy.push_back(std::move(it->second));
          sessions_.erase(it);
          if (notify_loss) {
            state_lost_sessions_.insert(env->session_id);
            lost_ids.push_back(env->session_id);
          }
        }
      } else {
        state_lost_sessions_.erase(env->session_id);
        // LRU 淘汰超出上限的空闲会话，防止常驻内存无限增长
        while (sessions_.size() > kMaxSessionEnvs) {
          auto oldest = sessions_.end();
          for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
            if (it->second->busy) continue;
            if (oldest == sessions_.end() || it->second->lru_tick < oldest->second->lru_tick) {
              oldest = it;
            }
          }
          if (oldest == sessions_.end()) break;
          if (oldest->second->has_state) {
            state_lost_sessions_.insert(oldest->second->session_id);
            lost_ids.push_back(oldest->second->session_id);
          }
          to_destroy.push_back(std::move(oldest->second));
          sessions_.erase(oldest);
        }
      }
    }

    // 在锁外释放 JSRuntime 与触发外部回调，杜绝锁序反转
    to_destroy.clear();
    if (cb) {
      for (const auto& sid : lost_ids) cb(sid);
    }
  }

  void disposeOwnerInternal(std::string_view owner_key, bool mark_state_lost) {
    if (owner_key.empty()) return;
    std::shared_ptr<SessionJsEnv> to_destroy;
    std::function<void(std::string_view)> cb;
    bool notify = false;
    std::string lost_session;
    {
      std::scoped_lock lk(state_mu_);
      const std::string key(owner_key);
      auto it = sessions_.find(key);
      if (it != sessions_.end()) {
        lost_session = it->second->session_id;
        if (it->second->busy) {
          it->second->pending_dispose = true;
          it->second->pending_dispose_silent = !mark_state_lost;
        } else {
          const bool had_state = it->second->has_state;
          to_destroy = std::move(it->second);
          sessions_.erase(it);
          if (mark_state_lost && had_state) {
            state_lost_sessions_.insert(lost_session);
            cb = on_state_lost_;
            notify = true;
          }
        }
      }
      if (!mark_state_lost) {
        state_lost_sessions_.erase(lost_session);
      }
    }
    to_destroy.reset();
    if (notify && cb) cb(lost_session);
  }

  std::mutex state_mu_;
  uint64_t lru_clock_ = 0;
  std::unordered_map<std::string, std::shared_ptr<SessionJsEnv>> sessions_;
  std::unordered_set<std::string> state_lost_sessions_;
  std::function<void(std::string_view)> on_state_lost_;
};

}  // namespace

std::shared_ptr<agent::IPtcRuntime> makeQuickJsPtcRuntime() {
  return std::make_shared<QuickJsPtcRuntime>();
}

size_t quickJsPtcTotalMemoryBytes() {
  return g_live_ptc_runtime_bytes.load(std::memory_order_relaxed);
}

}  // namespace dsh::exec
