#pragma once

#include "base/result.h"

#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::net {

struct ParsedUrl {
  std::string scheme;  // "http" or "https" (lowercase)
  std::string host;    // hostname or IP literal (without IPv6 brackets)
  uint16_t port = 0;
  std::string path_and_query;  // always starts with '/'
  bool is_https = false;
};

// 解析 HTTP(S) URL，拒绝其他协议与非法端口/主机名
Result<ParsedUrl> parseHttpUrl(std::string_view raw_url);

// SSRF 防护：判断 IPv4 / IPv6 字符串是否属于公网可路由地址
// 严格拒绝：环回、私有网段(RFC1918/ULA)、CGNAT(100.64/10)、链路本地/云元数据(169.254/16, fe80::/10)、
// 未指定(0.0.0.0/8, ::)、组播、广播以及 IPv4-mapped IPv6 (::ffff:127.0.0.1 等绕过形式)。
bool isPublicIpLiteral(std::string_view ip);

// 云元数据 (IMDS) 识别：覆盖云元数据域名、169.254.0.0/16（含 IPv4-mapped IPv6）、100.100.100.200 与 fd00:ec2::254
bool isCloudMetadataHostOrIp(std::string_view host_or_ip);

struct ResolvedEndpoint {
  std::string ip;
  bool is_ipv6 = false;
};

// 执行 DNS 解析并校验全部解析地址（支持超时与 stop_token 即时取消）；若 require_public=true 且存在任何非公网地址则 Fail-Closed 拒绝
Result<std::vector<ResolvedEndpoint>> resolveHost(
    std::string_view host,
    uint16_t port,
    bool require_public,
    int64_t timeout_ms = 10'000,
    std::stop_token stop = {});

}  // namespace dsh::net
