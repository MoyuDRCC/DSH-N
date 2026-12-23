#include "exec/ptc/workflow_js_runtime.h"

#include "exec/ptc/qjs_ts_compiler.h"
#include "exec/ptc/qjs_value_bridge.h"
#include "quickjs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace dsh::exec {

namespace {

constexpr size_t kWfMemoryLimitBytes = 64u * 1024u * 1024u;
constexpr size_t kWfStackLimitBytes = 2u * 1024u * 1024u;
constexpr size_t kWfMaxStdoutBytes = 256u * 1024u;

// 绑定调用方的 stop_token 与绝对截止时间点，供阻塞的子代理/工具调用及时取消
class LinkedDeadlineStop {
public:
  LinkedDeadlineStop(std::stop_token upstream, std::chrono::steady_clock::time_point deadline)
      : upstream_cb_(upstream, [this]() { src_.request_stop(); }),
        watcher_([this, deadline](std::stop_token wstop) {
          std::unique_lock lk(mu_);
          cv_.wait_until(lk, deadline, [&]() { return wstop.stop_requested() || src_.stop_requested(); });
          if (!wstop.stop_requested()) src_.request_stop();
        }) {}

  ~LinkedDeadlineStop() {
    watcher_.request_stop();
    {
      std::scoped_lock lk(mu_);
    }
    cv_.notify_all();
  }

  std::stop_token token() const noexcept { return src_.get_token(); }

private:
  std::stop_source src_;
  std::stop_callback<std::function<void()>> upstream_cb_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::jthread watcher_;
};

struct PendingWfOp {
  enum class Kind : uint8_t { Agent, ParallelAgents, CallTool };
  Kind kind = Kind::Agent;
  WorkflowAgentTask single_task;
  std::vector<WorkflowAgentTask> batch_tasks;
  int max_concurrency = 4;
  std::string tool_name;
  nlohmann::json tool_args = nlohmann::json::object();
  JSValue resolve_fn = JS_UNDEFINED;
  JSValue reject_fn = JS_UNDEFINED;
};

struct WorkflowJsState {
  const WorkflowHostCallbacks* host = nullptr;
  std::stop_token stop;
  std::chrono::steady_clock::time_point deadline;
  std::mutex out_mu;
  std::string stdout_buf;
  std::atomic<int> phases_count{0};
  std::atomic<int> agent_calls{0};
  std::vector<PendingWfOp> pending_ops;
  std::string latched_abort_msg;
  bool oom_tripped = false;

  const char* pollAbort() {
    if (!latched_abort_msg.empty()) return latched_abort_msg.c_str();
    if (stop.stop_requested()) {
      latched_abort_msg = "Workflow aborted";
      return latched_abort_msg.c_str();
    }
    if (std::chrono::steady_clock::now() > deadline) {
      latched_abort_msg = "Workflow exceeded execution timeout";
      return latched_abort_msg.c_str();
    }
    return nullptr;
  }

  void appendStdout(std::string_view chunk, bool add_newline) {
    std::scoped_lock lk(out_mu);
    if (stdout_buf.size() >= kWfMaxStdoutBytes) return;
    const size_t remain = kWfMaxStdoutBytes - stdout_buf.size();
    stdout_buf.append(chunk.substr(0, remain));
    if (add_newline && (stdout_buf.empty() || stdout_buf.back() != '\n') && stdout_buf.size() < kWfMaxStdoutBytes) {
      stdout_buf.push_back('\n');
    }
  }

  void freePendingCallbacks(JSContext* ctx) {
    for (auto& op : pending_ops) {
      JS_FreeValue(ctx, op.resolve_fn);
      JS_FreeValue(ctx, op.reject_fn);
    }
    pending_ops.clear();
  }
};

int onWfJsInterrupt(JSContext* /*ctx*/, void* opaque) {
  auto* st = static_cast<WorkflowJsState*>(opaque);
  return (st && st->pollAbort() != nullptr) ? 1 : 0;
}

WorkflowAgentTask parseAgentTaskJson(const nlohmann::json& j) {
  WorkflowAgentTask task;
  if (j.is_string()) {
    task.prompt = j.get<std::string>();
    return task;
  }
  if (!j.is_object()) return task;
  auto strField = [&](const char* k) -> std::string {
    auto it = j.find(k);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string{};
  };
  task.prompt = strField("prompt");
  task.role = strField("role");
  task.name = strField("name");
  task.model = strField("model");
  if (j.contains("output_schema") && j["output_schema"].is_object()) {
    task.output_schema = j["output_schema"];
  }
  if (j.contains("timeout_ms") && j["timeout_ms"].is_number_integer()) {
    task.timeout_ms = j["timeout_ms"].get<int64_t>();
  }
  return task;
}

std::chrono::steady_clock::time_point effectiveTaskDeadline(const WorkflowJsState& st, int64_t task_timeout_ms) {
  auto dl = st.deadline;
  if (task_timeout_ms > 0) {
    auto tdl = std::chrono::steady_clock::now() +
               std::chrono::milliseconds(std::clamp<int64_t>(task_timeout_ms, 1'000, 3'600'000));
    if (tdl < dl) dl = tdl;
  }
  return dl;
}

JSValue wfPhaseJs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* st = static_cast<WorkflowJsState*>(JS_GetContextOpaque(ctx));
  if (!st || argc < 1) return JS_UNDEFINED;
  const std::string title = jsToStdString(ctx, argv[0]);
  st->phases_count.fetch_add(1, std::memory_order_relaxed);
  if (st->host && st->host->on_phase) st->host->on_phase(title);
  return JS_UNDEFINED;
}

JSValue wfLogJs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* st = static_cast<WorkflowJsState*>(JS_GetContextOpaque(ctx));
  if (!st || argc < 1) return JS_UNDEFINED;
  const std::string msg = jsToStdString(ctx, argv[0]);
  st->appendStdout(msg, true);
  if (st->host && st->host->on_log) st->host->on_log(msg);
  return JS_UNDEFINED;
}

JSValue wfRunAgentJs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* st = static_cast<WorkflowJsState*>(JS_GetContextOpaque(ctx));
  if (!st || !st->host || !st->host->run_agent) {
    return JS_ThrowInternalError(ctx, "Workflow agent runner unavailable");
  }
  if (argc < 1) return JS_ThrowTypeError(ctx, "agent() requires a prompt or options object");

  nlohmann::json spec_j;
  std::string err;
  if (!jsToJson(ctx, argv[0], spec_j, err, false)) {
    return JS_ThrowTypeError(ctx, "Invalid agent() task: %s", err.c_str());
  }
  WorkflowAgentTask task = parseAgentTaskJson(spec_j);
  if (task.prompt.empty()) return JS_ThrowTypeError(ctx, "agent() requires a non-empty prompt");

  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) return promise;

  PendingWfOp op;
  op.kind = PendingWfOp::Kind::Agent;
  op.single_task = std::move(task);
  op.resolve_fn = resolving[0];
  op.reject_fn = resolving[1];
  st->pending_ops.push_back(std::move(op));
  return promise;
}

JSValue wfRunParallelJs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* st = static_cast<WorkflowJsState*>(JS_GetContextOpaque(ctx));
  if (!st || !st->host || !st->host->run_agent) {
    return JS_ThrowInternalError(ctx, "Workflow agent runner unavailable");
  }
  if (argc < 1) return JS_ThrowTypeError(ctx, "parallel() expects an array of tasks");

  nlohmann::json raw_tasks;
  std::string err;
  if (!jsToJson(ctx, argv[0], raw_tasks, err, false) || !raw_tasks.is_array()) {
    return JS_ThrowTypeError(ctx, "parallel() expects an array of agent.task(...) items");
  }
  int max_conc = 4;
  if (argc >= 2 && JS_IsNumber(argv[1])) {
    int32_t v = 4;
    if (JS_ToInt32(ctx, &v, argv[1]) == 0) max_conc = std::clamp(v, 1, 8);
  }

  std::vector<WorkflowAgentTask> tasks;
  tasks.reserve(raw_tasks.size());
  for (const auto& item : raw_tasks) {
    auto t = parseAgentTaskJson(item);
    if (t.prompt.empty()) return JS_ThrowTypeError(ctx, "Each parallel task requires a non-empty prompt");
    tasks.push_back(std::move(t));
  }

  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) return promise;

  if (tasks.empty()) {
    const bool settled = settleJsPromise(ctx, resolving[0], JS_NewArray(ctx), st->oom_tripped);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    if (!settled) {
      JS_FreeValue(ctx, promise);
      return JS_ThrowInternalError(ctx, "Failed to resolve empty parallel() batch");
    }
    return promise;
  }

  PendingWfOp op;
  op.kind = PendingWfOp::Kind::ParallelAgents;
  op.batch_tasks = std::move(tasks);
  op.max_concurrency = max_conc;
  op.resolve_fn = resolving[0];
  op.reject_fn = resolving[1];
  st->pending_ops.push_back(std::move(op));
  return promise;
}

JSValue wfCallToolJs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  auto* st = static_cast<WorkflowJsState*>(JS_GetContextOpaque(ctx));
  if (!st || !st->host || !st->host->call_tool) {
    return JS_ThrowInternalError(ctx, "Workflow call_tool bridge unavailable");
  }
  if (argc < 1 || !JS_IsString(argv[0])) return JS_ThrowTypeError(ctx, "call_tool() requires a tool name");

  nlohmann::json targs = nlohmann::json::object();
  if (argc >= 2 && JS_IsObject(argv[1]) && !JS_IsArray(argv[1])) {
    std::string err;
    (void)jsToJson(ctx, argv[1], targs, err, false);
  }

  JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving);
  if (JS_IsException(promise)) return promise;

  PendingWfOp op;
  op.kind = PendingWfOp::Kind::CallTool;
  op.tool_name = jsToStdString(ctx, argv[0]);
  op.tool_args = std::move(targs);
  op.resolve_fn = resolving[0];
  op.reject_fn = resolving[1];
  st->pending_ops.push_back(std::move(op));
  return promise;
}

// 受控并发度执行一组子代理任务
std::vector<WorkflowAgentOutcome> executeAgentBatch(WorkflowJsState& st,
                                                    const std::vector<WorkflowAgentTask>& tasks,
                                                    int max_conc) {
  std::vector<WorkflowAgentOutcome> outcomes(tasks.size());
  if (tasks.empty()) return outcomes;

  st.agent_calls.fetch_add(static_cast<int>(tasks.size()), std::memory_order_relaxed);
  LinkedDeadlineStop overall_stop(st.stop, st.deadline);
  const size_t workers = std::min(tasks.size(), static_cast<size_t>(std::clamp(max_conc, 1, 8)));

  if (workers == 1) {
    for (size_t i = 0; i < tasks.size(); ++i) {
      if (overall_stop.token().stop_requested()) {
        outcomes[i] = {false, nullptr, "Workflow cancelled or timed out", {}, 0};
        continue;
      }
      try {
        if (tasks[i].timeout_ms > 0) {
          LinkedDeadlineStop tstop(overall_stop.token(), effectiveTaskDeadline(st, tasks[i].timeout_ms));
          outcomes[i] = st.host->run_agent(tasks[i], tstop.token());
        } else {
          outcomes[i] = st.host->run_agent(tasks[i], overall_stop.token());
        }
      } catch (const std::exception& e) {
        outcomes[i] = {false, nullptr, e.what(), {}, 0};
      }
    }
    return outcomes;
  }

  std::atomic<size_t> cursor{0};
  std::vector<std::jthread> threads;
  threads.reserve(workers);
  for (size_t w = 0; w < workers; ++w) {
    threads.emplace_back([&]() {
      while (!overall_stop.token().stop_requested() && std::chrono::steady_clock::now() < st.deadline) {
        const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
        if (idx >= tasks.size()) break;
        try {
          if (tasks[idx].timeout_ms > 0) {
            LinkedDeadlineStop tstop(overall_stop.token(), effectiveTaskDeadline(st, tasks[idx].timeout_ms));
            outcomes[idx] = st.host->run_agent(tasks[idx], tstop.token());
          } else {
            outcomes[idx] = st.host->run_agent(tasks[idx], overall_stop.token());
          }
        } catch (const std::exception& e) {
          outcomes[idx] = {false, nullptr, e.what(), {}, 0};
        }
      }
    });
  }
  return outcomes;
}

constexpr const char* kWorkflowBootstrapJs = R"JS(
(() => {
  function buildTaskSpec(promptOrOpts, extra) {
    if (typeof promptOrOpts === 'string') {
      const base = { __wf_task__: true, prompt: promptOrOpts };
      if (extra && typeof extra === 'object') Object.assign(base, extra);
      return base;
    }
    if (promptOrOpts && typeof promptOrOpts === 'object') {
      return { __wf_task__: true, ...promptOrOpts };
    }
    return { __wf_task__: true, prompt: String(promptOrOpts ?? '') };
  }

  function agent(promptOrOpts, extra) {
    return globalThis.__wf_host.runAgent(buildTaskSpec(promptOrOpts, extra));
  }
  agent.task = (promptOrOpts, extra) => buildTaskSpec(promptOrOpts, extra);

  function phase(title) {
    globalThis.__wf_host.phase(String(title ?? ''));
  }

  function formatLogPart(p) {
    if (typeof p === 'string') return p;
    if (typeof p === 'object' && p !== null) {
      try {
        return JSON.stringify(p);
      } catch {
        return String(p);
      }
    }
    return String(p);
  }

  function log(...parts) {
    globalThis.__wf_host.log(parts.map(formatLogPart).join(' '));
  }

  function call_tool(name, toolArgs) {
    return globalThis.__wf_host.callTool(String(name ?? ''), toolArgs && typeof toolArgs === 'object' ? toolArgs : {});
  }

  async function parallel(tasks, maxConcurrency = 4) {
    const arr = Array.from(tasks ?? []);
    if (arr.length === 0) return [];
    if (arr.every((x) => x && typeof x === 'object' && x.__wf_task__ === true)) {
      return await globalThis.__wf_host.runParallel(arr, Number(maxConcurrency) || 4);
    }
    return await Promise.all(arr);
  }

  async function parallel_map(items, fn, maxConcurrency = 4) {
    const seq = Array.from(items ?? []);
    if (seq.length === 0) return [];
    const built = seq.map((item, idx) => fn(item, idx));
    if (built.every((x) => x && typeof x === 'object' && x.__wf_task__ === true)) {
      return await globalThis.__wf_host.runParallel(built, Number(maxConcurrency) || 4);
    }
    return await Promise.all(built);
  }

  async function pipeline(items, ...stages) {
    let cur = Array.from(items ?? []);
    let defaultConc = 4;
    if (stages.length > 0 && typeof stages[stages.length - 1] === 'number') {
      defaultConc = stages.pop();
    }
    for (const st of stages) {
      if (typeof st === 'function') {
        cur = await parallel_map(cur, st, defaultConc);
      } else if (st && typeof st === 'object' && typeof st.fn === 'function') {
        if (st.phase) phase(st.phase);
        cur = await parallel_map(cur, st.fn, st.max_concurrency ?? st.maxConcurrency ?? defaultConc);
      }
    }
    return cur;
  }

  globalThis.phase = phase;
  globalThis.log = log;
  globalThis.agent = agent;
  globalThis.call_tool = call_tool;
  globalThis.parallel = parallel;
  globalThis.parallel_map = parallel_map;
  globalThis.pipeline = pipeline;
  globalThis.console = { log, info: log, warn: log, error: log, debug: log };
})();
)JS";

std::string validateJsonSchemaImpl(const nlohmann::json& value,
                                   const nlohmann::json& schema,
                                   std::string_view path,
                                   int depth) {
  if (depth > 32 || !schema.is_object()) return {};

  if (schema.contains("enum") && schema["enum"].is_array()) {
    bool found = false;
    for (const auto& opt : schema["enum"]) {
      if (opt == value) {
        found = true;
        break;
      }
    }
    if (!found) return std::string(path) + ": value not in enum";
  }

  auto matchesSingleType = [&](const std::string& t) {
    return (t == "object" && value.is_object()) ||
           (t == "array" && value.is_array()) ||
           (t == "string" && value.is_string()) ||
           (t == "boolean" && value.is_boolean()) ||
           (t == "integer" && value.is_number_integer()) ||
           (t == "number" && value.is_number()) ||
           (t == "null" && value.is_null());
  };

  if (schema.contains("type")) {
    if (schema["type"].is_string()) {
      const std::string t = schema["type"].get<std::string>();
      if (!matchesSingleType(t)) return std::string(path) + ": expected type '" + t + "'";
    } else if (schema["type"].is_array()) {
      bool any_ok = false;
      for (const auto& item : schema["type"]) {
        if (item.is_string() && matchesSingleType(item.get<std::string>())) {
          any_ok = true;
          break;
        }
      }
      if (!any_ok) return std::string(path) + ": value does not match allowed schema types";
    }
  }

  if (value.is_object()) {
    if (schema.contains("required") && schema["required"].is_array()) {
      for (const auto& r : schema["required"]) {
        if (r.is_string() && !value.contains(r.get<std::string>())) {
          return std::string(path) + ": missing required property '" + r.get<std::string>() + "'";
        }
      }
    }
    if (schema.contains("properties") && schema["properties"].is_object()) {
      for (auto it = schema["properties"].begin(); it != schema["properties"].end(); ++it) {
        if (value.contains(it.key())) {
          std::string err = validateJsonSchemaImpl(value[it.key()], it.value(),
                                                   std::string(path) + "." + it.key(), depth + 1);
          if (!err.empty()) return err;
        }
      }
    }
  } else if (value.is_array() && schema.contains("items") && schema["items"].is_object()) {
    for (size_t i = 0; i < value.size(); ++i) {
      std::string err = validateJsonSchemaImpl(value[i], schema["items"],
                                               std::string(path) + "[" + std::to_string(i) + "]", depth + 1);
      if (!err.empty()) return err;
    }
  }
  return {};
}

}  // namespace

std::string validateJsonAgainstSchema(const nlohmann::json& value,
                                      const nlohmann::json& schema,
                                      std::string_view path) {
  return validateJsonSchemaImpl(value, schema, path, 0);
}

WorkflowScriptResult runWorkflowJsScript(const WorkflowScriptRequest& req,
                                         const WorkflowHostCallbacks& host,
                                         std::stop_token stop) {
  WorkflowScriptResult res;
  const TsCompileResult compiled = QjsTsCompiler::instance().compileWorkflowBody(req.script);
  if (!compiled.ok) {
    res.error_text = compiled.error;
    return res;
  }

  JSRuntime* rt = JS_NewRuntime();
  if (!rt) {
    res.error_text = "Failed to allocate QuickJS workflow runtime";
    return res;
  }
  JS_SetMemoryLimit(rt, kWfMemoryLimitBytes);
  JS_SetMaxStackSize(rt, kWfStackLimitBytes);
  JS_UpdateStackTop(rt);

  JSContext* ctx = JS_NewContext(rt);
  if (!ctx) {
    JS_FreeRuntime(rt);
    res.error_text = "Failed to allocate QuickJS workflow context";
    return res;
  }
  struct RtGuard {
    JSRuntime* r;
    JSContext* c;
    ~RtGuard() {
      JS_SetInterruptHandler(r, nullptr, nullptr);
      JS_SetContextOpaque(c, nullptr);
      JS_FreeContext(c);
      JS_FreeRuntime(r);
    }
  } guard{rt, ctx};

  WorkflowJsState wf_state;
  wf_state.host = &host;
  wf_state.stop = stop;
  wf_state.deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(req.timeout_ms, 100));

  JS_SetContextOpaque(ctx, &wf_state);
  JS_SetInterruptHandler(rt, &onWfJsInterrupt, &wf_state);

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue host_obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, host_obj, "phase", JS_NewCFunction(ctx, &wfPhaseJs, "phase", 1));
  JS_SetPropertyStr(ctx, host_obj, "log", JS_NewCFunction(ctx, &wfLogJs, "log", 1));
  JS_SetPropertyStr(ctx, host_obj, "runAgent", JS_NewCFunction(ctx, &wfRunAgentJs, "runAgent", 1));
  JS_SetPropertyStr(ctx, host_obj, "runParallel", JS_NewCFunction(ctx, &wfRunParallelJs, "runParallel", 2));
  JS_SetPropertyStr(ctx, host_obj, "callTool", JS_NewCFunction(ctx, &wfCallToolJs, "callTool", 2));
  JS_SetPropertyStr(ctx, global, "__wf_host", host_obj);
  JSValue args_js = jsonToJs(ctx, req.args.is_object() ? req.args : nlohmann::json::object());
  if (JS_IsException(args_js)) {
    JSValue exc = JS_GetException(ctx);
    res.error_text = isJsOomException(ctx, exc)
                         ? "Workflow JS VM exceeded 64 MB memory limit"
                         : ("Failed to serialize workflow args: " + formatJsException(ctx, exc));
    JS_FreeValue(ctx, exc);
    JS_FreeValue(ctx, global);
    return res;
  }
  JS_SetPropertyStr(ctx, global, "args", args_js);
  JS_FreeValue(ctx, global);

  JSValue boot_v = JS_Eval(ctx, kWorkflowBootstrapJs, std::strlen(kWorkflowBootstrapJs), "<workflow_bootstrap>", JS_EVAL_TYPE_GLOBAL);
  if (JS_IsException(boot_v)) {
    JSValue exc = JS_GetException(ctx);
    res.error_text = "Failed to initialize workflow JS runtime: " + formatJsException(ctx, exc);
    JS_FreeValue(ctx, exc);
    JS_FreeValue(ctx, boot_v);
    return res;
  }
  JS_FreeValue(ctx, boot_v);

  JSValue fn = JS_Eval(ctx, compiled.code.data(), compiled.code.size(), "<workflow>", JS_EVAL_TYPE_GLOBAL);
  JSValue main_promise = JS_UNDEFINED;
  if (JS_IsException(fn)) {
    JSValue exc = JS_GetException(ctx);
    res.error_text = formatJsException(ctx, exc, /*line_offset=*/1);
    JS_FreeValue(ctx, exc);
  } else {
    main_promise = JS_Call(ctx, fn, JS_UNDEFINED, 0, nullptr);
    if (JS_IsException(main_promise)) {
      JSValue exc = JS_GetException(ctx);
      res.error_text = isJsOomException(ctx, exc)
                           ? "Workflow JS VM exceeded 64 MB memory limit"
                           : formatJsException(ctx, exc, /*line_offset=*/1);
      JS_FreeValue(ctx, exc);
    } else {
      bool hard_aborted = false;
      while (JS_PromiseState(ctx, main_promise) == JS_PROMISE_PENDING) {
        if (!drainPendingJsJobs(rt, ctx, [&]() { return wf_state.pollAbort() != nullptr; }, wf_state.oom_tripped)) {
          hard_aborted = true;
          break;
        }
        if (JS_PromiseState(ctx, main_promise) != JS_PROMISE_PENDING) break;

        if (!wf_state.pending_ops.empty()) {
          auto ops = std::move(wf_state.pending_ops);
          wf_state.pending_ops.clear();

          // 将同一 tick 内并发提交的多个 agent(...)（如 Promise.all([agent(...), agent(...)])）合并为并行批
          std::vector<WorkflowAgentTask> single_agent_tasks;
          for (const auto& op : ops) {
            if (op.kind == PendingWfOp::Kind::Agent) {
              single_agent_tasks.push_back(op.single_task);
            }
          }
          std::vector<WorkflowAgentOutcome> single_outcomes;
          if (!single_agent_tasks.empty()) {
            single_outcomes = executeAgentBatch(wf_state, single_agent_tasks, 4);
          }

          size_t single_cursor = 0;
          for (size_t i = 0; i < ops.size(); ++i) {
            auto& op = ops[i];
            if (hard_aborted || wf_state.oom_tripped || wf_state.pollAbort() != nullptr) {
              JS_FreeValue(ctx, op.resolve_fn);
              JS_FreeValue(ctx, op.reject_fn);
              hard_aborted = true;
              continue;
            }
            if (op.kind == PendingWfOp::Kind::Agent) {
              const auto& out = single_outcomes[single_cursor++];
              if (!out.ok) {
                JSValue err = JS_NewPlainError(ctx, "%s", out.error.empty() ? "Subagent execution failed" : out.error.c_str());
                if (!settleJsPromise(ctx, op.reject_fn, err, wf_state.oom_tripped)) hard_aborted = true;
              } else {
                JSValue val = jsonToJs(ctx, out.value);
                if (!settleJsPromise(ctx, op.resolve_fn, val, wf_state.oom_tripped)) hard_aborted = true;
              }
            } else if (op.kind == PendingWfOp::Kind::ParallelAgents) {
              auto outs = executeAgentBatch(wf_state, op.batch_tasks, op.max_concurrency);
              nlohmann::json arr = nlohmann::json::array();
              for (const auto& o : outs) {
                if (!o.ok) arr.push_back({{"ok", false}, {"error", o.error}});
                else arr.push_back(o.value);
              }
              JSValue val = jsonToJs(ctx, arr);
              if (!settleJsPromise(ctx, op.resolve_fn, val, wf_state.oom_tripped)) hard_aborted = true;
            } else if (op.kind == PendingWfOp::Kind::CallTool) {
              LinkedDeadlineStop linked(wf_state.stop, wf_state.deadline);
              WorkflowToolOutcome to = wf_state.host->call_tool(op.tool_name, op.tool_args, linked.token());
              JSValue val = jsonToJs(ctx, nlohmann::json{{"ok", to.ok}, {"output", to.output}, {"is_error", to.is_error}});
              if (!settleJsPromise(ctx, op.resolve_fn, val, wf_state.oom_tripped)) hard_aborted = true;
            }
            JS_FreeValue(ctx, op.resolve_fn);
            JS_FreeValue(ctx, op.reject_fn);
          }
          if (hard_aborted || wf_state.oom_tripped) break;
          continue;
        }

        res.error_text = "Workflow script did not settle (dangling unresolved Promise)";
        hard_aborted = true;
        break;
      }

      if (wf_state.oom_tripped) {
        res.error_text = "Workflow JS VM exceeded 64 MB memory limit";
      } else if (hard_aborted) {
        if (res.error_text.empty()) {
          (void)wf_state.pollAbort();
          res.error_text = wf_state.latched_abort_msg.empty() ? "Workflow aborted" : wf_state.latched_abort_msg;
        }
      } else {
        const JSPromiseStateEnum st = JS_PromiseState(ctx, main_promise);
        if (st == JS_PROMISE_FULFILLED) {
          res.ok = true;
          JSValue rval = JS_PromiseResult(ctx, main_promise);
          std::string conv_err;
          if (!JS_IsUndefined(rval)) {
            (void)jsToJson(ctx, rval, res.result_value, conv_err, false);
          } else {
            JSValue g = JS_GetGlobalObject(ctx);
            JSValue gr = JS_GetPropertyStr(ctx, g, "result");
            if (!JS_IsUndefined(gr) && !JS_IsException(gr)) {
              (void)jsToJson(ctx, gr, res.result_value, conv_err, false);
            }
            JS_FreeValue(ctx, gr);
            JS_FreeValue(ctx, g);
          }
          JS_FreeValue(ctx, rval);
        } else if (st == JS_PROMISE_REJECTED) {
          JSValue reason = JS_PromiseResult(ctx, main_promise);
          res.error_text = isJsOomException(ctx, reason)
                               ? "Workflow JS VM exceeded 64 MB memory limit"
                               : formatJsException(ctx, reason, /*line_offset=*/1);
          JS_FreeValue(ctx, reason);
        }
      }
    }
  }

  wf_state.freePendingCallbacks(ctx);
  JS_FreeValue(ctx, main_promise);
  JS_FreeValue(ctx, fn);
  JS_SetInterruptHandler(rt, nullptr, nullptr);
  JS_SetContextOpaque(ctx, nullptr);

  {
    std::scoped_lock lk(wf_state.out_mu);
    res.stdout_text = std::move(wf_state.stdout_buf);
  }
  res.phases_count = wf_state.phases_count.load(std::memory_order_relaxed);
  res.agent_calls = wf_state.agent_calls.load(std::memory_order_relaxed);
  return res;
}

}  // namespace dsh::exec
