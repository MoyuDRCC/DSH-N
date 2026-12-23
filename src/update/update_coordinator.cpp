#include "update/update_coordinator.h"
#include "update/update_coordinator_internal.h"

#include "base/time_utils.h"
#include "compat/paths.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <random>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace dsh::update {

using namespace detail;

UpdateCoordinator::UpdateCoordinator(std::shared_ptr<net::IHttpTransport> transport,
                                     UpdateCoordinatorOptions opts,
                                     StateCallback on_state_changed)
    : transport_(std::move(transport)),
      opts_(std::move(opts)),
      feed_(transport_,
            [&]() {
              ReleaseFeedConfig fc = opts_.feed_override;
              if (fc.cache_dir.empty() && !opts_.updates_root.empty()) {
                fc.cache_dir = opts_.updates_root / "cache";
              }
              if (fc.mirror_url.empty()) {
                fc.mirror_url = opts_.mirror_url;
              }
              if (fc.mirror_url.empty()) {
                if (const char* env_mir = std::getenv("DSH_UPDATE_MIRROR_URL"); env_mir && *env_mir) {
                  fc.mirror_url = env_mir;
                }
              }
              return fc;
            }()),
      on_state_changed_(std::move(on_state_changed)) {
  opts_.base_interval_ms = readEnvDurationMs("DSH_UPDATE_INTERVAL_MS", opts_.base_interval_ms, 5'000);
  opts_.max_backoff_ms = std::max(opts_.base_interval_ms, opts_.max_backoff_ms);
  if (envTruthy("DSH_UPDATE_ENABLE_DEV")) {
    opts_.enable_in_dev_build = true;
  }

  state_.channel = opts_.initial_channel;
  state_.channel_unlocked = opts_.initial_unlocked;
  state_.install_mode = opts_.install_mode;
  state_.updates_enabled = (opts_.install_mode != UpdateInstallMode::DevBuild) || opts_.enable_in_dev_build;
  if (!opts_.initial_config_error.empty()) {
    state_.config_error = opts_.initial_config_error;
    state_.phase = UpdatePhase::Error;
    state_.failed_op = UpdateFailedOperation::Configuration;
    state_.failure_kind = UpdateFailureKind::Configuration;
    state_.error_message = "Invalid update configuration in config.json";
    state_.technical_details = opts_.initial_config_error_details;
  }
}

UpdateCoordinator::~UpdateCoordinator() {
  shutdown();
}

void UpdateCoordinator::ensureWorkerStartedLocked() {
  if (!disposed_ && !worker_thread_.joinable()) {
    worker_thread_ = std::jthread([this](std::stop_token st) { workerLoop(st); });
  }
}

void UpdateCoordinator::startSchedule() {
  std::lock_guard<std::mutex> lk(mu_);
  if (disposed_) return;
  if (started_epoch_ms_ == 0) started_epoch_ms_ = nowEpochMs();
  ensureWorkerStartedLocked();
  if (!sched_thread_.joinable() && state_.updates_enabled) {
    sched_thread_ = std::jthread([this](std::stop_token st) { scheduleLoop(st); });
  }
}

void UpdateCoordinator::shutdown() {
  std::jthread sched_to_join;
  std::jthread worker_to_join;
  std::deque<PendingCommand> dropped_cmds;
  std::vector<std::function<void(const UpdateSnapshot&)>> dropped_cbs;
  {
    std::lock_guard<std::mutex> lk(mu_);
    disposed_ = true;
    active_op_stop_.request_stop();
    dropped_cmds = std::move(cmd_queue_);
    cmd_queue_.clear();
    dropped_cbs = std::move(coalesced_check_cbs_);
    coalesced_check_cbs_.clear();
    sched_to_join = std::move(sched_thread_);
    worker_to_join = std::move(worker_thread_);
  }
  sched_cv_.notify_all();
  worker_cv_.notify_all();
  if (sched_to_join.joinable()) {
    sched_to_join.request_stop();
    sched_to_join.join();
  }
  if (worker_to_join.joinable()) {
    worker_to_join.request_stop();
    worker_to_join.join();
  }
}

UpdateSnapshot UpdateCoordinator::snapshot() const {
  std::lock_guard<std::mutex> lk(mu_);
  return state_;
}

bool UpdateCoordinator::hasReadyStagedTarget() const {
  std::filesystem::path staged;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_ || !state_.config_error.empty() || state_.version.empty() || staged_installer_path_.empty()) {
      return false;
    }
    staged = staged_installer_path_;
  }
  std::error_code ec;
  return std::filesystem::is_regular_file(compat::toNativeLongPath(staged), ec) && !ec;
}

void UpdateCoordinator::setChannelPersisting(bool active) {
  UpdateSnapshot snap;
  bool notify = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_ || channel_persisting_ == active) return;
    channel_persisting_ = active;
    state_.channel_changing = (pending_channel_switches_ > 0 || channel_persisting_);
    snap = state_;
    notify = true;
  }
  if (notify) notifySnapshot(snap);
}

void UpdateCoordinator::setMirrorUrl(std::string mirror_url) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    opts_.mirror_url = mirror_url;
  }
  feed_.setMirrorUrl(std::move(mirror_url));
}

bool UpdateCoordinator::hasReadyStagedLocked() const noexcept {
  return state_.phase == UpdatePhase::Ready ||
         (!staged_installer_path_.empty() && state_.phase == UpdatePhase::Error &&
          state_.failed_op == UpdateFailedOperation::Install);
}

void UpdateCoordinator::notifySnapshot(const UpdateSnapshot& snap) const {
  if (on_state_changed_) on_state_changed_(snap);
}

int64_t UpdateCoordinator::nextScheduleDelayMsLocked() const {
  int64_t delay = opts_.base_interval_ms;
  if (consecutive_auto_failures_ > 0) {
    const uint64_t mult = 1ULL << std::min(consecutive_auto_failures_, 4);
    const uint64_t cap = static_cast<uint64_t>(std::max<int64_t>(5'000, opts_.max_backoff_ms));
    const uint64_t base = static_cast<uint64_t>(std::max<int64_t>(5'000, opts_.base_interval_ms));
    delay = static_cast<int64_t>(base > cap / mult ? cap : base * mult);
  }
  thread_local std::mt19937_64 rng(std::random_device{}());
  std::uniform_real_distribution<double> dist(0.8, 1.2);
  return std::max<int64_t>(5'000, static_cast<int64_t>(static_cast<double>(delay) * dist(rng)));
}

void UpdateCoordinator::scheduleLoop(std::stop_token st) {
  // 延后冷启动窗口后再执行首次自动检查，避免争抢首帧与冷启动 I/O 资源
  {
    std::unique_lock<std::mutex> lk(mu_);
    const int64_t init_wait = std::min<int64_t>(opts_.startup_delay_ms, opts_.base_interval_ms);
    if (sched_cv_.wait_for(lk, st, std::chrono::milliseconds(init_wait), [&]() { return disposed_; })) {
      return;
    }
  }
  while (!st.stop_requested()) {
    checkAsync(false);
    std::unique_lock<std::mutex> lk(mu_);
    if (disposed_) break;
    const int64_t wait_ms = nextScheduleDelayMsLocked();
    if (sched_cv_.wait_for(lk, st, std::chrono::milliseconds(wait_ms), [&]() { return disposed_; })) {
      break;
    }
  }
}

void UpdateCoordinator::onWindowForeground() {
  bool should_check = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_ || !state_.updates_enabled || !state_.config_error.empty()) return;
    const int64_t now = nowEpochMs();
    if (last_check_epoch_ms_ == 0) {
      // 尚未完成首次检查前遵守冷启动延时期，不因首帧 WM_ACTIVATE 提前触发网络请求
      if (started_epoch_ms_ == 0 || (now - started_epoch_ms_) < opts_.startup_delay_ms) return;
      should_check = true;
    } else if ((now - last_check_epoch_ms_) >= nextScheduleDelayMsLocked()) {
      should_check = true;
    }
  }
  if (should_check) checkAsync(false);
}

void UpdateCoordinator::workerLoop(std::stop_token thread_stop) {
  while (!thread_stop.stop_requested()) {
    PendingCommand cmd;
    std::stop_token op_stop;
    {
      std::unique_lock<std::mutex> lk(mu_);
      worker_cv_.wait(lk, thread_stop, [&]() { return disposed_ || !cmd_queue_.empty(); });
      if (disposed_ || thread_stop.stop_requested()) break;
      cmd = std::move(cmd_queue_.front());
      cmd_queue_.pop_front();
      active_op_stop_ = std::stop_source{};
      op_stop = active_op_stop_.get_token();
      op_running_ = true;
    }

    switch (cmd.kind) {
      case PendingCommand::Kind::Check:
        execCheck(cmd, op_stop);
        break;
      case PendingCommand::Kind::Download:
        execDownload(cmd, op_stop);
        break;
      case PendingCommand::Kind::SwitchChannel:
        execSwitchChannel(cmd, op_stop);
        break;
    }

    {
      std::lock_guard<std::mutex> lk(mu_);
      op_running_ = false;
    }
  }
}

UpdateFailureKind UpdateCoordinator::classifyNetworkOrIoFailure(UpdateFailedOperation op,
                                                                const Error& err,
                                                                int os_errno,
                                                                unsigned long win_err) noexcept {
  if (op == UpdateFailedOperation::Download) {
#if defined(_WIN32)
    if (win_err == ERROR_DISK_FULL || win_err == ERROR_HANDLE_DISK_FULL) return UpdateFailureKind::DownloadSpace;
    if (win_err == ERROR_ACCESS_DENIED || win_err == ERROR_WRITE_PROTECT) return UpdateFailureKind::DownloadPermission;
    if (win_err == ERROR_SHARING_VIOLATION || win_err == ERROR_LOCK_VIOLATION) return UpdateFailureKind::DownloadBusy;
#else
    (void)win_err;
#endif
    if (os_errno == ENOSPC) return UpdateFailureKind::DownloadSpace;
    if (os_errno == EACCES || os_errno == EPERM || os_errno == EROFS) return UpdateFailureKind::DownloadPermission;
    if (os_errno == EBUSY) return UpdateFailureKind::DownloadBusy;
    return isNetworkError(err) ? UpdateFailureKind::DownloadNetwork : UpdateFailureKind::Download;
  }
  if (op == UpdateFailedOperation::Check) {
    return isNetworkError(err) ? UpdateFailureKind::CheckNetwork : UpdateFailureKind::Check;
  }
  if (op == UpdateFailedOperation::Install) {
    return isNetworkError(err) ? UpdateFailureKind::InstallNetwork : UpdateFailureKind::Install;
  }
  return UpdateFailureKind::Check;
}

void UpdateCoordinator::checkAsync(bool manual, std::function<void(const UpdateSnapshot&)> on_done) {
  bool should_notify = false;
  bool should_wake = false;
  bool immediate_done = false;
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!disposed_ && manual && state_.phase == UpdatePhase::Error &&
        state_.failed_op == UpdateFailedOperation::Install && !staged_installer_path_.empty()) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(compat::toNativeLongPath(staged_installer_path_), ec) || ec) {
        staged_installer_path_.clear();
      }
    }
    if (disposed_) {
      snap = state_;
      immediate_done = true;
    } else if (!state_.config_error.empty() || pending_channel_switches_ > 0 || channel_persisting_ ||
               state_.phase == UpdatePhase::Downloading || state_.phase == UpdatePhase::Verifying ||
               hasReadyStagedLocked() || state_.phase == UpdatePhase::Installing ||
               (!manual && state_.phase == UpdatePhase::Error &&
                state_.failed_op == UpdateFailedOperation::Download)) {
      snap = state_;
      immediate_done = true;
    } else if (check_in_flight_) {
      // 合并并发检查请求：自动检查直接复用结果，手动检查挂接完成回调并在必要时转为可见 Checking
      if (manual && state_.phase != UpdatePhase::Checking) {
        state_.phase = UpdatePhase::Checking;
        snap = state_;
        should_notify = true;
      }
      if (on_done) coalesced_check_cbs_.push_back(std::move(on_done));
    } else if (!manual && (op_running_ || !cmd_queue_.empty())) {
      snap = state_;
      immediate_done = true;
    } else if (!state_.updates_enabled) {
      if (manual) {
        // 对齐原版 update-coordinator.ts:294：本地开发构建手动检查显式报错而非误报「已是最新版本」
        state_.phase = UpdatePhase::Error;
        state_.failed_op = UpdateFailedOperation::Check;
        state_.failure_kind = UpdateFailureKind::Check;
        state_.error_message = "This development build has no packaged update source";
        state_.technical_details = "DEV_BUILD_UPDATE_DISABLED: Set DSH_UPDATE_ENABLE_DEV=1 to test updates in dev builds";
        should_notify = true;
      }
      snap = state_;
      immediate_done = true;
    } else {
      ensureWorkerStartedLocked();
      check_in_flight_ = true;
      if (manual) {
        state_.phase = UpdatePhase::Checking;
        clearErrorFields(state_);
        should_notify = true;
      }
      PendingCommand cmd;
      cmd.kind = PendingCommand::Kind::Check;
      cmd.manual = manual;
      cmd.expected_generation = state_.generation;
      cmd.on_state_done = std::move(on_done);
      cmd_queue_.push_back(std::move(cmd));
      snap = state_;
      should_wake = true;
    }
  }

  if (should_notify) notifySnapshot(snap);
  if (should_wake) worker_cv_.notify_one();
  if (immediate_done && on_done) on_done(snap);
}

void UpdateCoordinator::switchChannelAsync(
    UpdateChannel next_channel,
    bool unlock_nightly,
    PersistChannelFn persist_fn,
    std::function<void(Result<bool>, const UpdateSnapshot&)> on_done) {
  bool should_notify = false;
  bool should_wake = false;
  std::optional<Result<bool>> immediate_res;
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_) {
      snap = state_;
      immediate_res = Error::make(ErrorDomain::Internal, "DISPOSED", "Update coordinator is disposed");
    } else if (state_.phase == UpdatePhase::Installing) {
      snap = state_;
      immediate_res = Error::make(ErrorDomain::Internal, "INSTALL_IN_PROGRESS",
                                  "Cannot change update channel while installing");
    } else if (next_channel == UpdateChannel::Nightly && !state_.channel_unlocked && !unlock_nightly) {
      snap = state_;
      immediate_res = Error::make(ErrorDomain::Format, "NIGHTLY_LOCKED",
                                  "Nightly channel requires explicit unlock confirmation");
    } else if (pending_channel_switches_ == 0 && next_channel == state_.channel && state_.config_error.empty() &&
               (!unlock_nightly || state_.channel_unlocked)) {
      // 重复选择当前健康渠道：立即 no-op 返回，绝不中断正在进行的下载或检查
      snap = state_;
      immediate_res = false;
    } else {
      ensureWorkerStartedLocked();
      ++pending_channel_switches_;
      state_.channel_changing = true;
      // 仅中断当前在途的旧检查；在途下载仅在已持久化（persist_fn 为空）时立即中止，避免持久化失败误杀下载
      if (state_.phase == UpdatePhase::Checking ||
          (!persist_fn && state_.phase == UpdatePhase::Downloading)) {
        active_op_stop_.request_stop();
      }
      PendingCommand cmd;
      cmd.kind = PendingCommand::Kind::SwitchChannel;
      cmd.next_channel = next_channel;
      cmd.unlock_nightly = unlock_nightly;
      cmd.persist_fn = std::move(persist_fn);
      cmd.on_switch_done = std::move(on_done);
      cmd_queue_.push_back(std::move(cmd));
      snap = state_;
      should_notify = true;
      should_wake = true;
    }
  }

  if (should_notify) notifySnapshot(snap);
  if (should_wake) worker_cv_.notify_one();
  if (immediate_res.has_value() && on_done) on_done(std::move(*immediate_res), snap);
}

void UpdateCoordinator::downloadAsync(std::string expected_version,
                                      uint64_t expected_generation,
                                      std::function<void(const UpdateSnapshot&)> on_done) {
  bool should_notify = false;
  bool should_wake = false;
  bool immediate_done = false;
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_ || expected_generation != state_.generation || !state_.config_error.empty() ||
        pending_channel_switches_ > 0 || channel_persisting_ || !candidate_.has_value() ||
        candidate_->version != expected_version ||
        state_.phase == UpdatePhase::Downloading || state_.phase == UpdatePhase::Verifying ||
        state_.phase == UpdatePhase::Ready || state_.phase == UpdatePhase::Installing) {
      snap = state_;
      immediate_done = true;
    } else {
      ensureWorkerStartedLocked();
      state_.phase = UpdatePhase::Downloading;
      state_.percent = 0;
      state_.downloaded_bytes = 0;
      state_.total_bytes = candidate_->asset.size;
      clearErrorFields(state_);
      PendingCommand cmd;
      cmd.kind = PendingCommand::Kind::Download;
      cmd.expected_version = std::move(expected_version);
      cmd.expected_generation = expected_generation;
      cmd.on_state_done = std::move(on_done);
      cmd_queue_.push_back(std::move(cmd));
      snap = state_;
      should_notify = true;
      should_wake = true;
    }
  }

  if (should_notify) notifySnapshot(snap);
  if (should_wake) worker_cv_.notify_one();
  if (immediate_done && on_done) on_done(snap);
}

Result<PendingUpdateHandoff> UpdateCoordinator::beginInstallHandoff(std::string_view expected_version,
                                                                    uint64_t expected_generation) {
  PendingUpdateHandoff handoff;
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_) {
      return Error::make(ErrorDomain::Internal, "DISPOSED", "Update coordinator is disposed");
    }
    if (expected_generation != state_.generation || pending_channel_switches_ > 0 || channel_persisting_ ||
        !state_.config_error.empty()) {
      return Error::make(ErrorDomain::Internal, "STALE_GENERATION", "Update target changed while confirming");
    }
    if (!hasReadyStagedLocked() || state_.version != expected_version || staged_installer_path_.empty()) {
      return Error::make(ErrorDomain::Internal, "TARGET_NOT_READY", "Confirmed update target is not ready");
    }
    if (opts_.install_mode == UpdateInstallMode::DevBuild) {
      return Error::make(ErrorDomain::Internal, "DEV_BUILD_UPDATE_DISABLED",
                         "Cannot overwrite a local development build");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(compat::toNativeLongPath(staged_installer_path_), ec) || ec) {
      staged_installer_path_.clear();
      return Error::make(ErrorDomain::Io, "STAGED_TARGET_MISSING",
                         "Prepared update file is missing on disk; please download again");
    }

    state_.phase = UpdatePhase::Installing;
    clearErrorFields(state_);
    snap = state_;

    handoff.mode = opts_.install_mode;
    handoff.version = state_.version;
    handoff.installer_exe = staged_installer_path_;
    handoff.target_dir = opts_.target_dir;
    handoff.error_file = opts_.updates_root / "last_install_error.json";
    handoff.relaunch = true;
  }

  notifySnapshot(snap);
  return handoff;
}

void UpdateCoordinator::revertInstallingToReady(uint64_t expected_generation) {
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_ || expected_generation != state_.generation ||
        state_.phase != UpdatePhase::Installing || staged_installer_path_.empty()) {
      return;
    }
    state_.phase = UpdatePhase::Ready;
    snap = state_;
  }
  notifySnapshot(snap);
}

void UpdateCoordinator::reportInstallFailure(UpdateFailureKind kind,
                                             std::string message,
                                             std::string technical_details) {
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_) return;
    state_.phase = UpdatePhase::Error;
    state_.failed_op = UpdateFailedOperation::Install;
    state_.failure_kind = kind;
    state_.error_message = std::move(message);
    state_.technical_details = std::move(technical_details);
    snap = state_;
  }
  notifySnapshot(snap);
}

void UpdateCoordinator::reportStartupInstallFailure(const LastInstallError& err) {
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_) return;
    state_.phase = UpdatePhase::Error;
    state_.version = err.version;
    state_.failed_op = UpdateFailedOperation::Install;
    state_.failure_kind = (err.code == "TARGET_BUSY") ? UpdateFailureKind::DownloadBusy : UpdateFailureKind::Install;
    state_.error_message = err.message;
    state_.technical_details = err.code + "\n" + err.message + (err.path.empty() ? "" : ("\n" + err.path));
    snap = state_;
  }
  notifySnapshot(snap);
}

void UpdateCoordinator::suspendConfiguration(std::string error_code, std::string technical_details) {
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_) return;
    state_.config_error = std::move(error_code);
    state_.phase = UpdatePhase::Error;
    state_.failed_op = UpdateFailedOperation::Configuration;
    state_.failure_kind = UpdateFailureKind::Configuration;
    state_.error_message = "Invalid update configuration";
    state_.technical_details = std::move(technical_details);
    snap = state_;
  }
  notifySnapshot(snap);
}

}  // namespace dsh::update
