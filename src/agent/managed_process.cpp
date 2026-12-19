#include "agent/managed_process.h"

#include "base/utf.h"

#include <algorithm>
#include <utility>

namespace dsh::agent {

RingStreamBuffer::RingStreamBuffer(size_t capacity)
    : cap_(std::max<size_t>(capacity, 64u * 1024u)) {}

void RingStreamBuffer::append(std::string_view chunk) {
  if (chunk.empty()) return;
  std::scoped_lock lk(mu_);
  if (chunk.size() >= cap_) {
    const std::string_view tail = chunk.substr(chunk.size() - cap_);
    base_offset_ += buf_.size() + (chunk.size() - tail.size());
    buf_.assign(tail);
    return;
  }
  if (buf_.size() + chunk.size() > cap_) {
    const size_t drop = (buf_.size() + chunk.size()) - cap_;
    buf_.erase(0, drop);
    base_offset_ += drop;
  }
  buf_.append(chunk);
}

std::string RingStreamBuffer::readDelta(uint64_t& cursor) const {
  std::string raw;
  {
    std::scoped_lock lk(mu_);
    const uint64_t end_off = base_offset_ + buf_.size();
    if (cursor >= end_off) {
      cursor = end_off;
      return {};
    }
    if (cursor < base_offset_) {
      raw = "[...earlier output overwritten by ring buffer...]\n" + buf_;
    } else {
      const size_t rel = static_cast<size_t>(cursor - base_offset_);
      raw = buf_.substr(rel);
    }
    cursor = end_off;
  }
  return utf::normalizePipeBytesToUtf8(raw);
}

std::string RingStreamBuffer::readAll() const {
  std::string raw;
  {
    std::scoped_lock lk(mu_);
    raw = buf_;
  }
  return utf::normalizePipeBytesToUtf8(raw);
}

std::string RingStreamBuffer::readTail(size_t max_bytes) const {
  std::string raw;
  {
    std::scoped_lock lk(mu_);
    if (buf_.size() <= max_bytes) {
      raw = buf_;
    } else {
      size_t start = buf_.size() - max_bytes;
      // 跳过从多字节字符中间开始的字节，避免生成无效 UTF-8。
      while (start < buf_.size() && (static_cast<unsigned char>(buf_[start]) & 0xC0u) == 0x80u) ++start;
      raw = buf_.substr(start);
    }
  }
  return utf::normalizePipeBytesToUtf8(raw);
}

uint64_t RingStreamBuffer::totalWritten() const noexcept {
  std::scoped_lock lk(mu_);
  return base_offset_ + buf_.size();
}

void ManagedProcess::setOnExitCallback(std::function<void(int exit_code)> cb) {
  int code_if_already_done = 0;
  bool call_immediately = false;
  {
    std::scoped_lock lk(exit_mu_);
    if (exited_) {
      code_if_already_done = exit_code_;
      call_immediately = true;
    } else {
      on_exit_cb_ = std::move(cb);
    }
  }
  if (call_immediately && cb) {
    cb(code_if_already_done);
  }
}

void ManagedProcess::notifyExited(int exit_code) {
  std::function<void(int)> cb;
  {
    std::scoped_lock lk(exit_mu_);
    if (exited_) return;
    exited_ = true;
    exit_code_ = exit_code;
    cb = std::move(on_exit_cb_);
  }
  exit_cv_.notify_all();
  if (cb) cb(exit_code);
}

}  // namespace dsh::agent
