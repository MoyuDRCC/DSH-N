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

namespace detail {

int64_t readEnvDurationMs(const char* name, int64_t fallback, int64_t min_val, int64_t max_val) {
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


}  // namespace detail

using namespace detail;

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

}  // namespace dsh::update
