#include "account/loopback_callback.h"

#include "base/crypto.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace dsh::account {

namespace {

#if defined(_WIN32)
constexpr uintptr_t kInvalidSock = static_cast<uintptr_t>(INVALID_SOCKET);
void closeSock(uintptr_t& s) noexcept {
  if (s != kInvalidSock) {
    ::closesocket(static_cast<SOCKET>(s));
    s = kInvalidSock;
  }
}
int recvBytes(uintptr_t s, char* buf, int len) noexcept {
  return ::recv(static_cast<SOCKET>(s), buf, len, 0);
}
void sendAll(uintptr_t s, std::string_view data) noexcept {
  size_t sent = 0;
  while (sent < data.size()) {
    const int n = ::send(static_cast<SOCKET>(s),
                         data.data() + sent,
                         static_cast<int>(data.size() - sent),
                         0);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
}
void setRecvTimeoutMs(uintptr_t s, int ms) noexcept {
  const DWORD tv = static_cast<DWORD>(ms);
  ::setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&tv), sizeof(tv));
}
#else
constexpr uintptr_t kInvalidSock = ~uintptr_t{0};
void closeSock(uintptr_t& s) noexcept {
  if (s != kInvalidSock) {
    ::close(static_cast<int>(s));
    s = kInvalidSock;
  }
}
int recvBytes(uintptr_t s, char* buf, int len) noexcept {
  return static_cast<int>(::recv(static_cast<int>(s), buf, static_cast<size_t>(len), 0));
}
void sendAll(uintptr_t s, std::string_view data) noexcept {
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(static_cast<int>(s), data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
}
void setRecvTimeoutMs(uintptr_t s, int ms) noexcept {
  struct timeval tv{};
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  ::setsockopt(static_cast<int>(s), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}
#endif

int hexDigitVal(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string urlDecodeQueryPart(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '+') {
      out.push_back(' ');
    } else if (in[i] == '%' && i + 2 < in.size()) {
      const int hi = hexDigitVal(in[i + 1]);
      const int lo = hexDigitVal(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
      } else {
        out.push_back(in[i]);
      }
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
  return std::string(s.substr(b, e - b));
}

bool asciiEqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

std::string_view httpReasonPhrase(int status_code) noexcept {
  switch (status_code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 302: return "Found";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 410: return "Gone";
    case 500: return "Internal Server Error";
    default:  return (status_code >= 200 && status_code < 300) ? "OK" : "Error";
  }
}

std::string escapeHtml(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 16);
  for (char c : text) {
    switch (c) {
      case '&':  out += "&amp;"; break;
      case '<':  out += "&lt;"; break;
      case '>':  out += "&gt;"; break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default:   out.push_back(c); break;
    }
  }
  return out;
}

void sendSimpleStatus(uintptr_t sock, int code, std::string_view reason) noexcept {
  const std::string resp =
      "HTTP/1.1 " + std::to_string(code) + " " + std::string(reason) +
      "\r\nCache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  sendAll(sock, resp);
}

void sendHtmlResponse(uintptr_t sock, int status_code, std::string_view html) noexcept {
  try {
    std::string resp;
    resp.reserve(256 + html.size());
    resp += "HTTP/1.1 ";
    resp += std::to_string(status_code);
    resp.push_back(' ');
    resp.append(httpReasonPhrase(status_code));
    resp += "\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Cache-Control: no-store\r\n"
            "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'\r\n"
            "X-Content-Type-Options: nosniff\r\n"
            "Content-Length: ";
    resp += std::to_string(html.size());
    resp += "\r\nConnection: close\r\n\r\n";
    resp.append(html);
    sendAll(sock, resp);
  } catch (...) {
  }
}

std::string buildExpiredCallbackHtml() {
  return buildOAuthCallbackHtml(
      false,
      "授权链接已过期或已使用。请回到 DSH 重新发起授权。",
      "This authorization callback has expired or was already used. Return to DSH to try again.");
}

// 等待监听套接字可读（timeout_ms == 0 为非阻塞探查），返回 >0 表示有待接受连接
int waitListenReadable(uintptr_t listen_sock, int64_t timeout_ms) noexcept {
  const int64_t wait_ms = std::clamp<int64_t>(timeout_ms, 0, 60'000);
#if defined(_WIN32)
  fd_set rfds;
  FD_ZERO(&rfds);
  const SOCKET ls = static_cast<SOCKET>(listen_sock);
  if (ls == INVALID_SOCKET) return -1;
  FD_SET(ls, &rfds);
  timeval tv{};
  tv.tv_sec = static_cast<long>(wait_ms / 1000);
  tv.tv_usec = static_cast<long>((wait_ms % 1000) * 1000);
  return ::select(0, &rfds, nullptr, nullptr, &tv);
#else
  const int ls = static_cast<int>(listen_sock);
  if (ls < 0) return -1;
  struct pollfd pfd{};
  pfd.fd = ls;
  pfd.events = POLLIN;
  return ::poll(&pfd, 1, static_cast<int>(wait_ms));
#endif
}

std::string readHttpRequestHeaders(uintptr_t client, std::stop_token stop) {
  setRecvTimeoutMs(client, 1000);
  const auto hdr_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  std::string req_buf;
  req_buf.reserve(2048);
  char chunk[1024];
  while (req_buf.size() < 8192 && req_buf.find("\r\n\r\n") == std::string::npos &&
         !stop.stop_requested() && std::chrono::steady_clock::now() < hdr_deadline) {
    const int n = recvBytes(client, chunk, sizeof(chunk));
    if (n <= 0) break;
    req_buf.append(chunk, static_cast<size_t>(n));
  }
  return req_buf;
}

bool isValidOAuthRequestParams(const LoopbackCallbackServer::ParsedCallbackRequest& req,
                               std::string_view expected_state,
                               bool allow_oauth_error) noexcept {
  if (req.method != "GET") return false;
  if (req.hasDuplicateOAuthParams()) return false;
  if (req.state_count != 1) return false;
  if (expected_state.empty() || !crypto::constantTimeEquals(req.state, expected_state)) {
    return false;
  }
  const bool valid_code = (req.code_count == 1 && req.error_count == 0 && !req.code.empty());
  if (!allow_oauth_error) return valid_code;
  const bool valid_error = (req.error_count == 1 && req.code_count == 0 && !req.error.empty());
  return valid_code || valid_error;
}

}  // namespace

std::string buildOAuthCallbackHtml(bool success,
                                   std::string_view detail_zh,
                                   std::string_view detail_en) {
  const std::string_view zh =
      detail_zh.empty()
          ? (success ? std::string_view("已收到授权。可以关闭此页，回到 DSH 查看连接结果。")
                     : std::string_view("授权未完成。请回到 DSH 重试。"))
          : detail_zh;
  const std::string_view en =
      detail_en.empty()
          ? (success ? std::string_view("Authorization received. You can close this page and check the connection in DSH.")
                     : std::string_view("Authorization was not completed. Return to DSH to try again."))
          : detail_en;

  std::string html;
  html.reserve(640 + zh.size() + en.size());
  html += "<!doctype html><html><head><meta charset=\"utf-8\">"
          "<meta name=\"viewport\" content=\"width=device-width\"><title>DSH</title>"
          "<style>"
          "body{font:15px/1.6 system-ui,-apple-system,sans-serif;max-width:32em;margin:20vh auto;"
          "padding:0 1em;color:#1f2328;background:#fff}"
          "@media (prefers-color-scheme:dark){body{color:#e6edf3;background:#0d1117}}"
          ".st{font-size:17px;font-weight:600;margin:0 0 12px}"
          ".ok{color:#1a7f37}.err{color:#cf222e}"
          "@media (prefers-color-scheme:dark){.ok{color:#3fb950}.err{color:#f85149}}"
          "p{margin:0 0 10px}"
          "</style></head><body>";
  if (success) {
    html += "<p class=\"st ok\">授权成功 / Authorization Received</p>";
  } else {
    html += "<p class=\"st err\">授权未完成 / Authorization Incomplete</p>";
  }
  html += "<p>";
  html += escapeHtml(zh);
  html += "</p><p>";
  html += escapeHtml(en);
  html += "</p></body></html>";
  return html;
}

LoopbackCallbackServer::LoopbackCallbackServer()
    : listen_sock_(kInvalidSock), pending_client_sock_(kInvalidSock) {}

LoopbackCallbackServer::~LoopbackCallbackServer() {
  close();
#if defined(_WIN32)
  if (wsa_initialized_) {
    ::WSACleanup();
    wsa_initialized_ = false;
  }
#endif
}

Result<void> LoopbackCallbackServer::start(std::string_view callback_path, uint16_t preferred_port) {
  close();
  if (callback_path.empty()) {
    callback_path_ = "/oauth/callback";
  } else if (callback_path.front() == '/') {
    callback_path_ = std::string(callback_path);
  } else {
    callback_path_ = "/" + std::string(callback_path);
  }
#if defined(_WIN32)
  if (!wsa_initialized_) {
    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
      return Error::make(ErrorDomain::Network, "WSA_INIT_FAILED", "Failed to initialize Winsock2");
    }
    wsa_initialized_ = true;
  }
#endif

  // 尝试绑定指定端口（0=随机临时端口）。指定端口让 MCP OAuth 的 redirect_uri 跨会话稳定，
  // 从而 client_key 稳定、复用已动态注册的客户端；占用时再退回临时端口。
  auto tryBind = [&](uint16_t wanted) -> bool {
#if defined(_WIN32)
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    listen_sock_ = static_cast<uintptr_t>(s);
#else
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    listen_sock_ = static_cast<uintptr_t>(s);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 严格仅监听 127.0.0.1
    addr.sin_port = htons(wanted);
#if defined(_WIN32)
    // Windows 启用 SO_EXCLUSIVEADDRUSE 防止本地端口劫持
    const BOOL excl = TRUE;
    ::setsockopt(static_cast<SOCKET>(listen_sock_), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&excl), sizeof(excl));
    if (::bind(static_cast<SOCKET>(listen_sock_), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(static_cast<SOCKET>(listen_sock_), 4) != 0) {
      close();
      return false;
    }
    sockaddr_in bound{};
    int bound_len = sizeof(bound);
    if (::getsockname(static_cast<SOCKET>(listen_sock_), reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
      close();
      return false;
    }
#else
    if (::bind(static_cast<int>(listen_sock_), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(static_cast<int>(listen_sock_), 4) != 0) {
      close();
      return false;
    }
    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(static_cast<int>(listen_sock_), reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
      close();
      return false;
    }
#endif
    port_ = ntohs(bound.sin_port);
    return true;
  };

  if (preferred_port != 0 && tryBind(preferred_port)) return Result<void>::success();
  if (tryBind(0)) return Result<void>::success();
  return Error::make(ErrorDomain::Network, "LOOPBACK_BIND_FAILED", "Failed to bind 127.0.0.1 loopback port");
}

std::string LoopbackCallbackServer::origin() const {
  return "http://127.0.0.1:" + std::to_string(port_);
}

std::string LoopbackCallbackServer::redirectUri() const {
  return origin() + callback_path_;
}

std::optional<LoopbackCallbackServer::ParsedCallbackRequest>
LoopbackCallbackServer::parseHttpCallbackRequest(std::string_view raw_http) {
  const size_t line_end = raw_http.find("\r\n");
  if (line_end == std::string_view::npos) return std::nullopt;
  const std::string_view req_line = raw_http.substr(0, line_end);

  const size_t sp1 = req_line.find(' ');
  if (sp1 == std::string_view::npos || sp1 == 0) return std::nullopt;
  const size_t sp2 = req_line.find(' ', sp1 + 1);
  if (sp2 == std::string_view::npos) return std::nullopt;
  const std::string_view version = req_line.substr(sp2 + 1);
  if (!version.starts_with("HTTP/") || version.find(' ') != std::string_view::npos) {
    return std::nullopt;
  }

  ParsedCallbackRequest out;
  out.method = std::string(req_line.substr(0, sp1));
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  if (target.empty() || target.front() != '/') return std::nullopt;

  const size_t qpos = target.find('?');
  out.pathname = std::string(qpos == std::string_view::npos ? target : target.substr(0, qpos));
  if (qpos != std::string_view::npos) {
    std::string_view query = target.substr(qpos + 1);
    const size_t hash = query.find('#');
    if (hash != std::string_view::npos) query = query.substr(0, hash);

    size_t p = 0;
    while (p <= query.size()) {
      size_t amp = query.find('&', p);
      if (amp == std::string_view::npos) amp = query.size();
      const std::string_view pair = query.substr(p, amp - p);
      p = amp + 1;
      if (pair.empty()) continue;
      const size_t eq = pair.find('=');
      const std::string k = urlDecodeQueryPart(eq == std::string_view::npos ? pair : pair.substr(0, eq));
      const std::string v = eq == std::string_view::npos ? std::string{} : urlDecodeQueryPart(pair.substr(eq + 1));
      if (k == "code") {
        ++out.code_count;
        out.code = v;
      } else if (k == "state") {
        ++out.state_count;
        out.state = v;
      } else if (k == "error") {
        ++out.error_count;
        out.error = v;
      } else if (k == "error_description") {
        ++out.error_description_count;
        out.error_description = v;
      } else if (k == "iss") {
        ++out.iss_count;
        out.iss = v;
      }
      if (amp == query.size()) break;
    }
  }

  bool seen_host = false;
  size_t hpos = line_end + 2;
  while (hpos < raw_http.size()) {
    const size_t hend = raw_http.find("\r\n", hpos);
    if (hend == std::string_view::npos || hend == hpos) break;
    const std::string_view hline = raw_http.substr(hpos, hend - hpos);
    hpos = hend + 2;
    const size_t colon = hline.find(':');
    if (colon != std::string_view::npos) {
      const std::string_view name = hline.substr(0, colon);
      if (asciiEqualsIgnoreCase(name, "host")) {
        // RFC 9112 §3.2 拒绝重复 Host 头，防止主机头走私
        if (seen_host) return std::nullopt;
        seen_host = true;
        out.host = trimAscii(hline.substr(colon + 1));
      }
    }
  }
  return out;
}

Result<std::string> LoopbackCallbackServer::waitForCode(std::string_view expected_state,
                                                        int64_t timeout_ms,
                                                        std::stop_token stop) {
  auto payload = waitForCallbackImpl(expected_state, timeout_ms, stop, /*allow_oauth_error=*/false, {}, false);
  if (!payload) return payload.error();
  return std::move(payload.value().code);
}

Result<OAuthCallbackPayload> LoopbackCallbackServer::waitForCallback(std::string_view expected_state,
                                                                     int64_t timeout_ms,
                                                                     std::stop_token stop,
                                                                     std::string_view expected_issuer,
                                                                     bool iss_supported) {
  return waitForCallbackImpl(expected_state, timeout_ms, stop, /*allow_oauth_error=*/true,
                             expected_issuer, iss_supported);
}

Result<OAuthCallbackPayload> LoopbackCallbackServer::waitForCallbackImpl(std::string_view expected_state,
                                                                         int64_t timeout_ms,
                                                                         std::stop_token stop,
                                                                         bool allow_oauth_error,
                                                                         std::string_view expected_issuer,
                                                                         bool iss_supported) {
  if (listen_sock_ == kInvalidSock) {
    return Error::make(ErrorDomain::Network, "NOT_LISTENING", "Loopback callback server is not started");
  }
  if (consumed_ || expired_) {
    (void)rejectLateCallbackWithGone(0);
    return Error::make(ErrorDomain::Credential,
                       consumed_ ? "CALLBACK_ALREADY_CONSUMED" : "AUTH_EXPIRED",
                       consumed_ ? "OAuth callback has already been consumed"
                                 : "Sign-in attempt expired waiting for browser");
  }

  last_expected_state_ = std::string(expected_state);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  const std::string expected_host = "127.0.0.1:" + std::to_string(port_);

  while (true) {
    if (stop.stop_requested()) {
      expired_ = true;
      (void)rejectLateCallbackWithGone(0);
      return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Sign-in cancelled");
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      expired_ = true;
      (void)rejectLateCallbackWithGone(0);
      return Error::make(ErrorDomain::Credential, "AUTH_EXPIRED", "Sign-in attempt expired waiting for browser");
    }

    const auto rem_ms = std::min<int64_t>(
        100, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    const int ready = waitListenReadable(listen_sock_, std::max<int64_t>(10, rem_ms));
    if (ready < 0) {
      return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Loopback socket closed");
    }
    if (ready == 0) continue;

#if defined(_WIN32)
    SOCKET cs = ::accept(static_cast<SOCKET>(listen_sock_), nullptr, nullptr);
    if (cs == INVALID_SOCKET) continue;
    uintptr_t client = static_cast<uintptr_t>(cs);
#else
    const int cs = ::accept(static_cast<int>(listen_sock_), nullptr, nullptr);
    if (cs < 0) continue;
    uintptr_t client = static_cast<uintptr_t>(cs);
#endif

    const std::string req_buf = readHttpRequestHeaders(client, stop);
    const auto parsed = parseHttpCallbackRequest(req_buf);
    if (!parsed.has_value()) {
      sendHtmlResponse(client, 400, buildOAuthCallbackHtml(false));
      closeSock(client);
      continue;
    }

    // 非目标回调路径（例如浏览器预取 /favicon.ico）返回 404 并继续等待真实回调
    const bool host_ok = parsed->host == expected_host ||
                         (!host_alias_.empty() && parsed->host == host_alias_ + ":" + std::to_string(port_));
    if (!host_ok || parsed->pathname != callback_path_) {
      sendSimpleStatus(client, 404, "Not Found");
      closeSock(client);
      continue;
    }

    // 严格校验 GET、无重复关键参数、恒定时间 state 与 code/error 互斥
    if (!isValidOAuthRequestParams(*parsed, expected_state, allow_oauth_error)) {
      sendHtmlResponse(client, 400, buildOAuthCallbackHtml(false));
      closeSock(client);
      continue;
    }

    // 消费回调前前置校验 RFC 9207 iss：失配返回 HTTP 400 并继续等待真实回调，防止伪造请求中止会话
    if (!expected_issuer.empty()) {
      const bool iss_ok = iss_supported
                              ? (parsed->iss_count == 1 && parsed->iss == expected_issuer)
                              : (parsed->iss_count == 0 || parsed->iss == expected_issuer);
      if (!iss_ok) {
        sendHtmlResponse(client, 400, buildOAuthCallbackHtml(false));
        closeSock(client);
        continue;
      }
    }

    // 若读取请求头期间会话已超时或被取消，返回 HTTP 410 Gone 而非消费该回调
    if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline || consumed_ || expired_) {
      expired_ = true;
      sendHtmlResponse(client, 410, buildExpiredCallbackHtml());
      closeSock(client);
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Sign-in cancelled");
      }
      return Error::make(ErrorDomain::Credential, "AUTH_EXPIRED", "Sign-in attempt expired waiting for browser");
    }

    consumed_ = true;
    closeSock(pending_client_sock_);
    pending_client_sock_ = client;

    OAuthCallbackPayload payload;
    payload.code = parsed->code;
    payload.error = parsed->error;
    payload.error_description = parsed->error_description;
    if (parsed->iss_count == 1) {
      payload.iss = parsed->iss;
    }
    return payload;
  }
}

bool LoopbackCallbackServer::rejectLateCallbackWithGone(int64_t max_wait_ms) noexcept {
  if (listen_sock_ == kInvalidSock) return false;
  const std::string expected_host = "127.0.0.1:" + std::to_string(port_);
  bool handled_any = false;
  int64_t cur_wait_ms = std::max<int64_t>(0, max_wait_ms);

  // 最多连续排空 16 个滞后连接，避免异常客户端洪水阻塞
  for (int i = 0; i < 16; ++i) {
    const int ready = waitListenReadable(listen_sock_, cur_wait_ms);
    if (ready <= 0) break;
    cur_wait_ms = 0;

#if defined(_WIN32)
    SOCKET cs = ::accept(static_cast<SOCKET>(listen_sock_), nullptr, nullptr);
    if (cs == INVALID_SOCKET) break;
    uintptr_t client = static_cast<uintptr_t>(cs);
#else
    const int cs = ::accept(static_cast<int>(listen_sock_), nullptr, nullptr);
    if (cs < 0) break;
    uintptr_t client = static_cast<uintptr_t>(cs);
#endif
    handled_any = true;
    const std::string req_buf = readHttpRequestHeaders(client, {});
    const auto parsed = parseHttpCallbackRequest(req_buf);
    if (!parsed.has_value()) {
      sendHtmlResponse(client, 400, buildOAuthCallbackHtml(false));
    } else if ((parsed->host != expected_host &&
                (host_alias_.empty() || parsed->host != host_alias_ + ":" + std::to_string(port_))) ||
               parsed->pathname != callback_path_) {
      sendSimpleStatus(client, 404, "Not Found");
    } else if (!isValidOAuthRequestParams(*parsed, last_expected_state_, /*allow_oauth_error=*/true)) {
      sendHtmlResponse(client, 400, buildOAuthCallbackHtml(false));
    } else {
      sendHtmlResponse(client, 410, buildExpiredCallbackHtml());
    }
    closeSock(client);
  }
  return handled_any;
}

void LoopbackCallbackServer::respondRedirect(std::string_view location_url) noexcept {
  if (pending_client_sock_ == kInvalidSock) return;
  // 过滤潜在换行防止响应头注入
  std::string safe_loc;
  safe_loc.reserve(location_url.size());
  for (char c : location_url) {
    if (c != '\r' && c != '\n') safe_loc.push_back(c);
  }
  const std::string resp =
      "HTTP/1.1 302 Found\r\n"
      "Location: " + safe_loc + "\r\n"
      "Cache-Control: no-store\r\n"
      "Content-Length: 0\r\n"
      "Connection: close\r\n\r\n";
  sendAll(pending_client_sock_, resp);
  closeSock(pending_client_sock_);
}

void LoopbackCallbackServer::respondNoContent() noexcept {
  if (pending_client_sock_ == kInvalidSock) return;
  sendSimpleStatus(pending_client_sock_, 204, "No Content");
  closeSock(pending_client_sock_);
}

void LoopbackCallbackServer::respondHtml(int status_code, std::string_view html) noexcept {
  if (pending_client_sock_ == kInvalidSock) return;
  sendHtmlResponse(pending_client_sock_, status_code, html);
  closeSock(pending_client_sock_);
}

void LoopbackCallbackServer::close() noexcept {
  closeSock(pending_client_sock_);
  closeSock(listen_sock_);
  port_ = 0;
  consumed_ = false;
  expired_ = false;
  host_alias_.clear();  // 别名只属于这次监听，close 后不得沿用到下一个回调服务器
  if (!last_expected_state_.empty()) {
    crypto::secureWipeMemory(last_expected_state_.data(), last_expected_state_.size());
    last_expected_state_.clear();
  }
}

}  // namespace dsh::account
