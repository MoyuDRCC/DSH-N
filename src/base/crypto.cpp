#include "base/crypto.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <bcrypt.h>
#else
#  include <fcntl.h>
#  include <sys/random.h>
#  include <unistd.h>
#endif

namespace dsh::crypto {

namespace {

constexpr uint32_t kK[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr uint64_t kK512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

inline uint32_t rotl(uint32_t x, uint32_t n) noexcept {
  return (x << n) | (x >> (32u - n));
}

inline uint32_t rotr(uint32_t x, uint32_t n) noexcept {
  return (x >> n) | (x << (32u - n));
}

inline uint64_t rotr64(uint64_t x, uint32_t n) noexcept {
  return (x >> n) | (x << (64u - n));
}

void sha1Compress(uint32_t state[5], const uint8_t block[64]) noexcept {
  uint32_t w[80];
  for (int i = 0; i < 16; ++i) {
    w[i] = (uint32_t(block[i * 4]) << 24) |
           (uint32_t(block[i * 4 + 1]) << 16) |
           (uint32_t(block[i * 4 + 2]) << 8) |
           uint32_t(block[i * 4 + 3]);
  }
  for (int i = 16; i < 80; ++i) {
    w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  }
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
  for (int i = 0; i < 80; ++i) {
    uint32_t f = 0;
    uint32_t k = 0;
    if (i < 20) {
      f = (b & c) | ((~b) & d);
      k = 0x5A827999u;
    } else if (i < 40) {
      f = b ^ c ^ d;
      k = 0x6ED9EBA1u;
    } else if (i < 60) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8F1BBCDCu;
    } else {
      f = b ^ c ^ d;
      k = 0xCA62C1D6u;
    }
    const uint32_t temp = rotl(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotl(b, 30);
    b = a;
    a = temp;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
}

}  // namespace

Sha1Digest sha1(std::span<const uint8_t> bytes) noexcept {
  uint32_t state[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  const uint8_t* data = bytes.data();
  size_t len = bytes.size();
  const uint64_t bit_len = static_cast<uint64_t>(len) * 8u;
  while (len >= 64) {
    sha1Compress(state, data);
    data += 64;
    len -= 64;
  }
  uint8_t tail[64]{};
  if (len > 0) std::memcpy(tail, data, len);
  tail[len++] = 0x80u;
  if (len > 56) {
    sha1Compress(state, tail);
    std::memset(tail, 0, sizeof(tail));
  }
  for (int i = 0; i < 8; ++i) {
    tail[56 + i] = static_cast<uint8_t>((bit_len >> (56 - i * 8)) & 0xFFu);
  }
  sha1Compress(state, tail);

  Sha1Digest out{};
  for (int i = 0; i < 5; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>((state[i] >> 24) & 0xFFu);
    out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xFFu);
    out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xFFu);
    out[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xFFu);
  }
  return out;
}

Sha1Digest sha1(std::string_view text) noexcept {
  return sha1(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

std::string sha1Hex(std::string_view text) {
  const auto d = sha1(text);
  return toHexLower(d);
}

Sha256::Sha256() noexcept {
  state_[0] = 0x6a09e667u;
  state_[1] = 0xbb67ae85u;
  state_[2] = 0x3c6ef372u;
  state_[3] = 0xa54ff53au;
  state_[4] = 0x510e527fu;
  state_[5] = 0x9b05688cu;
  state_[6] = 0x1f83d9abu;
  state_[7] = 0x5be0cd19u;
}

Sha256::~Sha256() noexcept {
  wipe();
}

void Sha256::wipe() noexcept {
  secureWipeMemory(state_, sizeof(state_));
  secureWipeMemory(buf_, sizeof(buf_));
  bit_len_ = 0;
  buf_len_ = 0;
}

void Sha256::compress(const uint8_t block[64]) noexcept {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = (uint32_t(block[i * 4]) << 24) |
           (uint32_t(block[i * 4 + 1]) << 16) |
           (uint32_t(block[i * 4 + 2]) << 8) |
           uint32_t(block[i * 4 + 3]);
  }
  for (int i = 16; i < 64; ++i) {
    const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }

  uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
  uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];

  for (int i = 0; i < 64; ++i) {
    const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    const uint32_t ch = (e & f) ^ ((~e) & g);
    const uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
    const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t temp2 = S0 + maj;

    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }

  state_[0] += a;
  state_[1] += b;
  state_[2] += c;
  state_[3] += d;
  state_[4] += e;
  state_[5] += f;
  state_[6] += g;
  state_[7] += h;
  // 立即清零消息扩展调度表，避免 HMAC/HKDF 密钥块在栈帧残留
  secureWipeMemory(w, sizeof(w));
}

void Sha256::update(const void* data, size_t len) noexcept {
  if (!data || len == 0) return;
  update(std::span<const uint8_t>(static_cast<const uint8_t*>(data), len));
}

void Sha256::update(std::span<const uint8_t> bytes) noexcept {
  if (bytes.empty()) return;
  const uint8_t* data = bytes.data();
  size_t len = bytes.size();
  bit_len_ += static_cast<uint64_t>(len) * 8u;

  if (buf_len_ > 0) {
    const size_t take = (len < (64 - buf_len_)) ? len : (64 - buf_len_);
    std::memcpy(buf_ + buf_len_, data, take);
    buf_len_ += take;
    data += take;
    len -= take;
    if (buf_len_ == 64) {
      compress(buf_);
      buf_len_ = 0;
    }
  }
  while (len >= 64) {
    compress(data);
    data += 64;
    len -= 64;
  }
  if (len > 0) {
    std::memcpy(buf_, data, len);
    buf_len_ = len;
  }
}

void Sha256::update(std::string_view text) noexcept {
  update(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

Sha256Digest Sha256::finalize() noexcept {
  buf_[buf_len_++] = 0x80u;
  if (buf_len_ > 56) {
    std::memset(buf_ + buf_len_, 0, 64 - buf_len_);
    compress(buf_);
    buf_len_ = 0;
  }
  std::memset(buf_ + buf_len_, 0, 56 - buf_len_);
  for (int i = 0; i < 8; ++i) {
    buf_[56 + i] = static_cast<uint8_t>((bit_len_ >> (56 - i * 8)) & 0xFFu);
  }
  compress(buf_);

  Sha256Digest out{};
  for (int i = 0; i < 8; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xFFu);
    out[i * 4 + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xFFu);
    out[i * 4 + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xFFu);
    out[i * 4 + 3] = static_cast<uint8_t>(state_[i] & 0xFFu);
  }
  return out;
}

Sha256Digest sha256(std::span<const uint8_t> bytes) noexcept {
  Sha256 h;
  h.update(bytes);
  return h.finalize();
}

Sha256Digest sha256(std::string_view text) noexcept {
  Sha256 h;
  h.update(text);
  return h.finalize();
}

std::string toHexLower(std::span<const uint8_t> bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.resize(bytes.size() * 2);
  for (size_t i = 0; i < bytes.size(); ++i) {
    out[i * 2 + 0] = kHex[bytes[i] >> 4];
    out[i * 2 + 1] = kHex[bytes[i] & 0x0Fu];
  }
  return out;
}

std::string sha256Hex(std::string_view text) {
  const auto d = sha256(text);
  return toHexLower(d);
}

Sha512::Sha512() noexcept {
  state_[0] = 0x6a09e667f3bcc908ULL;
  state_[1] = 0xbb67ae8584caa73bULL;
  state_[2] = 0x3c6ef372fe94f82bULL;
  state_[3] = 0xa54ff53a5f1d36f1ULL;
  state_[4] = 0x510e527fade682d1ULL;
  state_[5] = 0x9b05688c2b3e6c1fULL;
  state_[6] = 0x1f83d9abfb41bd6bULL;
  state_[7] = 0x5be0cd19137e2179ULL;
}

void Sha512::compress(const uint8_t block[128]) noexcept {
  uint64_t w[80];
  for (int i = 0; i < 16; ++i) {
    const int off = i * 8;
    w[i] = (static_cast<uint64_t>(block[off + 0]) << 56) |
           (static_cast<uint64_t>(block[off + 1]) << 48) |
           (static_cast<uint64_t>(block[off + 2]) << 40) |
           (static_cast<uint64_t>(block[off + 3]) << 32) |
           (static_cast<uint64_t>(block[off + 4]) << 24) |
           (static_cast<uint64_t>(block[off + 5]) << 16) |
           (static_cast<uint64_t>(block[off + 6]) << 8) |
           static_cast<uint64_t>(block[off + 7]);
  }
  for (int i = 16; i < 80; ++i) {
    const uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
    const uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }

  uint64_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
  uint64_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];

  for (int i = 0; i < 80; ++i) {
    const uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
    const uint64_t ch = (e & f) ^ ((~e) & g);
    const uint64_t temp1 = h + S1 + ch + kK512[i] + w[i];
    const uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
    const uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint64_t temp2 = S0 + maj;

    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }

  state_[0] += a;
  state_[1] += b;
  state_[2] += c;
  state_[3] += d;
  state_[4] += e;
  state_[5] += f;
  state_[6] += g;
  state_[7] += h;
  // 立即清零消息扩展调度表，避免 HMAC/HKDF 密钥块在栈帧残留
  secureWipeMemory(w, sizeof(w));
}

void Sha512::update(const void* data, size_t len) noexcept {
  if (!data || len == 0) return;
  update(std::span<const uint8_t>(static_cast<const uint8_t*>(data), len));
}

void Sha512::update(std::span<const uint8_t> bytes) noexcept {
  if (bytes.empty()) return;
  const uint8_t* data = bytes.data();
  size_t len = bytes.size();

  // 维护 RFC 6234 要求的 128 位消息总比特长度
  const uint64_t add_lo = static_cast<uint64_t>(len) << 3;
  const uint64_t add_hi = static_cast<uint64_t>(len) >> 61;
  bit_len_lo_ += add_lo;
  if (bit_len_lo_ < add_lo) ++bit_len_hi_;
  bit_len_hi_ += add_hi;

  if (buf_len_ > 0) {
    const size_t take = (len < (128 - buf_len_)) ? len : (128 - buf_len_);
    std::memcpy(buf_ + buf_len_, data, take);
    buf_len_ += take;
    data += take;
    len -= take;
    if (buf_len_ == 128) {
      compress(buf_);
      buf_len_ = 0;
    }
  }
  while (len >= 128) {
    compress(data);
    data += 128;
    len -= 128;
  }
  if (len > 0) {
    std::memcpy(buf_, data, len);
    buf_len_ = len;
  }
}

void Sha512::update(std::string_view text) noexcept {
  if (text.empty()) return;
  update(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

Sha512Digest Sha512::finalize() noexcept {
  buf_[buf_len_++] = 0x80u;
  if (buf_len_ > 112) {
    std::memset(buf_ + buf_len_, 0, 128 - buf_len_);
    compress(buf_);
    buf_len_ = 0;
  }
  std::memset(buf_ + buf_len_, 0, 112 - buf_len_);
  for (int i = 0; i < 8; ++i) {
    buf_[112 + i] = static_cast<uint8_t>((bit_len_hi_ >> (56 - i * 8)) & 0xFFu);
    buf_[120 + i] = static_cast<uint8_t>((bit_len_lo_ >> (56 - i * 8)) & 0xFFu);
  }
  compress(buf_);

  Sha512Digest out{};
  for (int i = 0; i < 8; ++i) {
    for (int j = 0; j < 8; ++j) {
      out[i * 8 + j] = static_cast<uint8_t>((state_[i] >> (56 - j * 8)) & 0xFFu);
    }
  }
  return out;
}

std::string Sha512::finalizeBase64() {
  const auto d = finalize();
  return toBase64(d);
}

Sha512Digest sha512(std::span<const uint8_t> bytes) noexcept {
  Sha512 h;
  h.update(bytes);
  return h.finalize();
}

Sha512Digest sha512(std::string_view text) noexcept {
  Sha512 h;
  h.update(text);
  return h.finalize();
}

std::string sha512Hex(std::string_view text) {
  const auto d = sha512(text);
  return toHexLower(d);
}

std::string sha512Base64(std::string_view text) {
  const auto d = sha512(text);
  return toBase64(d);
}

Sha256Digest hmacSha256(std::span<const uint8_t> key, std::span<const uint8_t> message) noexcept {
  // RFC 2104：SHA-256 分组长度 B = 64 字节
  uint8_t key_block[64]{};
  if (key.size() > sizeof(key_block)) {
    Sha256Digest hashed_key = sha256(key);
    std::memcpy(key_block, hashed_key.data(), hashed_key.size());
    secureWipeMemory(hashed_key.data(), hashed_key.size());
  } else if (!key.empty()) {
    std::memcpy(key_block, key.data(), key.size());
  }

  uint8_t ipad[64]{};
  uint8_t opad[64]{};
  for (size_t i = 0; i < sizeof(key_block); ++i) {
    ipad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36u);
    opad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5cu);
  }

  Sha256 inner;
  inner.update(ipad);
  inner.update(message);
  Sha256Digest inner_digest = inner.finalize();
  inner.wipe();

  Sha256 outer;
  outer.update(opad);
  outer.update(inner_digest);
  const Sha256Digest out = outer.finalize();
  outer.wipe();

  // 擦除所有与密钥相关的中间栈缓冲，防止敏感密钥残留在栈内存中
  secureWipeMemory(key_block, sizeof(key_block));
  secureWipeMemory(ipad, sizeof(ipad));
  secureWipeMemory(opad, sizeof(opad));
  secureWipeMemory(inner_digest.data(), inner_digest.size());
  return out;
}

Sha256Digest hmacSha256(std::string_view key, std::string_view message) noexcept {
  return hmacSha256(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(key.data()), key.size()),
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(message.data()), message.size()));
}

std::string hmacSha256Hex(std::string_view key, std::string_view message) {
  const auto d = hmacSha256(key, message);
  return toHexLower(d);
}

std::vector<uint8_t> hkdfSha256(std::span<const uint8_t> ikm,
                                std::span<const uint8_t> salt,
                                std::string_view info,
                                size_t out_len) {
  constexpr size_t kHashLen = 32;
  if (out_len == 0 || out_len > 255u * kHashLen) return {};

  // RFC 5869 §2.2 Extract：salt 为空时以 32 字节全 0 替代
  uint8_t zero_salt[kHashLen]{};
  const std::span<const uint8_t> eff_salt = salt.empty() ? std::span<const uint8_t>(zero_salt) : salt;
  Sha256Digest prk = hmacSha256(eff_salt, ikm);

  // RFC 5869 §2.3 Expand：按 32 字节分组迭代生成派生密钥材料
  std::vector<uint8_t> okm;
  okm.reserve(out_len);
  Sha256Digest prev_t{};
  std::vector<uint8_t> step_in;
  step_in.reserve(kHashLen + info.size() + 1u);

  const size_t rounds = (out_len + kHashLen - 1u) / kHashLen;
  for (size_t i = 1; i <= rounds; ++i) {
    step_in.clear();
    if (i > 1) {
      step_in.insert(step_in.end(), prev_t.begin(), prev_t.end());
    }
    if (!info.empty()) {
      const auto* p = reinterpret_cast<const uint8_t*>(info.data());
      step_in.insert(step_in.end(), p, p + info.size());
    }
    step_in.push_back(static_cast<uint8_t>(i));
    prev_t = hmacSha256(std::span<const uint8_t>(prk), std::span<const uint8_t>(step_in));
    const size_t take = std::min(kHashLen, out_len - okm.size());
    okm.insert(okm.end(), prev_t.begin(), prev_t.begin() + static_cast<ptrdiff_t>(take));
  }

  secureWipeMemory(prk.data(), prk.size());
  secureWipeMemory(prev_t.data(), prev_t.size());
  if (!step_in.empty()) secureWipeMemory(step_in.data(), step_in.size());
  return okm;
}

#if defined(_WIN32)
namespace {

struct CngAesGcmAlg {
  BCRYPT_ALG_HANDLE handle = nullptr;
  DWORD key_obj_len = 0;

  ~CngAesGcmAlg() {
    if (handle) BCryptCloseAlgorithmProvider(handle, 0);
  }
};

const CngAesGcmAlg& getCngAesGcmAlg() {
  static CngAesGcmAlg s_alg;
  static std::once_flag s_once;
  std::call_once(s_once, []() {
    BCRYPT_ALG_HANDLE h = nullptr;
    if (BCryptOpenAlgorithmProvider(&h, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0 || !h) return;
    if (BCryptSetProperty(h, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                          static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_GCM)), 0) < 0) {
      BCryptCloseAlgorithmProvider(h, 0);
      return;
    }
    DWORD obj_len = 0;
    DWORD cb = 0;
    if (BCryptGetProperty(h, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0) < 0 ||
        obj_len == 0) {
      BCryptCloseAlgorithmProvider(h, 0);
      return;
    }
    s_alg.handle = h;
    s_alg.key_obj_len = obj_len;
  });
  return s_alg;
}

struct ScopedCngKey {
  BCRYPT_KEY_HANDLE key = nullptr;
  std::vector<uint8_t> key_obj;

  bool init(const CngAesGcmAlg& alg, std::span<const uint8_t, 32> raw_key) {
    if (!alg.handle || alg.key_obj_len == 0) return false;
    key_obj.resize(alg.key_obj_len);
    const NTSTATUS st = BCryptGenerateSymmetricKey(
        alg.handle, &key, key_obj.data(), static_cast<ULONG>(key_obj.size()),
        const_cast<PUCHAR>(raw_key.data()), static_cast<ULONG>(raw_key.size()), 0);
    return st >= 0 && key != nullptr;
  }

  ~ScopedCngKey() {
    if (key) BCryptDestroyKey(key);
    if (!key_obj.empty()) secureWipeMemory(key_obj.data(), key_obj.size());
  }
};

}  // namespace
#endif

bool aes256GcmEncrypt(std::span<const uint8_t, 32> key,
                      std::span<const uint8_t, 12> nonce,
                      std::span<const uint8_t> aad,
                      std::span<const uint8_t> plaintext,
                      std::vector<uint8_t>& out_ciphertext,
                      AesGcmTag& out_tag) {
  out_ciphertext.clear();
  out_tag.fill(0);
#if defined(_WIN32)
  if (plaintext.size() > static_cast<size_t>(std::numeric_limits<ULONG>::max()) ||
      aad.size() > static_cast<size_t>(std::numeric_limits<ULONG>::max())) {
    return false;
  }
  const auto& alg = getCngAesGcmAlg();
  ScopedCngKey sk;
  if (!sk.init(alg, key)) return false;

  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
  BCRYPT_INIT_AUTH_MODE_INFO(info);
  info.pbNonce = const_cast<PUCHAR>(nonce.data());
  info.cbNonce = static_cast<ULONG>(nonce.size());
  info.pbAuthData = aad.empty() ? nullptr : const_cast<PUCHAR>(aad.data());
  info.cbAuthData = static_cast<ULONG>(aad.size());
  info.pbTag = out_tag.data();
  info.cbTag = static_cast<ULONG>(out_tag.size());

  out_ciphertext.resize(plaintext.size());
  uint8_t dummy = 0;
  PUCHAR in_ptr = plaintext.empty() ? &dummy : const_cast<PUCHAR>(plaintext.data());
  PUCHAR out_ptr = out_ciphertext.empty() ? &dummy : out_ciphertext.data();
  ULONG cb_result = 0;
  const NTSTATUS st = BCryptEncrypt(sk.key, in_ptr, static_cast<ULONG>(plaintext.size()), &info, nullptr, 0,
                                    out_ptr, static_cast<ULONG>(out_ciphertext.size()), &cb_result, 0);
  if (st < 0 || cb_result != plaintext.size()) {
    out_ciphertext.clear();
    out_tag.fill(0);
    return false;
  }
  return true;
#else
  (void)key; (void)nonce; (void)aad; (void)plaintext;
  return false;
#endif
}

bool aes256GcmDecrypt(std::span<const uint8_t, 32> key,
                      std::span<const uint8_t, 12> nonce,
                      std::span<const uint8_t> aad,
                      std::span<const uint8_t> ciphertext,
                      std::span<const uint8_t, 16> tag,
                      std::vector<uint8_t>& out_plaintext) {
  out_plaintext.clear();
#if defined(_WIN32)
  if (ciphertext.size() > static_cast<size_t>(std::numeric_limits<ULONG>::max()) ||
      aad.size() > static_cast<size_t>(std::numeric_limits<ULONG>::max())) {
    return false;
  }
  const auto& alg = getCngAesGcmAlg();
  ScopedCngKey sk;
  if (!sk.init(alg, key)) return false;

  AesGcmTag tag_copy{};
  std::memcpy(tag_copy.data(), tag.data(), tag_copy.size());

  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
  BCRYPT_INIT_AUTH_MODE_INFO(info);
  info.pbNonce = const_cast<PUCHAR>(nonce.data());
  info.cbNonce = static_cast<ULONG>(nonce.size());
  info.pbAuthData = aad.empty() ? nullptr : const_cast<PUCHAR>(aad.data());
  info.cbAuthData = static_cast<ULONG>(aad.size());
  info.pbTag = tag_copy.data();
  info.cbTag = static_cast<ULONG>(tag_copy.size());

  out_plaintext.resize(ciphertext.size());
  uint8_t dummy = 0;
  PUCHAR in_ptr = ciphertext.empty() ? &dummy : const_cast<PUCHAR>(ciphertext.data());
  PUCHAR out_ptr = out_plaintext.empty() ? &dummy : out_plaintext.data();
  ULONG cb_result = 0;
  const NTSTATUS st = BCryptDecrypt(sk.key, in_ptr, static_cast<ULONG>(ciphertext.size()), &info, nullptr, 0,
                                    out_ptr, static_cast<ULONG>(out_plaintext.size()), &cb_result, 0);
  secureWipeMemory(tag_copy.data(), tag_copy.size());
  if (st < 0 || cb_result != ciphertext.size()) {
    if (!out_plaintext.empty()) secureWipeMemory(out_plaintext.data(), out_plaintext.size());
    out_plaintext.clear();
    return false;
  }
  return true;
#else
  (void)key; (void)nonce; (void)aad; (void)ciphertext; (void)tag;
  return false;
#endif
}

std::string toBase64(std::span<const uint8_t> bytes) {
  static constexpr char kAlpha[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= bytes.size()) {
    const uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                       (static_cast<uint32_t>(bytes[i + 1]) << 8) |
                       static_cast<uint32_t>(bytes[i + 2]);
    out.push_back(kAlpha[(v >> 18) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 12) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 6) & 0x3Fu]);
    out.push_back(kAlpha[v & 0x3Fu]);
    i += 3;
  }
  const size_t rem = bytes.size() - i;
  if (rem == 1) {
    const uint32_t v = static_cast<uint32_t>(bytes[i]) << 16;
    out.push_back(kAlpha[(v >> 18) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 12) & 0x3Fu]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                       (static_cast<uint32_t>(bytes[i + 1]) << 8);
    out.push_back(kAlpha[(v >> 18) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 12) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 6) & 0x3Fu]);
    out.push_back('=');
  }
  return out;
}

std::optional<std::vector<uint8_t>> fromBase64(std::string_view encoded) {
  auto decodeSextet = [](unsigned char c) noexcept -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  };

  std::vector<uint8_t> out;
  out.reserve((encoded.size() * 3) / 4);
  uint32_t val = 0;
  int bits = -8;
  size_t pad_count = 0;
  for (unsigned char c : encoded) {
    if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
    if (c == '=') {
      ++pad_count;
      continue;
    }
    if (pad_count > 0) return std::nullopt;
    const int d = decodeSextet(c);
    if (d < 0) return std::nullopt;
    val = (val << 6) | static_cast<uint32_t>(d);
    bits += 6;
    if (bits >= 0) {
      out.push_back(static_cast<uint8_t>((val >> bits) & 0xFFu));
      bits -= 8;
    }
  }
  // 4k+1 个非填充字符（bits==-2）必然截断；按 RFC 4648 §3.5 拒绝非零冗余填充位及错误 '=' 数量
  if (bits == -2) return std::nullopt;
  if (bits == -4 && (val & 0x0Fu) != 0) return std::nullopt;
  if (bits == -6 && (val & 0x03u) != 0) return std::nullopt;
  if (pad_count > 0) {
    const size_t expected_pad = (bits == -4) ? 2u : ((bits == -6) ? 1u : 0u);
    if (expected_pad == 0 || pad_count != expected_pad) return std::nullopt;
  }
  return out;
}

std::string toBase64Url(std::span<const uint8_t> bytes) {
  static constexpr char kAlpha[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve((bytes.size() * 4 + 2) / 3);
  size_t i = 0;
  while (i + 3 <= bytes.size()) {
    const uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                       (static_cast<uint32_t>(bytes[i + 1]) << 8) |
                       static_cast<uint32_t>(bytes[i + 2]);
    out.push_back(kAlpha[(v >> 18) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 12) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 6) & 0x3Fu]);
    out.push_back(kAlpha[v & 0x3Fu]);
    i += 3;
  }
  const size_t rem = bytes.size() - i;
  if (rem == 1) {
    const uint32_t v = static_cast<uint32_t>(bytes[i]) << 16;
    out.push_back(kAlpha[(v >> 18) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 12) & 0x3Fu]);
  } else if (rem == 2) {
    const uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                       (static_cast<uint32_t>(bytes[i + 1]) << 8);
    out.push_back(kAlpha[(v >> 18) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 12) & 0x3Fu]);
    out.push_back(kAlpha[(v >> 6) & 0x3Fu]);
  }
  return out;
}

std::string sha256Base64Url(std::string_view text) {
  const auto d = sha256(text);
  return toBase64Url(d);
}

bool constantTimeEquals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  volatile uint8_t diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff = static_cast<uint8_t>(diff | (static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i])));
  }
  return diff == 0;
}

bool randomBytes(std::span<uint8_t> out) noexcept {
  if (out.empty()) return true;
#if defined(_WIN32)
  const NTSTATUS st = BCryptGenRandom(
      nullptr, out.data(), static_cast<ULONG>(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  return st >= 0;
#else
  size_t done = 0;
  while (done < out.size()) {
    const ssize_t n = ::getrandom(out.data() + done, out.size() - done, 0);
    if (n > 0) {
      done += static_cast<size_t>(n);
      continue;
    }
    break;
  }
  if (done == out.size()) return true;
  const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  while (done < out.size()) {
    const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
    if (n <= 0) {
      ::close(fd);
      return false;
    }
    done += static_cast<size_t>(n);
  }
  ::close(fd);
  return true;
#endif
}

std::string randomUuidV4() {
  uint8_t b[16]{};
  randomBytes(b);
  b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u);  // version 4
  b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);  // variant RFC 4122
  const std::string hex = toHexLower(b);
  std::string out;
  out.reserve(36);
  out.append(hex, 0, 8);
  out.push_back('-');
  out.append(hex, 8, 4);
  out.push_back('-');
  out.append(hex, 12, 4);
  out.push_back('-');
  out.append(hex, 16, 4);
  out.push_back('-');
  out.append(hex, 20, 12);
  return out;
}

void secureWipeMemory(void* ptr, size_t len) noexcept {
  if (!ptr || len == 0) return;
#if defined(_WIN32)
  SecureZeroMemory(ptr, len);
#else
  volatile unsigned char* p = static_cast<volatile unsigned char*>(ptr);
  while (len-- > 0) {
    *p++ = 0;
  }
#endif
}

}  // namespace dsh::crypto
