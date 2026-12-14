#pragma once

#include "exec/ssh/ssh_session_pool.h"
#include "exec/ssh/ssh_socket_util.h"

#include <libssh2_sftp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace dsh::exec::ssh {

// 跨平台唤醒信号器（Linux eventfd / Windows 本地 UDP 回环套接字）
class WakeSignaler {
public:
  WakeSignaler() {
#ifdef _WIN32
    detail::ensureWinsockInitialized();
    sock_ = detail::createNonInheritableSocket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ != INVALID_SOCKET) {
      detail::setSocketNonBlocking(sock_);
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = 0;
      if (::bind(sock_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
        int len = sizeof(bound_);
        if (::getsockname(sock_, reinterpret_cast<sockaddr*>(&bound_), &len) == 0) {
          ready_ = true;
        }
      }
    }
#else
    fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#endif
  }

  ~WakeSignaler() {
#ifdef _WIN32
    detail::closeNativeSock(sock_);
#else
    if (fd_ >= 0) ::close(fd_);
#endif
  }

  void signal() noexcept {
#ifdef _WIN32
    if (ready_) {
      const char b = 1;
      (void)::sendto(sock_, &b, 1, 0, reinterpret_cast<const sockaddr*>(&bound_), sizeof(bound_));
    }
#else
    if (fd_ >= 0) {
      const uint64_t one = 1;
      [[maybe_unused]] const ssize_t r = ::write(fd_, &one, sizeof(one));
    }
#endif
  }

  void drain() noexcept {
#ifdef _WIN32
    if (!ready_) return;
    char buf[64];
    while (::recv(sock_, buf, sizeof(buf), 0) > 0) {
    }
#else
    if (fd_ < 0) return;
    uint64_t v = 0;
    while (::read(fd_, &v, sizeof(v)) > 0) {
    }
#endif
  }

#ifdef _WIN32
  SOCKET pollHandle() const noexcept { return ready_ ? sock_ : INVALID_SOCKET; }
#else
  int pollHandle() const noexcept { return fd_; }
#endif

private:
#ifdef _WIN32
  SOCKET sock_ = INVALID_SOCKET;
  sockaddr_in bound_{};
  bool ready_ = false;
#else
  int fd_ = -1;
#endif
};

class SshManagedProcess final : public agent::ManagedProcess {
public:
  explicit SshManagedProcess(std::function<void()> on_terminate)
      : on_terminate_(std::move(on_terminate)) {}

  bool isRunning() const override { return running_.load(std::memory_order_acquire); }

  bool waitForExit(int64_t timeout_ms, std::stop_token stop) override {
    std::stop_callback scb(stop, [this]() {
      {
        std::scoped_lock lk(exit_mu_);
      }
      exit_cv_.notify_all();
    });
    std::unique_lock lk(exit_mu_);
    if (exited_) return true;
    if (timeout_ms < 0) {
      exit_cv_.wait(lk, [&]() { return exited_ || stop.stop_requested(); });
    } else {
      exit_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                        [&]() { return exited_ || stop.stop_requested(); });
    }
    return exited_;
  }

  void terminateTree() override {
    if (cancel_requested_.exchange(true, std::memory_order_acq_rel)) return;
    if (on_terminate_) on_terminate_();
  }

  int exitCode() const override {
    std::scoped_lock lk(exit_mu_);
    return exit_code_;
  }

  bool isCancelRequested() const noexcept {
    return cancel_requested_.load(std::memory_order_acquire);
  }

  void markSettled(int code) {
    running_.store(false, std::memory_order_release);
    notifyExited(code);
  }

private:
  std::atomic<bool> running_{true};
  std::atomic<bool> cancel_requested_{false};
  std::function<void()> on_terminate_;
};

struct ExecChannelSlot {
  LIBSSH2_CHANNEL* channel = nullptr;
  std::shared_ptr<SshManagedProcess> proc;
  bool closing = false;
  bool close_sent = false;
  bool cancelled = false;
  std::chrono::steady_clock::time_point close_deadline{};
};

struct PtyChannelSlot {
  uint64_t id = 0;
  LIBSSH2_CHANNEL* channel = nullptr;
  std::mutex in_mu;
  std::string pending_input;
  std::optional<std::pair<int, int>> pending_resize;
  std::atomic<bool> close_requested{false};
  std::atomic<bool> alive{true};
  bool closing = false;
  bool close_sent = false;
  std::chrono::steady_clock::time_point close_deadline{};
  agent::IWorldPtySession::DataCallback on_data;
  agent::IWorldPtySession::ExitCallback on_exit;
};

struct JumpRelaySlot {
  detail::NativeSock listener_sock = detail::kInvalidSock;
  detail::NativeSock client_sock = detail::kInvalidSock;
  LIBSSH2_CHANNEL* channel = nullptr;
  std::string target_host;
  uint16_t target_port = 22;
  std::string to_remote_buf;
  std::string to_local_buf;
};

// 持久本地端口转发规则（可并发接受多个本地 TCP 客户端连接）
struct PortForwardRule {
  std::string id;
  std::string host_id;
  std::string local_host;
  uint16_t local_port = 0;
  std::string remote_host;
  uint16_t remote_port = 0;
  detail::NativeSock listener_sock = detail::kInvalidSock;
};

// 单条本地 TCP 客户端 <-> 远端 direct-tcpip 双向中继通道
struct ForwardRelayChannel {
  std::string rule_id;
  detail::NativeSock client_sock = detail::kInvalidSock;
  LIBSSH2_CHANNEL* channel = nullptr;
  std::string target_host;
  uint16_t target_port = 0;
  std::string to_remote_buf;
  std::string to_local_buf;
  bool local_eof = false;
  bool local_eof_sent = false;
  bool remote_eof = false;
};

struct SshHostConnection::Impl {
  detail::NativeSock sock = detail::kInvalidSock;
  LIBSSH2_SESSION* session = nullptr;
  LIBSSH2_SFTP* sftp = nullptr;
  std::shared_ptr<SshHostConnection> jump_upstream;
  std::string host_id;
  std::string remote_home = "/";
  int keepalive_sec = 15;

  WakeSignaler wake;
  std::atomic<bool> healthy{true};
  std::atomic<bool> stopping{false};
  std::atomic<bool> pump_started{false};

  std::mutex queue_mu;
  std::deque<std::function<void()>> pump_tasks;
  std::vector<ExecChannelSlot> exec_slots;
  std::vector<std::shared_ptr<PtyChannelSlot>> pty_slots;
  std::vector<std::unique_ptr<JumpRelaySlot>> jump_slots;
  std::vector<std::unique_ptr<PortForwardRule>> forward_rules;
  std::vector<std::unique_ptr<ForwardRelayChannel>> forward_relays;
  uint64_t next_pty_id = 1;

  std::atomic<size_t> active_exec_count{0};
  std::atomic<size_t> active_pty_count{0};
  std::atomic<size_t> active_forward_count{0};
  mutable std::mutex forward_snapshot_mu;
  std::vector<SshPortForwardInfo> forward_snapshots;

  std::atomic<std::thread::id> pump_tid{};
  std::thread pump_thread;

  template <typename Fn>
  auto runSyncOnPump(Fn&& fn) -> decltype(fn()) {
    using Ret = decltype(fn());
    if (std::this_thread::get_id() == pump_tid.load(std::memory_order_acquire)) {
      return fn();
    }
    struct Box {
      std::mutex m;
      std::condition_variable cv;
      bool done = false;
      std::optional<Ret> val;
    };
    auto box = std::make_shared<Box>();
    {
      std::scoped_lock lk(queue_mu);
      if (stopping.load(std::memory_order_acquire) || !healthy.load(std::memory_order_acquire)) {
        return Error::make(ErrorDomain::Network, "SSH_SESSION_CLOSED",
                           "SSH multiplexed connection is closed");
      }
      pump_tasks.push_back([box, f = std::forward<Fn>(fn)]() mutable {
        Ret r = f();
        {
          std::scoped_lock blk(box->m);
          box->val.emplace(std::move(r));
          box->done = true;
        }
        box->cv.notify_all();
      });
    }
    wake.signal();
    std::unique_lock blk(box->m);
    box->cv.wait(blk, [&]() { return box->done; });
    return std::move(*box->val);
  }

  bool waitSessionIo(int timeout_ms, std::stop_token stop = {}) {
    if (stopping.load(std::memory_order_acquire) || !healthy.load(std::memory_order_acquire)) {
      return false;
    }
    return detail::waitOnSingleSocket(sock, session, timeout_ms, stop);
  }

  template <typename StepFn>
  int driveEagain(StepFn&& step, std::stop_token stop = {}, int timeout_sec = 30) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
    for (;;) {
      if (stop.stop_requested() || stopping.load(std::memory_order_acquire)) {
        return LIBSSH2_ERROR_TIMEOUT;
      }
      const int rc = step();
      if (rc != LIBSSH2_ERROR_EAGAIN) return rc;
      if (std::chrono::steady_clock::now() >= deadline) return LIBSSH2_ERROR_TIMEOUT;
      if (!waitSessionIo(100, stop)) return LIBSSH2_ERROR_SOCKET_RECV;
    }
  }

  void syncRuntimeSnapshots();
  void teardownResources() noexcept;
  void pumpActiveChannels();
  bool pumpIdleTransport();
  void runLoop();
};

}  // namespace dsh::exec::ssh
