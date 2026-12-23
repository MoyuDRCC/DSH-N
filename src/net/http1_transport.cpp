#include "net/http_transport.h"

#include "net/proxy_policy.h"
#include "net/tls_socket.h"
#include "net/url.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <zlib.h>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#endif

namespace dsh::net {

namespace {

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string_view trimHttpWs(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

// 同名的全部响应头值（重复头按出现顺序，不只看第一条）
std::vector<std::string> headerValues(const HttpResponseMeta& meta, std::string_view lower_name) {
  std::vector<std::string> out;
  for (const auto& [k, v] : meta.headers) {
    if (k == lower_name) out.push_back(v);
  }
  return out;
}

// 逗号分隔的头部列表（Transfer-Encoding / Content-Length 可合写）→ 小写去空项
std::vector<std::string> splitHeaderList(std::string_view v) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= v.size()) {
    const size_t comma = v.find(',', pos);
    const size_t end = (comma == std::string_view::npos) ? v.size() : comma;
    std::string item = toLowerAscii(trimHttpWs(v.substr(pos, end - pos)));
    if (!item.empty()) out.push_back(std::move(item));
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return out;
}

// RFC 3986 §5.2.4 点段规范化（输入以 '/' 开头的路径）
std::string normalizeDotSegments(std::string_view path) {
  std::vector<std::string_view> segs;
  bool trailing_slash = false;
  size_t i = (!path.empty() && path.front() == '/') ? 1 : 0;
  while (i <= path.size()) {
    size_t j = path.find('/', i);
    if (j == std::string_view::npos) j = path.size();
    const std::string_view seg = path.substr(i, j - i);
    if (seg == "." || seg == "..") {
      if (seg == ".." && !segs.empty()) segs.pop_back();
      trailing_slash = true;
    } else if (!seg.empty()) {
      segs.push_back(seg);
      trailing_slash = false;
    }
    if (j == path.size()) break;
    i = j + 1;
    if (i == path.size()) trailing_slash = true;
  }
  std::string out = "/";
  for (size_t k = 0; k < segs.size(); ++k) {
    if (k) out.push_back('/');
    out.append(segs[k]);
  }
  if (trailing_slash && out.size() > 1) out.push_back('/');
  return out;
}

std::string formatHostHeader(const ParsedUrl& u) {
  const bool need_brackets = (u.host.find(':') != std::string::npos);
  std::string h = need_brackets ? ("[" + u.host + "]") : u.host;
  const uint16_t def_port = u.is_https ? 443 : 80;
  if (u.port != def_port) {
    h.push_back(':');
    h.append(std::to_string(u.port));
  }
  return h;
}

std::string resolveRedirectTargetUrl(const ParsedUrl& base, std::string_view raw_loc) {
  std::string_view loc = trimHttpWs(raw_loc);
  while (!loc.empty() && (loc.back() == '\r' || loc.back() == '\n')) loc.remove_suffix(1);
  if (loc.empty()) return {};
  const std::string low_prefix = toLowerAscii(loc.substr(0, std::min<size_t>(loc.size(), 8)));
  if (low_prefix.starts_with("http://") || low_prefix.starts_with("https://")) {
    return std::string(loc);
  }
  const std::string origin = base.scheme + "://" + formatHostHeader(base);
  if (loc.starts_with("//")) return base.scheme + ":" + std::string(loc);
  if (loc.front() == '?') {
    // 仅查询串：沿用基路径（不带原 query）
    std::string path = base.path_and_query;
    const size_t qpos = path.find('?');
    if (qpos != std::string::npos) path.resize(qpos);
    return origin + path + std::string(loc);
  }
  if (loc.front() == '#') return origin + base.path_and_query + std::string(loc);
  const size_t qf = loc.find_first_of("?#");
  const std::string_view loc_path = loc.substr(0, qf);
  const std::string suffix = (qf == std::string_view::npos) ? std::string() : std::string(loc.substr(qf));
  if (!loc.empty() && loc.front() == '/') {
    return origin + normalizeDotSegments(loc_path) + suffix;
  }

  std::string dir = base.path_and_query;
  const size_t q = dir.find('?');
  if (q != std::string::npos) dir.resize(q);
  const size_t slash = dir.rfind('/');
  if (slash != std::string::npos) dir.resize(slash + 1);
  else dir = "/";
  return origin + normalizeDotSegments(dir + std::string(loc_path)) + suffix;
}

// 校验 SSRF 内网域名特征（拒绝单标签内网名、.localhost 与 .local）
bool isInternalHostname(std::string_view host) {
  std::string h = toLowerAscii(host);
  if (!h.empty() && h.back() == '.') h.pop_back();
  if (h.empty()) return true;
  if (h == "localhost" || h.ends_with(".localhost") || h.ends_with(".local")) return true;
  // 非 IPv4/IPv6 字面量且不含点号的单标签内网主机名（如 "intranet" / "metadata"）一律拦截
  if (h.find('.') == std::string::npos && h.find(':') == std::string::npos) return true;
  return false;
}

bool isSensitiveRedirectHeader(std::string_view lower_name) {
  return lower_name == "authorization" ||
         lower_name == "proxy-authorization" ||
         lower_name == "cookie" ||
         lower_name == "x-api-key" ||
         lower_name == "x-ds-authorization" ||
         lower_name == "x-dsh-auth-token";
}

// 解析 HTTP/1.x 状态行与响应头块（输入不含末尾 \r\n\r\n）
Result<HttpResponseMeta> parseResponseHeaderBlock(std::string_view hdr_block) {
  const size_t first_eol = hdr_block.find("\r\n");
  const std::string_view status_line =
      (first_eol == std::string_view::npos) ? hdr_block : hdr_block.substr(0, first_eol);
  const size_t sp = status_line.find(' ');
  if (sp == std::string_view::npos || sp + 4 > status_line.size() || !status_line.starts_with("HTTP/")) {
    return Error::make(ErrorDomain::Network, "MALFORMED_HTTP_STATUS", "Invalid HTTP status line", true);
  }
  int code = 0;
  for (size_t i = sp + 1; i < sp + 4; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(status_line[i]))) {
      return Error::make(ErrorDomain::Network, "MALFORMED_HTTP_STATUS", "Non-numeric HTTP status code", true);
    }
    code = code * 10 + (status_line[i] - '0');
  }

  HttpResponseMeta meta;
  meta.status_code = code;

  if (first_eol != std::string_view::npos) {
    size_t pos = first_eol + 2;
    while (pos < hdr_block.size()) {
      const size_t next = hdr_block.find("\r\n", pos);
      const std::string_view line =
          (next == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, next - pos);
      const size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        meta.headers.emplace_back(toLowerAscii(trimHttpWs(line.substr(0, colon))),
                                  std::string(trimHttpWs(line.substr(colon + 1))));
      }
      if (next == std::string_view::npos) break;
      pos = next + 2;
    }
  }
  return meta;
}

// RFC 9112 §7.1 流式 Transfer-Encoding: chunked 有限状态解码器
class ChunkedBodyDecoder {
public:
  enum class Status : uint8_t { NeedMore, Done, AbortedBySink, Malformed };

  Status feed(std::string_view data, const ByteSink& sink) {
    size_t i = 0;
    while (i < data.size()) {
      switch (state_) {
        case State::ReadSizeLine: {
          const size_t nl = data.find('\n', i);
          if (nl == std::string_view::npos) {
            line_buf_.append(data.substr(i));
            if (line_buf_.size() > 1024) return Status::Malformed;
            return Status::NeedMore;
          }
          line_buf_.append(data.substr(i, nl - i + 1));
          i = nl + 1;
          if (line_buf_.size() < 2 || line_buf_[line_buf_.size() - 2] != '\r') {
            return Status::Malformed;
          }
          std::string_view sz_view(line_buf_.data(), line_buf_.size() - 2);
          const size_t semi = sz_view.find(';');
          if (semi != std::string_view::npos) sz_view = sz_view.substr(0, semi);
          sz_view = trimHttpWs(sz_view);
          if (sz_view.empty()) return Status::Malformed;

          uint64_t chunk_len = 0;
          for (char c : sz_view) {
            uint64_t v = 0;
            if (c >= '0' && c <= '9') v = static_cast<uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v = static_cast<uint64_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v = static_cast<uint64_t>(c - 'A' + 10);
            else return Status::Malformed;
            if (chunk_len > (UINT64_MAX >> 4)) return Status::Malformed;
            chunk_len = (chunk_len << 4) | v;
          }
          line_buf_.clear();
          remaining_ = chunk_len;
          state_ = (chunk_len == 0) ? State::ReadTrailers : State::ReadChunkData;
          break;
        }
        case State::ReadChunkData: {
          const size_t take = static_cast<size_t>(std::min<uint64_t>(remaining_, data.size() - i));
          if (take > 0 && sink) {
            if (!sink(data.substr(i, take))) return Status::AbortedBySink;
          }
          i += take;
          remaining_ -= take;
          if (remaining_ == 0) state_ = State::ReadChunkCr;
          break;
        }
        case State::ReadChunkCr: {
          if (data[i++] != '\r') return Status::Malformed;
          state_ = State::ReadChunkLf;
          break;
        }
        case State::ReadChunkLf: {
          if (data[i++] != '\n') return Status::Malformed;
          state_ = State::ReadSizeLine;
          break;
        }
        case State::ReadTrailers: {
          const size_t nl = data.find('\n', i);
          if (nl == std::string_view::npos) {
            const size_t n = data.size() - i;
            if (trailer_bytes_ + n > 65536) return Status::Malformed;
            trailer_bytes_ += n;
            line_buf_.append(data.substr(i));
            if (line_buf_.size() > 16384) return Status::Malformed;
            return Status::NeedMore;
          }
          const size_t n = nl - i + 1;
          if (trailer_bytes_ + n > 65536) return Status::Malformed;
          trailer_bytes_ += n;
          line_buf_.append(data.substr(i, n));
          i = nl + 1;
          if (line_buf_ == "\r\n") {
            state_ = State::Finished;
            return Status::Done;
          }
          line_buf_.clear();
          break;
        }
        case State::Finished:
          return Status::Done;
      }
    }
    return Status::NeedMore;
  }

private:
  enum class State : uint8_t { ReadSizeLine, ReadChunkData, ReadChunkCr, ReadChunkLf, ReadTrailers, Finished };
  State state_ = State::ReadSizeLine;
  uint64_t remaining_ = 0;
  size_t trailer_bytes_ = 0;
  std::string line_buf_;
};

// 单次 HTTP 请求的总超时预算控制（total_timeout_ms <= 0 时不启用总超时）
struct RequestBudget {
  bool enabled = false;
  std::chrono::steady_clock::time_point deadline{};

  static RequestBudget start(int64_t total_timeout_ms) noexcept {
    RequestBudget b;
    if (total_timeout_ms > 0) {
      b.enabled = true;
      b.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(total_timeout_ms);
    }
    return b;
  }

  // 将本次单步等待超时钳制为 min(cap_ms, remaining_ms)，若总预算已耗尽立即返回 TIMEOUT
  Result<int64_t> clampTimeout(int64_t cap_ms) const {
    if (!enabled) return cap_ms;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return Error::make(ErrorDomain::Network, "TIMEOUT",
                         "HTTP request exceeded total timeout budget", true);
    }
    const int64_t rem_ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
    return std::min(cap_ms, rem_ms);
  }
};

// 按 Happy Eyeballs 顺序依次尝试连接已解析的端点列表
Result<std::unique_ptr<ISocketStream>> dialResolvedEndpoints(
    const std::vector<ResolvedEndpoint>& endpoints,
    uint16_t port,
    int64_t connect_timeout_ms,
    const RequestBudget& budget,
    std::stop_token stop) {
  Error last_err = Error::make(ErrorDomain::Network, "CONNECT_FAILED", "No reachable endpoint", true);
  for (const auto& ep : endpoints) {
    auto step_ms = budget.clampTimeout(connect_timeout_ms);
    if (!step_ms) return step_ms.error();
    auto s = connectPinnedTcp({ep.ip, ep.is_ipv6, port, step_ms.value()}, stop);
    if (s) return std::move(s.value());
    last_err = s.error();
    if (last_err.domain == ErrorDomain::Cancelled) return last_err;
  }
  return last_err;
}

// 经 SOCKS5 / SOCKS5h 代理建立 RFC 1928 (+ RFC 1929 用户名密码认证) 隧道
Result<std::unique_ptr<ISocketStream>> establishSocks5Tunnel(
    std::unique_ptr<ISocketStream> proxy_stream,
    const ProxyEndpoint& proxy,
    const ParsedUrl& target,
    int64_t timeout_ms,
    const RequestBudget& budget,
    std::stop_token stop) {
  auto readExact = [&](uint8_t* dst, size_t n) -> Result<void> {
    size_t got = 0;
    while (got < n) {
      auto step_ms = budget.clampTimeout(timeout_ms);
      if (!step_ms) return step_ms.error();
      auto r = proxy_stream->readSome(
          std::span<char>(reinterpret_cast<char*>(dst + got), n - got), step_ms.value(), stop);
      if (!r) return r.error();
      if (r.value() == 0) {
        return Error::make(ErrorDomain::Network, "SOCKS5_EOF", "SOCKS5 proxy closed connection during handshake", true);
      }
      got += r.value();
    }
    return Result<void>::success();
  };

  // 1) 方法协商：支持无认证 (0x00) 与用户名/密码认证 (0x02)
  const bool has_auth = !proxy.username.empty() || !proxy.password.empty();
  std::string greet;
  greet.push_back(0x05);
  if (has_auth) {
    greet.push_back(0x02);
    greet.push_back(0x00);
    greet.push_back(0x02);
  } else {
    greet.push_back(0x01);
    greet.push_back(0x00);
  }
  {
    auto step_ms = budget.clampTimeout(timeout_ms);
    if (!step_ms) return step_ms.error();
    if (auto wr = proxy_stream->writeAll(greet, step_ms.value(), stop); !wr) return wr.error();
  }

  uint8_t method_resp[2]{};
  if (auto rr = readExact(method_resp, 2); !rr) return rr.error();
  if (method_resp[0] != 0x05 || method_resp[1] == 0xFF) {
    return Error::make(ErrorDomain::Network, "SOCKS5_AUTH_REJECTED", "SOCKS5 proxy rejected authentication methods");
  }

  // 2) RFC 1929 用户名/密码子协商
  if (method_resp[1] == 0x02) {
    if (!has_auth) {
      return Error::make(ErrorDomain::Network, "SOCKS5_UNOFFERED_AUTH",
                         "SOCKS5 server selected username/password auth when not offered");
    }
    if (proxy.username.size() > 255 || proxy.password.size() > 255) {
      return Error::make(ErrorDomain::Network, "SOCKS5_AUTH_TOO_LONG", "SOCKS5 credentials exceed 255 bytes");
    }
    std::string auth;
    auth.push_back(0x01);
    auth.push_back(static_cast<char>(proxy.username.size()));
    auth.append(proxy.username);
    auth.push_back(static_cast<char>(proxy.password.size()));
    auth.append(proxy.password);
    auto step_ms = budget.clampTimeout(timeout_ms);
    if (!step_ms) return step_ms.error();
    if (auto wr = proxy_stream->writeAll(auth, step_ms.value(), stop); !wr) return wr.error();
    uint8_t auth_resp[2]{};
    if (auto rr = readExact(auth_resp, 2); !rr) return rr.error();
    if (auth_resp[0] != 0x01 || auth_resp[1] != 0x00) {
      return Error::make(ErrorDomain::Network, "SOCKS5_AUTH_FAILED", "SOCKS5 username/password authentication failed");
    }
  } else if (method_resp[1] != 0x00) {
    return Error::make(ErrorDomain::Network, "SOCKS5_UNSUPPORTED_METHOD", "SOCKS5 server chose unsupported auth method");
  }

  // 3) CONNECT 请求：IPv4/IPv6 字面量按 RFC 1928 使用 ATYP=0x01/0x04，socks5h 域名使用 ATYP=0x03
  std::string connect_host = target.host;
  if (proxy.kind == ProxyKind::Socks5) {
    // socks5 必须由本地解析并发送 IP 字面量；解析失败不得退化为把域名交给代理（防 DNS 泄漏/绕过）
    auto step_ms = budget.clampTimeout(timeout_ms);
    if (!step_ms) return step_ms.error();
    auto eps = resolveHost(target.host, target.port, false, step_ms.value(), stop);
    if (!eps || eps.value().empty()) {
      return Error::make(ErrorDomain::Network, "SOCKS5_DNS_FAILED",
                         "Failed to resolve SOCKS5 target host locally", true);
    }
    connect_host = eps.value().front().ip;
  }
  if (connect_host.empty() || connect_host.size() > 255) {
    return Error::make(ErrorDomain::Network, "SOCKS5_BAD_HOST", "Invalid or overly long SOCKS5 target host");
  }

  std::string req_pkt;
  req_pkt.push_back(0x05);
  req_pkt.push_back(0x01);  // CMD = CONNECT
  req_pkt.push_back(0x00);  // RSV
  in_addr v4{};
  in6_addr v6{};
  if (::inet_pton(AF_INET, connect_host.c_str(), &v4) == 1) {
    req_pkt.push_back(0x01);  // ATYP = IPv4
    req_pkt.append(reinterpret_cast<const char*>(&v4), 4);
  } else if (::inet_pton(AF_INET6, connect_host.c_str(), &v6) == 1) {
    req_pkt.push_back(0x04);  // ATYP = IPv6
    req_pkt.append(reinterpret_cast<const char*>(&v6), 16);
  } else {
    req_pkt.push_back(0x03);  // ATYP = DOMAINNAME
    req_pkt.push_back(static_cast<char>(connect_host.size()));
    req_pkt.append(connect_host);
  }
  req_pkt.push_back(static_cast<char>((target.port >> 8) & 0xFF));
  req_pkt.push_back(static_cast<char>(target.port & 0xFF));
  {
    auto step_ms = budget.clampTimeout(timeout_ms);
    if (!step_ms) return step_ms.error();
    if (auto wr = proxy_stream->writeAll(req_pkt, step_ms.value(), stop); !wr) return wr.error();
  }

  uint8_t rep_hdr[4]{};
  if (auto rr = readExact(rep_hdr, 4); !rr) return rr.error();
  if (rep_hdr[0] != 0x05 || rep_hdr[1] != 0x00) {
    return Error::make(ErrorDomain::Network, "SOCKS5_CONNECT_FAILED",
                       "SOCKS5 CONNECT failed with reply code " + std::to_string(rep_hdr[1]));
  }
  size_t addr_len = 0;
  if (rep_hdr[3] == 0x01) addr_len = 4;
  else if (rep_hdr[3] == 0x04) addr_len = 16;
  else if (rep_hdr[3] == 0x03) {
    uint8_t dlen = 0;
    if (auto rr = readExact(&dlen, 1); !rr) return rr.error();
    addr_len = dlen;
  } else {
    return Error::make(ErrorDomain::Network, "SOCKS5_BAD_ATYP", "SOCKS5 server returned unknown address type");
  }
  uint8_t discard[260]{};
  if (auto rr = readExact(discard, addr_len + 2); !rr) return rr.error();
  return proxy_stream;
}

// 经代理服务器建立 HTTP CONNECT 隧道
Result<std::unique_ptr<ISocketStream>> establishConnectTunnel(
    std::unique_ptr<ISocketStream> proxy_stream,
    const ProxyEndpoint& proxy,
    const ParsedUrl& target,
    int64_t timeout_ms,
    const RequestBudget& budget,
    std::stop_token stop) {
  const std::string authority =
      (target.host.find(':') != std::string::npos ? ("[" + target.host + "]") : target.host) +
      ":" + std::to_string(target.port);

  std::string req_wire = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n";
  if (!proxy.proxy_auth_header.empty()) {
    req_wire += "Proxy-Authorization: " + proxy.proxy_auth_header + "\r\n";
  }
  req_wire += "Proxy-Connection: keep-alive\r\n\r\n";

  {
    auto step_ms = budget.clampTimeout(timeout_ms);
    if (!step_ms) return step_ms.error();
    auto wr = proxy_stream->writeAll(req_wire, step_ms.value(), stop);
    if (!wr) return wr.error();
  }

  std::string hdr_buf;
  char tmp[4096];
  while (true) {
    auto step_ms = budget.clampTimeout(timeout_ms);
    if (!step_ms) return step_ms.error();
    auto n = proxy_stream->readSome(tmp, step_ms.value(), stop);
    if (!n) return n.error();
    if (n.value() == 0) {
      return Error::make(ErrorDomain::Network, "PROXY_TUNNEL_EOF",
                         "Proxy closed connection during CONNECT handshake", true);
    }
    hdr_buf.append(tmp, n.value());
    const size_t sep = hdr_buf.find("\r\n\r\n");
    if (sep != std::string::npos) {
      auto meta = parseResponseHeaderBlock(std::string_view(hdr_buf.data(), sep));
      if (!meta) return meta.error();
      if (meta.value().status_code < 200 || meta.value().status_code >= 300) {
        return Error::make(ErrorDomain::Network, "PROXY_CONNECT_REJECTED",
                           "Proxy CONNECT failed with HTTP " + std::to_string(meta.value().status_code));
      }
      return proxy_stream;
    }
    if (hdr_buf.size() > 32768) {
      return Error::make(ErrorDomain::Network, "PROXY_HEADERS_TOO_LARGE", "Proxy CONNECT headers exceeded 32KB");
    }
  }
}

// gzip 响应体流式解码（zlib inflate，16+MAX_WBITS 即 gzip 容器）；feed 返回 false 表示下游中止或出错
class GzipStreamDecoder {
public:
  explicit GzipStreamDecoder(ByteSink sink) : sink_(std::move(sink)) {
    ok_ = (inflateInit2(&strm_, 16 + MAX_WBITS) == Z_OK);
  }
  ~GzipStreamDecoder() {
    if (ok_) inflateEnd(&strm_);
  }
  GzipStreamDecoder(const GzipStreamDecoder&) = delete;
  GzipStreamDecoder& operator=(const GzipStreamDecoder&) = delete;

  bool feed(std::string_view in) {
    if (!ok_) {
      fail("GZIP_INIT_FAILED", "gzip decoder init failed");
      return false;
    }
    if (failed_) return false;
    if (aborted_) return false;
    if (in.empty()) return true;
    strm_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    strm_.avail_in = static_cast<uInt>(in.size());
    char out[16384];
    while (true) {
      if (stream_end_) {
        // RFC 1952 允许 gzip 成员拼接：上一成员结束后还有数据就按下一个成员继续解。
        // 成员之间/末尾的全零是常见填充，先跳过；非零且不是合法 gzip 头会在 inflate 里报损坏。
        while (strm_.avail_in > 0 && *strm_.next_in == 0) {
          ++strm_.next_in;
          --strm_.avail_in;
        }
        if (strm_.avail_in == 0) return true;
        if (inflateReset2(&strm_, 16 + MAX_WBITS) != Z_OK) {
          fail("GZIP_INFLATE_FAILED", "gzip decoder reset failed");
          return false;
        }
        stream_end_ = false;
      }
      strm_.next_out = reinterpret_cast<Bytef*>(out);
      strm_.avail_out = sizeof(out);
      const int rc = inflate(&strm_, Z_NO_FLUSH);
      const size_t produced = sizeof(out) - strm_.avail_out;
      if (produced > 0 && sink_ && !sink_(std::string_view(out, produced))) {
        aborted_ = true;  // 下游主动中止（如缓冲上限），不是 gzip 流错误
        return false;
      }
      if (rc == Z_STREAM_END) {
        stream_end_ = true;
        continue;  // 同一段输入里可能还有后续成员
      }
      if (rc != Z_OK && rc != Z_BUF_ERROR) {
        fail("GZIP_INFLATE_FAILED", "gzip response body is corrupt");
        return false;
      }
      if (rc == Z_BUF_ERROR && produced == 0) return true;  // 需要更多输入
      if (strm_.avail_in == 0 && strm_.avail_out > 0) return true;
    }
  }

  Result<void> finish() const {
    if (failed_) return err_;
    if (!ok_) return Error::make(ErrorDomain::Network, "GZIP_INIT_FAILED", "gzip decoder init failed");
    if (aborted_) return Result<void>::success();
    if (!stream_end_) {
      return Error::make(ErrorDomain::Network, "GZIP_TRUNCATED",
                         "gzip response body ended before stream trailer", true);
    }
    return Result<void>::success();
  }

private:
  void fail(const char* code, std::string msg) {
    failed_ = true;
    err_ = Error::make(ErrorDomain::Network, code, std::move(msg), true);
  }
  ByteSink sink_;
  z_stream strm_{};
  bool ok_ = false;
  bool stream_end_ = false;
  bool aborted_ = false;
  bool failed_ = false;
  Error err_;
};

class Http1Transport final : public IHttpTransport {
public:
  // 空闲 keep-alive 连接池：key = scheme://host:port|proxy host:port|public/any；每 key 最多 2 条、全池最多 8 条；空闲超过 60s 丢弃
  struct IdleStream {
    std::unique_ptr<ISocketStream> stream;
    std::chrono::steady_clock::time_point since;
  };
  static constexpr std::chrono::seconds kIdleTtl{60};
  std::mutex pool_mu_;
  std::unordered_map<std::string, std::vector<IdleStream>> idle_;

  Result<HttpResponseMeta> sendStream(
      const HttpRequest& initial_req, ByteSink on_chunk, std::stop_token stop) override {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "ABORTED", "HTTP request cancelled before start");
    }

    ProxyPolicy proxy_policy;
    std::string cur_url = initial_req.url;
    std::string cur_method = initial_req.method;
    std::string cur_body = initial_req.body;
    auto cur_headers = initial_req.headers;

    const RequestBudget budget = RequestBudget::start(initial_req.total_timeout_ms);
    const int max_hops = initial_req.allow_redirects ? std::clamp(initial_req.max_redirects, 0, 16) : 0;

    for (int hop = 0; hop <= max_hops; ++hop) {
      if (auto check_ms = budget.clampTimeout(1); !check_ms) return check_ms.error();

      auto parsed_res = parseHttpUrl(cur_url);
      if (!parsed_res) return parsed_res.error();
      const ParsedUrl& target = parsed_res.value();

      // 云元数据 (IMDS) 与内网主机名 SSRF 预检（覆盖初始 URL 与每一跳 30x 重定向目标）
      const bool check_imds = initial_req.block_cloud_metadata || initial_req.enforce_public_ip;
      if (check_imds && isCloudMetadataHostOrIp(target.host)) {
        return Error::make(ErrorDomain::Sandbox, "SSRF_BLOCKED",
                           "Cloud metadata endpoint is forbidden");
      }
      if (initial_req.enforce_public_ip && isInternalHostname(target.host)) {
        return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                           "Blocked request to non-public internal hostname: " + target.host);
      }

      const int64_t conn_ms = std::clamp<int64_t>(initial_req.connect_timeout_ms, 1000, 300'000);
      const int64_t idle_ms = std::clamp<int64_t>(initial_req.idle_timeout_ms, 1000, 600'000);

      const auto proxy_opt = proxy_policy.selectFor(target);
      std::unique_ptr<ISocketStream> stream;
      // 连接池：只复用 Content-Length 精确读尽、服务端同意 keep-alive 的连接；chunked/EOF 帧不池化
      // key 要覆盖影响连接形态/安全校验的全部维度：目标 origin、代理类型与身份、公网 IP 与 IMDS 校验开关
      const std::string pool_key =
          target.scheme + "://" + toLowerAscii(target.host) + ":" + std::to_string(target.port) + "|" +
          (proxy_opt ? std::to_string(static_cast<int>(proxy_opt->kind)) + ":" + proxy_opt->host + ":" +
                           std::to_string(proxy_opt->port) + ":" + (proxy_opt->is_https ? "tls" : "plain") +
                           ":" + proxy_opt->proxy_auth_header
                     : std::string("direct")) +
          "|" + (initial_req.enforce_public_ip ? "public" : "any") + "|" +
          (initial_req.block_cloud_metadata ? "imds" : "-");
      {
        std::scoped_lock lk(pool_mu_);
        auto it = idle_.find(pool_key);
        if (it != idle_.end()) {
          const auto now = std::chrono::steady_clock::now();
          // 空闲过久的连接已被服务端回收：整桶清掉过期项，不留占位的死 socket
          std::erase_if(it->second, [&](const IdleStream& e) { return now - e.since > kIdleTtl; });
          if (!it->second.empty()) {
            stream = std::move(it->second.back().stream);
            it->second.pop_back();
          }
          if (it->second.empty()) idle_.erase(it);
        }
      }
      bool reused_idle = stream != nullptr;
      bool send_absolute_form = proxy_opt && !proxy_opt->isSocks5() && !target.is_https &&
                                !initial_req.enforce_public_ip;
      auto openFresh = [&]() -> Result<void> {
        bool absolute_form = false;
        if (!proxy_opt.has_value()) {
        // 直连路径：DNS 仅解析一次并校验全部端点 IP 后直接钉扎连接（消除 DNS Rebinding）
        auto dns_ms = budget.clampTimeout(conn_ms);
        if (!dns_ms) return dns_ms.error();
        auto eps = resolveHost(target.host, target.port, /*require_public=*/false, dns_ms.value(), stop);
        if (!eps) return eps.error();
        if (check_imds) {
          for (const auto& ep : eps.value()) {
            if (isCloudMetadataHostOrIp(ep.ip)) {
              return Error::make(ErrorDomain::Sandbox, "SSRF_BLOCKED",
                                 "Cloud metadata endpoint is forbidden");
            }
          }
        }
        if (initial_req.enforce_public_ip) {
          for (const auto& ep : eps.value()) {
            if (!isPublicIpLiteral(ep.ip)) {
              return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                                 "Blocked connection to non-public IP address");
            }
          }
        }
        auto tcp = dialResolvedEndpoints(eps.value(), target.port, conn_ms, budget, stop);
        if (!tcp) return tcp.error();
        stream = std::move(tcp.value());
        if (target.is_https) {
          auto tls_ms = budget.clampTimeout(conn_ms);
          if (!tls_ms) return tls_ms.error();
          auto tls = upgradeClientTls(std::move(stream), target.host, tls_ms.value(), stop);
          if (!tls) return tls.error();
          stream = std::move(tls.value());
        }
      } else {
        // 代理路径：socks5h 禁止本地 DNS 泄漏（仅校验字面量主机）；非 socks5h 执行本地 IMDS/公网 IP 校验
        const ProxyEndpoint& px = *proxy_opt;
        ParsedUrl tunnel_target = target;
        if (check_imds && (px.kind != ProxyKind::Socks5h || initial_req.enforce_public_ip)) {
          auto dns_ms = budget.clampTimeout(conn_ms);
          if (!dns_ms) return dns_ms.error();
          auto check_eps = resolveHost(target.host, target.port, /*require_public=*/false, dns_ms.value(), stop);
          if (!check_eps) {
            if (initial_req.enforce_public_ip) return check_eps.error();
          } else {
            for (const auto& ep : check_eps.value()) {
              if (isCloudMetadataHostOrIp(ep.ip)) {
                return Error::make(ErrorDomain::Sandbox, "SSRF_BLOCKED",
                                   "Cloud metadata endpoint is forbidden");
              }
              if (initial_req.enforce_public_ip && !isPublicIpLiteral(ep.ip)) {
                return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                                   "Blocked connection to non-public IP address");
              }
            }
            if (initial_req.enforce_public_ip && !check_eps->empty()) {
              tunnel_target.host = check_eps->front().ip;
            }
          }
        }
        auto px_dns_ms = budget.clampTimeout(conn_ms);
        if (!px_dns_ms) return px_dns_ms.error();
        auto px_eps = resolveHost(px.host, px.port, /*require_public=*/false, px_dns_ms.value(), stop);
        if (!px_eps) return px_eps.error();
        auto tcp = dialResolvedEndpoints(px_eps.value(), px.port, conn_ms, budget, stop);
        if (!tcp) return tcp.error();
        stream = std::move(tcp.value());
        if (px.isSocks5()) {
          auto tunnel = establishSocks5Tunnel(std::move(stream), px, tunnel_target, conn_ms, budget, stop);
          if (!tunnel) return tunnel.error();
          stream = std::move(tunnel.value());
          if (target.is_https) {
            auto tls_ms = budget.clampTimeout(conn_ms);
            if (!tls_ms) return tls_ms.error();
            auto tls = upgradeClientTls(std::move(stream), target.host, tls_ms.value(), stop);
            if (!tls) return tls.error();
            stream = std::move(tls.value());
          }
        } else {
          if (px.is_https) {
            auto px_tls_ms = budget.clampTimeout(conn_ms);
            if (!px_tls_ms) return px_tls_ms.error();
            auto px_tls = upgradeClientTls(std::move(stream), px.host, px_tls_ms.value(), stop);
            if (!px_tls) return px_tls.error();
            stream = std::move(px_tls.value());
          }
          if (target.is_https) {
            auto tunnel = establishConnectTunnel(std::move(stream), px, tunnel_target, conn_ms, budget, stop);
            if (!tunnel) return tunnel.error();
            auto tls_ms = budget.clampTimeout(conn_ms);
            if (!tls_ms) return tls_ms.error();
            auto tls = upgradeClientTls(std::move(tunnel.value()), target.host, tls_ms.value(), stop);
            if (!tls) return tls.error();
            stream = std::move(tls.value());
          } else if (initial_req.enforce_public_ip) {
            auto tunnel = establishConnectTunnel(std::move(stream), px, tunnel_target, conn_ms, budget, stop);
            if (!tunnel) return tunnel.error();
            stream = std::move(tunnel.value());
          } else {
            absolute_form = true;
          }
        }
        }
        send_absolute_form = absolute_form;
        return Result<void>::success();
      };
      if (!stream) {
        auto opened = openFresh();
        if (!opened) return opened.error();
      }

      // 组装 HTTP/1.1 请求报文
      const std::string req_target = send_absolute_form
                                         ? (target.scheme + "://" + formatHostHeader(target) + target.path_and_query)
                                         : target.path_and_query;
      std::string wire;
      wire.reserve(512 + cur_body.size());
      wire.append(cur_method).append(" ").append(req_target).append(" HTTP/1.1\r\n");

      bool has_host = false;
      bool has_conn = false;
      bool has_clen = false;
      bool has_accept_enc = false;
      bool has_user_agent = false;
      for (const auto& [k, v] : cur_headers) {
        const std::string lk = toLowerAscii(k);
        if (lk == "host") has_host = true;
        else if (lk == "connection") has_conn = true;
        else if (lk == "content-length") has_clen = true;
        else if (lk == "accept-encoding") has_accept_enc = true;
        else if (lk == "user-agent") has_user_agent = true;
      }
      if (!has_host) wire.append("Host: ").append(formatHostHeader(target)).append("\r\n");
      if (!has_conn) wire.append("Connection: keep-alive\r\n");
      if (!has_accept_enc) wire.append("Accept-Encoding: gzip, identity\r\n");
      if (!has_user_agent) wire.append("User-Agent: ").append(defaultUserAgent()).append("\r\n");
      // 剔除请求头键值中的 CR/LF 控制字符，防止 HTTP 请求头注入
      auto stripCrLf = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
          if (c != '\r' && c != '\n') out.push_back(c);
        }
        return out;
      };
      if (send_absolute_form && !proxy_opt->proxy_auth_header.empty()) {
        wire.append("Proxy-Authorization: ").append(stripCrLf(proxy_opt->proxy_auth_header)).append("\r\n");
      }
      for (const auto& [k, v] : cur_headers) {
        const std::string sk = stripCrLf(k);
        if (sk.empty()) continue;
        wire.append(sk).append(": ").append(stripCrLf(v)).append("\r\n");
      }
      if (!has_clen && (!cur_body.empty() || cur_method == "POST" || cur_method == "PUT" || cur_method == "PATCH")) {
        wire.append("Content-Length: ").append(std::to_string(cur_body.size())).append("\r\n");
      }
      wire.append("\r\n");
      wire.append(cur_body);

      std::string raw_buf;
      HttpResponseMeta meta;
      size_t body_start = 0;
      std::vector<char> io_buf(16384);
      std::string http_version;
      bool saw_any_bytes = false;  // 是否收到过任何响应字节（含 1xx）；收到过就不算陈旧连接，不重试
      // 读取状态行与响应头（处理 1xx 信息响应）
      auto readHeaders = [&]() -> Result<void> {
        while (true) {
          const size_t sep = raw_buf.find("\r\n\r\n", body_start);
          if (sep != std::string::npos) {
            const std::string_view block(raw_buf.data() + body_start, sep - body_start);
            auto parsed_meta = parseResponseHeaderBlock(block);
            if (!parsed_meta) return parsed_meta.error();
            body_start = sep + 4;
            if (parsed_meta.value().status_code >= 100 && parsed_meta.value().status_code < 200 &&
                parsed_meta.value().status_code != 101) {
              // 已消费的 1xx 头块移出缓冲，避免服务端无限发 1xx 撑爆 raw_buf
              raw_buf.erase(0, body_start);
              body_start = 0;
              continue;
            }
            http_version = block.starts_with("HTTP/1.1") ? "1.1"
                                                     : (block.starts_with("HTTP/1.0") ? "1.0" : "");
            meta = std::move(parsed_meta.value());
            return Result<void>::success();
          }
          if (raw_buf.size() - body_start > 65536) {
            return Error::make(ErrorDomain::Network, "HEADERS_TOO_LARGE", "HTTP response headers exceeded 64KB");
          }
          auto hdr_read_ms = budget.clampTimeout(idle_ms);
          if (!hdr_read_ms) return hdr_read_ms.error();
          auto n = stream->readSome(io_buf, hdr_read_ms.value(), stop);
          if (!n) return n.error();
          if (n.value() == 0) {
            return Error::make(ErrorDomain::Network, "TRUNCATED_RESPONSE",
                               "Connection closed before HTTP headers completed", true);
          }
          saw_any_bytes = true;
          raw_buf.append(io_buf.data(), n.value());
        }
      };
      // 池中空闲连接可能已被对端关闭：未收到任何响应字节且未被取消时换一条新连接重试一次
      //（写失败仅在幂等的 GET/HEAD 上重试，避免 POST 等有副作用的请求重复执行）
      while (true) {
        saw_any_bytes = false;
        auto write_ms = budget.clampTimeout(idle_ms);
        if (!write_ms) return write_ms.error();
        auto wr = stream->writeAll(wire, write_ms.value(), stop);
        if (wr.ok()) {
          auto hdr = readHeaders();
          if (hdr.ok()) break;
          // 仅幂等方法在池连接上重试；POST/PATCH 已把请求发出，可能已被服务端受理，
          // 交给上层（LLM 重试层）决定是否重试，避免非幂等请求重复执行。
          const bool idempotent = cur_method == "GET" || cur_method == "HEAD" || cur_method == "OPTIONS" ||
                                  cur_method == "PUT" || cur_method == "DELETE";
          // 只有“连接级”错误（对端关闭/复位）才像是复用了陈旧连接；超时、头过大等重试没有意义
          const bool stale_conn = hdr.error().domain == ErrorDomain::Network &&
                                  (hdr.error().code == "TRUNCATED_RESPONSE" || hdr.error().code == "READ_FAILED");
          if (!(reused_idle && idempotent && stale_conn && !saw_any_bytes && !stop.stop_requested())) return hdr.error();
        } else {
          const bool safe_method = cur_method == "GET" || cur_method == "HEAD";
          if (!(reused_idle && safe_method && !stop.stop_requested())) return wr.error();
        }
        reused_idle = false;
        raw_buf.clear();
        meta = HttpResponseMeta{};
        body_start = 0;
        auto opened = openFresh();
        if (!opened) return opened.error();
      }

      // 处理重定向
      const int st = meta.status_code;
      const bool is_redirect = (st == 301 || st == 302 || st == 303 || st == 307 || st == 308);
      if (is_redirect && initial_req.allow_redirects) {
        const std::string loc = meta.headerValue("location");
        if (!loc.empty()) {
          if (hop >= max_hops) {
            return Error::make(ErrorDomain::Network, "TOO_MANY_REDIRECTS",
                               "Exceeded maximum HTTP redirects (" + std::to_string(max_hops) + ")");
          }
          const std::string next_url = resolveRedirectTargetUrl(target, loc);
          auto next_parsed = parseHttpUrl(next_url);
          if (!next_parsed) return next_parsed.error();

          // 禁止重定向从 HTTPS 降级为明文 HTTP
          if (initial_req.forbid_https_downgrade && target.is_https && !next_parsed.value().is_https) {
            return Error::make(ErrorDomain::Network, "HTTPS_DOWNGRADE_BLOCKED",
                               "Blocked HTTPS to HTTP redirect downgrade: " + next_url);
          }

          const bool same_origin =
              (next_parsed.value().scheme == target.scheme) &&
              (toLowerAscii(next_parsed.value().host) == toLowerAscii(target.host)) &&
              (next_parsed.value().port == target.port);

          if (initial_req.same_origin_redirects_only && !same_origin) {
            return Error::make(ErrorDomain::Sandbox, "WEB_REDIRECT_BLOCKED",
                               "Cross-origin redirect blocked: " + next_url);
          }

          if (initial_req.on_redirect) {
            if (auto vr = initial_req.on_redirect(next_url); !vr) {
              return vr.error();
            }
          }

          if (!same_origin) {
            std::erase_if(cur_headers, [](const auto& kv) {
              return isSensitiveRedirectHeader(toLowerAscii(kv.first));
            });
          }

          if (st == 303 || ((st == 301 || st == 302) && cur_method == "POST")) {
            cur_method = "GET";
            cur_body.clear();
            std::erase_if(cur_headers, [](const auto& kv) {
              const std::string lk = toLowerAscii(kv.first);
              return lk.starts_with("content-");
            });
          }

          cur_url = next_url;
          stream->close();
          if (auto check_ms = budget.clampTimeout(1); !check_ms) return check_ms.error();
          continue;
        }
      }

      // 回填最终命中的请求 URL（含经历 30x 重定向后的最终地址）
      meta.final_url = cur_url;

      // 通知调用方最终响应头已到达（供流式下载提前获知 Content-Length 总长度）
      if (initial_req.on_headers) {
        initial_req.on_headers(meta);
      }

      // HEAD / 101 / 204 / 205 / 304 无响应体
      if (cur_method == "HEAD" || st == 101 || st == 204 || st == 205 || st == 304) {
        return meta;
      }

      // 内容编码：仅 identity 与 gzip/x-gzip；gzip 边收边解压（压缩流未到 Z_STREAM_END 视为截断）
      // 取全部 Content-Encoding 头（重复头也合并），去掉 identity 后只允许唯一 gzip/x-gzip
      std::vector<std::string> ce_tokens;
      for (const auto& v : headerValues(meta, "content-encoding")) {
        for (auto& t : splitHeaderList(v)) {
          if (t != "identity") ce_tokens.push_back(std::move(t));
        }
      }
      const bool is_gzip = (ce_tokens.size() == 1 && (ce_tokens[0] == "gzip" || ce_tokens[0] == "x-gzip"));
      if (!ce_tokens.empty() && !is_gzip) {
        return Error::make(ErrorDomain::Network, "UNSUPPORTED_CONTENT_ENCODING",
                           "Unsupported Content-Encoding", true);
      }
      std::optional<GzipStreamDecoder> gzip;
      if (is_gzip) {
        // 调用方不消费正文时也要解码校验：截断/损坏的 gzip 响应不能因为 on_chunk 为空而静默成功
        gzip.emplace(on_chunk ? on_chunk : ByteSink([](std::string_view) { return true; }));
      }
      auto emit = [&](std::string_view chunk) -> bool {
        if (gzip) return gzip->feed(chunk);
        return on_chunk ? on_chunk(chunk) : true;
      };
      auto finishBody = [&]() -> Result<HttpResponseMeta> {
        if (gzip) {
          auto fin = gzip->finish();
          if (!fin) return fin.error();
        }
        return meta;
      };

      // RFC 9112 §6.3：TE 与 CL 同时出现、重复 CL 不一致、TE 的 coding 不只 chunked 一律拒绝
      bool is_chunked = false;
      std::optional<uint64_t> content_length;
      {
        std::vector<std::string> te_tokens;
        for (const auto& v : headerValues(meta, "transfer-encoding")) {
          for (auto& t : splitHeaderList(v)) te_tokens.push_back(std::move(t));
        }
        for (const auto& v : headerValues(meta, "content-length")) {
          for (const auto& t : splitHeaderList(v)) {
            uint64_t val = 0;
            for (char c : t) {
              if (!std::isdigit(static_cast<unsigned char>(c))) {
                return Error::make(ErrorDomain::Network, "MALFORMED_CONTENT_LENGTH",
                                   "Invalid Content-Length header", true);
              }
              const uint64_t digit = static_cast<uint64_t>(c - '0');
              if (val > (UINT64_MAX - digit) / 10u) {
                return Error::make(ErrorDomain::Network, "MALFORMED_CONTENT_LENGTH",
                                   "Content-Length header overflow", true);
              }
              val = val * 10u + digit;
            }
            if (content_length.has_value() && *content_length != val) {
              return Error::make(ErrorDomain::Network, "MALFORMED_CONTENT_LENGTH",
                                 "Conflicting Content-Length headers", true);
            }
            content_length = val;
          }
        }
        if (!te_tokens.empty()) {
          if (content_length.has_value()) {
            return Error::make(ErrorDomain::Network, "MALFORMED_TRANSFER_ENCODING",
                               "Transfer-Encoding and Content-Length must not both be present", true);
          }
          if (te_tokens.size() != 1 || te_tokens.back() != "chunked") {
            return Error::make(ErrorDomain::Network, "UNSUPPORTED_TRANSFER_ENCODING",
                               "Unsupported Transfer-Encoding (only chunked is handled)", true);
          }
          is_chunked = true;
        }
      }

      const std::string_view initial_body(raw_buf.data() + body_start, raw_buf.size() - body_start);

      // 响应正文读尽（Content-Length 精确对齐，或 chunked 终止块 + trailer 读尽）且双方同意 keep-alive 时把连接放回池。
      // SSE（text/event-stream）是长连接事件流：不归池，连接随请求结束关闭。
      bool is_event_stream = false;
      for (const auto& [hk, hv] : cur_headers) {
        if (toLowerAscii(hk) == "content-type" && toLowerAscii(hv).find("text/event-stream") != std::string::npos) {
          is_event_stream = true;
        }
      }
      auto returnConnectionToPool = [&]() {
        if (is_event_stream) return;
        bool keep_alive = http_version == "1.1";
        bool saw_close = false;  // close 是终态，不能被后面的 keep-alive 覆盖
        for (const auto& v : headerValues(meta, "connection")) {
          for (const auto& t : splitHeaderList(v)) {
            if (t == "close") saw_close = true;
            else if (t == "keep-alive") keep_alive = true;
          }
        }
        for (const auto& [hk, hv] : cur_headers) {
          if (toLowerAscii(hk) != "connection") continue;
          for (const auto& t : splitHeaderList(hv)) {
            if (t == "close") saw_close = true;
          }
        }
        if (saw_close) keep_alive = false;
        if (!keep_alive) return;
        std::scoped_lock lk(pool_mu_);
        const auto now = std::chrono::steady_clock::now();
        size_t total_idle = 0;
        for (auto it = idle_.begin(); it != idle_.end();) {
          std::erase_if(it->second, [&](const IdleStream& e) { return now - e.since > kIdleTtl; });
          if (it->second.empty()) {
            it = idle_.erase(it);
          } else {
            total_idle += it->second.size();
            ++it;
          }
        }
        auto& bucket = idle_[pool_key];
        if (bucket.size() < 2 && total_idle < 8) bucket.push_back(IdleStream{std::move(stream), now});
      };

      if (is_chunked) {
        ChunkedBodyDecoder decoder;
        if (!initial_body.empty()) {
          const auto ds = decoder.feed(initial_body, emit);
          if (ds == ChunkedBodyDecoder::Status::Done) {
            returnConnectionToPool();
            return finishBody();
          }
          if (ds == ChunkedBodyDecoder::Status::AbortedBySink) return finishBody();
          if (ds == ChunkedBodyDecoder::Status::Malformed) {
            return Error::make(ErrorDomain::Network, "MALFORMED_CHUNKED_BODY",
                               "Invalid HTTP chunked encoding", true);
          }
        }
        while (true) {
          auto read_ms = budget.clampTimeout(idle_ms);
          if (!read_ms) return read_ms.error();
          auto n = stream->readSome(io_buf, read_ms.value(), stop);
          if (!n) return n.error();
          if (n.value() == 0) {
            return Error::make(ErrorDomain::Network, "TRUNCATED_CHUNKED_BODY",
                               "Connection closed before terminal 0-length chunk", true);
          }
          const auto ds = decoder.feed(std::string_view(io_buf.data(), n.value()), emit);
          if (ds == ChunkedBodyDecoder::Status::Done) {
            returnConnectionToPool();
            return finishBody();
          }
          if (ds == ChunkedBodyDecoder::Status::AbortedBySink) return finishBody();
          if (ds == ChunkedBodyDecoder::Status::Malformed) {
            return Error::make(ErrorDomain::Network, "MALFORMED_CHUNKED_BODY",
                               "Invalid HTTP chunked encoding", true);
          }
        }
      }

      if (content_length.has_value()) {
        uint64_t rem = *content_length;
        if (!initial_body.empty() && rem > 0) {
          const size_t take = static_cast<size_t>(std::min<uint64_t>(rem, initial_body.size()));
          if (!emit(initial_body.substr(0, take))) return finishBody();
          rem -= take;
        }
        while (rem > 0) {
          auto read_ms = budget.clampTimeout(idle_ms);
          if (!read_ms) return read_ms.error();
          const size_t ask = static_cast<size_t>(std::min<uint64_t>(rem, io_buf.size()));
          auto n = stream->readSome(std::span<char>(io_buf.data(), ask), read_ms.value(), stop);
          if (!n) return n.error();
          if (n.value() == 0) {
            return Error::make(ErrorDomain::Network, "TRUNCATED_BODY",
                               "Connection closed before Content-Length satisfied", true);
          }
          if (!emit(std::string_view(io_buf.data(), n.value()))) return finishBody();
          rem -= n.value();
        }
        auto fin = finishBody();
        if (!fin) return fin.error();
        // 正文与 Content-Length 精确对齐（头部读缓冲里没有多余字节）时才放回池
        if (initial_body.size() <= *content_length) returnConnectionToPool();
        return fin;
      }

      // 无 Content-Length 且非 chunked：读至连接关闭（EOF）
      if (!initial_body.empty()) {
        if (!emit(initial_body)) return finishBody();
      }
      while (true) {
        auto read_ms = budget.clampTimeout(idle_ms);
        if (!read_ms) return read_ms.error();
        auto n = stream->readSome(io_buf, read_ms.value(), stop);
        if (!n) return n.error();
        if (n.value() == 0) break;
        if (!emit(std::string_view(io_buf.data(), n.value()))) break;
      }
      return finishBody();
    }

    return Error::make(ErrorDomain::Network, "TOO_MANY_REDIRECTS", "Exceeded maximum HTTP redirects");
  }
};

}  // namespace

std::string HttpResponseMeta::headerValue(std::string_view lower_name) const {
  for (const auto& [k, v] : headers) {
    if (k == lower_name) return v;
  }
  return {};
}

std::unique_ptr<IHttpTransport> createDefaultHttpTransport() {
  return std::make_unique<Http1Transport>();
}

std::string defaultUserAgent() {
  // 统一产品 User-Agent 格式：deepseek-harness/<version> (+url) [suffix]
  static constexpr std::string_view kBaseUa =
      "deepseek-harness/" DSH_APP_VERSION " (+https://github.com/deepseek-ai/deepseek-harness)";
  const char* suffix_env = std::getenv("DSH_USER_AGENT_SUFFIX");
  if (suffix_env == nullptr || *suffix_env == '\0') {
    return std::string(kBaseUa);
  }
  const std::string_view suffix(suffix_env);
  auto isTchar = [](unsigned char c) noexcept {
    if (std::isalnum(c)) return true;
    switch (c) {
      case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
      case '+': case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
      default:
        return false;
    }
  };
  // 校验 RFC 9110 §10.1.5 product = token ["/" product-version]
  size_t slash_pos = std::string_view::npos;
  bool valid = !suffix.empty();
  for (size_t i = 0; i < suffix.size() && valid; ++i) {
    const unsigned char c = static_cast<unsigned char>(suffix[i]);
    if (c == '/') {
      if (slash_pos != std::string_view::npos || i == 0 || i + 1 == suffix.size()) {
        valid = false;
      } else {
        slash_pos = i;
      }
    } else if (!isTchar(c)) {
      valid = false;
    }
  }
  if (!valid) return std::string(kBaseUa);
  std::string out;
  out.reserve(kBaseUa.size() + 1 + suffix.size());
  out.append(kBaseUa).push_back(' ');
  out.append(suffix);
  return out;
}

}  // namespace dsh::net
