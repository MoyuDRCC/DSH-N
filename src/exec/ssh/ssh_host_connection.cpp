#include "exec/ssh/ssh_host_connection_impl.h"

#include <dsh_libssh2_session_io.h>

namespace dsh::exec::ssh {

namespace {

using detail::closeNativeSock;
using detail::createNonInheritableSocket;
using detail::kInvalidSock;
using detail::lastLibssh2ErrorText;
using detail::NativeSock;
using detail::setSocketNonBlocking;

constexpr size_t kMaxJumpRelayBufBytes = 1024u * 1024u;

bool isSocketWouldBlock() noexcept {
#ifdef _WIN32
  const int e = ::WSAGetLastError();
  return e == WSAEWOULDBLOCK || e == WSAEINTR;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

std::string expandLeadingTilde(std::string_view p, std::string_view home) {
  if (p == "~") return home.empty() ? "/" : std::string(home);
  if (p.starts_with("~/")) {
    return normalizeRemotePosixPath(p.substr(2), home.empty() ? "/" : home);
  }
  return std::string(p);
}

class SshPtySessionHandle final : public agent::IWorldPtySession {
public:
  SshPtySessionHandle(std::shared_ptr<PtyChannelSlot> slot, std::function<void()> wake_fn)
      : slot_(std::move(slot)), wake_fn_(std::move(wake_fn)) {}

  ~SshPtySessionHandle() override { close(); }

  bool writeInput(std::string_view data) override {
    if (!slot_ || !slot_->alive.load(std::memory_order_acquire)) return false;
    {
      std::scoped_lock lk(slot_->in_mu);
      slot_->pending_input.append(data);
    }
    if (wake_fn_) wake_fn_();
    return true;
  }

  void resize(int cols, int rows) override {
    if (!slot_ || !slot_->alive.load(std::memory_order_acquire)) return;
    {
      std::scoped_lock lk(slot_->in_mu);
      slot_->pending_resize = std::make_pair(std::max(10, cols), std::max(4, rows));
    }
    if (wake_fn_) wake_fn_();
  }

  void close() override {
    if (!slot_) return;
    if (!slot_->close_requested.exchange(true, std::memory_order_acq_rel)) {
      if (wake_fn_) wake_fn_();
    }
  }

  bool isRunning() const override {
    return slot_ && slot_->alive.load(std::memory_order_acquire);
  }

private:
  std::shared_ptr<PtyChannelSlot> slot_;
  std::function<void()> wake_fn_;
};

}  // namespace

void SshHostConnection::Impl::syncRuntimeSnapshots() {
  active_exec_count.store(exec_slots.size(), std::memory_order_release);
  active_pty_count.store(pty_slots.size(), std::memory_order_release);
  active_forward_count.store(forward_rules.size(), std::memory_order_release);

  std::vector<SshPortForwardInfo> snap;
  snap.reserve(forward_rules.size());
  for (const auto& rule : forward_rules) {
    SshPortForwardInfo info;
    info.id = rule->id;
    info.host_id = rule->host_id;
    info.local_host = rule->local_host;
    info.local_port = rule->local_port;
    info.remote_host = rule->remote_host;
    info.remote_port = rule->remote_port;
    for (const auto& relay : forward_relays) {
      if (relay->rule_id == rule->id) ++info.active_connections;
    }
    snap.push_back(std::move(info));
  }
  std::scoped_lock lk(forward_snapshot_mu);
  forward_snapshots = std::move(snap);
}

void SshHostConnection::Impl::teardownResources() noexcept {
  if (sftp != nullptr) {
    (void)libssh2_sftp_shutdown(sftp);
    sftp = nullptr;
  }
  if (session != nullptr) {
    (void)libssh2_session_disconnect(session, "DSH-N closing session");
    (void)libssh2_session_free(session);
    session = nullptr;
  }
  closeNativeSock(sock);
  sock = kInvalidSock;
  jump_upstream.reset();
}

void SshHostConnection::Impl::pumpActiveChannels() {
  char buf[16384];
  const auto now = std::chrono::steady_clock::now();

  for (auto it = exec_slots.begin(); it != exec_slots.end();) {
    if (!it->closing) {
      if (it->proc->isCancelRequested()) {
        it->closing = true;
        it->cancelled = true;
        it->close_deadline = now + std::chrono::seconds(2);
      } else {
        for (;;) {
          const ssize_t n1 = libssh2_channel_read_ex(it->channel, 0, buf, sizeof(buf));
          if (n1 > 0) it->proc->stdoutBuffer().append(std::string_view(buf, static_cast<size_t>(n1)));
          const ssize_t n2 =
              libssh2_channel_read_ex(it->channel, SSH_EXTENDED_DATA_STDERR, buf, sizeof(buf));
          if (n2 > 0) it->proc->stderrBuffer().append(std::string_view(buf, static_cast<size_t>(n2)));
          if (n1 <= 0 && n2 <= 0) break;
        }
        if (libssh2_channel_eof(it->channel) == 1) {
          it->closing = true;
          it->close_deadline = now + std::chrono::seconds(2);
        }
      }
    }

    if (it->closing) {
      const bool expired = (now >= it->close_deadline);
      if (!it->close_sent) {
        const int crc = libssh2_channel_close(it->channel);
        if (crc == LIBSSH2_ERROR_EAGAIN && !expired) {
          ++it;
          continue;
        }
        it->close_sent = true;
      }
      const int wrc = libssh2_channel_wait_closed(it->channel);
      if (wrc == LIBSSH2_ERROR_EAGAIN && !expired) {
        ++it;
        continue;
      }
      const int exit_code = it->cancelled ? -1 : libssh2_channel_get_exit_status(it->channel);
      const int frc = libssh2_channel_free(it->channel);
      if (frc == LIBSSH2_ERROR_EAGAIN && !expired) {
        ++it;
        continue;
      }
      it->proc->markSettled(exit_code);
      it = exec_slots.erase(it);
    } else {
      ++it;
    }
  }

  for (auto it = pty_slots.begin(); it != pty_slots.end();) {
    auto& slot = *it;
    if (!slot->closing) {
      if (slot->close_requested.load(std::memory_order_acquire)) {
        slot->closing = true;
        slot->close_deadline = now + std::chrono::seconds(2);
      } else {
        std::optional<std::pair<int, int>> resize_req;
        std::string to_write;
        {
          std::scoped_lock lk(slot->in_mu);
          resize_req = slot->pending_resize;
          slot->pending_resize.reset();
          to_write.swap(slot->pending_input);
        }
        if (resize_req.has_value()) {
          (void)libssh2_channel_request_pty_size_ex(
              slot->channel, resize_req->first, resize_req->second, 0, 0);
        }
        if (!to_write.empty()) {
          size_t off = 0;
          while (off < to_write.size()) {
            const ssize_t nw = libssh2_channel_write_ex(
                slot->channel, 0, to_write.data() + off, to_write.size() - off);
            if (nw > 0) {
              off += static_cast<size_t>(nw);
            } else {
              std::scoped_lock lk(slot->in_mu);
              slot->pending_input.insert(0, to_write.substr(off));
              break;
            }
          }
        }
        for (;;) {
          const ssize_t nr = libssh2_channel_read_ex(slot->channel, 0, buf, sizeof(buf));
          if (nr > 0) {
            if (slot->on_data) slot->on_data(std::string_view(buf, static_cast<size_t>(nr)));
          } else {
            break;
          }
        }
        if (libssh2_channel_eof(slot->channel) == 1) {
          slot->closing = true;
          slot->close_deadline = now + std::chrono::seconds(2);
        }
      }
    }

    if (slot->closing) {
      const bool expired = (now >= slot->close_deadline);
      if (!slot->close_sent) {
        const int crc = libssh2_channel_close(slot->channel);
        if (crc == LIBSSH2_ERROR_EAGAIN && !expired) {
          ++it;
          continue;
        }
        slot->close_sent = true;
      }
      const int wrc = libssh2_channel_wait_closed(slot->channel);
      if (wrc == LIBSSH2_ERROR_EAGAIN && !expired) {
        ++it;
        continue;
      }
      const int code = libssh2_channel_get_exit_status(slot->channel);
      const int frc = libssh2_channel_free(slot->channel);
      if (frc == LIBSSH2_ERROR_EAGAIN && !expired) {
        ++it;
        continue;
      }
      slot->alive.store(false, std::memory_order_release);
      if (slot->on_exit) slot->on_exit(code);
      it = pty_slots.erase(it);
    } else {
      ++it;
    }
  }

  for (auto it = jump_slots.begin(); it != jump_slots.end();) {
    auto& jr = *it;
    if (jr->client_sock == kInvalidSock && jr->listener_sock != kInvalidSock) {
      NativeSock accepted = ::accept(jr->listener_sock, nullptr, nullptr);
      if (accepted != kInvalidSock) {
#ifdef _WIN32
        SetHandleInformation(reinterpret_cast<HANDLE>(accepted), HANDLE_FLAG_INHERIT, 0);
#else
        const int fd_flags = ::fcntl(accepted, F_GETFD, 0);
        if (fd_flags >= 0) (void)::fcntl(accepted, F_SETFD, fd_flags | FD_CLOEXEC);
#endif
        setSocketNonBlocking(accepted);
        jr->client_sock = accepted;
        closeNativeSock(jr->listener_sock);
        jr->listener_sock = kInvalidSock;
      }
    }
    if (jr->client_sock != kInvalidSock && jr->channel == nullptr) {
      LIBSSH2_CHANNEL* ch = libssh2_channel_direct_tcpip_ex(
          session, jr->target_host.c_str(), jr->target_port, "127.0.0.1", 0);
      if (ch != nullptr) {
        jr->channel = ch;
      } else if (libssh2_session_last_errno(session) != LIBSSH2_ERROR_EAGAIN) {
        closeNativeSock(jr->client_sock);
        it = jump_slots.erase(it);
        continue;
      }
    }
    if (jr->client_sock != kInvalidSock && jr->channel != nullptr) {
      bool eof_any = false;
      if (jr->to_remote_buf.size() < kMaxJumpRelayBufBytes) {
        const auto lr = ::recv(jr->client_sock, buf, sizeof(buf), 0);
        if (lr > 0) jr->to_remote_buf.append(buf, static_cast<size_t>(lr));
        else if (lr == 0 || !isSocketWouldBlock()) eof_any = true;
      }
      if (!jr->to_remote_buf.empty()) {
        const ssize_t cw = libssh2_channel_write_ex(
            jr->channel, 0, jr->to_remote_buf.data(), jr->to_remote_buf.size());
        if (cw > 0) jr->to_remote_buf.erase(0, static_cast<size_t>(cw));
        else if (cw < 0 && cw != LIBSSH2_ERROR_EAGAIN) eof_any = true;
      }
      if (jr->to_local_buf.size() < kMaxJumpRelayBufBytes) {
        const ssize_t cr = libssh2_channel_read_ex(jr->channel, 0, buf, sizeof(buf));
        if (cr > 0) jr->to_local_buf.append(buf, static_cast<size_t>(cr));
        else if (cr < 0 && cr != LIBSSH2_ERROR_EAGAIN) eof_any = true;
      }
      if (!jr->to_local_buf.empty()) {
        const auto lw = ::send(jr->client_sock, jr->to_local_buf.data(),
#ifdef _WIN32
                               static_cast<int>(jr->to_local_buf.size()),
#else
                               jr->to_local_buf.size(),
#endif
                               0);
        if (lw > 0) jr->to_local_buf.erase(0, static_cast<size_t>(lw));
        else if (lw < 0 && !isSocketWouldBlock()) eof_any = true;
      }
      if (eof_any || libssh2_channel_eof(jr->channel) == 1) {
        (void)libssh2_channel_close(jr->channel);
        (void)libssh2_channel_free(jr->channel);
        closeNativeSock(jr->client_sock);
        it = jump_slots.erase(it);
        continue;
      }
    }
    ++it;
  }
  // 通用本地端口转发：接受新本地 TCP 客户端并驱动双向 direct-tcpip 中继
  bool forward_topology_changed = false;
  for (const auto& rule : forward_rules) {
    if (rule->listener_sock == kInvalidSock) continue;
    for (;;) {
      NativeSock accepted = ::accept(rule->listener_sock, nullptr, nullptr);
      if (accepted == kInvalidSock) break;
#ifdef _WIN32
      SetHandleInformation(reinterpret_cast<HANDLE>(accepted), HANDLE_FLAG_INHERIT, 0);
#else
      const int fd_flags = ::fcntl(accepted, F_GETFD, 0);
      if (fd_flags >= 0) (void)::fcntl(accepted, F_SETFD, fd_flags | FD_CLOEXEC);
#endif
      setSocketNonBlocking(accepted);
      auto relay = std::make_unique<ForwardRelayChannel>();
      relay->rule_id = rule->id;
      relay->client_sock = accepted;
      relay->target_host = rule->remote_host;
      relay->target_port = rule->remote_port;
      forward_relays.push_back(std::move(relay));
      forward_topology_changed = true;
    }
  }

  for (auto it = forward_relays.begin(); it != forward_relays.end();) {
    auto& relay = *it;
    if (relay->channel == nullptr) {
      LIBSSH2_CHANNEL* ch = libssh2_channel_direct_tcpip_ex(
          session, relay->target_host.c_str(), relay->target_port, "127.0.0.1", 0);
      if (ch != nullptr) {
        relay->channel = ch;
      } else if (libssh2_session_last_errno(session) != LIBSSH2_ERROR_EAGAIN) {
        closeNativeSock(relay->client_sock);
        it = forward_relays.erase(it);
        forward_topology_changed = true;
        continue;
      } else {
        ++it;
        continue;
      }
    }

    bool fatal = false;
    if (!relay->local_eof && relay->to_remote_buf.size() < kMaxJumpRelayBufBytes) {
      const auto lr = ::recv(relay->client_sock, buf, sizeof(buf), 0);
      if (lr > 0) {
        relay->to_remote_buf.append(buf, static_cast<size_t>(lr));
      } else if (lr == 0) {
        relay->local_eof = true;
      } else if (!isSocketWouldBlock()) {
        fatal = true;
      }
    }

    if (!relay->to_remote_buf.empty()) {
      const ssize_t cw = libssh2_channel_write_ex(
          relay->channel, 0, relay->to_remote_buf.data(), relay->to_remote_buf.size());
      if (cw > 0) {
        relay->to_remote_buf.erase(0, static_cast<size_t>(cw));
      } else if (cw < 0 && cw != LIBSSH2_ERROR_EAGAIN) {
        fatal = true;
      }
    } else if (relay->local_eof && !relay->local_eof_sent) {
      if (libssh2_channel_send_eof(relay->channel) == 0) {
        relay->local_eof_sent = true;
      }
    }

    if (!relay->remote_eof && relay->to_local_buf.size() < kMaxJumpRelayBufBytes) {
      const ssize_t cr = libssh2_channel_read_ex(relay->channel, 0, buf, sizeof(buf));
      if (cr > 0) {
        relay->to_local_buf.append(buf, static_cast<size_t>(cr));
      } else if (cr < 0 && cr != LIBSSH2_ERROR_EAGAIN) {
        fatal = true;
      }
      if (cr >= 0 && libssh2_channel_eof(relay->channel) == 1) {
        relay->remote_eof = true;
      }
    }

    if (!relay->to_local_buf.empty()) {
      const auto lw = ::send(relay->client_sock, relay->to_local_buf.data(),
#ifdef _WIN32
                             static_cast<int>(relay->to_local_buf.size()),
#else
                             relay->to_local_buf.size(),
#endif
                             0);
      if (lw > 0) {
        relay->to_local_buf.erase(0, static_cast<size_t>(lw));
      } else if (lw < 0 && !isSocketWouldBlock()) {
        fatal = true;
      }
    }

    const bool finished = fatal ||
                          (relay->remote_eof && relay->to_local_buf.empty()) ||
                          (relay->local_eof && relay->to_remote_buf.empty() && relay->remote_eof);
    if (finished) {
      (void)libssh2_channel_close(relay->channel);
      (void)libssh2_channel_free(relay->channel);
      closeNativeSock(relay->client_sock);
      it = forward_relays.erase(it);
      forward_topology_changed = true;
      continue;
    }
    ++it;
  }

  if (forward_topology_changed ||
      active_exec_count.load(std::memory_order_relaxed) != exec_slots.size() ||
      active_pty_count.load(std::memory_order_relaxed) != pty_slots.size() ||
      active_forward_count.load(std::memory_order_relaxed) != forward_rules.size()) {
    syncRuntimeSnapshots();
  }
}

bool SshHostConnection::Impl::pumpIdleTransport() {
  // 空闲时没有通道读取来消费协议包。通过 libssh2 排空可用数据，
  // 让水平触发的可读事件复位，同时由协议层处理远端断开和密钥更新。
  int rc;
  do {
    rc = driveEagain([&]() { return dsh_libssh2_session_read_packet(session); });
  } while (rc > 0 && !stopping.load(std::memory_order_acquire));
  return rc >= 0;
}

void SshHostConnection::Impl::runLoop() {
  // 保活只负责维持连接。客户端不轮询保活应答，避免应答留在 libssh2 的全局包队列中。
  libssh2_keepalive_config(session, 0, static_cast<unsigned int>(std::max(5, keepalive_sec)));
  auto next_keepalive = std::chrono::steady_clock::now() + std::chrono::seconds(keepalive_sec);

  while (!stopping.load(std::memory_order_acquire) && healthy.load(std::memory_order_acquire)) {
    std::deque<std::function<void()>> batch;
    {
      std::scoped_lock lk(queue_mu);
      batch.swap(pump_tasks);
    }
    for (auto& task : batch) {
      if (task) task();
    }

    pumpActiveChannels();

    const auto now = std::chrono::steady_clock::now();
    if (now >= next_keepalive) {
      int sec_to_next = keepalive_sec;
      const int krc = libssh2_keepalive_send(session, &sec_to_next);
      if (krc != 0 && krc != LIBSSH2_ERROR_EAGAIN) {
        healthy.store(false, std::memory_order_release);
        break;
      }
      next_keepalive = now + std::chrono::seconds(std::max(5, sec_to_next));
    }

    // 仅等待本地接入的跳板监听器没有 SSH 通道，仍按空闲连接处理协议包。
    const bool has_active_streams = !exec_slots.empty() || !pty_slots.empty() ||
        !forward_relays.empty() || std::ranges::any_of(jump_slots, [](const auto& slot) {
          return slot->client_sock != kInvalidSock;
        });
    const int poll_ms = has_active_streams ? 20 : 1000;

    short ssh_ev = POLLIN;
    if (has_active_streams &&
        (libssh2_session_block_directions(session) & LIBSSH2_SESSION_BLOCK_OUTBOUND) != 0) {
      ssh_ev = static_cast<short>(ssh_ev | POLLOUT);
    }

#ifdef _WIN32
    std::vector<WSAPOLLFD> pfds;
    pfds.reserve(2 + jump_slots.size() + forward_rules.size() + forward_relays.size());
    pfds.push_back(WSAPOLLFD{sock, ssh_ev, 0});
    const bool has_wake = (wake.pollHandle() != INVALID_SOCKET);
    if (has_wake) {
      pfds.push_back(WSAPOLLFD{wake.pollHandle(), POLLIN, 0});
    }
    for (const auto& jr : jump_slots) {
      if (jr->listener_sock != INVALID_SOCKET) pfds.push_back(WSAPOLLFD{jr->listener_sock, POLLIN, 0});
      else if (jr->client_sock != INVALID_SOCKET) pfds.push_back(WSAPOLLFD{jr->client_sock, POLLIN, 0});
    }
    for (const auto& rule : forward_rules) {
      if (rule->listener_sock != INVALID_SOCKET) {
        pfds.push_back(WSAPOLLFD{rule->listener_sock, POLLIN, 0});
      }
    }
    for (const auto& relay : forward_relays) {
      if (relay->client_sock != INVALID_SOCKET) {
        const short ev = static_cast<short>(POLLIN | (relay->to_local_buf.empty() ? 0 : POLLOUT));
        pfds.push_back(WSAPOLLFD{relay->client_sock, ev, 0});
      }
    }
    const int ready = ::WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), poll_ms);
    if (ready < 0 && WSAGetLastError() != WSAEINTR) break;
#else
    std::vector<pollfd> pfds;
    pfds.reserve(2 + jump_slots.size() + forward_rules.size() + forward_relays.size());
    pfds.push_back(pollfd{sock, ssh_ev, 0});
    const bool has_wake = (wake.pollHandle() >= 0);
    if (has_wake) {
      pfds.push_back(pollfd{wake.pollHandle(), POLLIN, 0});
    }
    for (const auto& jr : jump_slots) {
      if (jr->listener_sock >= 0) pfds.push_back(pollfd{jr->listener_sock, POLLIN, 0});
      else if (jr->client_sock >= 0) pfds.push_back(pollfd{jr->client_sock, POLLIN, 0});
    }
    for (const auto& rule : forward_rules) {
      if (rule->listener_sock >= 0) {
        pfds.push_back(pollfd{rule->listener_sock, POLLIN, 0});
      }
    }
    for (const auto& relay : forward_relays) {
      if (relay->client_sock >= 0) {
        const short ev = static_cast<short>(POLLIN | (relay->to_local_buf.empty() ? 0 : POLLOUT));
        pfds.push_back(pollfd{relay->client_sock, ev, 0});
      }
    }
    const int ready = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), poll_ms);
    if (ready < 0 && errno != EINTR) break;
#endif
    if (ready <= 0) continue;
    if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) break;
    if (has_wake && (pfds[1].revents & POLLIN) != 0) wake.drain();
    if (!has_active_streams && (pfds[0].revents & POLLIN) != 0 && !pumpIdleTransport()) break;
  }

  healthy.store(false, std::memory_order_release);
  std::deque<std::function<void()>> leftover;
  {
    std::scoped_lock lk(queue_mu);
    leftover.swap(pump_tasks);
  }
  for (auto& task : leftover) {
    if (task) task();
  }
  for (auto& es : exec_slots) {
    (void)libssh2_channel_free(es.channel);
    es.proc->markSettled(-1);
  }
  exec_slots.clear();
  for (auto& ps : pty_slots) {
    (void)libssh2_channel_free(ps->channel);
    ps->alive.store(false, std::memory_order_release);
    if (ps->on_exit) ps->on_exit(-1);
  }
  pty_slots.clear();
  for (auto& jr : jump_slots) {
    if (jr->channel != nullptr) (void)libssh2_channel_free(jr->channel);
    closeNativeSock(jr->listener_sock);
    closeNativeSock(jr->client_sock);
  }
  jump_slots.clear();
  for (auto& relay : forward_relays) {
    if (relay->channel != nullptr) (void)libssh2_channel_free(relay->channel);
    closeNativeSock(relay->client_sock);
  }
  forward_relays.clear();
  for (auto& rule : forward_rules) {
    closeNativeSock(rule->listener_sock);
  }
  forward_rules.clear();
  syncRuntimeSnapshots();
  teardownResources();
}

SshHostConnection::SshHostConnection(ResolvedSshEndpoint endpoint,
                                     intptr_t connected_sock,
                                     void* raw_session,
                                     void* raw_sftp,
                                     std::string fingerprint,
                                     std::shared_ptr<SshHostConnection> jump_upstream)
    : endpoint_(std::move(endpoint)),
      fingerprint_(std::move(fingerprint)),
      impl_(std::make_shared<Impl>()) {
  impl_->sock = static_cast<NativeSock>(connected_sock);
  impl_->session = static_cast<LIBSSH2_SESSION*>(raw_session);
  impl_->sftp = static_cast<LIBSSH2_SFTP*>(raw_sftp);
  impl_->jump_upstream = std::move(jump_upstream);
  impl_->host_id = endpoint_.profile_id;
  impl_->keepalive_sec = endpoint_.keepalive_interval_sec;
}

SshHostConnection::~SshHostConnection() { close(); }

void SshHostConnection::startPump() {
  char home_buf[1024]{};
  const int rlen = impl_->driveEagain([&]() {
    return libssh2_sftp_symlink_ex(
        impl_->sftp, ".", 1, home_buf, sizeof(home_buf) - 1, LIBSSH2_SFTP_REALPATH);
  });
  if (rlen > 0) impl_->remote_home.assign(home_buf, static_cast<size_t>(rlen));
  impl_->pump_thread = std::thread([impl = impl_]() {
    impl->pump_tid.store(std::this_thread::get_id(), std::memory_order_release);
    impl->runLoop();
  });
  impl_->pump_tid.store(impl_->pump_thread.get_id(), std::memory_order_release);
  impl_->pump_started.store(true, std::memory_order_release);
}

void SshHostConnection::close() noexcept {
  if (!impl_) return;
  if (!impl_->stopping.exchange(true, std::memory_order_acq_rel)) {
    impl_->wake.signal();
    if (!impl_->pump_started.load(std::memory_order_acquire)) {
      impl_->teardownResources();
      return;
    }
    if (impl_->pump_thread.joinable()) {
      if (std::this_thread::get_id() == impl_->pump_tid.load(std::memory_order_acquire)) {
        // 回调重入自泵线程：detach 并交由 runLoop 尾部安全释放 impl 持有的底层句柄
        impl_->pump_thread.detach();
      } else {
        impl_->pump_thread.join();
      }
    }
  }
}

bool SshHostConnection::isHealthy() const noexcept {
  return impl_ && impl_->healthy.load(std::memory_order_acquire) &&
         !impl_->stopping.load(std::memory_order_acquire);
}

const std::string& SshHostConnection::remoteHomeDir() const { return impl_->remote_home; }

Result<std::shared_ptr<agent::ManagedProcess>> SshHostConnection::spawnExecProcess(
    std::string_view command,
    std::string_view cwd) {
  const std::string expanded_cwd = expandLeadingTilde(cwd, impl_->remote_home);
  const std::string wrapped =
      expanded_cwd.empty()
          ? std::string(command)
          : ("cd " + shellQuotePosixSingle(expanded_cwd) + " && ( " + std::string(command) + " )");
  const std::string full_cmd = "/bin/sh -lc " + shellQuotePosixSingle(wrapped);

  std::weak_ptr<SshHostConnection> weak_self = shared_from_this();
  auto proc = std::make_shared<SshManagedProcess>([weak_self]() {
    if (auto self = weak_self.lock()) self->impl_->wake.signal();
  });

  return impl_->runSyncOnPump([&]() -> Result<std::shared_ptr<agent::ManagedProcess>> {
    LIBSSH2_CHANNEL* ch = nullptr;
    const int orc = impl_->driveEagain([&]() -> int {
      ch = libssh2_channel_open_ex(
          impl_->session, "session", 7,
          LIBSSH2_CHANNEL_WINDOW_DEFAULT, LIBSSH2_CHANNEL_PACKET_DEFAULT, nullptr, 0);
      if (ch != nullptr) return 0;
      const int err = libssh2_session_last_errno(impl_->session);
      return err == LIBSSH2_ERROR_EAGAIN ? LIBSSH2_ERROR_EAGAIN : err;
    });
    if (orc < 0 || ch == nullptr) {
      return Error::make(ErrorDomain::Network, "SSH_CHANNEL_OPEN_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Failed to open SSH exec channel"));
    }
    const int erc = impl_->driveEagain([&]() {
      return libssh2_channel_process_startup(
          ch, "exec", 4, full_cmd.c_str(), static_cast<unsigned int>(full_cmd.size()));
    });
    if (erc < 0) {
      (void)libssh2_channel_free(ch);
      return Error::make(ErrorDomain::Network, "SSH_EXEC_START_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Failed to start remote exec command"));
    }
    (void)impl_->driveEagain([&]() { return libssh2_channel_send_eof(ch); });
    impl_->exec_slots.push_back(ExecChannelSlot{ch, proc});
    impl_->syncRuntimeSnapshots();
    return std::shared_ptr<agent::ManagedProcess>(proc);
  });
}

Result<std::unique_ptr<agent::IWorldPtySession>> SshHostConnection::openPtySession(
    std::string_view cwd,
    int cols,
    int rows,
    agent::IWorldPtySession::DataCallback on_data,
    agent::IWorldPtySession::ExitCallback on_exit,
    std::string_view exec_command) {
  const std::string init_dir = expandLeadingTilde(cwd, impl_->remote_home);
  std::weak_ptr<SshHostConnection> weak_self = shared_from_this();

  return impl_->runSyncOnPump([&]() -> Result<std::unique_ptr<agent::IWorldPtySession>> {
    LIBSSH2_CHANNEL* ch = nullptr;
    const int orc = impl_->driveEagain([&]() -> int {
      ch = libssh2_channel_open_ex(
          impl_->session, "session", 7,
          LIBSSH2_CHANNEL_WINDOW_DEFAULT, LIBSSH2_CHANNEL_PACKET_DEFAULT, nullptr, 0);
      if (ch != nullptr) return 0;
      const int err = libssh2_session_last_errno(impl_->session);
      return err == LIBSSH2_ERROR_EAGAIN ? LIBSSH2_ERROR_EAGAIN : err;
    });
    if (orc < 0 || ch == nullptr) {
      return Error::make(ErrorDomain::Network, "SSH_PTY_CHANNEL_FAILED", "Cannot open SSH PTY channel");
    }
    if (impl_->driveEagain([&]() {
          return libssh2_channel_request_pty_ex(
              ch, "xterm-256color", 14, nullptr, 0, std::max(10, cols), std::max(4, rows), 0, 0);
        }) < 0) {
      (void)libssh2_channel_free(ch);
      return Error::make(ErrorDomain::Network, "SSH_PTY_REQ_FAILED", "Failed to request remote PTY");
    }
    const bool use_exec = !exec_command.empty();
    if (impl_->driveEagain([&]() {
          return use_exec ? libssh2_channel_process_startup(ch, "exec", 4, exec_command.data(),
                                                             static_cast<unsigned int>(exec_command.size()))
                          : libssh2_channel_process_startup(ch, "shell", 5, nullptr, 0);
        }) < 0) {
      (void)libssh2_channel_free(ch);
      return Error::make(ErrorDomain::Network, "SSH_SHELL_START_FAILED", "Failed to start remote shell");
    }

    auto slot = std::make_shared<PtyChannelSlot>();
    slot->id = impl_->next_pty_id++;
    slot->channel = ch;
    slot->on_data = std::move(on_data);
    slot->on_exit = std::move(on_exit);
    if (!init_dir.empty() && init_dir != "~") {
      slot->pending_input = "cd " + shellQuotePosixSingle(init_dir) + " && clear\n";
    }
    impl_->pty_slots.push_back(slot);
    impl_->syncRuntimeSnapshots();

    return std::unique_ptr<agent::IWorldPtySession>(
        std::make_unique<SshPtySessionHandle>(slot, [weak_self]() {
          if (auto self = weak_self.lock()) self->impl_->wake.signal();
        }));
  });
}

Result<uint16_t> SshHostConnection::openLocalProxyJumpListener(std::string_view target_host,
                                                               uint16_t target_port) {
  const std::string thost(target_host);
  return impl_->runSyncOnPump([&]() -> Result<uint16_t> {
    NativeSock ls = createNonInheritableSocket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == kInvalidSock) {
      return Error::make(ErrorDomain::Network, "SSH_PROXYJUMP_SOCKET_FAILED",
                         "Failed to create local ProxyJump loopback socket");
    }
    setSocketNonBlocking(ls);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(ls, 1) != 0) {
      closeNativeSock(ls);
      return Error::make(ErrorDomain::Network, "SSH_PROXYJUMP_LISTEN_FAILED",
                         "Failed to bind local ProxyJump loopback listener");
    }
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
      closeNativeSock(ls);
      return Error::make(ErrorDomain::Network, "SSH_PROXYJUMP_PORT_FAILED", "getsockname failed");
    }
    auto slot = std::make_unique<JumpRelaySlot>();
    slot->listener_sock = ls;
    slot->target_host = thost;
    slot->target_port = target_port;
    impl_->jump_slots.push_back(std::move(slot));
    return ntohs(bound.sin_port);
  });
}

Result<SshPortForwardInfo> SshHostConnection::openPortForward(std::string id,
                                                              std::string local_host,
                                                              uint16_t local_port,
                                                              std::string remote_host,
                                                              uint16_t remote_port) {
  if (remote_port == 0) {
    return Error::make(ErrorDomain::Format, "SSH_INVALID_FORWARD_PORT",
                       "Remote forward port must be in 1..65535");
  }
  if (local_host.empty() || local_host == "localhost") local_host = "127.0.0.1";
  if (remote_host.empty()) remote_host = "127.0.0.1";

  return impl_->runSyncOnPump([&]() -> Result<SshPortForwardInfo> {
    NativeSock ls = createNonInheritableSocket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == kInvalidSock) {
      return Error::make(ErrorDomain::Network, "SSH_FORWARD_SOCKET_FAILED",
                         "Failed to create local port-forward socket");
    }
#ifndef _WIN32
    int reuse = 1;
    (void)::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
    setSocketNonBlocking(ls);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(local_port);
    if (::inet_pton(AF_INET, local_host.c_str(), &addr.sin_addr) != 1) {
      closeNativeSock(ls);
      return Error::make(ErrorDomain::Format, "SSH_INVALID_LOCAL_HOST",
                         "Local bind host must be a valid IPv4 address (e.g. 127.0.0.1 or 0.0.0.0): " +
                             local_host);
    }

    if (::bind(ls, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(ls, 64) != 0) {
      closeNativeSock(ls);
      return Error::make(ErrorDomain::Network, "SSH_FORWARD_BIND_FAILED",
                         "Failed to listen on " + local_host + ":" + std::to_string(local_port) +
                             " (port may already be in use)");
    }

    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
      closeNativeSock(ls);
      return Error::make(ErrorDomain::Network, "SSH_FORWARD_PORT_FAILED", "getsockname failed");
    }
    const uint16_t actual_port = ntohs(bound.sin_port);

    auto rule = std::make_unique<PortForwardRule>();
    rule->id = std::move(id);
    rule->host_id = impl_->host_id;
    rule->local_host = local_host;
    rule->local_port = actual_port;
    rule->remote_host = remote_host;
    rule->remote_port = remote_port;
    rule->listener_sock = ls;

    SshPortForwardInfo info{
        rule->id,
        rule->host_id,
        rule->local_host,
        rule->local_port,
        rule->remote_host,
        rule->remote_port,
        0,
    };
    impl_->forward_rules.push_back(std::move(rule));
    impl_->syncRuntimeSnapshots();
    return info;
  });
}

Result<bool> SshHostConnection::closePortForward(std::string_view forward_id) {
  const std::string target_id(forward_id);
  return impl_->runSyncOnPump([&]() -> Result<bool> {
    auto it = std::find_if(impl_->forward_rules.begin(), impl_->forward_rules.end(),
                           [&](const auto& r) { return r->id == target_id; });
    if (it == impl_->forward_rules.end()) return false;

    closeNativeSock((*it)->listener_sock);
    impl_->forward_rules.erase(it);

    for (auto rit = impl_->forward_relays.begin(); rit != impl_->forward_relays.end();) {
      if ((*rit)->rule_id == target_id) {
        if ((*rit)->channel != nullptr) {
          (void)libssh2_channel_close((*rit)->channel);
          (void)libssh2_channel_free((*rit)->channel);
        }
        closeNativeSock((*rit)->client_sock);
        rit = impl_->forward_relays.erase(rit);
      } else {
        ++rit;
      }
    }
    impl_->syncRuntimeSnapshots();
    return true;
  });
}

std::vector<SshPortForwardInfo> SshHostConnection::listPortForwards() const {
  std::scoped_lock lk(impl_->forward_snapshot_mu);
  return impl_->forward_snapshots;
}

SshConnectionRuntimeStats SshHostConnection::runtimeStats() const noexcept {
  return {
      impl_->active_exec_count.load(std::memory_order_acquire),
      impl_->active_pty_count.load(std::memory_order_acquire),
      impl_->active_forward_count.load(std::memory_order_acquire),
  };
}

}  // namespace dsh::exec::ssh
