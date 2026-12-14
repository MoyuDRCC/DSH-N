#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::crypto {

using Sha1Digest = std::array<uint8_t, 20>;
using Sha256Digest = std::array<uint8_t, 32>;
using Sha512Digest = std::array<uint8_t, 64>;

// RFC 3174 标准 SHA-1（仅用于与原版 DSH 内容摘要协议对齐，不用于密码学安全场景）
Sha1Digest sha1(std::span<const uint8_t> bytes) noexcept;
Sha1Digest sha1(std::string_view text) noexcept;
std::string sha1Hex(std::string_view text);

// RFC 6234 标准 SHA-256（跨平台零外部依赖，析构自动擦除内部状态与分块缓冲）
class Sha256 {
public:
  Sha256() noexcept;
  ~Sha256() noexcept;
  Sha256(const Sha256&) noexcept = default;
  Sha256& operator=(const Sha256&) noexcept = default;
  void update(const void* data, size_t len) noexcept;
  void update(std::span<const uint8_t> bytes) noexcept;
  void update(std::string_view text) noexcept;
  Sha256Digest finalize() noexcept;
  void wipe() noexcept;

private:
  void compress(const uint8_t block[64]) noexcept;

  uint32_t state_[8]{};
  uint64_t bit_len_ = 0;
  uint8_t buf_[64]{};
  size_t buf_len_ = 0;
};

Sha256Digest sha256(std::span<const uint8_t> bytes) noexcept;
Sha256Digest sha256(std::string_view text) noexcept;
std::string toHexLower(std::span<const uint8_t> bytes);
std::string sha256Hex(std::string_view text);

// RFC 6234 标准流式 SHA-512（跨平台零外部依赖，支持 npm SRI sha512-<base64> 流式校验）
class Sha512 {
public:
  Sha512() noexcept;
  void update(const void* data, size_t len) noexcept;
  void update(std::span<const uint8_t> bytes) noexcept;
  void update(std::string_view text) noexcept;
  Sha512Digest finalize() noexcept;
  std::string finalizeBase64();

private:
  void compress(const uint8_t block[128]) noexcept;

  uint64_t state_[8]{};
  uint64_t bit_len_lo_ = 0;
  uint64_t bit_len_hi_ = 0;
  uint8_t buf_[128]{};
  size_t buf_len_ = 0;
};

Sha512Digest sha512(std::span<const uint8_t> bytes) noexcept;
Sha512Digest sha512(std::string_view text) noexcept;
std::string sha512Hex(std::string_view text);
std::string sha512Base64(std::string_view text);

// RFC 2104 标准 HMAC-SHA256（结束时使用 secureWipeMemory 擦除密钥派生栈缓冲）
Sha256Digest hmacSha256(std::string_view key, std::string_view message) noexcept;
std::string hmacSha256Hex(std::string_view key, std::string_view message);

// RFC 4648 §4 标准带填充 Base64 编解码（多模态图像载荷与协议帧专用）
std::string toBase64(std::span<const uint8_t> bytes);
std::optional<std::vector<uint8_t>> fromBase64(std::string_view encoded);

// RFC 4648 §5 无填充 Base64URL 编码（PKCE S256 与 OAuth state 专用）
std::string toBase64Url(std::span<const uint8_t> bytes);
std::string sha256Base64Url(std::string_view text);

// 恒定时间字符串比对（防止 OAuth callback state 时序侧信道泄漏）
bool constantTimeEquals(std::string_view a, std::string_view b) noexcept;

// 密码学安全随机字节（Windows BCryptGenRandom / Linux getrandom + /dev/urandom）
bool randomBytes(std::span<uint8_t> out) noexcept;
// 生成 RFC 4122 UUID v4（小写连字符格式）
std::string randomUuidV4();

// 防止编译器优化消除的内存敏感凭据擦除（Windows SecureZeroMemory / POSIX volatile 擦写）
void secureWipeMemory(void* ptr, size_t len) noexcept;

}  // namespace dsh::crypto
