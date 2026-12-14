#include "net/tls_socket.h"

#include <algorithm>
#include <cstring>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace dsh::net {

namespace {

#if defined(_WIN32)

using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;

void ensureWinsockInit() {
  struct Init {
    Init() {
      WSADATA wsa{};
      WSAStartup(MAKEWORD(2, 2), &wsa);
    }
  };
  static Init g_init;
}

void closeNativeSocket(NativeSocket s) noexcept {
  if (s != INVALID_SOCKET) ::closesocket(s);
}

bool waitSocketEvent(NativeSocket s, short events, int64_t timeout_ms, std::stop_token stop, bool& timed_out) {
  timed_out = false;
  int64_t rem = std::max<int64_t>(timeout_ms, 1);
  while (rem > 0) {
    if (stop.stop_requested()) return false;
    const int slice = static_cast<int>(std::min<int64_t>(rem, 100));
    WSAPOLLFD pfd{};
    pfd.fd = s;
    pfd.events = events;
    const int rc = ::WSAPoll(&pfd, 1, slice);
    if (rc > 0) return true;
    if (rc < 0) return false;
    rem -= slice;
  }
  timed_out = true;
  return false;
}

#else

using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;

void closeNativeSocket(NativeSocket s) noexcept {
  if (s >= 0) ::close(s);
}

bool waitSocketEvent(NativeSocket s, short events, int64_t timeout_ms, std::stop_token stop, bool& timed_out) {
  timed_out = false;
  int64_t rem = std::max<int64_t>(timeout_ms, 1);
  while (rem > 0) {
    if (stop.stop_requested()) return false;
    const int slice = static_cast<int>(std::min<int64_t>(rem, 100));
    pollfd pfd{};
    pfd.fd = s;
    pfd.events = events;
    const int rc = ::poll(&pfd, 1, slice);
    if (rc > 0) return true;
    if (rc < 0 && errno != EINTR) return false;
    rem -= slice;
  }
  timed_out = true;
  return false;
}

#endif

class RawTcpSocketStream final : public ISocketStream {
public:
  explicit RawTcpSocketStream(NativeSocket s) noexcept : sock_(s) {}
  ~RawTcpSocketStream() override { close(); }

  Result<size_t> readSome(std::span<char> buf, int64_t timeout_ms, std::stop_token stop) override {
    if (buf.empty()) return size_t{0};
    while (true) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "TCP read cancelled");
      }
#if defined(_WIN32)
      const int n = ::recv(sock_, buf.data(), static_cast<int>(buf.size()), 0);
      if (n >= 0) return static_cast<size_t>(n);
      const int err = ::WSAGetLastError();
      if (err != WSAEWOULDBLOCK) {
        return Error::make(ErrorDomain::Network, "READ_FAILED",
                           "TCP recv failed (wsa=" + std::to_string(err) + ")", true);
      }
#else
      const ssize_t n = ::recv(sock_, buf.data(), buf.size(), 0);
      if (n >= 0) return static_cast<size_t>(n);
      if (errno == EINTR) continue;
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        return Error::make(ErrorDomain::Network, "READ_FAILED",
                           "TCP recv failed (errno=" + std::to_string(errno) + ")", true);
      }
#endif
      bool timed_out = false;
      if (!waitSocketEvent(sock_, POLLIN, timeout_ms, stop, timed_out)) {
        if (stop.stop_requested()) {
          return Error::make(ErrorDomain::Cancelled, "ABORTED", "TCP read cancelled");
        }
        return Error::make(ErrorDomain::Network, timed_out ? "TIMEOUT" : "READ_FAILED",
                           timed_out ? "TCP read timed out" : "TCP poll failed", true);
      }
    }
  }

  Result<void> writeAll(std::string_view data, int64_t timeout_ms, std::stop_token stop) override {
    size_t sent = 0;
    while (sent < data.size()) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "TCP write cancelled");
      }
#if defined(_WIN32)
      const int chunk = static_cast<int>(std::min<size_t>(data.size() - sent, 1u << 20));
      const int n = ::send(sock_, data.data() + sent, chunk, 0);
      if (n > 0) {
        sent += static_cast<size_t>(n);
        continue;
      }
      const int err = ::WSAGetLastError();
      if (err != WSAEWOULDBLOCK) {
        return Error::make(ErrorDomain::Network, "SEND_FAILED",
                           "TCP send failed (wsa=" + std::to_string(err) + ")", true);
      }
#else
      const ssize_t n = ::send(sock_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
      if (n > 0) {
        sent += static_cast<size_t>(n);
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        return Error::make(ErrorDomain::Network, "SEND_FAILED",
                           "TCP send failed (errno=" + std::to_string(errno) + ")", true);
      }
#endif
      bool timed_out = false;
      if (!waitSocketEvent(sock_, POLLOUT, timeout_ms, stop, timed_out)) {
        if (stop.stop_requested()) {
          return Error::make(ErrorDomain::Cancelled, "ABORTED", "TCP write cancelled");
        }
        return Error::make(ErrorDomain::Network, timed_out ? "TIMEOUT" : "SEND_FAILED",
                           timed_out ? "TCP write timed out" : "TCP poll failed", true);
      }
    }
    return Result<void>::success();
  }

  void close() noexcept override {
    if (sock_ != kInvalidSock) {
      closeNativeSocket(sock_);
      sock_ = kInvalidSock;
    }
  }

private:
  NativeSocket sock_ = kInvalidSock;
};

}  // namespace

Result<std::unique_ptr<ISocketStream>> connectPinnedTcp(const TcpConnectSpec& spec, std::stop_token stop) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "ABORTED", "TCP connect cancelled before start");
  }
#if defined(_WIN32)
  ensureWinsockInit();
#endif

  const int family = spec.is_ipv6 ? AF_INET6 : AF_INET;
#if defined(_WIN32)
  NativeSocket sock = ::WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  if (sock == INVALID_SOCKET) {
    return Error::make(ErrorDomain::Network, "SOCKET_FAILED", "WSASocketW failed", true);
  }
  u_long nonblock = 1;
  ::ioctlsocket(sock, FIONBIO, &nonblock);
#else
  NativeSocket sock = ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (sock < 0) {
    return Error::make(ErrorDomain::Network, "SOCKET_FAILED", "socket() failed", true);
  }
#endif

  int nodelay = 1;
  (void)::setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

  sockaddr_storage addr{};
  socklen_t addr_len = 0;
  if (spec.is_ipv6) {
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&addr);
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(spec.connect_port);
    if (::inet_pton(AF_INET6, spec.connect_ip.c_str(), &sin6->sin6_addr) != 1) {
      closeNativeSocket(sock);
      return Error::make(ErrorDomain::Network, "INVALID_IP", "Malformed IPv6 connect literal");
    }
    addr_len = sizeof(sockaddr_in6);
  } else {
    auto* sin = reinterpret_cast<sockaddr_in*>(&addr);
    sin->sin_family = AF_INET;
    sin->sin_port = htons(spec.connect_port);
    if (::inet_pton(AF_INET, spec.connect_ip.c_str(), &sin->sin_addr) != 1) {
      closeNativeSocket(sock);
      return Error::make(ErrorDomain::Network, "INVALID_IP", "Malformed IPv4 connect literal");
    }
    addr_len = sizeof(sockaddr_in);
  }

  const int rc = ::connect(sock, reinterpret_cast<const sockaddr*>(&addr), addr_len);
  if (rc != 0) {
#if defined(_WIN32)
    const int err = ::WSAGetLastError();
    const bool in_prog = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
    const bool in_prog = (errno == EINPROGRESS);
#endif
    if (!in_prog) {
      closeNativeSocket(sock);
      return Error::make(ErrorDomain::Network, "CONNECT_FAILED", "TCP connect refused", true);
    }

    bool timed_out = false;
    if (!waitSocketEvent(sock, POLLOUT, spec.timeout_ms, stop, timed_out)) {
      closeNativeSocket(sock);
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "TCP connect cancelled");
      }
      return Error::make(ErrorDomain::Network, timed_out ? "TIMEOUT" : "CONNECT_FAILED",
                         timed_out ? "TCP connect timed out" : "TCP connect poll failed", true);
    }

    int so_err = 0;
    socklen_t len = sizeof(so_err);
    if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) != 0 || so_err != 0) {
      closeNativeSocket(sock);
      return Error::make(ErrorDomain::Network, "CONNECT_FAILED",
                         "TCP connect failed (so_error=" + std::to_string(so_err) + ")", true);
    }
  }

  return std::unique_ptr<ISocketStream>(std::make_unique<RawTcpSocketStream>(sock));
}

}  // namespace dsh::net
