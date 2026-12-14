#pragma once

#include "net/url.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::net {

enum class ProxyKind : uint8_t {
  Http = 0,
  Https = 1,
  Socks5 = 2,   // 客户端本地解析 DNS 后向 SOCKS5 代理建连
  Socks5h = 3,  // 域名交由 SOCKS5 代理远端解析 (ATYP=0x03)
};

struct ProxyEndpoint {
  ProxyKind kind = ProxyKind::Http;
  bool is_https = false;
  std::string host;
  uint16_t port = 0;
  std::string username;
  std::string password;
  std::string proxy_auth_header;  // 若代理 URL 携带 user:pass，预生成 "Basic <base64>"

  bool isSocks5() const noexcept { return kind == ProxyKind::Socks5 || kind == ProxyKind::Socks5h; }
};

// 环境变量代理决策引擎（严格对齐 @deepseek-ai/util-http-proxy/policy.ts）：
// 1. Loopback 目标（localhost / *.localhost / 127.0.0.0/8 / ::1）恒定直连，忽略任何代理配置；
// 2. no_proxy > NO_PROXY：支持 '*'、IP 字面量、CIDR 网段、域名后缀（.example.com 匹配根域与子域）及可选 :port；
// 3. 变量优先级：https 目标取 https_proxy > HTTPS_PROXY；http 目标取 http_proxy > HTTP_PROXY；未配置时回退 all_proxy > ALL_PROXY；
// 4. 仅支持 http:// 与 https:// 代理；高优先级变量非空但协议非法时直接忽略，绝不回退至 all_proxy。
class ProxyPolicy {
public:
  using EnvLookup = std::function<std::optional<std::string>(std::string_view)>;

  explicit ProxyPolicy(EnvLookup env = defaultProcessEnv);

  std::optional<ProxyEndpoint> selectFor(const ParsedUrl& target) const;

  static bool isLoopbackHost(std::string_view host);
  static std::optional<std::string> defaultProcessEnv(std::string_view name);

private:
  EnvLookup env_;
};

}  // namespace dsh::net
