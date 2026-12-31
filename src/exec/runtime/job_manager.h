#pragma once

#include "base/result.h"
#include "agent/execution_world.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::exec {

using RingStreamBuffer = agent::RingStreamBuffer;
using ManagedProcess = agent::ManagedProcess;

// 平台沙箱受控进程启动原语（由 sandbox_win.cpp / sandbox_linux.cpp 实现）
Result<std::shared_ptr<ManagedProcess>> spawnSandboxedManagedProcess(
    const agent::ProcessRequest& req,
    std::string_view workspace_root,
    agent::SandboxMode mode,
    std::stop_token stop = {});

enum class JobLifecycle : uint8_t { Running, Stopping, Completed, Failed, Canceled };

struct JobView {
  std::string job_id;
  std::string session_id;
  std::string command;
  std::string description;
  std::string kind;               // 任务类型（bash/pwsh/ssh/terminal/subagent）
  std::string cwd;
  JobLifecycle lifecycle = JobLifecycle::Running;
  int exit_code = 0;
  // 生产者提供的实时进度行（结算时清空）与终态原因（仅结算后有效），对应上游 JobView.progress/detail。
  std::string progress;
  std::string detail;
  int64_t started_at_ms = 0;
  int64_t finished_at_ms = 0;
  std::string combined_output_preview;

  bool isRunning() const noexcept {
    return lifecycle == JobLifecycle::Running || lifecycle == JobLifecycle::Stopping;
  }
  bool isStopping() const noexcept { return lifecycle == JobLifecycle::Stopping; }
  bool isSettled() const noexcept { return !isRunning(); }
  bool wasCanceled() const noexcept { return lifecycle == JobLifecycle::Canceled; }
};

struct JobOutputChunk {
  JobView view;
  std::string stdout_delta;
  std::string stderr_delta;
  bool timed_out_waiting = false;
  bool truncated = false;  // 只读尾窗读取时，更早的输出已被截断
};

// 进程内异步任务挂载到 BackgroundJobManager 的控制句柄
class VirtualJobHandle {
public:
  void appendStdout(std::string_view chunk);
  void appendStderr(std::string_view chunk);
  // 生产者可在运行期间更新进度行；complete 可携带终态原因。
  void updateProgress(std::string line);
  void complete(int exit_code, std::string preview = {}, std::string detail = {});
  std::stop_token stopToken() const noexcept { return stop_src_.get_token(); }
  void requestCancel() noexcept;
  bool isRunning() const noexcept;
  int exitCode() const noexcept;
  bool waitForExit(int64_t timeout_ms, std::stop_token caller_stop) const;
  RingStreamBuffer& stdoutBuffer() noexcept { return stdout_buf_; }
  RingStreamBuffer& stderrBuffer() noexcept { return stderr_buf_; }
  void setOnProgressCallback(std::function<void(std::string)> cb);
  void setOnCompleteCallback(std::function<void(int, std::string, std::string)> cb);

private:
  mutable std::mutex mu_;
  mutable std::condition_variable cv_;
  std::stop_source stop_src_;
  RingStreamBuffer stdout_buf_;
  RingStreamBuffer stderr_buf_;
  bool running_ = true;
  int exit_code_ = 0;
  std::string preview_;
  std::string detail_;
  std::function<void(std::string)> on_progress_;
  std::function<void(int, std::string, std::string)> on_complete_;
};

// 前后台统一后台作业管理器（支持前台命令超时零拷贝无缝提升为后台 Job 及进程内后台任务）
class BackgroundJobManager {
public:
  using CompletionNotifier = std::function<void(const JobView&)>;
  using StateChangeNotifier = std::function<void(std::string_view session_id)>;
  using OutputReadHook = std::function<void(std::string_view session_id, std::string_view job_id, bool settled)>;

  BackgroundJobManager() = default;
  ~BackgroundJobManager();

  void setCompletionNotifier(CompletionNotifier cb);
  void setStateChangeNotifier(StateChangeNotifier cb);
  void setOutputReadHook(OutputReadHook cb);

  // 将正在运行的 ManagedProcess 注册为受管后台作业并返回唯一 job_id
  std::string adoptProcess(std::string session_id,
                           std::string command,
                           std::string description,
                           std::string cwd,
                           std::shared_ptr<ManagedProcess> proc,
                           uint64_t initial_out_cursor = 0,
                           uint64_t initial_err_cursor = 0,
                           std::string kind = "other");

// 注册进程内受管后台作业（如 run_in_background），返回 {job_id, handle}
  std::pair<std::string, std::shared_ptr<VirtualJobHandle>> createVirtualJob(
      std::string session_id,
      std::string command,
      std::string description,
      std::string cwd,
      std::string kind = "other");

  Result<JobOutputChunk> readOutput(std::string_view job_id,
                                    bool wait,
                                    int64_t timeout_ms,
                                    bool from_start,
                                    std::stop_token stop,
                                    std::string_view caller_session_id = {});

  // 只读快照预览（不推进 out_cursor/err_cursor、不触发 output_read_hook，供 UI 面板安全展示）
  Result<JobOutputChunk> peekOutput(std::string_view job_id,
                                    std::string_view caller_session_id = {}) const;

  std::vector<JobView> listJobs(std::string_view session_id = {}) const;
  Result<JobView> killJob(std::string_view job_id,
                          std::string_view caller_session_id = {},
                          bool* out_was_running = nullptr,
                          std::string_view reason = {});
  // 请求停止并立即返回 Stopping；进程真正退出后由完成回调把状态收口为 Canceled/Failed。
  Result<JobView> requestStopJob(std::string_view job_id,
                                 std::string_view caller_session_id = {},
                                 bool* out_was_running = nullptr,
                                 std::string_view reason = {});
  // 只读尾窗：不推进 readOutput 游标、不触发 output_read_hook；更早输出用 truncated 表示。
  Result<JobOutputChunk> peekOutputTail(std::string_view job_id,
                                        size_t max_bytes,
                                        std::string_view caller_session_id = {}) const;
  void killSessionJobs(std::string_view session_id);
  void shutdownAll();

  static BackgroundJobManager& shared();

private:
  struct JobRecord {
    JobView meta;
    std::shared_ptr<ManagedProcess> proc;
    std::shared_ptr<VirtualJobHandle> vjob;
    uint64_t out_cursor = 0;
    uint64_t err_cursor = 0;
    std::string stop_reason;   // 停止请求携带的原因，结算时并入被杀任务的 detail
  };

  void notifyStateChanged(std::string_view session_id);

  mutable std::mutex mu_;
  std::condition_variable notifier_cv_;
  uint64_t active_notifier_calls_ = 0;
  uint64_t next_id_ = 1;
  CompletionNotifier notifier_;
  StateChangeNotifier state_notifier_;
  OutputReadHook output_read_hook_;
  std::unordered_map<std::string, std::shared_ptr<JobRecord>> jobs_;
};

}  // namespace dsh::exec
