#include "exec/runtime/sandbox_runner.h"

#include "exec/runtime/job_manager.h"
#include "exec/runtime/shell_probe.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace dsh::exec {

namespace {

bool hasExecutableInPath(const char* name) {
  const char* path_env = std::getenv("PATH");
  if (!path_env) return false;
  std::string_view sv(path_env);
  size_t pos = 0;
  while (pos < sv.size()) {
    size_t next = sv.find(':', pos);
    if (next == std::string_view::npos) next = sv.size();
    std::string candidate(sv.substr(pos, next - pos));
    if (!candidate.empty()) {
      candidate.push_back('/');
      candidate.append(name);
      if (::access(candidate.c_str(), X_OK) == 0) return true;
    }
    pos = next + 1;
  }
  return false;
}

inline constexpr size_t kPipeBufferBytes = 65536;
inline constexpr int kMaxSyncReadsPerTurn = 8;
inline constexpr int64_t kPipeDrainIdleMs = 250;
inline constexpr int64_t kPipeDrainHardMaxMs = 3000;
inline constexpr int64_t kTerminateDrainMs = 150;
inline constexpr int64_t kDestroyProcWaitMs = 2000;

void setFdNonBlockCloexec(int fd) noexcept {
  if (fd < 0) return;
  const int fl = ::fcntl(fd, F_GETFL, 0);
  if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  const int fdfl = ::fcntl(fd, F_GETFD, 0);
  if (fdfl >= 0) (void)::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
}

class PosixManagedProcess final : public ManagedProcess {
public:
  PosixManagedProcess(pid_t pid, int out_fd, int err_fd, size_t ring_cap)
      : ManagedProcess(std::max<size_t>(ring_cap, 512u * 1024u)),
        pid_(pid),
        out_fd_(out_fd),
        err_fd_(err_fd) {
    setFdNonBlockCloexec(out_fd_);
    setFdNonBlockCloexec(err_fd_);
    if (::pipe(wake_pipe_) == 0) {
      setFdNonBlockCloexec(wake_pipe_[0]);
      setFdNonBlockCloexec(wake_pipe_[1]);
    }
    monitor_thread_ = std::thread([this]() { monitorLifecycle(); });
  }

  ~PosixManagedProcess() override {
    destroying_.store(true, std::memory_order_release);
    if (isRunning()) {
      terminateTree();
    }
    signalWake();
    if (monitor_thread_.joinable()) {
      if (monitor_thread_.get_id() == std::this_thread::get_id()) {
        monitor_thread_.detach();
      } else {
        monitor_thread_.join();
      }
    }
    if (out_fd_ >= 0) ::close(out_fd_);
    if (err_fd_ >= 0) ::close(err_fd_);
    if (wake_pipe_[0] >= 0) ::close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) ::close(wake_pipe_[1]);
  }

  bool isRunning() const override {
    std::scoped_lock lk(exit_mu_);
    return !exited_;
  }

  bool waitForExit(int64_t timeout_ms, std::stop_token stop) override {
    std::stop_callback stop_cb(stop, [this]() {
      {
        std::scoped_lock lk(exit_mu_);
      }
      exit_cv_.notify_all();
    });
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 10));
    std::unique_lock lk(exit_mu_);
    exit_cv_.wait_until(lk, deadline, [this, &stop]() {
      return exited_ || stop.stop_requested();
    });
    return exited_;
  }

  void terminateTree() override {
    if (!terminated_.exchange(true, std::memory_order_acq_rel)) {
      {
        // 与 waitpid 回收互斥，杜绝子进程已回收且 PID 被内核复用后误杀无关进程组
        std::scoped_lock lk(pid_mu_);
        if (!reaped_ && pid_ > 0) {
          ::kill(-pid_, SIGKILL);
        }
      }
      signalWake();
    }
  }

  int exitCode() const override {
    std::scoped_lock lk(exit_mu_);
    return exit_code_;
  }

private:
  void signalWake() noexcept {
    if (wake_pipe_[1] >= 0) {
      const char b = 1;
      (void)::write(wake_pipe_[1], &b, 1);
    }
  }

  // 非阻塞限流读取，返回 true 表示命中单轮上限、下轮需立即继续 poll
  static bool drainNonBlock(int& fd, RingStreamBuffer& target, std::vector<char>& buf, bool& out_got) {
    for (int i = 0; i < kMaxSyncReadsPerTurn && fd >= 0; ++i) {
      const ssize_t n = ::read(fd, buf.data(), buf.size());
      if (n > 0) {
        target.append(std::string_view(buf.data(), static_cast<size_t>(n)));
        out_got = true;
      } else if (n == 0) {
        ::close(fd);
        fd = -1;
        return false;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return false;
      } else if (errno == EINTR) {
        continue;
      } else {
        ::close(fd);
        fd = -1;
        return false;
      }
    }
    return fd >= 0;
  }

  // 单线程 poll 事件泵：与 Windows 侧对称，防止 setsid 守护进程占住管道导致永久阻塞
  void monitorLifecycle() {
    using Clock = std::chrono::steady_clock;
    std::vector<char> buf(kPipeBufferBytes);
    bool proc_exited = false;
    int status = 0;
    Clock::time_point hard_deadline{};
    Clock::time_point idle_deadline{};
    std::optional<Clock::time_point> destroy_proc_deadline;
    bool burst_more = false;

    auto armDrainDeadlines = [&](Clock::time_point now) {
      if (terminated_.load(std::memory_order_acquire)) {
        hard_deadline = now + std::chrono::milliseconds(kTerminateDrainMs);
        idle_deadline = hard_deadline;
      } else {
        hard_deadline = now + std::chrono::milliseconds(kPipeDrainHardMaxMs);
        idle_deadline = now + std::chrono::milliseconds(kPipeDrainIdleMs);
      }
    };

    while (true) {
      if (!proc_exited && pid_ > 0) {
        std::scoped_lock lk(pid_mu_);
        const pid_t w = ::waitpid(pid_, &status, WNOHANG);
        if (w == pid_ || (w < 0 && errno == ECHILD)) {
          if (!reaped_) {
            ::kill(-pid_, SIGKILL);
            reaped_ = true;
          }
          proc_exited = true;
          armDrainDeadlines(Clock::now());
        }
      }

      const auto now = Clock::now();
      if (proc_exited) {
        if ((out_fd_ < 0 && err_fd_ < 0) ||
            destroying_.load(std::memory_order_acquire) ||
            now >= hard_deadline || now >= idle_deadline) {
          break;
        }
      } else if (destroying_.load(std::memory_order_acquire)) {
        if (!destroy_proc_deadline.has_value()) {
          destroy_proc_deadline = now + std::chrono::milliseconds(kDestroyProcWaitMs);
        } else if (now >= *destroy_proc_deadline) {
          break;
        }
      }

      int poll_ms = 50;
      if (burst_more) {
        poll_ms = 0;
      } else if (proc_exited) {
        const auto target = std::min(hard_deadline, idle_deadline);
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(target - now).count();
        poll_ms = rem > 0 ? static_cast<int>(rem) : 0;
      } else if (destroy_proc_deadline.has_value()) {
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(*destroy_proc_deadline - now).count();
        poll_ms = static_cast<int>(std::clamp<int64_t>(rem, 0, 50));
      }

      struct pollfd pfds[3]{};
      nfds_t nfds = 0;
      int idx_wake = -1, idx_out = -1, idx_err = -1;
      if (wake_pipe_[0] >= 0) {
        idx_wake = static_cast<int>(nfds);
        pfds[nfds++] = {wake_pipe_[0], POLLIN, 0};
      }
      if (out_fd_ >= 0) {
        idx_out = static_cast<int>(nfds);
        pfds[nfds++] = {out_fd_, POLLIN, 0};
      }
      if (err_fd_ >= 0) {
        idx_err = static_cast<int>(nfds);
        pfds[nfds++] = {err_fd_, POLLIN, 0};
      }

      const int pr = (nfds > 0) ? ::poll(pfds, nfds, poll_ms) : ::poll(nullptr, 0, poll_ms);
      bool data_got = false;
      burst_more = false;

      if (pr > 0) {
        if (idx_wake >= 0 && (pfds[idx_wake].revents & POLLIN)) {
          char tmp[64];
          while (::read(wake_pipe_[0], tmp, sizeof(tmp)) > 0) {}
          if (proc_exited && terminated_.load(std::memory_order_acquire)) {
            const auto cap = Clock::now() + std::chrono::milliseconds(kTerminateDrainMs);
            hard_deadline = std::min(hard_deadline, cap);
            idle_deadline = std::min(idle_deadline, cap);
          }
        }
        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
          burst_more |= drainNonBlock(out_fd_, stdout_buf_, buf, data_got);
        }
        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
          burst_more |= drainNonBlock(err_fd_, stderr_buf_, buf, data_got);
        }
      } else if (pr < 0 && errno != EINTR) {
        break;
      }

      if (proc_exited && data_got) {
        idle_deadline = std::min(hard_deadline, Clock::now() + std::chrono::milliseconds(kPipeDrainIdleMs));
      }
    }

    if (out_fd_ >= 0) { ::close(out_fd_); out_fd_ = -1; }
    if (err_fd_ >= 0) { ::close(err_fd_); err_fd_ = -1; }

    int code = 1;
    if (proc_exited) {
      if (WIFEXITED(status)) code = WEXITSTATUS(status);
      else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);
    }
    notifyExited(code);
  }

  pid_t pid_ = -1;
  std::mutex pid_mu_;
  bool reaped_ = false;
  int out_fd_ = -1;
  int err_fd_ = -1;
  int wake_pipe_[2]{-1, -1};
  std::atomic<bool> terminated_{false};
  std::atomic<bool> destroying_{false};
  std::thread monitor_thread_;
};

}  // namespace

Result<std::shared_ptr<ManagedProcess>> spawnSandboxedManagedProcess(
    const agent::ProcessRequest& req,
    std::string_view workspace_root,
    agent::SandboxMode mode,
    std::stop_token stop) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "ABORTED", "Command cancelled before launch");
  }
  const std::string cwd = req.cwd.empty() ? std::string(workspace_root) : req.cwd;
  const bool use_bwrap = (mode != agent::SandboxMode::DangerFullAccess);
  if (use_bwrap && !hasExecutableInPath("bwrap")) {
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_BWRAP_MISSING",
                       "Fail-closed: bubblewrap (bwrap) is required for Linux sandboxed execution. "
                       "Install 'bubblewrap' or explicitly switch permission mode to danger-full-access.");
  }

  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
    if (out_pipe[0] >= 0) { ::close(out_pipe[0]); ::close(out_pipe[1]); }
    if (err_pipe[0] >= 0) { ::close(err_pipe[0]); ::close(err_pipe[1]); }
    return Error::make(ErrorDomain::Io, "PIPE_CREATE_FAILED", "pipe() failed");
  }

  const auto& shell_info = detectHostShellRuntime();
  const std::string shell_bin = shell_info.executable_path.empty() ? "/bin/sh" : shell_info.executable_path;

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    ::close(err_pipe[0]); ::close(err_pipe[1]);
    return Error::make(ErrorDomain::Sandbox, "FORK_FAILED", "fork() failed");
  }

  if (pid == 0) {
    ::setsid();
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    const int dev_null = ::open("/dev/null", O_RDONLY);
    if (dev_null >= 0) {
      ::dup2(dev_null, STDIN_FILENO);
      ::close(dev_null);
    }
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    ::close(err_pipe[0]); ::close(err_pipe[1]);

    if (::chdir(cwd.c_str()) != 0) {
      _exit(126);
    }

    if (use_bwrap) {
      std::vector<std::string> argv_s = {
          "bwrap",
          "--die-with-parent",
          "--ro-bind", "/", "/",
          "--dev", "/dev",
          "--proc", "/proc",
          "--tmpfs", "/tmp",
      };
      if (mode == agent::SandboxMode::WorkspaceWrite && !workspace_root.empty()) {
        argv_s.emplace_back("--bind");
        argv_s.emplace_back(workspace_root);
        argv_s.emplace_back(workspace_root);
        for (const auto& extra_w : req.extra_writable_dirs) {
          if (extra_w.empty()) continue;
          argv_s.emplace_back("--bind");
          argv_s.emplace_back(extra_w);
          argv_s.emplace_back(extra_w);
        }
        // 强制只读子路径（如 linked worktree 的 .git/hooks）覆写回只读，防钩子逃逸
        for (const auto& extra_ro : req.extra_readonly_subpaths) {
          if (extra_ro.empty()) continue;
          argv_s.emplace_back("--ro-bind");
          argv_s.emplace_back(extra_ro);
          argv_s.emplace_back(extra_ro);
        }
      }
      if (!req.allow_network) {
        argv_s.emplace_back("--unshare-net");
      }
      argv_s.emplace_back("--chdir");
      argv_s.emplace_back(cwd);
      argv_s.emplace_back("--");
      argv_s.push_back(shell_bin);
      argv_s.emplace_back("-c");
      argv_s.push_back(req.command);

      std::vector<char*> argv_c;
      for (auto& s : argv_s) argv_c.push_back(s.data());
      argv_c.push_back(nullptr);
      ::execvp("bwrap", argv_c.data());
      _exit(127);
    } else {
      const char* argv_c[] = {shell_bin.c_str(), "-c", req.command.c_str(), nullptr};
      ::execv(shell_bin.c_str(), const_cast<char* const*>(argv_c));
      _exit(127);
    }
  }

  ::close(out_pipe[1]);
  ::close(err_pipe[1]);
  std::shared_ptr<ManagedProcess> proc =
      std::make_shared<PosixManagedProcess>(pid, out_pipe[0], err_pipe[0], req.max_output_bytes);
  return proc;
}

Result<agent::ProcessResult> runSandboxedCommand(const agent::ProcessRequest& req,
                                          std::string_view workspace_root,
                                          agent::SandboxMode mode,
                                          std::stop_token stop) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "ABORTED", "Command cancelled before launch");
  }
  auto spawned = spawnSandboxedManagedProcess(req, workspace_root, mode, stop);
  if (!spawned) return spawned.error();

  auto proc = spawned.value();
  const bool exited = proc->waitForExit(std::max<int64_t>(req.timeout_ms, 100), stop);

  agent::ProcessResult res;
  if (!exited) {
    if (stop.stop_requested()) res.cancelled = true;
    else res.timed_out = true;
    proc->terminateTree();
    (void)proc->waitForExit(2000, {});
  }
  res.exit_code = proc->exitCode();
  res.stdout_text = proc->stdoutBuffer().readAll();
  res.stderr_text = proc->stderrBuffer().readAll();
  if (res.stdout_text.size() > req.max_output_bytes) res.stdout_text.resize(req.max_output_bytes);
  if (res.stderr_text.size() > req.max_output_bytes) res.stderr_text.resize(req.max_output_bytes);
  return res;
}

}  // namespace dsh::exec
