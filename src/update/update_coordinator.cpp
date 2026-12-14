#include "update/update_coordinator.h"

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

namespace {

constexpr uint64_t kMaxUnknownDownloadBytes = 512ULL * 1024ULL * 1024ULL;

int64_t readEnvDurationMs(const char* name, int64_t fallback, int64_t min_val, int64_t max_val = 86'400'000) {
  const char* raw = std::getenv(name);
  if (!raw || !*raw) return fallback;
  char* end = nullptr;
  const long long v = std::strtoll(raw, &end, 10);
  if (end == raw || v < min_val) return fallback;
  return std::min<int64_t>(max_val, static_cast<int64_t>(v));
}

bool envTruthy(const char* name) {
  const char* raw = std::getenv(name);
  if (!raw || !*raw) return false;
  const std::string_view sv(raw);
  return sv == "1" || sv == "true" || sv == "TRUE" || sv == "yes";
}

bool isNetworkError(const Error& err) noexcept {
  if (err.domain == ErrorDomain::Network) return true;
  const std::string_view msg = err.message;
  return msg.find("TIMEOUT") != std::string_view::npos || msg.find("timeout") != std::string_view::npos ||
         msg.find("timed out") != std::string_view::npos || msg.find("DNS") != std::string_view::npos ||
         msg.find("resolve") != std::string_view::npos || msg.find("connect") != std::string_view::npos ||
         msg.find("reset") != std::string_view::npos || msg.find("closed") != std::string_view::npos;
}

void clearErrorFields(UpdateSnapshot& s) noexcept {
  s.failure_kind = UpdateFailureKind::None;
  s.failed_op = UpdateFailedOperation::None;
  s.error_message.clear();
  s.technical_details.clear();
}

void clearTargetFields(UpdateSnapshot& s) noexcept {
  s.version.clear();
  s.tag.clear();
  s.percent = 0;
  s.downloaded_bytes = 0;
  s.total_bytes = 0;
  clearErrorFields(s);
}

unsigned long winErrFromEc(const std::error_code& ec) noexcept {
#if defined(_WIN32)
  return static_cast<unsigned long>(ec.value());
#else
  (void)ec;
  return 0;
#endif
}

}  // namespace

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

void UpdateCoordinator::execCheck(const PendingCommand& cmd, std::stop_token op_stop) {
  auto flushCheckDone = [&](const UpdateSnapshot& snap,
                            std::vector<std::function<void(const UpdateSnapshot&)>>& extra_cbs) {
    if (cmd.on_state_done) cmd.on_state_done(snap);
    for (auto& cb : extra_cbs) {
      if (cb) cb(snap);
    }
  };

  UpdateChannel ch = UpdateChannel::Stable;
  uint64_t gen = 0;
  bool skip = false;
  bool notify_skip = false;
  UpdateSnapshot early_snap;
  std::vector<std::function<void(const UpdateSnapshot&)>> extra_cbs;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_ || cmd.expected_generation != state_.generation || !state_.config_error.empty() ||
        pending_channel_switches_ > 0 || channel_persisting_ || hasReadyStagedLocked() ||
        state_.phase == UpdatePhase::Installing) {
      check_in_flight_ = false;
      extra_cbs = std::move(coalesced_check_cbs_);
      coalesced_check_cbs_.clear();
      if (!disposed_ && cmd.expected_generation == state_.generation && state_.phase == UpdatePhase::Checking) {
        state_.phase = candidate_.has_value() ? UpdatePhase::Available : UpdatePhase::Idle;
        notify_skip = true;
      }
      early_snap = state_;
      skip = true;
    } else {
      ch = state_.channel;
      gen = state_.generation;
    }
  }
  if (skip) {
    if (notify_skip) notifySnapshot(early_snap);
    flushCheckDone(early_snap, extra_cbs);
    return;
  }

  auto res = feed_.checkLatest(ch, opts_.current_version, opts_.install_mode, op_stop);

  bool should_notify = false;
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    check_in_flight_ = false;
    extra_cbs = std::move(coalesced_check_cbs_);
    coalesced_check_cbs_.clear();
    last_check_epoch_ms_ = nowEpochMs();

    if (disposed_ || gen != state_.generation) {
      snap = state_;
    } else if (op_stop.stop_requested()) {
      // 被中断但未切代际时恢复到安全稳态，避免永久卡在 Checking
      if (state_.phase == UpdatePhase::Checking) {
        state_.phase = candidate_.has_value() ? UpdatePhase::Available : UpdatePhase::Idle;
        should_notify = true;
      }
      snap = state_;
    } else if (!res) {
      const Error& err = res.error();
      const bool surface_error = cmd.manual || (state_.phase == UpdatePhase::Checking);
      if (!surface_error) {
        ++consecutive_auto_failures_;
      } else {
        state_.phase = UpdatePhase::Error;
        state_.failed_op = UpdateFailedOperation::Check;
        state_.failure_kind = classifyNetworkOrIoFailure(UpdateFailedOperation::Check, err);
        state_.error_message = err.message;
        state_.technical_details = err.code + ": " + err.message;
        should_notify = true;
      }
      snap = state_;
    } else {
      consecutive_auto_failures_ = 0;
      const auto& cand_opt = res.value();
      if (!cand_opt) {
        candidate_.reset();
        staged_installer_path_.clear();
        state_.phase = UpdatePhase::Idle;
        clearTargetFields(state_);
      } else {
        candidate_ = *cand_opt;
        staged_installer_path_.clear();
        clearTargetFields(state_);
        state_.phase = UpdatePhase::Available;
        state_.version = cand_opt->version;
        state_.tag = cand_opt->tag;
        state_.total_bytes = cand_opt->asset.size;
      }
      should_notify = true;
      snap = state_;
    }
  }
  if (should_notify) notifySnapshot(snap);
  flushCheckDone(snap, extra_cbs);
}

void UpdateCoordinator::execSwitchChannel(const PendingCommand& cmd, std::stop_token op_stop) {
  auto finishSwitch = [&](Result<bool> res) {
    UpdateSnapshot snap;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      pending_channel_switches_ = std::max(0, pending_channel_switches_ - 1);
      state_.channel_changing = (pending_channel_switches_ > 0 || channel_persisting_);
      if (pending_channel_switches_ == 0 && !check_in_flight_ && state_.phase == UpdatePhase::Checking) {
        state_.phase = candidate_.has_value() ? UpdatePhase::Available : UpdatePhase::Idle;
      }
      snap = state_;
      should_notify = !disposed_;
    }
    if (should_notify) notifySnapshot(snap);
    if (cmd.on_switch_done) cmd.on_switch_done(std::move(res), snap);
  };

  bool is_disposed = false;
  bool unchanged = false;
  bool next_unlocked = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    is_disposed = disposed_;
    unchanged = (cmd.next_channel == state_.channel && state_.config_error.empty() &&
                 (!cmd.unlock_nightly || state_.channel_unlocked));
    next_unlocked = state_.channel_unlocked || cmd.unlock_nightly;
  }
  if (is_disposed) {
    finishSwitch(Error::make(ErrorDomain::Internal, "DISPOSED", "Update coordinator is disposed"));
    return;
  }
  if (unchanged) {
    finishSwitch(false);
    return;
  }

  // 先持久化：失败时完整保留旧渠道与旧已下载目标
  if (cmd.persist_fn) {
    if (auto pr = cmd.persist_fn(cmd.next_channel, next_unlocked); !pr) {
      finishSwitch(pr.error());
      return;
    }
  }

  if (!opts_.updates_root.empty()) {
    if (auto dr = discardAllStagedUpdates(opts_.updates_root); !dr) {
      UpdateSnapshot err_snap;
      {
        std::lock_guard<std::mutex> lk(mu_);
        state_.config_error = "cleanup";
        state_.phase = UpdatePhase::Error;
        state_.failed_op = UpdateFailedOperation::Configuration;
        state_.failure_kind = UpdateFailureKind::Configuration;
        state_.error_message = dr.error().message;
        state_.technical_details = dr.error().code + ": " + dr.error().message;
        err_snap = state_;
      }
      notifySnapshot(err_snap);
      finishSwitch(dr.error());
      return;
    }
  }

  uint64_t new_gen = 0;
  bool can_check = false;
  UpdateSnapshot switching_snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    ++state_.generation;
    new_gen = state_.generation;
    candidate_.reset();
    staged_installer_path_.clear();
    state_.channel = cmd.next_channel;
    state_.channel_unlocked = next_unlocked;
    state_.config_error.clear();
    clearTargetFields(state_);
    can_check = state_.updates_enabled && !disposed_;
    state_.phase = (can_check && pending_channel_switches_ == 1) ? UpdatePhase::Checking : UpdatePhase::Idle;
    switching_snap = state_;
  }
  notifySnapshot(switching_snap);

  // 仅当队列里没有后续待处理的切渠道请求时，立即对新渠道执行一次显式检查
  bool more_switches = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    more_switches = (pending_channel_switches_ > 1);
  }
  if (can_check && !more_switches) {
    auto res = feed_.checkLatest(cmd.next_channel, opts_.current_version, opts_.install_mode, op_stop);
    UpdateSnapshot checked_snap;
    bool notify_checked = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      last_check_epoch_ms_ = nowEpochMs();
      if (!disposed_ && new_gen == state_.generation && !op_stop.stop_requested()) {
        if (!res) {
          state_.phase = UpdatePhase::Error;
          state_.failed_op = UpdateFailedOperation::Check;
          state_.failure_kind = classifyNetworkOrIoFailure(UpdateFailedOperation::Check, res.error());
          state_.error_message = res.error().message;
          state_.technical_details = res.error().code + ": " + res.error().message;
        } else if (!res.value()) {
          state_.phase = UpdatePhase::Idle;
        } else {
          candidate_ = *res.value();
          state_.phase = UpdatePhase::Available;
          state_.version = candidate_->version;
          state_.tag = candidate_->tag;
          state_.total_bytes = candidate_->asset.size;
        }
        checked_snap = state_;
        notify_checked = true;
      }
    }
    if (notify_checked) notifySnapshot(checked_snap);
  }
  finishSwitch(true);
}

void UpdateCoordinator::execDownload(const PendingCommand& cmd, std::stop_token op_stop) {
  ReleaseCandidate cand;
  uint64_t gen = 0;
  bool skip = false;
  UpdateSnapshot early_snap;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (disposed_ || cmd.expected_generation != state_.generation || pending_channel_switches_ > 0 ||
        !candidate_.has_value() || candidate_->version != cmd.expected_version) {
      // 若因新切渠道排队跳过，确保不残留 Downloading 状态
      if (!disposed_ && cmd.expected_generation == state_.generation && state_.phase == UpdatePhase::Downloading) {
        state_.phase = candidate_.has_value() ? UpdatePhase::Available : UpdatePhase::Idle;
        state_.percent = 0;
        state_.downloaded_bytes = 0;
      }
      early_snap = state_;
      skip = true;
    } else {
      cand = *candidate_;
      gen = state_.generation;
    }
  }
  if (skip) {
    notifySnapshot(early_snap);
    if (cmd.on_state_done) cmd.on_state_done(early_snap);
    return;
  }

  const auto stage_dir = opts_.updates_root / "staging" / cand.version;
  const auto part_path = stage_dir / (cand.asset.file_name + ".part");
  const auto final_path = stage_dir / cand.asset.file_name;

  auto failDownload = [&](const Error& err, int os_err, unsigned long win_err) {
    std::error_code rm_ec;
    std::filesystem::remove(compat::toNativeLongPath(part_path), rm_ec);
    UpdateSnapshot snap;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!disposed_ && gen == state_.generation && !op_stop.stop_requested()) {
        state_.phase = UpdatePhase::Error;
        state_.failed_op = UpdateFailedOperation::Download;
        state_.failure_kind = classifyNetworkOrIoFailure(UpdateFailedOperation::Download, err, os_err, win_err);
        state_.error_message = err.message;
        state_.technical_details = err.code + ": " + err.message;
        should_notify = true;
      }
      snap = state_;
    }
    if (should_notify) notifySnapshot(snap);
    if (cmd.on_state_done) cmd.on_state_done(snap);
  };

  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(stage_dir), ec);
  if (ec) {
    failDownload(Error::make(ErrorDomain::Io, "STAGE_DIR_FAILED", ec.message()), ec.value(), winErrFromEc(ec));
    return;
  }

  std::ofstream ofs(compat::toNativeLongPath(part_path), std::ios::binary | std::ios::trunc);
  if (!ofs) {
    const int err_no = errno;
#if defined(_WIN32)
    const unsigned long we = GetLastError();
#else
    const unsigned long we = 0;
#endif
    failDownload(Error::make(ErrorDomain::Io, "STAGE_OPEN_FAILED",
                             "Cannot open staging file for writing: " + pathToUtf8(part_path)),
                 err_no, we);
    return;
  }

  uint64_t total_bytes = cand.asset.size;
  const uint64_t max_allowed_bytes =
      (cand.asset.size > 0) ? std::min(cand.asset.size, kMaxUnknownDownloadBytes) : kMaxUnknownDownloadBytes;
  uint64_t downloaded_bytes = 0;
  int last_pct = 0;
  int64_t last_emit_ms = nowEpochMs();
  int io_errno = 0;
  unsigned long io_win_err = 0;
  int http_status = 0;
  bool write_failed = false;
  bool size_exceeded = false;

  net::HttpRequest req = feed_.buildDownloadRequest(cand.asset);
  req.on_headers = [&](const net::HttpResponseMeta& meta) {
    http_status = meta.status_code;
    if (total_bytes == 0) {
      const std::string cl = meta.headerValue("content-length");
      if (!cl.empty()) total_bytes = std::strtoull(cl.c_str(), nullptr, 10);
    }
  };

  auto stream_res = transport_->sendStream(
      req,
      [&](std::string_view chunk) -> bool {
        if (op_stop.stop_requested()) return false;
        // 非 2xx 响应体立即中止写入磁盘，避免把错误页当作安装包或提前显示 100% Verifying
        if (http_status != 0 && (http_status < 200 || http_status >= 300)) {
          return false;
        }
        if (downloaded_bytes + chunk.size() > max_allowed_bytes) {
          size_exceeded = true;
          return false;
        }
        ofs.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        if (!ofs) {
          io_errno = errno;
#if defined(_WIN32)
          io_win_err = GetLastError();
#endif
          write_failed = true;
          return false;
        }
        downloaded_bytes += chunk.size();
        const int pct = (total_bytes > 0)
                            ? static_cast<int>(std::min<uint64_t>(99u, (downloaded_bytes * 100u) / total_bytes))
                            : 0;
        const int64_t now = nowEpochMs();
        if (pct != last_pct && (now - last_emit_ms >= 100)) {
          last_pct = pct;
          last_emit_ms = now;
          UpdateSnapshot prog_snap;
          bool should_notify = false;
          {
            std::lock_guard<std::mutex> lk(mu_);
            if (!disposed_ && gen == state_.generation) {
              state_.phase = UpdatePhase::Downloading;
              state_.percent = pct;
              state_.downloaded_bytes = downloaded_bytes;
              state_.total_bytes = total_bytes;
              prog_snap = state_;
              should_notify = true;
            }
          }
          if (should_notify) notifySnapshot(prog_snap);
        }
        return true;
      },
      op_stop);

  ofs.flush();
  if (!ofs && !write_failed) {
    io_errno = errno;
#if defined(_WIN32)
    io_win_err = GetLastError();
#endif
    write_failed = true;
  }
  ofs.close();

  if (op_stop.stop_requested()) {
    std::error_code rm_ec;
    std::filesystem::remove(compat::toNativeLongPath(part_path), rm_ec);
    UpdateSnapshot cancel_snap;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!disposed_ && gen == state_.generation && state_.phase == UpdatePhase::Downloading) {
        // 中断下载但未切代际（例如后续渠道持久化失败）时恢复到 Available，绝不卡死在 Downloading
        state_.phase = candidate_.has_value() ? UpdatePhase::Available : UpdatePhase::Idle;
        state_.percent = 0;
        state_.downloaded_bytes = 0;
        should_notify = true;
      }
      cancel_snap = state_;
    }
    if (should_notify) notifySnapshot(cancel_snap);
    if (cmd.on_state_done) cmd.on_state_done(cancel_snap);
    return;
  }
  if (size_exceeded) {
    failDownload(Error::make(ErrorDomain::Format, "DOWNLOAD_SIZE_EXCEEDED",
                             "Downloaded update exceeded expected size limit"),
                 0, 0);
    return;
  }
  if (write_failed) {
    failDownload(Error::make(ErrorDomain::Io, "STAGE_WRITE_FAILED", "Failed writing downloaded update payload"),
                 io_errno, io_win_err);
    return;
  }
  if (!stream_res) {
    failDownload(stream_res.error(), 0, 0);
    return;
  }
  const int status = stream_res.value().status_code;
  if (status < 200 || status >= 300) {
    failDownload(Error::make(ErrorDomain::Network, "HTTP_STATUS_" + std::to_string(status),
                             "Download failed with HTTP " + std::to_string(status)),
                 0, 0);
    return;
  }

  {
    UpdateSnapshot verify_snap;
    bool proceed = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!disposed_ && gen == state_.generation) {
        state_.phase = UpdatePhase::Verifying;
        state_.percent = 100;
        state_.downloaded_bytes = downloaded_bytes;
        state_.total_bytes = std::max(total_bytes, downloaded_bytes);
        verify_snap = state_;
        proceed = true;
      } else {
        verify_snap = state_;
      }
    }
    if (!proceed) {
      if (cmd.on_state_done) cmd.on_state_done(verify_snap);
      return;
    }
    notifySnapshot(verify_snap);
  }

  if (auto vr = verifyFileSha256(part_path, cand.asset.sha256); !vr) {
    failDownload(vr.error(), 0, 0);
    return;
  }

  ec.clear();
  std::filesystem::remove(compat::toNativeLongPath(final_path), ec);
  ec.clear();
  std::filesystem::rename(compat::toNativeLongPath(part_path), compat::toNativeLongPath(final_path), ec);
  if (ec) {
    failDownload(Error::make(ErrorDomain::Io, "STAGE_RENAME_FAILED", ec.message()), ec.value(), winErrFromEc(ec));
    return;
  }

  std::filesystem::path prepared_exe = final_path;
  if (opts_.install_mode == UpdateInstallMode::WindowsPortable ||
      opts_.install_mode == UpdateInstallMode::LinuxTarGz) {
    const auto unpacked_dir = stage_dir / "unpacked";
    auto prep = preparePortablePayload(final_path, unpacked_dir, opts_.install_mode);
    if (!prep) {
      failDownload(prep.error(), 0, 0);
      return;
    }
    prepared_exe = std::move(prep.value());
  }

  UpdateSnapshot ready_snap;
  bool should_notify = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!disposed_ && gen == state_.generation) {
      staged_installer_path_ = std::move(prepared_exe);
      state_.phase = UpdatePhase::Ready;
      state_.percent = 100;
      clearErrorFields(state_);
      should_notify = true;
    }
    ready_snap = state_;
  }
  if (should_notify) notifySnapshot(ready_snap);
  if (cmd.on_state_done) cmd.on_state_done(ready_snap);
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
