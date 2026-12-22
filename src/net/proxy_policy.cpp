#include "net/proxy_policy.h"

#include "base/crypto.h"
#include "base/utf.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>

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

std::string_view trimAscii(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

int hexNibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string percentDecode(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hexNibble(s[i + 1]);
      const int lo = hexNibble(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

bool parseIpv4Bytes(std::string_view host, std::array<uint8_t, 4>& out) {
  std::string s(host);
  in_addr v4{};
  if (inet_pton(AF_INET, s.c_str(), &v4) != 1) return false;
  std::memcpy(out.data(), &v4.s_addr, 4);
  return true;
}

bool parseIpv6Bytes(std::string_view host, std::array<uint8_t, 16>& out) {
  std::string s(host);
  const size_t pct = s.find('%');
  if (pct != std::string::npos) s.resize(pct);
  in6_addr v6{};
  if (inet_pton(AF_INET6, s.c_str(), &v6) != 1) return false;
  std::memcpy(out.data(), v6.s6_addr, 16);
  return true;
}

bool matchCidrBits(const uint8_t* ip, const uint8_t* net, int prefix_bits, int total_bits) {
  if (prefix_bits < 0 || prefix_bits > total_bits) return false;
  const int full_bytes = prefix_bits / 8;
  const int rem_bits = prefix_bits % 8;
  if (full_bytes > 0 && std::memcmp(ip, net, static_cast<size_t>(full_bytes)) != 0) return false;
  if (rem_bits > 0) {
    const uint8_t mask = static_cast<uint8_t>(0xFFu << (8 - rem_bits));
    if ((ip[full_bytes] & mask) != (net[full_bytes] & mask)) return false;
  }
  return true;
}

// 判断单条 no_proxy 规则是否命中目标 (host, port)
bool matchesNoProxyRule(std::string_view raw_rule, std::string_view lower_host, uint16_t target_port) {
  std::string_view rule = trimAscii(raw_rule);
  if (rule.empty()) return false;
  if (rule == "*") return true;
  // "*.example.com" 与 ".example.com" 同义
  if (rule.starts_with("*.")) rule.remove_prefix(1);

  // 解析可选端口后缀（注意区分 IPv6 方括号 [::1]:8080 与 CIDR /24）
  std::optional<uint16_t> rule_port;
  if (rule.find('/') == std::string_view::npos) {
    size_t colon = std::string_view::npos;
    if (rule.front() == '[') {
      const size_t rb = rule.find(']');
      if (rb != std::string_view::npos && rb + 1 < rule.size() && rule[rb + 1] == ':') {
        colon = rb + 1;
      }
    } else if (rule.find(':') == rule.rfind(':')) {
      colon = rule.rfind(':');
    }
    if (colon != std::string_view::npos) {
      std::string_view ps = rule.substr(colon + 1);
      uint32_t pv = 0;
      bool ok = !ps.empty();
      for (char c : ps) {
        if (!std::isdigit(static_cast<unsigned char>(c))) { ok = false; break; }
        pv = pv * 10u + static_cast<uint32_t>(c - '0');
        if (pv > 65535u) { ok = false; break; }
      }
      if (ok && pv > 0) {
        rule_port = static_cast<uint16_t>(pv);
        rule = rule.substr(0, colon);
      }
    }
  }
  if (rule_port.has_value() && *rule_port != target_port) return false;

  if (rule.size() >= 2 && rule.front() == '[' && rule.back() == ']') {
    rule = rule.substr(1, rule.size() - 2);
  }
  if (rule.empty()) return false;

  // CIDR 匹配
  const size_t slash = rule.find('/');
  if (slash != std::string_view::npos) {
    std::string_view net_str = rule.substr(0, slash);
    std::string_view pfx_str = rule.substr(slash + 1);
    int pfx = 0;
    if (pfx_str.empty()) return false;
    for (char c : pfx_str) {
      if (!std::isdigit(static_cast<unsigned char>(c))) return false;
      pfx = pfx * 10 + (c - '0');
      if (pfx > 128) return false;
    }
    std::array<uint8_t, 4> ip4{}, net4{};
    if (parseIpv4Bytes(lower_host, ip4) && parseIpv4Bytes(net_str, net4)) {
      return matchCidrBits(ip4.data(), net4.data(), pfx, 32);
    }
    std::array<uint8_t, 16> ip6{}, net6{};
    if (parseIpv6Bytes(lower_host, ip6) && parseIpv6Bytes(net_str, net6)) {
      return matchCidrBits(ip6.data(), net6.data(), pfx, 128);
    }
    return false;
  }

  // 精确 IP 匹配
  std::array<uint8_t, 4> ip4{}, rule4{};
  if (parseIpv4Bytes(lower_host, ip4) && parseIpv4Bytes(rule, rule4)) {
    return ip4 == rule4;
  }
  std::array<uint8_t, 16> ip6{}, rule6{};
  if (parseIpv6Bytes(lower_host, ip6) && parseIpv6Bytes(rule, rule6)) {
    return ip6 == rule6;
  }

  // 域名后缀匹配（".example.com" 与 "example.com" 均匹配 example.com 及 *.example.com）
  std::string r_dom = toLowerAscii(rule.front() == '.' ? rule.substr(1) : rule);
  if (!r_dom.empty() && r_dom.back() == '.') r_dom.pop_back();
  std::string h_dom(lower_host);
  if (!h_dom.empty() && h_dom.back() == '.') h_dom.pop_back();
  if (r_dom.empty() || h_dom.empty()) return false;
  if (h_dom == r_dom) return true;
  if (h_dom.size() > r_dom.size() + 1 &&
      h_dom.ends_with(r_dom) &&
      h_dom[h_dom.size() - r_dom.size() - 1] == '.') {
    return true;
  }
  return false;
}

// 解析代理 URL（允许携带 user:pass@ 认证信息，支持 http://、https://、socks5://、socks5h://）
std::optional<ProxyEndpoint> parseProxyUrl(std::string_view raw) {
  std::string_view trimmed = trimAscii(raw);
  const size_t scheme_end = trimmed.find("://");
  if (scheme_end == std::string_view::npos) return std::nullopt;

  const std::string scheme = toLowerAscii(trimmed.substr(0, scheme_end));
  ProxyEndpoint out;
  std::string parse_scheme = "http";
  uint16_t default_port = 80;
  if (scheme == "http") {
    out.kind = ProxyKind::Http;
    out.is_https = false;
    default_port = 80;
  } else if (scheme == "https") {
    out.kind = ProxyKind::Https;
    out.is_https = true;
    parse_scheme = "https";
    default_port = 443;
  } else if (scheme == "socks5") {
    out.kind = ProxyKind::Socks5;
    default_port = 1080;
  } else if (scheme == "socks5h") {
    out.kind = ProxyKind::Socks5h;
    default_port = 1080;
  } else {
    return std::nullopt;
  }

  std::string_view rest = trimmed.substr(scheme_end + 3);
  const size_t slash = rest.find_first_of("/?#");
  std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
  if (authority.empty()) return std::nullopt;

  std::string_view hostport = authority;
  const size_t at = authority.rfind('@');
  if (at != std::string_view::npos) {
    std::string_view userinfo = authority.substr(0, at);
    hostport = authority.substr(at + 1);
    const size_t colon = userinfo.find(':');
    out.username = percentDecode(colon == std::string_view::npos ? userinfo : userinfo.substr(0, colon));
    out.password = colon == std::string_view::npos ? std::string{} : percentDecode(userinfo.substr(colon + 1));
    const std::string cred = out.username + ":" + out.password;
    out.proxy_auth_header = "Basic " + crypto::toBase64(std::span<const uint8_t>(
                                           reinterpret_cast<const uint8_t*>(cred.data()), cred.size()));
  }

  // 构造无 userinfo 的临时 URL 复用 parseHttpUrl 校验主机与端口
  const std::string clean_url = parse_scheme + "://" + std::string(hostport);
  auto parsed = parseHttpUrl(clean_url);
  if (!parsed) return std::nullopt;
  out.host = std::move(parsed.value().host);
  const bool explicit_port = (hostport.rfind(':') != std::string_view::npos) &&
                             (hostport.find(']') == std::string_view::npos || hostport.rfind(':') > hostport.find(']'));
  out.port = explicit_port ? parsed.value().port : default_port;
  return out;
}

}  // namespace

ProxyPolicy::ProxyPolicy(EnvLookup env) : env_(std::move(env)) {}

bool ProxyPolicy::isLoopbackHost(std::string_view host) {
  std::string h = toLowerAscii(host);
  if (!h.empty() && h.back() == '.') h.pop_back();
  if (h == "localhost" || h.ends_with(".localhost")) return true;

  std::array<uint8_t, 4> ip4{};
  if (parseIpv4Bytes(h, ip4)) {
    // 127.0.0.0/8 与 0.0.0.0（本机未指定地址）都视为本机，绕过代理
    return ip4[0] == 127 || (ip4[0] == 0 && ip4[1] == 0 && ip4[2] == 0 && ip4[3] == 0);
  }
  std::array<uint8_t, 16> ip6{};
  if (parseIpv6Bytes(h, ip6)) {
    bool high_zero = true;
    for (int i = 0; i < 15; ++i) {
      if (ip6[i] != 0) { high_zero = false; break; }
    }
    if (high_zero) return ip6[15] == 0 || ip6[15] == 1;  // :: 与 ::1
    // v4-mapped ::ffff:a.b.c.d：按内嵌 IPv4 判断
    bool mapped = true;
    for (int i = 0; i < 10; ++i) {
      if (ip6[i] != 0) { mapped = false; break; }
    }
    if (mapped && ip6[10] == 0xFF && ip6[11] == 0xFF) {
      return ip6[12] == 127 || (ip6[12] == 0 && ip6[13] == 0 && ip6[14] == 0 && ip6[15] == 0);
    }
  }
  return false;
}

std::optional<std::string> ProxyPolicy::defaultProcessEnv(std::string_view name) {
#if defined(_WIN32)
  const std::wstring wname = utf::utf8ToWide(name);
  wchar_t stack_buf[512];
  DWORD n = GetEnvironmentVariableW(wname.c_str(), stack_buf, 512);
  if (n == 0) return std::nullopt;
  if (n < 512) return utf::wideToUtf8(std::wstring_view(stack_buf, n));
  std::wstring heap_buf(n, L'\0');
  n = GetEnvironmentVariableW(wname.c_str(), heap_buf.data(), n + 1);
  if (n == 0) return std::nullopt;
  heap_buf.resize(n);
  return utf::wideToUtf8(heap_buf);
#else
  const std::string key(name);
  const char* val = std::getenv(key.c_str());
  if (!val || *val == '\0') return std::nullopt;
  return std::string(val);
#endif
}

std::optional<ProxyEndpoint> ProxyPolicy::selectFor(const ParsedUrl& target) const {
  if (!env_ || isLoopbackHost(target.host)) return std::nullopt;

  auto pickNonEmpty = [&](std::string_view lo, std::string_view hi) -> std::optional<std::string> {
    if (auto v = env_(lo); v.has_value() && !trimAscii(*v).empty()) return v;
    if (auto v = env_(hi); v.has_value() && !trimAscii(*v).empty()) return v;
    return std::nullopt;
  };

  const std::string lower_host = toLowerAscii(target.host);
  if (auto no_proxy = pickNonEmpty("no_proxy", "NO_PROXY"); no_proxy.has_value()) {
    // 条目可按逗号或空白（空格/制表符）分隔
    std::string_view s = *no_proxy;
    size_t pos = 0;
    while (pos < s.size()) {
      while (pos < s.size() && (s[pos] == ',' || s[pos] == ' ' || s[pos] == '\t')) ++pos;
      size_t end = pos;
      while (end < s.size() && s[end] != ',' && s[end] != ' ' && s[end] != '\t') ++end;
      if (end > pos && matchesNoProxyRule(s.substr(pos, end - pos), lower_host, target.port)) {
        return std::nullopt;
      }
      pos = end;
    }
  }

  // 优先级（对齐上游 policy.ts / undici）：协议专属变量 → ALL_PROXY → 仅 HTTPS 再回退 HTTP_PROXY
  // 专属变量已配置但协议非法时直接忽略且绝不回退（视为用户明确指定）
  std::optional<std::string> scheme_var =
      target.is_https ? pickNonEmpty("https_proxy", "HTTPS_PROXY")
                      : pickNonEmpty("http_proxy", "HTTP_PROXY");
  if (scheme_var.has_value()) return parseProxyUrl(*scheme_var);

  if (auto fallback = pickNonEmpty("all_proxy", "ALL_PROXY"); fallback.has_value()) {
    // 上游把非法 ALL_PROXY 视作未配置：仍可继续走 HTTPS→HTTP_PROXY 回退
    if (auto px = parseProxyUrl(*fallback); px.has_value()) return px;
  }
  if (target.is_https) {
    if (auto http_fb = pickNonEmpty("http_proxy", "HTTP_PROXY"); http_fb.has_value()) {
      return parseProxyUrl(*http_fb);
    }
  }
  return std::nullopt;
}

}  // namespace dsh::net
