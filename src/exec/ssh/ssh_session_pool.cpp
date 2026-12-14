#include "exec/ssh/ssh_session_pool.h"

#include "base/crypto.h"
#include "exec/ssh/ssh_auth.h"
#include "exec/ssh/ssh_socket_util.h"

#include <libssh2_sftp.h>

#include <algorithm>
#include <chrono>

namespace dsh::exec::ssh {

using detail::closeNativeSock;
using detail::connectTcpSocketNonBlocking;
using detail::ensureLibssh2Initialized;
using detail::lastLibssh2ErrorText;
using detail::NativeSock;
using detail::waitOnSingleSocket;

SshSessionPool::SshSessionPool(std::shared_ptr<compat::SshHostStore> host_store)
    : host_store_(std::move(host_store)) {
  ensureLibssh2Initialized();
}

SshSessionPool::~SshSessionPool() {
  closeAll();
}

Result<std::shared_ptr<SshHostConnection>> SshSessionPool::acquire(
    std::string_view host_id,
    agent::IUserInteractionGate* interaction_gate,
    std::stop_token stop,
    int jump_depth) {
  if (jump_depth > 3) {
    return Error::make(ErrorDomain::Network, "SSH_PROXYJUMP_LOOP",
                       "ProxyJump chain exceeded maximum depth of 3");
  }
  const std::string key(host_id);
  {
    std::scoped_lock lk(mu_);
    if (auto it = active_.find(key); it != active_.end()) {
      if (it->second && it->second->isHealthy()) {
        return it->second;
      }
      active_.erase(it);
    }
  }

  auto ep_res = resolveSshEndpoint(*host_store_, host_id);
  if (!ep_res) return ep_res.error();
  ResolvedSshEndpoint endpoint = std::move(ep_res.value());

  std::shared_ptr<SshHostConnection> jump_conn;
  std::string tcp_host = endpoint.host;
  uint16_t tcp_port = endpoint.port;

  if (!endpoint.proxy_jump.empty()) {
    auto jc = acquire(endpoint.proxy_jump, interaction_gate, stop, jump_depth + 1);
    if (!jc) return jc.error();
    jump_conn = jc.value();
    auto tunnel_port = jump_conn->openLocalProxyJumpListener(endpoint.host, endpoint.port);
    if (!tunnel_port) return tunnel_port.error();
    tcp_host = "127.0.0.1";
    tcp_port = tunnel_port.value();
  }

  auto sock_res = connectTcpSocketNonBlocking(tcp_host, tcp_port, 15'000, stop);
  if (!sock_res) return sock_res.error();
  const NativeSock sock = sock_res.value();

  LIBSSH2_SESSION* session = libssh2_session_init();
  if (session == nullptr) {
    closeNativeSock(sock);
    return Error::make(ErrorDomain::Network, "SSH_SESSION_INIT_FAILED", "libssh2_session_init failed");
  }
  libssh2_session_set_blocking(session, 0);

  auto waitSock = [&](int ms, std::stop_token st) {
    return waitOnSingleSocket(sock, session, ms, st);
  };

  struct EndpointSecretWiper {
    ResolvedSshEndpoint& ep;
    ~EndpointSecretWiper() {
      if (!ep.secret.empty()) {
        crypto::secureWipeMemory(ep.secret.data(), ep.secret.size());
        ep.secret.clear();
      }
    }
  } secret_wiper{endpoint};

  const auto hs_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  for (;;) {
    if (stop.stop_requested()) {
      libssh2_session_free(session);
      closeNativeSock(sock);
      return Error::make(ErrorDomain::Cancelled, "SSH_HANDSHAKE_CANCELLED", "SSH handshake cancelled");
    }
    const int hrc = libssh2_session_handshake(session, static_cast<libssh2_socket_t>(sock));
    if (hrc == 0) break;
    if (hrc != LIBSSH2_ERROR_EAGAIN || std::chrono::steady_clock::now() >= hs_deadline || !waitSock(250, stop)) {
      const std::string err = lastLibssh2ErrorText(session, "SSH handshake failed");
      libssh2_session_free(session);
      closeNativeSock(sock);
      return Error::make(ErrorDomain::Network, "SSH_HANDSHAKE_FAILED", err);
    }
  }

  auto fp_res = verifyOrTrustHostKey(session, endpoint, interaction_gate, stop);
  if (!fp_res) {
    libssh2_session_disconnect(session, "Host key verification failed");
    libssh2_session_free(session);
    closeNativeSock(sock);
    return fp_res.error();
  }

  if (auto auth_res = authenticateSshSession(session, endpoint, waitSock, stop); !auth_res) {
    libssh2_session_disconnect(session, "Authentication failed");
    libssh2_session_free(session);
    closeNativeSock(sock);
    return auth_res.error();
  }

  // 鉴权成功后立即安全擦除明文口令/私钥密码，防止驻留于活跃连接元数据
  if (!endpoint.secret.empty()) {
    crypto::secureWipeMemory(endpoint.secret.data(), endpoint.secret.size());
    endpoint.secret.clear();
  }

  LIBSSH2_SFTP* sftp = nullptr;
  const auto sftp_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  for (;;) {
    sftp = libssh2_sftp_init(session);
    if (sftp != nullptr) break;
    if (libssh2_session_last_errno(session) != LIBSSH2_ERROR_EAGAIN ||
        std::chrono::steady_clock::now() >= sftp_deadline || !waitSock(250, stop)) {
      const std::string err = lastLibssh2ErrorText(session, "Failed to initialize SFTP subsystem");
      libssh2_session_disconnect(session, "SFTP init failed");
      libssh2_session_free(session);
      closeNativeSock(sock);
      return Error::make(ErrorDomain::Network, "SSH_SFTP_INIT_FAILED", err);
    }
  }

  auto conn = std::make_shared<SshHostConnection>(
      std::move(endpoint),
      static_cast<intptr_t>(sock),
      session,
      sftp,
      fp_res.value(),
      std::move(jump_conn));
  conn->startPump();

  {
    std::scoped_lock lk(mu_);
    if (auto it = active_.find(key); it != active_.end() && it->second && it->second->isHealthy()) {
      conn->close();
      return it->second;
    }
    active_[key] = conn;
  }
  return conn;
}

Result<SshConnectionTestReport> SshSessionPool::testConnection(
    std::string_view host_id,
    agent::IUserInteractionGate* interaction_gate,
    std::stop_token stop) {
  evict(host_id);
  const auto t0 = std::chrono::steady_clock::now();
  auto conn_res = acquire(host_id, interaction_gate, stop);
  if (!conn_res) return conn_res.error();
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();

  const auto& conn = conn_res.value();
  SshConnectionTestReport rep;
  rep.host_id = std::string(host_id);
  rep.resolved_endpoint = conn->endpoint().user + "@" + conn->endpoint().host + ":" +
                          std::to_string(conn->endpoint().port);
  rep.fingerprint = conn->fingerprint();
  rep.remote_home = conn->remoteHomeDir();
  rep.handshake_ms = elapsed_ms;

  if (auto proc = conn->spawnExecProcess("uname -srm", ""); proc) {
    (void)proc.value()->waitForExit(5000, stop);
    std::string u = proc.value()->stdoutBuffer().readAll();
    while (!u.empty() && (u.back() == '\r' || u.back() == '\n' || u.back() == ' ')) u.pop_back();
    rep.remote_uname = std::move(u);
  }
  return rep;
}

void SshSessionPool::evict(std::string_view host_id) {
  (void)disconnect(host_id);
}

SshDisconnectReport SshSessionPool::disconnect(std::string_view host_id) {
  SshDisconnectReport report;
  std::shared_ptr<SshHostConnection> victim;
  {
    std::scoped_lock lk(mu_);
    if (auto it = active_.find(std::string(host_id)); it != active_.end()) {
      victim = std::move(it->second);
      active_.erase(it);
    }
  }
  if (victim) {
    report.was_connected = true;
    report.closed_forwards = victim->runtimeStats().active_forwards;
    victim->close();
  }
  return report;
}

void SshSessionPool::closeAll() {
  std::vector<std::shared_ptr<SshHostConnection>> all;
  {
    std::scoped_lock lk(mu_);
    for (auto& [_, c] : active_) {
      if (c) all.push_back(std::move(c));
    }
    active_.clear();
  }
  for (auto& c : all) c->close();
}

std::string SshSessionPool::cachedRemoteHome(std::string_view host_id) const {
  std::scoped_lock lk(mu_);
  auto it = active_.find(std::string(host_id));
  if (it != active_.end() && it->second) {
    return it->second->remoteHomeDir();
  }
  return {};
}

std::vector<SshActiveConnectionState> SshSessionPool::listActiveStates() const {
  std::vector<std::pair<std::string, std::shared_ptr<SshHostConnection>>> snapshot;
  {
    std::scoped_lock lk(mu_);
    snapshot.reserve(active_.size());
    for (const auto& [id, conn] : active_) {
      if (conn) snapshot.emplace_back(id, conn);
    }
  }
  std::vector<SshActiveConnectionState> out;
  out.reserve(snapshot.size());
  for (const auto& [id, conn] : snapshot) {
    const auto stats = conn->runtimeStats();
    SshActiveConnectionState st;
    st.host_id = id;
    st.resolved_endpoint = conn->endpoint().user + "@" + conn->endpoint().host + ":" +
                           std::to_string(conn->endpoint().port);
    st.fingerprint = conn->fingerprint();
    st.healthy = conn->isHealthy();
    st.active_execs = stats.active_execs;
    st.active_ptys = stats.active_ptys;
    st.active_forwards = stats.active_forwards;
    out.push_back(std::move(st));
  }
  std::sort(out.begin(), out.end(),
            [](const SshActiveConnectionState& a, const SshActiveConnectionState& b) {
              return a.host_id < b.host_id;
            });
  return out;
}

Result<SshPortForwardInfo> SshSessionPool::openForward(
    std::string_view host_id,
    std::string local_host,
    uint16_t local_port,
    std::string remote_host,
    uint16_t remote_port,
    agent::IUserInteractionGate* interaction_gate,
    std::stop_token stop) {
  auto conn_res = acquire(host_id, interaction_gate, stop);
  if (!conn_res) return conn_res.error();
  const uint64_t seq = next_forward_seq_.fetch_add(1, std::memory_order_relaxed);
  const std::string fwd_id = "fwd-" + std::string(host_id) + "-" + std::to_string(seq);
  return conn_res.value()->openPortForward(
      fwd_id, std::move(local_host), local_port, std::move(remote_host), remote_port);
}

Result<bool> SshSessionPool::closeForward(std::string_view forward_id) {
  std::vector<std::shared_ptr<SshHostConnection>> conns;
  {
    std::scoped_lock lk(mu_);
    conns.reserve(active_.size());
    for (const auto& [_, conn] : active_) {
      if (conn && conn->isHealthy()) conns.push_back(conn);
    }
  }
  for (const auto& conn : conns) {
    auto res = conn->closePortForward(forward_id);
    if (!res) return res.error();
    if (res.value()) return true;
  }
  return false;
}

std::vector<SshPortForwardInfo> SshSessionPool::listForwards(std::string_view host_filter) const {
  std::vector<std::shared_ptr<SshHostConnection>> conns;
  {
    std::scoped_lock lk(mu_);
    for (const auto& [id, conn] : active_) {
      if (!conn || !conn->isHealthy()) continue;
      if (!host_filter.empty() && id != host_filter) continue;
      conns.push_back(conn);
    }
  }
  std::vector<SshPortForwardInfo> out;
  for (const auto& conn : conns) {
    auto items = conn->listPortForwards();
    for (auto& item : items) out.push_back(std::move(item));
  }
  std::sort(out.begin(), out.end(),
            [](const SshPortForwardInfo& a, const SshPortForwardInfo& b) {
              if (a.host_id != b.host_id) return a.host_id < b.host_id;
              return a.local_port < b.local_port;
            });
  return out;
}

Result<std::vector<SshKnownHostKeyEntry>> SshSessionPool::queryKnownHostFingerprints(
    std::string_view host_id) const {
  auto ep = resolveSshEndpoint(*host_store_, host_id);
  if (!ep) return ep.error();
  auto raw = dsh::exec::ssh::queryKnownHostFingerprints(ep->host, ep->port);
  if (!raw) return raw.error();
  std::vector<SshKnownHostKeyEntry> out;
  out.reserve(raw->size());
  for (auto& item : *raw) {
    out.push_back({std::move(item.host_pattern), std::move(item.algorithm), std::move(item.fingerprint)});
  }
  return out;
}

Result<size_t> SshSessionPool::forgetKnownHostKeys(std::string_view host_id) {
  auto ep = resolveSshEndpoint(*host_store_, host_id);
  if (!ep) return ep.error();
  evict(host_id);
  return dsh::exec::ssh::forgetKnownHostKeys(ep->host, ep->port);
}

}  // namespace dsh::exec::ssh
