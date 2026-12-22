#include "net/url.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <sys/socket.h>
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

bool isPublicIpv4(uint32_t ip) noexcept {
  const uint8_t a = static_cast<uint8_t>((ip >> 24) & 0xFFu);
  const uint8_t b = static_cast<uint8_t>((ip >> 16) & 0xFFu);
  const uint8_t c = static_cast<uint8_t>((ip >> 8) & 0xFFu);

  if (a == 0) return false;                              // 0.0.0.0/8
  if (a == 10) return false;                             // 10.0.0.0/8 (RFC1918)
  if (a == 100 && (b >= 64 && b <= 127)) return false;   // 100.64.0.0/10 (CGNAT)
  if (a == 127) return false;                            // 127.0.0.0/8 (Loopback)
  if (a == 169 && b == 254) return false;                // 169.254.0.0/16 (Link-local / Cloud metadata)
  if (a == 172 && (b >= 16 && b <= 31)) return false;    // 172.16.0.0/12 (RFC1918)
  if (a == 192 && b == 0 && c == 0) return false;        // 192.0.0.0/24
  if (a == 192 && b == 0 && c == 2) return false;        // 192.0.2.0/24 (TEST-NET-1)
  if (a == 192 && b == 168) return false;                // 192.168.0.0/16 (RFC1918)
  if (a == 198 && (b == 18 || b == 19)) return false;    // 198.18.0.0/15 (Benchmark)
  if (a == 198 && b == 51 && c == 100) return false;     // 198.51.100.0/24 (TEST-NET-2)
  if (a == 203 && b == 0 && c == 113) return false;      // 203.0.113.0/24 (TEST-NET-3)
  if (a >= 224) return false;                            // 224.0.0.0/4 Multicast & 240/4 Reserved/Broadcast
  return true;
}

bool isPublicIpv6(const uint8_t bytes[16]) noexcept {
  // :: (unspecified) and ::1 (loopback)
  bool first_15_zero = true;
  for (int i = 0; i < 15; ++i) {
    if (bytes[i] != 0) {
      first_15_zero = false;
      break;
    }
  }
  if (first_15_zero && (bytes[15] == 0 || bytes[15] == 1)) return false;

  // IPv4-mapped IPv6 (::ffff:a.b.c.d) & IPv4-compatible (::a.b.c.d)
  bool first_10_zero = true;
  for (int i = 0; i < 10; ++i) {
    if (bytes[i] != 0) {
      first_10_zero = false;
      break;
    }
  }
  if (first_10_zero && bytes[10] == 0xFF && bytes[11] == 0xFF) {
    const uint32_t v4 = (uint32_t(bytes[12]) << 24) | (uint32_t(bytes[13]) << 16) |
                        (uint32_t(bytes[14]) << 8) | uint32_t(bytes[15]);
    return isPublicIpv4(v4);
  }
  if (first_10_zero && bytes[10] == 0 && bytes[11] == 0) {
    const uint32_t v4 = (uint32_t(bytes[12]) << 24) | (uint32_t(bytes[13]) << 16) |
                        (uint32_t(bytes[14]) << 8) | uint32_t(bytes[15]);
    return isPublicIpv4(v4);
  }

  // fc00::/7 Unique Local Address (ULA)
  if ((bytes[0] & 0xFEu) == 0xFCu) return false;
  // fe80::/10 Link-Local
  if (bytes[0] == 0xFEu && (bytes[1] & 0xC0u) == 0x80u) return false;
  // fec0::/10 Deprecated Site-Local
  if (bytes[0] == 0xFEu && (bytes[1] & 0xC0u) == 0xC0u) return false;
  // ff00::/8 Multicast
  if (bytes[0] == 0xFFu) return false;
  // 2001:db8::/32 Documentation
  if (bytes[0] == 0x20 && bytes[1] == 0x01 && bytes[2] == 0x0D && bytes[3] == 0xB8) return false;
  // 64:ff9b::/96 NAT64 well-known prefix -> check embedded IPv4
  if (bytes[0] == 0x00 && bytes[1] == 0x64 && bytes[2] == 0xFF && bytes[3] == 0x9B &&
      bytes[4] == 0 && bytes[5] == 0 && bytes[6] == 0 && bytes[7] == 0 &&
      bytes[8] == 0 && bytes[9] == 0 && bytes[10] == 0 && bytes[11] == 0) {
    const uint32_t v4 = (uint32_t(bytes[12]) << 24) | (uint32_t(bytes[13]) << 16) |
                        (uint32_t(bytes[14]) << 8) | uint32_t(bytes[15]);
    return isPublicIpv4(v4);
  }
  return true;
}

bool isCloudMetadataIpv4(uint32_t ip) noexcept {
  const uint8_t a = static_cast<uint8_t>((ip >> 24) & 0xFFu);
  const uint8_t b = static_cast<uint8_t>((ip >> 16) & 0xFFu);
  const uint8_t c = static_cast<uint8_t>((ip >> 8) & 0xFFu);
  const uint8_t d = static_cast<uint8_t>(ip & 0xFFu);
  if (a == 169 && b == 254) return true;                          // 169.254.0.0/16 (AWS EC2/ECS, GCP, Azure IMDS)
  if (a == 100 && b == 100 && c == 100 && d == 200) return true;  // 100.100.100.200 (Alibaba Cloud IMDS)
  return false;
}

bool isCloudMetadataIpv6(const uint8_t bytes[16]) noexcept {
  // fd00:ec2::254 (AWS IPv6 IMDS)
  if (bytes[0] == 0xFD && bytes[1] == 0x00 && bytes[2] == 0x0E && bytes[3] == 0xC2 &&
      bytes[4] == 0 && bytes[5] == 0 && bytes[6] == 0 && bytes[7] == 0 &&
      bytes[8] == 0 && bytes[9] == 0 && bytes[10] == 0 && bytes[11] == 0 &&
      bytes[12] == 0 && bytes[13] == 0 && bytes[14] == 0x02 && bytes[15] == 0x54) {
    return true;
  }
  bool first_10_zero = true;
  for (int i = 0; i < 10; ++i) {
    if (bytes[i] != 0) {
      first_10_zero = false;
      break;
    }
  }
  if (first_10_zero &&
      ((bytes[10] == 0xFF && bytes[11] == 0xFF) || (bytes[10] == 0 && bytes[11] == 0))) {
    const uint32_t v4 = (uint32_t(bytes[12]) << 24) | (uint32_t(bytes[13]) << 16) |
                        (uint32_t(bytes[14]) << 8) | uint32_t(bytes[15]);
    return isCloudMetadataIpv4(v4);
  }
  if (bytes[0] == 0x00 && bytes[1] == 0x64 && bytes[2] == 0xFF && bytes[3] == 0x9B &&
      bytes[4] == 0 && bytes[5] == 0 && bytes[6] == 0 && bytes[7] == 0 &&
      bytes[8] == 0 && bytes[9] == 0 && bytes[10] == 0 && bytes[11] == 0) {
    const uint32_t v4 = (uint32_t(bytes[12]) << 24) | (uint32_t(bytes[13]) << 16) |
                        (uint32_t(bytes[14]) << 8) | uint32_t(bytes[15]);
    return isCloudMetadataIpv4(v4);
  }
  return false;
}

#if defined(_WIN32)
void ensureWinsock() {
  struct Init {
    Init() {
      WSADATA wsa{};
      WSAStartup(MAKEWORD(2, 2), &wsa);
    }
  };
  static Init init;
}
#endif

// RFC 3492 Punycode 编码（仅编码方向，用于把 IDN 主机名转成 xn-- ASCII 形式）
constexpr uint32_t kPunyBase = 36, kPunyTmin = 1, kPunyTmax = 26, kPunySkew = 38,
                   kPunyDamp = 700, kPunyInitialBias = 72, kPunyInitialN = 128;

char punyEncodeDigit(uint32_t d) {
  return d < 26 ? static_cast<char>('a' + d) : static_cast<char>('0' + (d - 26));
}

uint32_t punyAdapt(uint32_t delta, uint32_t num_points, bool first_time) {
  delta = first_time ? delta / kPunyDamp : delta >> 1;
  delta += delta / num_points;
  uint32_t k = 0;
  while (delta > ((kPunyBase - kPunyTmin) * kPunyTmax) / 2) {
    delta /= kPunyBase - kPunyTmin;
    k += kPunyBase;
  }
  return k + (kPunyBase - kPunyTmin + 1) * delta / (delta + kPunySkew);
}

std::string punycodeEncode(const std::vector<uint32_t>& cps) {
  std::string out;
  uint32_t n = kPunyInitialN;
  uint32_t delta = 0;
  uint32_t bias = kPunyInitialBias;
  size_t basic = 0;
  for (uint32_t c : cps) {
    if (c < 0x80) {
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      ++basic;
    }
  }
  size_t handled = basic;
  if (basic > 0) out.push_back('-');
  while (handled < cps.size()) {
    uint32_t m = UINT32_MAX;
    for (uint32_t c : cps) {
      if (c >= n && c < m) m = c;
    }
    delta += (m - n) * static_cast<uint32_t>(handled + 1);
    n = m;
    for (uint32_t c : cps) {
      if (c < n) {
        ++delta;
      } else if (c == n) {
        uint32_t q = delta;
        for (uint32_t k = kPunyBase;; k += kPunyBase) {
          const uint32_t t = k <= bias ? kPunyTmin : (k >= bias + kPunyTmax ? kPunyTmax : k - bias);
          if (q < t) break;
          out.push_back(punyEncodeDigit(t + (q - t) % (kPunyBase - t)));
          q = (q - t) / (kPunyBase - t);
        }
        out.push_back(punyEncodeDigit(q));
        bias = punyAdapt(delta, static_cast<uint32_t>(handled + 1), handled == basic);
        delta = 0;
        ++handled;
      }
    }
    ++delta;
    ++n;
  }
  return out;
}

bool utf8ToCodePoints(std::string_view s, std::vector<uint32_t>& out) {
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    uint32_t cp = 0;
    size_t len = 0;
    if (c < 0x80) { cp = c; len = 1; }
    else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
    else return false;
    if (i + len > s.size()) return false;
    for (size_t k = 1; k < len; ++k) {
      const unsigned char cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    // 严格 UTF-8：拒绝 overlong、代理区与超范围码点（否则可伪造 NUL/控制字符混进主机名）
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000)) return false;
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return false;
    out.push_back(cp);
    i += len;
  }
  return true;
}

// 简化的 Unicode 小写映射（覆盖 IDN 常见字母区段），保证 BÜCHER.de 与 bücher.de 得到同一 punycode
uint32_t unicodeSimpleLower(uint32_t c) {
  if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
  if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 0x20;
  if (c >= 0x100 && c <= 0x17F) {
    if (c == 0x130) return 0x69;
    if (c == 0x131 || c == 0x138) return c;
    if (c == 0x178) return 0xFF;
    return (c & 1) ? c : c + 1;
  }
  if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 0x20;
  if (c >= 0x410 && c <= 0x42F) return c + 0x20;
  if (c >= 0x400 && c <= 0x40F) return c + 0x50;
  return c;
}

// 逐标签把主机名转 ASCII：非 ASCII 标签按 IDNA 前置 'xn--' 的 punycode 形式
bool idnHostToAscii(std::string_view host, std::string& out) {
  out.clear();
  size_t pos = 0;
  while (true) {
    const size_t dot = host.find('.', pos);
    const std::string_view label =
        (dot == std::string_view::npos) ? host.substr(pos) : host.substr(pos, dot - pos);
    bool non_ascii = false;
    for (unsigned char c : label) {
      if (c >= 0x80) { non_ascii = true; break; }
    }
    if (!non_ascii) {
      out.append(label);
    } else if (!label.empty()) {
      std::vector<uint32_t> cps;
      if (!utf8ToCodePoints(label, cps)) return false;
      // punycode 会把 <0x80 的码点原样写进结果；主机名标签只允许字母/数字/连字符
      for (uint32_t c : cps) {
        if (c < 0x80 && !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) {
          return false;
        }
      }
      for (uint32_t& c : cps) c = unicodeSimpleLower(c);
      std::string enc = punycodeEncode(cps);
      if (enc.size() + 4 > 63) return false;
      out.append("xn--").append(enc);
    }
    if (dot == std::string_view::npos) break;
    out.push_back('.');
    pos = dot + 1;
  }
  return true;
}

}  // namespace

Result<ParsedUrl> parseHttpUrl(std::string_view raw_url) {
  for (unsigned char ch : raw_url) {
    if (ch <= 0x20 || ch == 0x7F) {
      return Error::make(ErrorDomain::Network, "INVALID_URL", "URL contains control characters or whitespace");
    }
  }
  const size_t scheme_end = raw_url.find("://");
  if (scheme_end == std::string_view::npos) {
    return Error::make(ErrorDomain::Network, "INVALID_URL", "URL missing scheme");
  }

  ParsedUrl out;
  out.scheme = toLowerAscii(raw_url.substr(0, scheme_end));
  if (out.scheme == "https") {
    out.is_https = true;
    out.port = 443;
  } else if (out.scheme == "http") {
    out.is_https = false;
    out.port = 80;
  } else {
    return Error::make(ErrorDomain::Network, "UNSUPPORTED_SCHEME",
                       "Only http:// and https:// URLs are supported");
  }

  std::string_view rest = raw_url.substr(scheme_end + 3);
  if (rest.empty()) {
    return Error::make(ErrorDomain::Network, "INVALID_URL", "URL missing host");
  }

  // Strip fragment (#...)
  const size_t hash_pos = rest.find('#');
  if (hash_pos != std::string_view::npos) {
    rest = rest.substr(0, hash_pos);
  }

  // Split authority and path/query
  const size_t slash_pos = rest.find_first_of("/?");
  std::string_view authority = (slash_pos == std::string_view::npos) ? rest : rest.substr(0, slash_pos);
  if (slash_pos == std::string_view::npos) {
    out.path_and_query = "/";
  } else if (rest[slash_pos] == '?') {
    out.path_and_query = "/" + std::string(rest.substr(slash_pos));
  } else {
    out.path_and_query = std::string(rest.substr(slash_pos));
  }

  // Reject embedded userinfo (user:pass@host) for security
  if (authority.find('@') != std::string_view::npos) {
    return Error::make(ErrorDomain::Network, "INVALID_URL", "URL userinfo is not permitted");
  }

  std::string_view port_str;
  if (!authority.empty() && authority.front() == '[') {
    const size_t close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos) {
      return Error::make(ErrorDomain::Network, "INVALID_URL", "Malformed IPv6 host literal");
    }
    // 方括号里必须是合法 IPv6 字面量（用 inet_pton 完整校验，[1:2]/[::::] 之类的半成品会被拒）
    const std::string_view ipv6_lit = authority.substr(1, close_bracket - 1);
    in6_addr v6_check{};
    const std::string ipv6_str(ipv6_lit);
    if (::inet_pton(AF_INET6, ipv6_str.c_str(), &v6_check) != 1) {
      return Error::make(ErrorDomain::Network, "INVALID_URL", "Malformed IPv6 host literal");
    }
    out.host = ipv6_str;
    if (close_bracket + 1 < authority.size()) {
      if (authority[close_bracket + 1] != ':') {
        return Error::make(ErrorDomain::Network, "INVALID_URL", "Unexpected trailing characters after IPv6 host");
      }
      port_str = authority.substr(close_bracket + 2);
    }
  } else {
    const size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      out.host = std::string(authority.substr(0, colon));
      port_str = authority.substr(colon + 1);
    } else {
      out.host = std::string(authority);
    }
  }

  if (out.host.empty()) {
    return Error::make(ErrorDomain::Network, "INVALID_URL", "URL host is empty");
  }
  for (char c : out.host) {
    if (std::isspace(static_cast<unsigned char>(c)) || c == '\0') {
      return Error::make(ErrorDomain::Network, "INVALID_URL", "URL host contains invalid whitespace");
    }
  }
  // IDN：非 ASCII 标签转 punycode 的 xn-- ASCII 形式
  {
    std::string ascii_host;
    if (!idnHostToAscii(out.host, ascii_host)) {
      return Error::make(ErrorDomain::Network, "INVALID_URL", "URL host is not valid IDN");
    }
    out.host = std::move(ascii_host);
  }

  if (!port_str.empty()) {
    uint32_t port_val = 0;
    for (char c : port_str) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        return Error::make(ErrorDomain::Network, "INVALID_URL", "URL port is not numeric");
      }
      port_val = port_val * 10u + static_cast<uint32_t>(c - '0');
      if (port_val > 65535u) {
        return Error::make(ErrorDomain::Network, "INVALID_URL", "URL port out of range");
      }
    }
    if (port_val == 0) {
      return Error::make(ErrorDomain::Network, "INVALID_URL", "URL port cannot be zero");
    }
    out.port = static_cast<uint16_t>(port_val);
  }

  return out;
}

bool isPublicIpLiteral(std::string_view ip) {
  if (ip.empty()) return false;
  std::string clean(ip);
  // Strip IPv6 zone index (%eth0)
  const size_t pct = clean.find('%');
  if (pct != std::string::npos) {
    clean.resize(pct);
  }

  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) {
    return isPublicIpv4(ntohl(v4.s_addr));
  }
  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) {
    return isPublicIpv6(v6.s6_addr);
  }
  return false;
}

bool isCloudMetadataHostOrIp(std::string_view host_or_ip) {
#if defined(_WIN32)
  ensureWinsock();
#endif
  if (host_or_ip.size() >= 2 && host_or_ip.front() == '[' && host_or_ip.back() == ']') {
    host_or_ip = host_or_ip.substr(1, host_or_ip.size() - 2);
  }
  if (host_or_ip.empty()) return false;

  std::string h = toLowerAscii(host_or_ip);
  while (!h.empty() && h.back() == '.') h.pop_back();
  if (h == "metadata" || h == "metadata.google.internal" ||
      h.ends_with(".metadata.google.internal")) {
    return true;
  }

  std::string clean(host_or_ip);
  if (const size_t pct = clean.find('%'); pct != std::string::npos) {
    clean.resize(pct);
  }
  in_addr v4{};
  if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) {
    return isCloudMetadataIpv4(ntohl(v4.s_addr));
  }
  in6_addr v6{};
  if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) {
    return isCloudMetadataIpv6(v6.s6_addr);
  }
  return false;
}

#if defined(_WIN32)
std::wstring utf8ToWideDns(const std::string& s) {
  if (s.empty()) return {};
  const int need = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (need <= 0) return {};
  std::wstring out(static_cast<size_t>(need), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), need);
  return out;
}

struct AsyncWinDnsState {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  DWORD err = 0;
  PADDRINFOEXW res = nullptr;
  HANDLE cancel_handle = nullptr;

  ~AsyncWinDnsState() {
    if (res != nullptr) {
      FreeAddrInfoExW(res);
      res = nullptr;
    }
  }
};

struct AsyncWinDnsOp {
  WSAOVERLAPPED ov{};  // 首成员确保完成回调可安全还原对象指针，且全部内核写回目标均位于堆上杜绝栈破坏
  std::shared_ptr<AsyncWinDnsState> state;
};

void CALLBACK onWinDnsComplete(DWORD err, DWORD, LPWSAOVERLAPPED lpov) {
  std::unique_ptr<AsyncWinDnsOp> op(reinterpret_cast<AsyncWinDnsOp*>(lpov));
  auto st = op->state;
  {
    std::scoped_lock lk(st->mu);
    st->err = err;
    st->done = true;
  }
  st->cv.notify_all();
}
#endif

Result<std::vector<ResolvedEndpoint>> resolveHost(
    std::string_view host,
    uint16_t port,
    bool require_public,
    int64_t timeout_ms,
    std::stop_token stop) {
#if defined(_WIN32)
  ensureWinsock();
#endif
  if (host.empty()) {
    return Error::make(ErrorDomain::Network, "INVALID_HOST", "Host is empty");
  }
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "DNS_CANCELLED", "DNS lookup cancelled");
  }

  // Direct IP literal fast-path
  in_addr v4{};
  in6_addr v6{};
  const std::string host_str(host);
  if (inet_pton(AF_INET, host_str.c_str(), &v4) == 1) {
    if (require_public && !isPublicIpv4(ntohl(v4.s_addr))) {
      return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                         "Blocked connection to non-public IPv4 address");
    }
    return std::vector<ResolvedEndpoint>{{host_str, false}};
  }
  if (inet_pton(AF_INET6, host_str.c_str(), &v6) == 1) {
    if (require_public && !isPublicIpv6(v6.s6_addr)) {
      return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                         "Blocked connection to non-public IPv6 address");
    }
    return std::vector<ResolvedEndpoint>{{host_str, true}};
  }

  const int64_t eff_timeout_ms = std::clamp<int64_t>(timeout_ms > 0 ? timeout_ms : 10'000, 500, 60'000);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout_ms);

#if defined(_WIN32)
  const std::wstring host_w = utf8ToWideDns(host_str);
  const std::wstring port_w = std::to_wstring(port);

  ADDRINFOEXW hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  auto state = std::make_shared<AsyncWinDnsState>();
  auto* op = new AsyncWinDnsOp{};
  op->state = state;

  const int rc = GetAddrInfoExW(
      host_w.c_str(), port_w.c_str(), NS_DNS, nullptr, &hints,
      &state->res, nullptr, &op->ov, &onWinDnsComplete, &state->cancel_handle);

  if (rc == WSA_IO_PENDING) {
    std::stop_callback stop_cb(stop, [state]() {
      {
        std::scoped_lock slk(state->mu);
      }
      state->cv.notify_all();
    });
    std::unique_lock lk(state->mu);
    const bool finished = state->cv.wait_until(lk, deadline, [&]() {
      return state->done || stop.stop_requested();
    });
    if (!state->done) {
      HANDLE cancel_h = state->cancel_handle;
      lk.unlock();
      if (cancel_h != nullptr) {
        (void)GetAddrInfoExCancel(&cancel_h);
      }
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "DNS_CANCELLED", "DNS lookup cancelled");
      }
      return Error::make(ErrorDomain::Network, "DNS_TIMEOUT",
                         "DNS lookup timed out for host: " + host_str, true);
    }
    (void)finished;
    if (state->err != 0 || state->res == nullptr) {
      return Error::make(ErrorDomain::Network, "DNS_FAILED",
                         "Failed to resolve host: " + host_str, true);
    }
  } else {
    // 同步完成（成功或失败）时内核不会触发完成回调，由当前线程立即释放 op
    delete op;
    if (rc != NO_ERROR || state->res == nullptr) {
      return Error::make(ErrorDomain::Network, "DNS_FAILED",
                         "Failed to resolve host: " + host_str, true);
    }
  }

  std::vector<ResolvedEndpoint> endpoints;
  for (PADDRINFOEXW p = state->res; p != nullptr; p = p->ai_next) {
    char buf[INET6_ADDRSTRLEN]{};
    if (p->ai_family == AF_INET) {
      const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
      if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
        if (require_public && !isPublicIpv4(ntohl(sin->sin_addr.s_addr))) {
          return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                             "Host resolved to non-public IPv4 address");
        }
        endpoints.push_back(ResolvedEndpoint{buf, false});
      }
    } else if (p->ai_family == AF_INET6) {
      const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(p->ai_addr);
      if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf))) {
        if (require_public && !isPublicIpv6(sin6->sin6_addr.s6_addr)) {
          return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                             "Host resolved to non-public IPv6 address");
        }
        endpoints.push_back(ResolvedEndpoint{buf, true});
      }
    }
  }
#else
  struct PosixDnsState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    int rc = 0;
    addrinfo* res = nullptr;
    ~PosixDnsState() {
      if (res) {
        freeaddrinfo(res);
        res = nullptr;
      }
    }
  };
  auto state = std::make_shared<PosixDnsState>();
  const std::string port_s = std::to_string(port);
  std::thread([state, host_str, port_s]() {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* raw_res = nullptr;
    const int rc = getaddrinfo(host_str.c_str(), port_s.c_str(), &hints, &raw_res);
    {
      std::scoped_lock lk(state->mu);
      state->rc = rc;
      state->res = raw_res;
      state->done = true;
    }
    state->cv.notify_all();
  }).detach();

  std::stop_callback stop_cb(stop, [state]() {
    {
      std::scoped_lock slk(state->mu);
    }
    state->cv.notify_all();
  });
  std::unique_lock lk(state->mu);
  state->cv.wait_until(lk, deadline, [&]() { return state->done || stop.stop_requested(); });
  if (!state->done) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "DNS_CANCELLED", "DNS lookup cancelled");
    }
    return Error::make(ErrorDomain::Network, "DNS_TIMEOUT",
                       "DNS lookup timed out for host: " + host_str, true);
  }
  if (state->rc != 0 || !state->res) {
    return Error::make(ErrorDomain::Network, "DNS_FAILED",
                       "Failed to resolve host: " + host_str, true);
  }

  std::vector<ResolvedEndpoint> endpoints;
  for (addrinfo* p = state->res; p != nullptr; p = p->ai_next) {
    char buf[INET6_ADDRSTRLEN]{};
    if (p->ai_family == AF_INET) {
      const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
      if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
        if (require_public && !isPublicIpv4(ntohl(sin->sin_addr.s_addr))) {
          return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                             "Host resolved to non-public IPv4 address");
        }
        endpoints.push_back(ResolvedEndpoint{buf, false});
      }
    } else if (p->ai_family == AF_INET6) {
      const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(p->ai_addr);
      if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf))) {
        if (require_public && !isPublicIpv6(sin6->sin6_addr.s6_addr)) {
          return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                             "Host resolved to non-public IPv6 address");
        }
        endpoints.push_back(ResolvedEndpoint{buf, true});
      }
    }
  }
#endif

  if (endpoints.empty()) {
    return Error::make(ErrorDomain::Network, "DNS_EMPTY", "Host resolved to no addresses", true);
  }
  return endpoints;
}

}  // namespace dsh::net
