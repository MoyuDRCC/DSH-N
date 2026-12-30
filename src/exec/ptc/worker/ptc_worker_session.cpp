#include "exec/ptc/worker/ptc_worker_session.h"

#include "exec/ptc/qjs_ts_compiler.h"
#include "exec/ptc/qjs_value_bridge.h"
#include "exec/ptc/ptc_ipc_protocol.h"
#include "quickjs.h"

#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::exec {

namespace {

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
    if (stop.stop_requested()) {
      latched_abort_code = "ABORTED";
      latched_abort_msg = "ABORTED: tool call aborted";
      return latched_abort_msg.c_str();
    }
    if (std::chrono::steady_clock::now() > deadline) {
      latched_abort_code = "CODE_RUN_TIMEOUT";
      latched_abort_msg = "CODE_RUN_TIMEOUT: run_code exceeded its execution timeout";
      return latched_abort_msg.c_str();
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

// QuickJS 字节码回边硬中断回调：返回非零立即中断执行，配合 pollAbort 状态使 try/catch 无法继续循环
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
  if (run_ctx->pending_calls.size() >= ptcwire::kMaxPendingWaveCalls) {
    run_ctx->latched_abort_code = "CODE_RUN_FAILED";
    run_ctx->latched_abort_msg =
        "CODE_RUN_FAILED: too many unawaited pending tool calls in a single tick (" +
        std::to_string(ptcwire::kMaxPendingWaveCalls) + " limit)";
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
      tool_name, std::move(args_json), resolving[0], resolving[1],
  });
  return promise;
}

JSValue hostInspectTextJs(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
  auto* run_ctx = static_cast<PtcRunContext*>(JS_GetContextOpaque(ctx));
  if (!run_ctx || !run_ctx->bridge || argc < 1) return JS_UNDEFINED;
  run_ctx->bridge->recordInspectText(jsToStdString(ctx, argv[0]));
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
  run_ctx->bridge->recordPrintOutput(jsToStdString(ctx, argv[0]));
  return JS_UNDEFINED;
}

}  // namespace

// 单个常驻 QuickJS 环境（仅由 worker 主线程持有与访问）
struct SessionJsEnv {
  JSRuntime* rt = nullptr;
  JSContext* ctx = nullptr;
  std::vector<std::pair<std::string, std::string>> bindings;
  std::unordered_set<std::string> installed_facades;
  std::unordered_map<std::string, std::string> host_modules;
  size_t last_malloc_bytes = 0;
  bool has_state = false;

  ~SessionJsEnv() {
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

  uint64_t heapBytes() const {
    return last_malloc_bytes;
  }

  void refreshHeapBytes() {
    if (!rt) { last_malloc_bytes = 0; return; }
    JSMemoryUsage usage{};
    JS_ComputeMemoryUsage(rt, &usage);
    last_malloc_bytes = usage.malloc_size > 0 ? static_cast<size_t>(usage.malloc_size) : 0u;
  }
};

namespace {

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
  JS_SetMemoryLimit(env->rt, ptcwire::kVmMemoryLimitBytes);
  JS_SetMaxStackSize(env->rt, ptcwire::kVmStackLimitBytes);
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
  env->refreshHeapBytes();
  return env;
}

// 将本次执行已初始化的顶层声明回写到 __ptc_vars 并断开闭包引用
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
          (void)JS_SetPropertyStr(ctx, vars_obj, name.c_str(), val);
          if (seen.insert(name).second) next_bindings.emplace_back(name, kind.empty() ? "let" : kind);
        } else {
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
  for (const auto& [k, v] : bindings) {
    if (seen.insert(k).second) next_bindings.emplace_back(k, v);
  }
  bindings = std::move(next_bindings);
  (void)JS_SetPropertyStr(ctx, capture_arr, "length", JS_NewInt32(ctx, 0));
  JS_FreeValue(ctx, vars_obj);
}

}  // namespace

PtcWorkerSessionEngine::~PtcWorkerSessionEngine() { env_.reset(); }

agent::PtcProgramResult PtcWorkerSessionEngine::run(const agent::PtcProgramRequest& req,
                                                    agent::IPtcHostBridge& bridge,
                                                    std::stop_token stop,
                                                    WorkerRunStateInfo& state_info) {
  state_info = {};
  std::string init_err;
  if (!env_) {
    env_ = createFreshSessionEnv(init_err);
    if (!env_) return {false, "CODE_RUN_FAILED", "CODE_RUN_FAILED: " + init_err};
  }

  auto env = env_;
  // host_modules 白名单按每次请求重建，旧请求/已卸载工具的模块绝不残留
  env->host_modules.clear();
  for (const auto& m : req.host_modules) {
    if (!m.specifier.empty() && !m.source.empty()) env->host_modules[m.specifier] = m.source;
  }
  const TsCompileResult compiled = QjsTsCompiler::instance().compilePtcScopedRepl(req.code, env->bindings);
  if (!compiled.ok) {
    env->refreshHeapBytes();
    state_info.has_state = env->has_state;
    state_info.vm_heap_bytes = env->heapBytes();
    return {false, "CODE_RUN_FAILED", "CODE_RUN_FAILED:\n" + compiled.error};
  }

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

  JSValue factory = JS_UNDEFINED, async_fn = JS_UNDEFINED, main_promise = JS_UNDEFINED, capture_arr = JS_UNDEFINED;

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

  // 每个常驻环境按需安装一次活跃工具声明的 JS 门面脚本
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
          // 异步微任务与同 tick 工具并发波次循环：工具波次通过 IPC 回宿主执行
          while (JS_PromiseState(ctx, main_promise) == JS_PROMISE_PENDING) {
            if (!drainPendingJsJobs(rt, ctx, [&]() { return run_ctx.pollAbort() != nullptr; }, run_ctx.oom_tripped)) {
              hard_aborted = true;
              break;
            }
            if (JS_PromiseState(ctx, main_promise) != JS_PROMISE_PENDING) break;
            if (!run_ctx.pending_calls.empty()) {
              auto wave = std::move(run_ctx.pending_calls);
              run_ctx.pending_calls.clear();
              std::vector<agent::PtcSubCallSpec> specs;
              specs.reserve(wave.size());
              for (const auto& item : wave) specs.push_back({item.tool_name, item.args});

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
                    if (!settleJsPromise(ctx, item.resolve_fn, wrapped, run_ctx.oom_tripped)) hard_aborted = true;
                  } else {
                    const std::string err_msg = has_out ? outcomes[i].output : "Subcall returned no outcome";
                    JSValue err_obj = makeJsToolCallError(ctx, item.tool_name, err_msg);
                    if (!settleJsPromise(ctx, item.reject_fn, err_obj, run_ctx.oom_tripped)) hard_aborted = true;
                  }
                }
                JS_FreeValue(ctx, item.resolve_fn);
                JS_FreeValue(ctx, item.reject_fn);
              }
              if (hard_aborted || run_ctx.oom_tripped) break;
              continue;
            }
            // 微任务与待办工具调用均为空但顶层 Promise 仍挂起：悬空 Promise 直接判失败
            res.ok = false;
            res.error_code = "CODE_RUN_FAILED";
            res.error_detail = "CODE_RUN_FAILED: Top-level program did not settle (dangling unresolved Promise)";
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

  if (invalidate_env || hard_aborted || run_ctx.oom_tripped) {
    const bool lost_state = env->has_state;
    env_.reset();
    state_info.has_state = false;
    state_info.state_lost = lost_state;
    state_info.vm_heap_bytes = 0;
    res.ephemeral = false;
    return res;
  }

  JSMemoryUsage usage{};
  JS_ComputeMemoryUsage(rt, &usage);
  if (usage.malloc_size > static_cast<int64_t>(ptcwire::kVmGcThresholdBytes)) JS_RunGC(rt);
  env->refreshHeapBytes();
  state_info.has_state = env->has_state;
  state_info.vm_heap_bytes = env->heapBytes();
  res.ephemeral = false;
  return res;
}

}  // namespace dsh::exec