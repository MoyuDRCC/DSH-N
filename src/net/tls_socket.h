#pragma once

#include "base/result.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::net {

struct TcpConnectSpec {
  std::string connect_ip;         // 已经过 resolveHost 产出的精确 IPv4/IPv6 字面量
  bool is_ipv6 = false;
  uint16_t connect_port = 0;
  int64_t timeout_ms = 15'000;
};

class ISocketStream {
public:
  virtual ~ISocketStream() = default;

  // 读取至多 buf.size() 字节；返回 0 表示对端正常关闭（EOF）
  virtual Result<size_t> readSome(std::span<char> buf, int64_t timeout_ms, std::stop_token stop) = 0;
  virtual Result<void> writeAll(std::string_view data, int64_t timeout_ms, std::stop_token stop) = 0;
  virtual void close() noexcept = 0;
};

// 建立非阻塞 IP 钉扎 TCP 连接（支持 std::stop_token 即时中断）
Result<std::unique_ptr<ISocketStream>> connectPinnedTcp(const TcpConnectSpec& spec, std::stop_token stop);

// 在已建立的字节流（直连 TCP 或 HTTP CONNECT 隧道）之上完成客户端 TLS 1.2/1.3 握手与主机名证书校验
Result<std::unique_ptr<ISocketStream>> upgradeClientTls(
    std::unique_ptr<ISocketStream> transport,
    std::string_view sni_hostname,
    int64_t handshake_timeout_ms,
    std::stop_token stop);

}  // namespace dsh::net
