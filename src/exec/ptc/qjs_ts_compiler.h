#pragma once

#include <condition_variable>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::exec {

struct TsCompileResult {
  bool ok = false;
  std::string code;
  std::string error;
};

// 共享 TypeScript 编译器封装（内嵌 Sucrase + Acorn）
// 运行于独立的 8MB 大栈常驻线程，避免递归下降解析复杂箭头函数/嵌套泛型时触碰默认线程栈限制
class QjsTsCompiler {
public:
  static QjsTsCompiler& instance();

  TsCompileResult compilePtcScopedRepl(
      std::string_view ts_code,
      const std::vector<std::pair<std::string, std::string>>& prev_bindings);

  TsCompileResult compileWorkflowBody(std::string_view ts_code);

private:
  struct Job {
    const char* fn_name = nullptr;
    std::string arg0;
    bool has_arg1 = false;
    std::string arg1;
    TsCompileResult result;
    bool done = false;
  };

  QjsTsCompiler() = default;
  ~QjsTsCompiler();

  void ensureWorkerLocked();
  void workerMain();
  TsCompileResult submitJob(const char* fn_name, std::string arg0, const std::string* arg1);

  std::mutex call_mu_;
  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::condition_variable done_cv_;
  Job* active_job_ = nullptr;
  bool stopping_ = false;
  bool worker_started_ = false;
  void* native_thread_ = nullptr;
};

}  // namespace dsh::exec
