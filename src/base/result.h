#pragma once

#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace dsh {

enum class ErrorDomain : uint8_t {
  Io,
  Format,
  LockContention,
  Credential,
  Network,
  Llm,
  Sandbox,
  Tool,
  Mcp,
  Cancelled,
  Internal,
};

inline constexpr std::string_view errorDomainName(ErrorDomain d) noexcept {
  switch (d) {
    case ErrorDomain::Io:             return "io";
    case ErrorDomain::Format:         return "format";
    case ErrorDomain::LockContention: return "lock_contention";
    case ErrorDomain::Credential:     return "credential";
    case ErrorDomain::Network:        return "network";
    case ErrorDomain::Llm:            return "llm";
    case ErrorDomain::Sandbox:        return "sandbox";
    case ErrorDomain::Tool:           return "tool";
    case ErrorDomain::Mcp:            return "mcp";
    case ErrorDomain::Cancelled:      return "cancelled";
    case ErrorDomain::Internal:       return "internal";
  }
  return "internal";
}

struct Error {
  ErrorDomain domain = ErrorDomain::Internal;
  std::string code;
  std::string message;
  bool retryable = false;
  std::optional<int64_t> retry_after_ms;
  // 结构化错误详情：触发错误的规范路径（当前用于 workspace/installation-directory）
  std::optional<std::string> path;

  static Error make(ErrorDomain d, std::string c, std::string msg,
                    bool retry = false, std::optional<int64_t> retry_after = std::nullopt,
                    std::optional<std::string> path = std::nullopt) {
    return Error{d, std::move(c), std::move(msg), retry, retry_after, std::move(path)};
  }
};

// C++20 零开销 Result<T>（兼容 MSVC / Zig Clang，不依赖 C++23 <expected>）
template <typename T>
class Result {
public:
  Result(T val) : storage_(std::in_place_index<0>, std::move(val)) {}
  Result(Error err) : storage_(std::in_place_index<1>, std::move(err)) {}

  bool ok() const noexcept { return storage_.index() == 0; }
  explicit operator bool() const noexcept { return ok(); }

  T& value() & {
    if (!ok()) throw std::logic_error("dsh::Result::value() called on error");
    return std::get<0>(storage_);
  }
  const T& value() const& {
    if (!ok()) throw std::logic_error("dsh::Result::value() called on error");
    return std::get<0>(storage_);
  }
  T&& value() && {
    if (!ok()) throw std::logic_error("dsh::Result::value() called on error");
    return std::get<0>(std::move(storage_));
  }

  T* operator->() { return &value(); }
  const T* operator->() const { return &value(); }
  T& operator*() & { return value(); }
  const T& operator*() const& { return value(); }

  Error& error() & {
    if (ok()) throw std::logic_error("dsh::Result::error() called on ok");
    return std::get<1>(storage_);
  }
  const Error& error() const& {
    if (ok()) throw std::logic_error("dsh::Result::error() called on ok");
    return std::get<1>(storage_);
  }

  T valueOr(T fallback) const& {
    return ok() ? std::get<0>(storage_) : std::move(fallback);
  }

private:
  std::variant<T, Error> storage_;
};

template <>
class Result<void> {
public:
  Result() noexcept = default;
  Result(Error err) : error_(std::move(err)) {}

  static Result success() noexcept { return Result{}; }

  bool ok() const noexcept { return !error_.has_value(); }
  explicit operator bool() const noexcept { return ok(); }

  const Error& error() const& {
    if (ok()) throw std::logic_error("dsh::Result<void>::error() called on ok");
    return *error_;
  }
  Error& error() & {
    if (ok()) throw std::logic_error("dsh::Result<void>::error() called on ok");
    return *error_;
  }

private:
  std::optional<Error> error_;
};

inline void secureWipeMemory(void* ptr, size_t len) noexcept {
  if (!ptr || len == 0) return;
  volatile unsigned char* p = static_cast<volatile unsigned char*>(ptr);
  while (len--) {
    *p++ = 0;
  }
}

// 仅可移动的密钥包装：析构强制擦除内存，禁用隐式日志序列化
class SecretString {
public:
  SecretString() noexcept = default;
  explicit SecretString(std::string raw) noexcept : data_(std::move(raw)) {}
  ~SecretString() { clear(); }

  SecretString(const SecretString&) = delete;
  SecretString& operator=(const SecretString&) = delete;

  // 用 swap 而不是 move 内部 string：std::string move 后源已为空，clear() 会因 size==0 跳过擦除，
  // 密钥字节会残留在 moved-from 的内联小缓冲（SSO）里。swap 零分配地转移缓冲，
  // 随后 other.clear() 擦掉换过去的内容（ctor 时为空）。
  SecretString(SecretString&& other) noexcept { data_.swap(other.data_); other.clear(); }
  SecretString& operator=(SecretString&& other) noexcept {
    if (this != &other) {
      clear();
      data_.swap(other.data_);
      other.clear();
    }
    return *this;
  }

  void clear() noexcept {
    if (!data_.empty()) {
      secureWipeMemory(data_.data(), data_.size());
      data_.clear();
    }
  }

  std::string_view expose() const noexcept { return data_; }
  bool empty() const noexcept { return data_.empty(); }
  size_t size() const noexcept { return data_.size(); }

private:
  std::string data_;
};

}  // namespace dsh
