#include "llm/provider_internal.h"
#include "llm/protocol_wire.h"
#include "llm/provider_catalog.h"
#include "llm/provider_login.h"
#include "llm/extended_protocols.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/log.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "base/utf.h"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <poll.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace dsh::llm::detail {

namespace {

struct DerValue {
  const uint8_t* data = nullptr;
  size_t size = 0;
};

bool derRead(const uint8_t*& ptr, const uint8_t* end, uint8_t expected, DerValue& out) {
  if (ptr >= end || *ptr++ != expected || ptr >= end) return false;
  size_t length = *ptr++;
  if (length & 0x80u) {
    const size_t n = length & 0x7fu;
    if (n == 0 || n > 4 || static_cast<size_t>(end - ptr) < n) return false;
    length = 0;
    for (size_t i = 0; i < n; ++i) length = (length << 8) | *ptr++;
  }
  if (static_cast<size_t>(end - ptr) < length) return false;
  out = {ptr, length};
  ptr += length;
  return true;
}

using BigLimbs = std::vector<uint32_t>;

void bigTrim(BigLimbs& value) {
  while (!value.empty() && value.back() == 0) value.pop_back();
}

int bigCmp(const BigLimbs& a, const BigLimbs& b) {
  if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
  for (size_t i = a.size(); i-- > 0;) {
    if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  }
  return 0;
}

BigLimbs bigFromBytes(std::string_view bytes) {
  BigLimbs out((bytes.size() + 3) / 4, 0);
  for (size_t i = 0; i < bytes.size(); ++i) {
    const size_t pos = bytes.size() - 1 - i;
    out[i / 4] |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[pos])) << ((i % 4) * 8);
  }
  bigTrim(out);
  return out;
}

std::string bigToBytes(const BigLimbs& value, size_t length) {
  std::string out(length, '\0');
  for (size_t i = 0; i < length; ++i) {
    const size_t limb = i / 4;
    const uint32_t word = limb < value.size() ? value[limb] : 0u;
    out[length - 1 - i] = static_cast<char>((word >> ((i % 4) * 8)) & 0xffu);
  }
  return out;
}

size_t bigBitLength(const BigLimbs& value) {
  if (value.empty()) return 0;
  size_t bits = (value.size() - 1) * 32;
  uint32_t top = value.back();
  while (top != 0) {
    ++bits;
    top >>= 1;
  }
  return bits;
}

void bigSubInPlace(BigLimbs& a, const BigLimbs& b) {
  uint64_t borrow = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const uint64_t bi = i < b.size() ? b[i] : 0u;
    const uint64_t ai = a[i];
    const uint64_t sub = bi + borrow;
    if (ai >= sub) {
      a[i] = static_cast<uint32_t>(ai - sub);
      borrow = 0;
    } else {
      a[i] = static_cast<uint32_t>((1ull << 32) + ai - sub);
      borrow = 1;
    }
  }
  bigTrim(a);
}

BigLimbs bigDoubleMod(const BigLimbs& value, const BigLimbs& mod) {
  BigLimbs out(value.size() + 1, 0);
  uint64_t carry = 0;
  for (size_t i = 0; i < value.size(); ++i) {
    const uint64_t cur = (static_cast<uint64_t>(value[i]) << 1) | carry;
    out[i] = static_cast<uint32_t>(cur);
    carry = cur >> 32;
  }
  out[value.size()] = static_cast<uint32_t>(carry);
  bigTrim(out);
  if (bigCmp(out, mod) >= 0) bigSubInPlace(out, mod);
  return out;
}

// Montgomery 乘法：用于服务账号的 RSA-SHA256 签名，避免引入外部大数依赖。
BigLimbs montMul(const BigLimbs& a, const BigLimbs& b, const BigLimbs& mod, uint32_t n0inv) {
  const size_t k = mod.size();
  std::vector<uint32_t> t(k + 2, 0);
  for (size_t i = 0; i < k; ++i) {
    const uint32_t bi = i < b.size() ? b[i] : 0u;
    uint64_t carry = 0;
    for (size_t j = 0; j < k; ++j) {
      const uint32_t aj = j < a.size() ? a[j] : 0u;
      const uint64_t cur = static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(aj) * bi + carry;
      t[j] = static_cast<uint32_t>(cur);
      carry = cur >> 32;
    }
    uint64_t cur = static_cast<uint64_t>(t[k]) + carry;
    t[k] = static_cast<uint32_t>(cur);
    t[k + 1] = static_cast<uint32_t>(cur >> 32);
    const uint32_t m = t[0] * n0inv;
    carry = 0;
    for (size_t j = 0; j < k; ++j) {
      cur = static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(m) * mod[j] + carry;
      t[j] = static_cast<uint32_t>(cur);
      carry = cur >> 32;
    }
    cur = static_cast<uint64_t>(t[k]) + carry;
    t[k] = static_cast<uint32_t>(cur);
    t[k + 1] += static_cast<uint32_t>(cur >> 32);
    for (size_t j = 0; j < k; ++j) t[j] = t[j + 1];
    t[k] = t[k + 1];
    t[k + 1] = 0;
  }
  BigLimbs out(t.begin(), t.end());
  bigTrim(out);
  while (bigCmp(out, mod) >= 0) bigSubInPlace(out, mod);
  out.resize(k, 0);
  return out;
}

bool parseRsaPrivateKey(const uint8_t* data, size_t size, BigLimbs& modulus, BigLimbs& exponent) {
  const uint8_t* ptr = data;
  const uint8_t* end = data + size;
  DerValue sequence;
  if (!derRead(ptr, end, 0x30, sequence)) return false;
  const uint8_t* q = sequence.data;
  const uint8_t* qend = sequence.data + sequence.size;
  DerValue version, n, e, d;
  if (!derRead(q, qend, 0x02, version) || !derRead(q, qend, 0x02, n) ||
      !derRead(q, qend, 0x02, e) || !derRead(q, qend, 0x02, d)) {
    return false;
  }
  modulus = bigFromBytes(std::string_view(reinterpret_cast<const char*>(n.data), n.size));
  exponent = bigFromBytes(std::string_view(reinterpret_cast<const char*>(d.data), d.size));
  return !modulus.empty() && !exponent.empty() && (modulus[0] & 1u) != 0;
}

bool loadRsaPrivateKeyFromPem(std::string_view pem, BigLimbs& modulus, BigLimbs& exponent) {
  const bool pkcs1 = pem.find("BEGIN RSA PRIVATE KEY") != std::string_view::npos;
  std::string base64;
  size_t pos = 0;
  while (pos <= pem.size()) {
    const size_t nl = pem.find('\n', pos);
    std::string line(pem.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.find("-----") == std::string::npos) base64 += line;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  const auto der = crypto::fromBase64(base64);
  if (!der.has_value() || der->empty()) return false;
  if (pkcs1) return parseRsaPrivateKey(der->data(), der->size(), modulus, exponent);
  const uint8_t* ptr = der->data();
  const uint8_t* end = ptr + der->size();
  DerValue top, version, algorithm, key;
  if (!derRead(ptr, end, 0x30, top)) return false;
  const uint8_t* q = top.data;
  const uint8_t* qend = top.data + top.size;
  if (!derRead(q, qend, 0x02, version) || !derRead(q, qend, 0x30, algorithm) ||
      !derRead(q, qend, 0x04, key)) {
    return false;
  }
  return parseRsaPrivateKey(key.data, key.size, modulus, exponent);
}

}  // namespace

// RS256 签名：EMSA-PKCS1-v1_5 + SHA-256。
std::optional<std::vector<uint8_t>> rsaSha256Sign(std::string_view pem, std::string_view message) {
  BigLimbs modulus;
  BigLimbs exponent;
  if (!loadRsaPrivateKeyFromPem(pem, modulus, exponent)) return std::nullopt;
  const size_t k = (bigBitLength(modulus) + 7) / 8;
  static constexpr uint8_t kDigestInfo[] = {
      0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
      0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
  if (k < sizeof(kDigestInfo) + 32 + 11) return std::nullopt;
  const auto digest = crypto::sha256(message);
  std::string em;
  em.reserve(k);
  em.push_back('\0');
  em.push_back('\x01');
  em.append(k - 3 - sizeof(kDigestInfo) - 32, '\xff');
  em.push_back('\0');
  em.append(reinterpret_cast<const char*>(kDigestInfo), sizeof(kDigestInfo));
  em.append(reinterpret_cast<const char*>(digest.data()), digest.size());

  uint32_t inv = 1;
  for (int i = 0; i < 5; ++i) inv *= 2u - modulus[0] * inv;
  const uint32_t n0inv = 0u - inv;

  BigLimbs rmod(1, 1);
  for (size_t i = 0; i < 8 * k; ++i) rmod = bigDoubleMod(rmod, modulus);
  BigLimbs r2 = rmod;
  for (size_t i = 0; i < 8 * k; ++i) r2 = bigDoubleMod(r2, modulus);

  const BigLimbs base = bigFromBytes(em);
  const BigLimbs base_mont = montMul(base, r2, modulus, n0inv);
  BigLimbs acc = rmod;
  const size_t bits = bigBitLength(exponent);
  for (size_t bit = bits; bit-- > 0;) {
    acc = montMul(acc, acc, modulus, n0inv);
    if (((exponent[bit / 32] >> (bit % 32)) & 1u) != 0) {
      acc = montMul(acc, base_mont, modulus, n0inv);
    }
  }
  const BigLimbs one(1, 1);
  const BigLimbs signature = montMul(acc, one, modulus, n0inv);
  const std::string bytes = bigToBytes(signature, k);
  return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

}  // namespace dsh::llm::detail
