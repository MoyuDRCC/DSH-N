#include "exec/runtime/job_manager.h"

#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>

namespace dsh::exec {

// ---- VirtualJobHandle ----

void VirtualJobHandle::appendStdout(std::string_view chunk) {
  if (!chunk.empty()) stdout_buf_.append(chunk);
}

void VirtualJobHandle::appendStderr(std::string_view chunk) {
  if (!chunk.empty()) stderr_buf_.append(chunk);
}

void VirtualJobHandle::complete(int exit_code, std::string preview) {
  std::function<void(int, std::string)> cb;
  std::string preview_copy;
  {
    std::scoped_lock lk(mu_);
    if (!running_) return;
    running_ = false;
    exit_code_ = exit_code;
    preview_ = std::move(preview);
    preview_copy = preview_;
    cb = std::move(on_complete_);
  }
  cv_.notify_all();
  if (cb) cb(exit_code, std::move(preview_copy));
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

void VirtualJobHandle::setOnCompleteCallback(std::function<void(int, std::string)> cb) {
  int code = 0;
  std::string preview;
  std::function<void(int, std::string)> immediate_cb;
  {
    std::scoped_lock lk(mu_);
    if (!running_) {
      code = exit_code_;
      preview = preview_;
      immediate_cb = std::move(cb);
    } else {
      on_complete_ = std::move(cb);
    }
  }
  if (immediate_cb) immediate_cb(code, std::move(preview));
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
                                               uint64_t initial_err_cursor) {
  auto rec = std::make_shared<JobRecord>();
  {
    std::scoped_lock lk(mu_);
    rec->meta.job_id = "job_" + std::to_string(next_id_++);
    rec->meta.session_id = std::move(session_id);
    rec->meta.command = std::move(command);
    rec->meta.description = std::move(description);
    rec->meta.cwd = std::move(cwd);
    rec->meta.running = proc->isRunning();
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
      r->meta.running = false;
      r->meta.exit_code = code;
      r->meta.finished_at_ms = nowEpochMs();
      r->meta.combined_output_preview = std::move(combined);
      snapshot = r->meta;
      if (notifier_ && !snapshot.killed) {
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
    std::string cwd) {
  auto rec = std::make_shared<JobRecord>();
  auto handle = std::make_shared<VirtualJobHandle>();
  {
    std::scoped_lock lk(mu_);
    rec->meta.job_id = "job_" + std::to_string(next_id_++);
    rec->meta.session_id = std::move(session_id);
    rec->meta.command = std::move(command);
    rec->meta.description = std::move(description);
    rec->meta.cwd = std::move(cwd);
    rec->meta.running = true;
    rec->meta.started_at_ms = nowEpochMs();
    rec->vjob = handle;
    jobs_[rec->meta.job_id] = rec;
  }

  std::weak_ptr<JobRecord> weak_rec = rec;
  handle->setOnCompleteCallback([this, weak_rec](int code, std::string preview) {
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
      r->meta.running = false;
      r->meta.exit_code = code;
      r->meta.finished_at_ms = nowEpochMs();
      r->meta.combined_output_preview = std::move(preview);
      snapshot = r->meta;
      if (notifier_ && !snapshot.killed) {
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
      rec->meta.running = false;
      rec->meta.exit_code = rec->proc->exitCode();
      if (rec->meta.finished_at_ms == 0) rec->meta.finished_at_ms = nowEpochMs();
    } else if (rec->vjob && !rec->vjob->isRunning()) {
      rec->meta.running = false;
      rec->meta.exit_code = rec->vjob->exitCode();
      if (rec->meta.finished_at_ms == 0) rec->meta.finished_at_ms = nowEpochMs();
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
    read_hook(out.view.session_id, out.view.job_id, !out.view.running);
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
    out.view.running = false;
    out.view.exit_code = rec->proc->exitCode();
  } else if (rec->vjob && !rec->vjob->isRunning()) {
    out.view.running = false;
    out.view.exit_code = rec->vjob->exitCode();
  }
  if (rec->proc) {
    out.stdout_delta = rec->proc->stdoutBuffer().readAll();
    out.stderr_delta = rec->proc->stderrBuffer().readAll();
  } else if (rec->vjob) {
    out.stdout_delta = rec->vjob->stdoutBuffer().readAll();
    out.stderr_delta = rec->vjob->stderrBuffer().readAll();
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
      v.running = false;
      v.exit_code = rec->proc->exitCode();
    } else if (rec->vjob && !rec->vjob->isRunning()) {
      v.running = false;
      v.exit_code = rec->vjob->exitCode();
    }
    views.push_back(std::move(v));
  }
  std::sort(views.begin(), views.end(),
            [](const JobView& a, const JobView& b) { return a.started_at_ms < b.started_at_ms; });
  return views;
}

Result<JobView> BackgroundJobManager::killJob(std::string_view job_id,
                                              std::string_view caller_session_id,
                                              bool* out_was_running) {
  std::shared_ptr<JobRecord> rec;
  bool was_running = false;
  JobView already_settled;
  {
    std::scoped_lock lk(mu_);
    auto it = jobs_.find(std::string(job_id));
    if (it == jobs_.end() ||
        (!caller_session_id.empty() && it->second->meta.session_id != caller_session_id)) {
      return Error::make(ErrorDomain::Tool, "JOB_NOT_FOUND", "Unknown job_id: " + std::string(job_id));
    }
    rec = it->second;
    const bool proc_alive = rec->proc ? rec->proc->isRunning() : (rec->vjob ? rec->vjob->isRunning() : false);
    was_running = rec->meta.running && proc_alive;
    if (was_running) {
      rec->meta.killed = true;
    } else {
      // 作业已自然结束或此前已终止：保持原终态与 finished_at_ms 不被误覆写
      rec->meta.running = false;
      if (rec->proc) rec->meta.exit_code = rec->proc->exitCode();
      else if (rec->vjob) rec->meta.exit_code = rec->vjob->exitCode();
      if (rec->meta.finished_at_ms == 0) rec->meta.finished_at_ms = nowEpochMs();
      already_settled = rec->meta;
    }
  }
  if (out_was_running) *out_was_running = was_running;
  if (!was_running) return already_settled;

  if (rec->proc) {
    rec->proc->terminateTree();
  }
  if (rec->vjob) {
    rec->vjob->requestCancel();
    rec->vjob->complete(-1, "Cancelled");
  }
  JobView snap;
  {
    std::scoped_lock lk(mu_);
    rec->meta.running = false;
    rec->meta.exit_code = rec->proc ? rec->proc->exitCode() : (rec->vjob ? rec->vjob->exitCode() : -1);
    if (rec->meta.finished_at_ms == 0) rec->meta.finished_at_ms = nowEpochMs();
    snap = rec->meta;
  }
  notifyStateChanged(snap.session_id);
  return snap;
}

void BackgroundJobManager::killSessionJobs(std::string_view session_id) {
  std::vector<std::shared_ptr<ManagedProcess>> procs;
  std::vector<std::shared_ptr<VirtualJobHandle>> vjobs;
  {
    std::scoped_lock lk(mu_);
    for (auto& [_, rec] : jobs_) {
      if (rec->meta.session_id == session_id && rec->meta.running) {
        rec->meta.killed = true;
        rec->meta.running = false;
        if (rec->proc) procs.push_back(rec->proc);
        if (rec->vjob) vjobs.push_back(rec->vjob);
      }
    }
  }
  for (auto& p : procs) p->terminateTree();
  for (auto& v : vjobs) {
    v->requestCancel();
    v->complete(-1, "Cancelled");
  }
  if (!procs.empty() || !vjobs.empty()) notifyStateChanged(session_id);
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
      rec->meta.killed = true;
      rec->meta.running = false;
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
