#include "exec/ptc/qjs_ts_compiler.h"

#include "exec/ptc/qjs_value_bridge.h"
#include "quickjs.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace dsh::exec {

// 由 CMake EmbedBinary.cmake 从 res/ptc/ptc_ts_compiler.min.js 生成（末尾带 0x00 哨兵）
extern const uint8_t kPtcTsCompilerJs[];
extern const size_t kPtcTsCompilerJsSize;

namespace {

constexpr size_t kCompilerThreadStackBytes = 8u * 1024u * 1024u;
constexpr size_t kCompilerJsStackLimitBytes = 4u * 1024u * 1024u;
constexpr size_t kCompilerMemoryLimitBytes = 64u * 1024u * 1024u;

#ifdef _WIN32
DWORD WINAPI compilerThreadEntry(LPVOID param) {
  auto* fn = static_cast<std::function<void()>*>(param);
  (*fn)();
  delete fn;
  return 0;
}
#else
void* compilerThreadEntry(void* param) {
  auto* fn = static_cast<std::function<void()>*>(param);
  (*fn)();
  delete fn;
  return nullptr;
}
#endif

}  // namespace

QjsTsCompiler& QjsTsCompiler::instance() {
  static QjsTsCompiler inst;
  return inst;
}

QjsTsCompiler::~QjsTsCompiler() {
  void* thr = nullptr;
  {
    std::scoped_lock lk(queue_mu_);
    stopping_ = true;
    thr = native_thread_;
    native_thread_ = nullptr;
  }
  queue_cv_.notify_all();
  if (thr != nullptr) {
#ifdef _WIN32
    HANDLE h = static_cast<HANDLE>(thr);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    auto* pt = static_cast<pthread_t*>(thr);
    pthread_join(*pt, nullptr);
    delete pt;
#endif
  }
}

void QjsTsCompiler::ensureWorkerLocked() {
  if (worker_started_) return;
  worker_started_ = true;
  auto* entry = new std::function<void()>([this]() { workerMain(); });
#ifdef _WIN32
  HANDLE h = CreateThread(nullptr, kCompilerThreadStackBytes, &compilerThreadEntry, entry, 0, nullptr);
  if (!h) {
    delete entry;
    worker_started_ = false;
    return;
  }
  native_thread_ = h;
#else
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kCompilerThreadStackBytes);
  auto* pt = new pthread_t{};
  if (pthread_create(pt, &attr, &compilerThreadEntry, entry) != 0) {
    pthread_attr_destroy(&attr);
    delete pt;
    delete entry;
    worker_started_ = false;
    return;
  }
  pthread_attr_destroy(&attr);
  native_thread_ = pt;
#endif
}

void QjsTsCompiler::workerMain() {
  JSRuntime* rt = JS_NewRuntime();
  JSContext* ctx = nullptr;
  std::string init_err;

  if (!rt) {
    init_err = "Failed to allocate QuickJS compiler runtime";
  } else {
    JS_SetMemoryLimit(rt, kCompilerMemoryLimitBytes);
    JS_SetMaxStackSize(rt, kCompilerJsStackLimitBytes);
    JS_UpdateStackTop(rt);
    ctx = JS_NewContext(rt);
    if (!ctx) {
      init_err = "Failed to allocate QuickJS compiler context";
    } else {
      JSValue eval_res = JS_Eval(
          ctx,
          reinterpret_cast<const char*>(kPtcTsCompilerJs),
          kPtcTsCompilerJsSize,
          "<ptc_ts_compiler>",
          JS_EVAL_TYPE_GLOBAL);
      if (JS_IsException(eval_res)) {
        JSValue exc = JS_GetException(ctx);
        init_err = "Failed to initialize embedded TS compiler: " + formatJsException(ctx, exc);
        JS_FreeValue(ctx, exc);
        JS_FreeValue(ctx, eval_res);
        JS_FreeContext(ctx);
        ctx = nullptr;
      } else {
        JS_FreeValue(ctx, eval_res);
      }
    }
  }

  uint64_t compile_count = 0;
  while (true) {
    Job* job = nullptr;
    {
      std::unique_lock lk(queue_mu_);
      queue_cv_.wait(lk, [&]() { return stopping_ || active_job_ != nullptr; });
      if (stopping_ && active_job_ == nullptr) break;
      job = active_job_;
    }

    TsCompileResult out;
    if (!ctx) {
      out.error = init_err.empty() ? "Embedded TS compiler unavailable" : init_err;
    } else {
      JS_UpdateStackTop(rt);
      JSValue global = JS_GetGlobalObject(ctx);
      JSValue fn = JS_GetPropertyStr(ctx, global, job->fn_name);
      JS_FreeValue(ctx, global);
      if (!JS_IsFunction(ctx, fn)) {
        JS_FreeValue(ctx, fn);
        out.error = std::string("Missing compiler entry: ") + job->fn_name;
      } else {
        JSValue args[2] = {JS_UNDEFINED, JS_UNDEFINED};
        int argc = 1;
        args[0] = JS_NewStringLen(ctx, job->arg0.data(), job->arg0.size());
        bool arg_ok = !JS_IsException(args[0]);
        if (arg_ok && job->has_arg1) {
          args[1] = JS_NewStringLen(ctx, job->arg1.data(), job->arg1.size());
          argc = 2;
          arg_ok = !JS_IsException(args[1]);
        }
        if (!arg_ok) {
          JSValue exc = JS_GetException(ctx);
          out.error = formatJsException(ctx, exc);
          JS_FreeValue(ctx, exc);
          JS_FreeValue(ctx, args[0]);
          JS_FreeValue(ctx, args[1]);
          JS_FreeValue(ctx, fn);
        } else {
          JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, argc, args);
          JS_FreeValue(ctx, args[0]);
          if (argc == 2) JS_FreeValue(ctx, args[1]);
          JS_FreeValue(ctx, fn);

          if (JS_IsException(ret)) {
            JSValue exc = JS_GetException(ctx);
            out.error = formatJsException(ctx, exc);
            JS_FreeValue(ctx, exc);
          } else {
            const std::string raw = jsToStdString(ctx, ret);
            JS_FreeValue(ctx, ret);
            if ((++compile_count & 63u) == 0u) JS_RunGC(rt);
            try {
              auto parsed = nlohmann::json::parse(raw);
              out.ok = parsed.value("ok", false);
              if (out.ok) out.code = parsed.value("code", std::string{});
              else out.error = parsed.value("error", std::string{"TypeScript compilation failed"});
            } catch (const std::exception& ex) {
              out.error = std::string("Invalid compiler response: ") + ex.what();
            }
          }
        }
      }
    }

    {
      std::scoped_lock lk(queue_mu_);
      job->result = std::move(out);
      job->done = true;
      active_job_ = nullptr;
    }
    done_cv_.notify_one();
  }

  if (ctx) JS_FreeContext(ctx);
  if (rt) JS_FreeRuntime(rt);
}

TsCompileResult QjsTsCompiler::submitJob(const char* fn_name, std::string arg0, const std::string* arg1) {
  std::scoped_lock call_lk(call_mu_);
  Job job;
  job.fn_name = fn_name;
  job.arg0 = std::move(arg0);
  if (arg1 != nullptr) {
    job.has_arg1 = true;
    job.arg1 = *arg1;
  }

  {
    std::unique_lock lk(queue_mu_);
    if (stopping_) {
      return {false, {}, "TS compiler is shutting down"};
    }
    ensureWorkerLocked();
    if (!worker_started_) {
      return {false, {}, "Failed to launch TS compiler worker thread"};
    }
    active_job_ = &job;
  }
  queue_cv_.notify_one();

  {
    std::unique_lock lk(queue_mu_);
    done_cv_.wait(lk, [&]() { return job.done; });
  }
  return std::move(job.result);
}

TsCompileResult QjsTsCompiler::compilePtcScopedRepl(
    std::string_view ts_code,
    const std::vector<std::pair<std::string, std::string>>& prev_bindings) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& [name, kind] : prev_bindings) {
    arr.push_back({{"name", name}, {"kind", kind}});
  }
  const std::string bindings_json = arr.dump();
  return submitJob("__dshCompilePtc", std::string(ts_code), &bindings_json);
}

TsCompileResult QjsTsCompiler::compileWorkflowBody(std::string_view ts_code) {
  return submitJob("__dshCompileWorkflow", std::string(ts_code), nullptr);
}

}  // namespace dsh::exec
