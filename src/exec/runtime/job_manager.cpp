#include "exec/runtime/job_manager.h"

#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>

namespace dsh::exec {

namespace {

// 进程结束/查询时由当前生命周期收口：停止请求产生 Canceled，其余按退出码 Completed/Failed。
JobLifecycle settledLifecycle(JobLifecycle current, int exit_code) noexcept {
  if (current == JobLifecycle::Stopping) return JobLifecycle::Canceled;
  if (current == JobLifecycle::Running) return exit_code == 0 ? JobLifecycle::Completed : JobLifecycle::Failed;
  return current;
}

void settleJobView(JobView& meta, int exit_code) {
  meta.lifecycle = settledLifecycle(meta.lifecycle, exit_code);
  meta.exit_code = exit_code;
  meta.progress.clear();
  if (meta.finished_at_ms == 0) meta.finished_at_ms = nowEpochMs();
}

}  // namespace

// ---- VirtualJobHandle ----

void VirtualJobHandle::appendStdout(std::string_view chunk) {
  if (!chunk.empty()) stdout_buf_.append(chunk);
}

void VirtualJobHandle::appendStderr(std::string_view chunk) {
  if (!chunk.empty()) stderr_buf_.append(chunk);
}

void VirtualJobHandle::updateProgress(std::string line) {
  std::function<void(std::string)> cb;
  {
    std::scoped_lock lk(mu_);
    if (!running_) return;
    cb = on_progress_;
  }
  if (cb) cb(std::move(line));
}

void VirtualJobHandle::complete(int exit_code, std::string preview, std::string detail) {
  std::function<void(int, std::string, std::string)> cb;
  std::string preview_copy;
  std::string detail_copy;
  {
    std::scoped_lock lk(mu_);
    if (!running_) return;
    running_ = false;
    exit_code_ = exit_code;
    preview_ = std::move(preview);
    detail_ = std::move(detail);
    preview_copy = preview_;
    detail_copy = detail_;
    cb = std::move(on_complete_);
  }
  cv_.notify_all();
  if (cb) cb(exit_code, std::move(preview_copy), std::move(detail_copy));
}

void VirtualJobHandle::requestCancel() noexcept {
  stop_src_.request_stop();
  cv_.notify_all();
}

bool VirtualJobHandle::isRunning() const noexcept {
  std::scoped_lock lk(mu_);
  return running_;
}

int VirtualJobHandle::exitCode() const noexcept {
  std::scoped_lock lk(mu_);
  return exit_code_;
}

bool VirtualJobHandle::waitForExit(int64_t timeout_ms, std::stop_token caller_stop) const {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 1));
  std::stop_callback stop_cb(caller_stop, [this]() {
    std::scoped_lock lk(mu_);
    cv_.notify_all();
  });
  std::unique_lock lk(mu_);
  return cv_.wait_until(lk, deadline, [&]() { return !running_ || caller_stop.stop_requested(); }) && !running_;
}

void VirtualJobHandle::setOnProgressCallback(std::function<void(std::string)> cb) {
  std::scoped_lock lk(mu_);
  on_progress_ = std::move(cb);
}

void VirtualJobHandle::setOnCompleteCallback(std::function<void(int, std::string, std::string)> cb) {
  int code = 0;
  std::string preview;
  std::string detail;
  std::function<void(int, std::string, std::string)> immediate_cb;
  {
    std::scoped_lock lk(mu_);
    if (!running_) {
      code = exit_code_;
      preview = preview_;
      detail = detail_;
      immediate_cb = std::move(cb);
    } else {
      on_complete_ = std::move(cb);
    }
  }
  if (immediate_cb) immediate_cb(code, std::move(preview), std::move(detail));
}

// ---- BackgroundJobManager ----

BackgroundJobManager& BackgroundJobManager::shared() {
  static BackgroundJobManager instance;
  return instance;
}

BackgroundJobManager::~BackgroundJobManager() {
  shutdownAll();
}

void BackgroundJobManager::setCompletionNotifier(CompletionNotifier cb) {
  std::unique_lock lk(mu_);
  notifier_ = std::move(cb);
  notifier_cv_.wait(lk, [this]() { return active_notifier_calls_ == 0; });
}

void BackgroundJobManager::setStateChangeNotifier(StateChangeNotifier cb) {
  std::unique_lock lk(mu_);
  state_notifier_ = std::move(cb);
  notifier_cv_.wait(lk, [this]() { return active_notifier_calls_ == 0; });
}

void BackgroundJobManager::notifyStateChanged(std::string_view session_id) {
  StateChangeNotifier cb;
  {
    std::scoped_lock lk(mu_);
    if (!state_notifier_) return;
    cb = state_notifier_;
    ++active_notifier_calls_;
  }
  struct ActiveCallGuard {
    BackgroundJobManager* self;
    ~ActiveCallGuard() {
      {
        std::scoped_lock lk(self->mu_);
        --self->active_notifier_calls_;
      }
      self->notifier_cv_.notify_all();
    }
  } guard{this};
  cb(session_id);
}

void BackgroundJobManager::setOutputReadHook(OutputReadHook cb) {
  std::scoped_lock lk(mu_);
  output_read_hook_ = std::move(cb);
}

std::string BackgroundJobManager::adoptProcess(std::string session_id,
                                               std::string command,
                                               std::string description,
                                               std::string cwd,
                                               std::shared_ptr<ManagedProcess> proc,
                                               uint64_t initial_out_cursor,
                                               uint64_t initial_err_cursor,
                                               std::string kind) {
  auto rec = std::make_shared<JobRecord>();
  {
    std::scoped_lock lk(mu_);
    rec->meta.job_id = "job_" + std::to_string(next_id_++);
    rec->meta.session_id = std::move(session_id);
    rec->meta.command = std::move(command);
    rec->meta.description = std::move(description);
    rec->meta.kind = std::move(kind);
    rec->meta.cwd = std::move(cwd);
    rec->meta.lifecycle = proc->isRunning() ? JobLifecycle::Running
                                              : (proc->exitCode() == 0 ? JobLifecycle::Completed : JobLifecycle::Failed);
    rec->meta.started_at_ms = nowEpochMs();
    rec->proc = proc;
    rec->out_cursor = initial_out_cursor;
    rec->err_cursor = initial_err_cursor;
    jobs_[rec->meta.job_id] = rec;
  }

  std::weak_ptr<JobRecord> weak_rec = rec;
  proc->setOnExitCallback([this, weak_rec](int code) {
    auto r = weak_rec.lock();
    if (!r) return;
    std::string combined;
    if (r->proc) {
      combined = r->proc->stdoutBuffer().readAll();
      const std::string err_txt = r->proc->stderrBuffer().readAll();
      if (!err_txt.empty()) {
        if (!combined.empty()) combined.push_back('\n');
        combined += "[stderr]\n" + err_txt;
      }
      if (combined.size() > 4096) {
        combined = utf::truncateUtf8Safe(combined, 4096, "");
      }
    }
    CompletionNotifier cb;
    JobView snapshot;
    bool invoke_cb = false;
    {
      std::scoped_lock lk(mu_);
      settleJobView(r->meta, code);
      // 进程类任务的终态原因与上游 shell 后台任务一致：退出码，或被终止原因。
      if (r->meta.lifecycle == JobLifecycle::Canceled) {
        r->meta.detail = "killed before exit";
        if (!r->stop_reason.empty()) r->meta.detail += "; " + r->stop_reason;
      } else if (r->meta.detail.empty()) {
        r->meta.detail = "exit code: " + std::to_string(code);
      }
      r->meta.combined_output_preview = std::move(combined);
      snapshot = r->meta;
      if (notifier_ && snapshot.lifecycle != JobLifecycle::Canceled) {
        cb = notifier_;
        ++active_notifier_calls_;
        invoke_cb = true;
      }
    }
    if (invoke_cb) {
      struct ActiveCallGuard {
        BackgroundJobManager* self;
        ~ActiveCallGuard() {
          {
            std::scoped_lock lk(self->mu_);
            --self->active_notifier_calls_;
          }
          self->notifier_cv_.notify_all();
        }
      } guard{this};
      cb(snapshot);
    }
    notifyStateChanged(snapshot.session_id);
  });

  notifyStateChanged(rec->meta.session_id);
  return rec->meta.job_id;
}

std::pair<std::string, std::shared_ptr<VirtualJobHandle>> BackgroundJobManager::createVirtualJob(
    std::string session_id,
    std::string command,
    std::string description,
    std::string cwd,
    std::string kind) {
  auto rec = std::make_shared<JobRecord>();
  auto handle = std::make_shared<VirtualJobHandle>();
  {
    std::scoped_lock lk(mu_);
    rec->meta.job_id = "job_" + std::to_string(next_id_++);
    rec->meta.session_id = std::move(session_id);
    rec->meta.command = std::move(command);
    rec->meta.description = std::move(description);
    rec->meta.kind = std::move(kind);
    rec->meta.cwd = std::move(cwd);
    rec->meta.lifecycle = JobLifecycle::Running;
    rec->meta.started_at_ms = nowEpochMs();
    rec->vjob = handle;
    jobs_[rec->meta.job_id] = rec;
  }

  std::weak_ptr<JobRecord> weak_rec = rec;
  handle->setOnProgressCallback([this, weak_rec](std::string line) {
    auto r = weak_rec.lock();
    if (!r) return;
    std::string session_id;
    bool changed = false;
    {
      std::scoped_lock lk(mu_);
      if (r->meta.isRunning() && r->meta.progress != line) {
        r->meta.progress = std::move(line);
        session_id = r->meta.session_id;
        changed = true;
      }
    }
    if (changed) notifyStateChanged(session_id);
  });
  handle->setOnCompleteCallback([this, weak_rec](int code, std::string preview, std::string detail) {
    auto r = weak_rec.lock();
    if (!r) return;
    if (preview.empty() && r->vjob) {
      preview = r->vjob->stdoutBuffer().readAll();
      const std::string err_txt = r->vjob->stderrBuffer().readAll();
      if (!err_txt.empty()) {
        if (!preview.empty()) preview.push_back('\n');
        preview += "[stderr]\n" + err_txt;
      }
    }
    if (preview.size() > 4096) preview = utf::truncateUtf8Safe(preview, 4096, "");

    CompletionNotifier cb;
    JobView snapshot;
    bool invoke_cb = false;
    {
      std::scoped_lock lk(mu_);
      settleJobView(r->meta, code);
      r->meta.detail = std::move(detail);
      if (r->meta.lifecycle == JobLifecycle::Canceled) {
        if (r->meta.detail.empty()) r->meta.detail = "killed before exit";
        if (!r->stop_reason.empty()) r->meta.detail += "; " + r->stop_reason;
      }
      r->meta.combined_output_preview = std::move(preview);
      snapshot = r->meta;
      if (notifier_ && snapshot.lifecycle != JobLifecycle::Canceled) {
        cb = notifier_;
        ++active_notifier_calls_;
        invoke_cb = true;
      }
    }
    if (invoke_cb) {
      struct ActiveCallGuard {
        BackgroundJobManager* self;
        ~ActiveCallGuard() {
          {
            std::scoped_lock lk(self->mu_);
            --self->active_notifier_calls_;
          }
          self->notifier_cv_.notify_all();
        }
      } guard{this};
      cb(snapshot);
    }
    notifyStateChanged(snapshot.session_id);
  });

  notifyStateChanged(rec->meta.session_id);
  return {rec->meta.job_id, handle};
}

Result<JobOutputChunk> BackgroundJobManager::readOutput(std::string_view job_id,
                                                        bool wait,
                                                        int64_t timeout_ms,
                                                        bool from_start,
                                                        std::stop_token stop,
                                                        std::string_view caller_session_id) {
  std::shared_ptr<JobRecord> rec;
  {
    std::scoped_lock lk(mu_);
    auto it = jobs_.find(std::string(job_id));
    if (it == jobs_.end() ||
        (!caller_session_id.empty() && it->second->meta.session_id != caller_session_id)) {
      return Error::make(ErrorDomain::Tool, "JOB_NOT_FOUND", "Unknown job_id: " + std::string(job_id));
    }
    rec = it->second;
  }

  bool timed_out = false;
  if (wait && rec->proc && rec->proc->isRunning()) {
    const bool exited = rec->proc->waitForExit(std::max<int64_t>(timeout_ms, 50), stop);
    if (!exited && !stop.stop_requested()) {
      timed_out = true;
    }
  } else if (wait && rec->vjob && rec->vjob->isRunning()) {
    const bool exited = rec->vjob->waitForExit(std::max<int64_t>(timeout_ms, 50), stop);
    if (!exited && !stop.stop_requested()) {
      timed_out = true;
    }
  }

  JobOutputChunk out;
  out.timed_out_waiting = timed_out;
  OutputReadHook read_hook;
  {
    std::scoped_lock lk(mu_);
    if (rec->proc && !rec->proc->isRunning()) {
      settleJobView(rec->meta, rec->proc->exitCode());
    } else if (rec->vjob && !rec->vjob->isRunning()) {
      settleJobView(rec->meta, rec->vjob->exitCode());
    }
    out.view = rec->meta;
    read_hook = output_read_hook_;
    auto* out_buf = rec->proc ? &rec->proc->stdoutBuffer() : (rec->vjob ? &rec->vjob->stdoutBuffer() : nullptr);
    auto* err_buf = rec->proc ? &rec->proc->stderrBuffer() : (rec->vjob ? &rec->vjob->stderrBuffer() : nullptr);
    if (out_buf && err_buf) {
      if (from_start) {
        uint64_t zero_out = 0;
        uint64_t zero_err = 0;
        out.stdout_delta = out_buf->readDelta(zero_out);
        out.stderr_delta = err_buf->readDelta(zero_err);
        rec->out_cursor = zero_out;
        rec->err_cursor = zero_err;
      } else {
        out.stdout_delta = out_buf->readDelta(rec->out_cursor);
        out.stderr_delta = err_buf->readDelta(rec->err_cursor);
      }
    }
  }
  if (read_hook) {
    read_hook(out.view.session_id, out.view.job_id, out.view.isSettled());
  }
  return out;
}

Result<JobOutputChunk> BackgroundJobManager::peekOutput(std::string_view job_id,
                                                        std::string_view caller_session_id) const {
  std::shared_ptr<JobRecord> rec;
  JobOutputChunk out;
  {
    std::scoped_lock lk(mu_);
    auto it = jobs_.find(std::string(job_id));
    if (it == jobs_.end() ||
        (!caller_session_id.empty() && it->second->meta.session_id != caller_session_id)) {
      return Error::make(ErrorDomain::Tool, "JOB_NOT_FOUND", "Unknown job_id: " + std::string(job_id));
    }
    rec = it->second;
    out.view = rec->meta;
  }
  if (rec->proc && !rec->proc->isRunning()) {
    settleJobView(out.view, rec->proc->exitCode());
  } else if (rec->vjob && !rec->vjob->isRunning()) {
    settleJobView(out.view, rec->vjob->exitCode());
  }
  if (rec->proc) {
    out.stdout_delta = rec->proc->stdoutBuffer().readAll();
    out.stderr_delta = rec->proc->stderrBuffer().readAll();
    out.truncated = rec->proc->stdoutBuffer().totalWritten() > out.stdout_delta.size() ||
                    rec->proc->stderrBuffer().totalWritten() > out.stderr_delta.size();
  } else if (rec->vjob) {
    out.stdout_delta = rec->vjob->stdoutBuffer().readAll();
    out.stderr_delta = rec->vjob->stderrBuffer().readAll();
    out.truncated = rec->vjob->stdoutBuffer().totalWritten() > out.stdout_delta.size() ||
                    rec->vjob->stderrBuffer().totalWritten() > out.stderr_delta.size();
  }
  return out;
}

Result<JobOutputChunk> BackgroundJobManager::peekOutputTail(std::string_view job_id,
                                                          size_t max_bytes,
                                                          std::string_view caller_session_id) const {
  std::shared_ptr<JobRecord> rec;
  JobOutputChunk out;
  {
    std::scoped_lock lk(mu_);
    auto it = jobs_.find(std::string(job_id));
    if (it == jobs_.end() ||
        (!caller_session_id.empty() && it->second->meta.session_id != caller_session_id)) {
      return Error::make(ErrorDomain::Tool, "JOB_NOT_FOUND", "Unknown job_id: " + std::string(job_id));
    }
    rec = it->second;
    out.view = rec->meta;
  }
  if (rec->proc && !rec->proc->isRunning()) {
    settleJobView(out.view, rec->proc->exitCode());
  } else if (rec->vjob && !rec->vjob->isRunning()) {
    settleJobView(out.view, rec->vjob->exitCode());
  }
  const size_t limit = std::max<size_t>(1, max_bytes);
  const RingStreamBuffer* out_buf = rec->proc ? &rec->proc->stdoutBuffer()
                                               : (rec->vjob ? &rec->vjob->stdoutBuffer() : nullptr);
  const RingStreamBuffer* err_buf = rec->proc ? &rec->proc->stderrBuffer()
                                               : (rec->vjob ? &rec->vjob->stderrBuffer() : nullptr);
  if (out_buf != nullptr) {
    out.truncated = out_buf->totalWritten() > limit;
    out.stdout_delta = out_buf->readTail(limit);
  }
  if (err_buf != nullptr) {
    out.truncated = out.truncated || err_buf->totalWritten() > limit;
    out.stderr_delta = err_buf->readTail(limit);
  }
  return out;
}

std::vector<JobView> BackgroundJobManager::listJobs(std::string_view session_id) const {
  std::scoped_lock lk(mu_);
  std::vector<JobView> views;
  for (const auto& [_, rec] : jobs_) {
    if (!session_id.empty() && rec->meta.session_id != session_id) continue;
    JobView v = rec->meta;
    if (rec->proc && !rec->proc->isRunning()) {
      settleJobView(v, rec->proc->exitCode());
    } else if (rec->vjob && !rec->vjob->isRunning()) {
      settleJobView(v, rec->vjob->exitCode());
    }
    views.push_back(std::move(v));
  }
  std::sort(views.begin(), views.end(),
            [](const JobView& a, const JobView& b) { return a.started_at_ms < b.started_at_ms; });
  return views;
}

Result<JobView> BackgroundJobManager::requestStopJob(std::string_view job_id,
                                                    std::string_view caller_session_id,
                                                    bool* out_was_running,
                                                    std::string_view reason) {
  std::shared_ptr<JobRecord> rec;
  JobView snapshot;
  bool accepted = false;
  {
    std::scoped_lock lk(mu_);
    auto it = jobs_.find(std::string(job_id));
    if (it == jobs_.end() ||
        (!caller_session_id.empty() && it->second->meta.session_id != caller_session_id)) {
      return Error::make(ErrorDomain::Tool, "JOB_NOT_FOUND", "Unknown job_id: " + std::string(job_id));
    }
    rec = it->second;
    const bool proc_alive = rec->proc ? rec->proc->isRunning() : (rec->vjob ? rec->vjob->isRunning() : false);
    if (rec->meta.lifecycle == JobLifecycle::Running && proc_alive) {
      rec->meta.lifecycle = JobLifecycle::Stopping;
      if (!reason.empty()) rec->stop_reason = std::string(reason);
      accepted = true;
    } else if (rec->meta.lifecycle == JobLifecycle::Running) {
      // 进程已退出但回调尚未落盘：先用实际退出码补一次终态，不能把已结束作业变成 Stopping。
      const int code = rec->proc ? rec->proc->exitCode() : (rec->vjob ? rec->vjob->exitCode() : -1);
      settleJobView(rec->meta, code);
    }
    snapshot = rec->meta;
  }
  if (out_was_running) *out_was_running = accepted;
  if (!accepted) return snapshot;
  if (rec->proc) rec->proc->terminateTree();
  if (rec->vjob) rec->vjob->requestCancel();
  notifyStateChanged(snapshot.session_id);
  return snapshot;
}

Result<JobView> BackgroundJobManager::killJob(std::string_view job_id,
                                              std::string_view caller_session_id,
                                              bool* out_was_running,
                                              std::string_view reason) {
  auto requested = requestStopJob(job_id, caller_session_id, out_was_running, reason);
  if (!requested) return requested;
  JobView view = requested.value();
  if (view.isStopping()) {
    std::shared_ptr<JobRecord> rec;
    {
      std::scoped_lock lk(mu_);
      auto it = jobs_.find(std::string(job_id));
      if (it != jobs_.end()) rec = it->second;
    }
    if (rec) {
      // 旧工具/调用方仍期望阻塞到结果；UI 走 requestStopJob 立即拿到 Stopping。
      if (rec->proc) rec->proc->waitForExit(3000, {});
      else if (rec->vjob) rec->vjob->complete(-1, "Cancelled");
      std::scoped_lock lk(mu_);
      if (rec->proc && !rec->proc->isRunning()) settleJobView(rec->meta, rec->proc->exitCode());
      else if (rec->vjob && !rec->vjob->isRunning()) settleJobView(rec->meta, rec->vjob->exitCode());
      view = rec->meta;
    }
  }
  return view;
}

void BackgroundJobManager::killSessionJobs(std::string_view session_id) {
  std::vector<std::shared_ptr<ManagedProcess>> procs;
  std::vector<std::shared_ptr<VirtualJobHandle>> vjobs;
  bool touched = false;
  {
    std::scoped_lock lk(mu_);
    for (auto& [_, rec] : jobs_) {
      if (rec->meta.session_id != session_id || rec->meta.lifecycle != JobLifecycle::Running) continue;
      touched = true;
      // 与 requestStopJob 同一口径：进程已退出但退出回调尚未落盘时，按实际退出码补终态，
      // 不能把自然结束的作业标成 Stopping（随后回调会把它结算成 Canceled）。
      const bool proc_alive = rec->proc ? rec->proc->isRunning() : (rec->vjob ? rec->vjob->isRunning() : false);
      if (!proc_alive) {
        const int code = rec->proc ? rec->proc->exitCode() : (rec->vjob ? rec->vjob->exitCode() : -1);
        settleJobView(rec->meta, code);
        continue;
      }
      rec->meta.lifecycle = JobLifecycle::Stopping;
      if (rec->proc) procs.push_back(rec->proc);
      if (rec->vjob) vjobs.push_back(rec->vjob);
    }
  }
  for (auto& p : procs) p->terminateTree();
  for (auto& v : vjobs) {
    v->requestCancel();
    v->complete(-1, "Cancelled");
  }
  if (touched) notifyStateChanged(session_id);
}

void BackgroundJobManager::shutdownAll() {
  std::vector<std::shared_ptr<ManagedProcess>> procs;
  std::vector<std::shared_ptr<VirtualJobHandle>> vjobs;
  {
    std::unique_lock lk(mu_);
    notifier_ = nullptr;
    state_notifier_ = nullptr;
    output_read_hook_ = nullptr;
    for (auto& [_, rec] : jobs_) {
      rec->meta.lifecycle = JobLifecycle::Canceled;
      rec->meta.finished_at_ms = nowEpochMs();
      if (rec->proc) procs.push_back(rec->proc);
      if (rec->vjob) vjobs.push_back(rec->vjob);
    }
    jobs_.clear();
    notifier_cv_.wait(lk, [this]() { return active_notifier_calls_ == 0; });
  }
  for (auto& p : procs) p->terminateTree();
  for (auto& v : vjobs) {
    v->requestCancel();
    v->complete(-1, "Shutdown");
  }
}

}  // namespace dsh::exec
