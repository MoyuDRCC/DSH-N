#include "net/http1_transport_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#endif

namespace dsh::net::http1 {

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

}  // namespace dsh::net::http1
