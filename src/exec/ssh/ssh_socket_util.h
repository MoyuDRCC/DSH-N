#pragma once

#include "base/result.h"
#include "net/url.h"

#include <libssh2.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace dsh::exec::ssh::detail {

#ifdef _WIN32
using NativeSock = SOCKET;
inline constexpr NativeSock kInvalidSock = INVALID_SOCKET;
inline void closeNativeSock(NativeSock s) noexcept {
  if (s != INVALID_SOCKET) ::closesocket(s);
}
inline void ensureWinsockInitialized() {
  static std::once_flag once;
  std::call_once(once, []() {
    WSADATA wsa{};
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
  });
}
#else
using NativeSock = int;
inline constexpr NativeSock kInvalidSock = -1;
inline void closeNativeSock(NativeSock s) noexcept {
  if (s >= 0) ::close(s);
}
inline void ensureWinsockInitialized() {}
#endif

inline void ensureLibssh2Initialized() {
  static std::once_flag once;
  std::call_once(once, []() {
    ensureWinsockInitialized();
    (void)libssh2_init(0);
  });
}

inline NativeSock createNonInheritableSocket(int af, int type, int proto) noexcept {
#ifdef _WIN32
  return ::WSASocketW(af, type, proto, nullptr, 0,
                      WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
  return ::socket(af, type | SOCK_CLOEXEC, proto);
#endif
}

inline bool setSocketNonBlocking(NativeSock s) noexcept {
#ifdef _WIN32
  u_long nb = 1;
  return ::ioctlsocket(s, FIONBIO, &nb) == 0;
#else
  const int flags = ::fcntl(s, F_GETFL, 0);
  return flags >= 0 && ::fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

inline bool waitOnSingleSocket(NativeSock sock,
                               LIBSSH2_SESSION* session,
                               int timeout_ms,
                               std::stop_token stop) {
  if (stop.stop_requested()) return false;
  short ev = POLLIN;
  if (session != nullptr) {
    const int dir = libssh2_session_block_directions(session);
    ev = 0;
    if ((dir & LIBSSH2_SESSION_BLOCK_INBOUND) != 0) ev |= POLLIN;
    if ((dir & LIBSSH2_SESSION_BLOCK_OUTBOUND) != 0) ev |= POLLOUT;
    if (ev == 0) ev = POLLIN;
  }
#ifdef _WIN32
  WSAPOLLFD pfd{};
  pfd.fd = sock;
  pfd.events = ev;
  const int rc = ::WSAPoll(&pfd, 1, timeout_ms);
  return rc >= 0 && (pfd.revents & (POLLERR | POLLNVAL)) == 0;
#else
  pollfd pfd{};
  pfd.fd = sock;
  pfd.events = ev;
  const int rc = ::poll(&pfd, 1, timeout_ms);
  if (rc < 0 && errno == EINTR) return true;
  return rc >= 0 && (pfd.revents & (POLLERR | POLLNVAL)) == 0;
#endif
}

inline Result<NativeSock> connectTcpSocketNonBlocking(const std::string& host,
                                                      uint16_t port,
                                                      int64_t timeout_ms,
                                                      std::stop_token stop) {
  ensureWinsockInitialized();
  auto resolved = net::resolveHost(host, port, false, timeout_ms, stop);
  if (!resolved || resolved->empty()) {
    if (!resolved && resolved.error().domain == ErrorDomain::Cancelled) {
      return Error::make(ErrorDomain::Cancelled, "SSH_CONNECT_CANCELLED", "SSH connect cancelled");
    }
    return Error::make(ErrorDomain::Network, "SSH_DNS_FAILED",
                       "Failed to resolve SSH host: " + host);
  }

  for (const auto& ep : resolved.value()) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "SSH_CONNECT_CANCELLED", "SSH connect cancelled");
    }
    const bool v6 = ep.is_ipv6;
    const std::string& ip = ep.ip;
    NativeSock s = createNonInheritableSocket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSock) continue;
    int nodelay = 1;
    (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    setSocketNonBlocking(s);

    sockaddr_storage ss{};
    socklen_t slen = 0;
    if (v6) {
      auto* a6 = reinterpret_cast<sockaddr_in6*>(&ss);
      a6->sin6_family = AF_INET6;
      a6->sin6_port = htons(port);
      if (::inet_pton(AF_INET6, ip.c_str(), &a6->sin6_addr) != 1) {
        closeNativeSock(s);
        continue;
      }
      slen = sizeof(sockaddr_in6);
    } else {
      auto* a4 = reinterpret_cast<sockaddr_in*>(&ss);
      a4->sin_family = AF_INET;
      a4->sin_port = htons(port);
      if (::inet_pton(AF_INET, ip.c_str(), &a4->sin_addr) != 1) {
        closeNativeSock(s);
        continue;
      }
      slen = sizeof(sockaddr_in);
    }

    const int crc = ::connect(s, reinterpret_cast<const sockaddr*>(&ss), slen);
    if (crc == 0) return s;
#ifdef _WIN32
    if (WSAGetLastError() != WSAEWOULDBLOCK) {
      closeNativeSock(s);
      continue;
    }
#else
    if (errno != EINPROGRESS) {
      closeNativeSock(s);
      continue;
    }
#endif

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    bool connected = false;
    while (std::chrono::steady_clock::now() < deadline) {
      if (stop.stop_requested()) {
        closeNativeSock(s);
        return Error::make(ErrorDomain::Cancelled, "SSH_CONNECT_CANCELLED", "SSH connect cancelled");
      }
#ifdef _WIN32
      WSAPOLLFD pfd{s, POLLOUT, 0};
      const int prc = ::WSAPoll(&pfd, 1, 100);
#else
      pollfd pfd{s, POLLOUT, 0};
      const int prc = ::poll(&pfd, 1, 100);
#endif
      if (prc > 0) {
        int so_err = 0;
        socklen_t opt_len = sizeof(so_err);
        if (::getsockopt(s, SOL_SOCKET, SO_ERROR,
                         reinterpret_cast<char*>(&so_err), &opt_len) == 0 &&
            so_err == 0) {
          connected = true;
        }
        break;
      }
    }
    if (connected) return s;
    closeNativeSock(s);
  }

  return Error::make(ErrorDomain::Network, "SSH_TCP_CONNECT_FAILED",
                     "Unable to connect TCP to " + host + ":" + std::to_string(port));
}

inline std::string lastLibssh2ErrorText(LIBSSH2_SESSION* session, std::string_view prefix) {
  char* msg = nullptr;
  int len = 0;
  libssh2_session_last_error(session, &msg, &len, 0);
  std::string out(prefix);
  if (msg != nullptr && len > 0) {
    out.append(": ").append(msg, static_cast<size_t>(len));
  }
  return out;
}

}  // namespace dsh::exec::ssh::detail
