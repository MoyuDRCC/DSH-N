#include "proto/rpc/stdio_frame_channel.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#endif

namespace dsh::proto::rpc {

namespace {

std::string_view trimAsciiCrLf(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
    sv.remove_suffix(1);
  }
  return sv;
}

bool startsWithIgnoreCase(std::string_view text, std::string_view prefix) noexcept {
  if (text.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(text[i]);
    const unsigned char b = static_cast<unsigned char>(prefix[i]);
    if (std::tolower(a) != std::tolower(b)) return false;
  }
  return true;
}

}  // namespace

StdioFrameChannel::StdioFrameChannel() {
#ifndef _WIN32
  const int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (efd >= 0) {
    stop_fd_read_ = efd;
    stop_fd_write_ = efd;
  } else {
    int fds[2]{-1, -1};
    if (::pipe(fds) == 0) {
      ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
      ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
      ::fcntl(fds[0], F_SETFL, O_NONBLOCK);
      ::fcntl(fds[1], F_SETFL, O_NONBLOCK);
      stop_fd_read_ = fds[0];
      stop_fd_write_ = fds[1];
    }
  }
#endif
}

StdioFrameChannel::StdioFrameChannel(WriteOverride custom_writer)
    : StdioFrameChannel() {
  custom_writer_ = std::move(custom_writer);
}

StdioFrameChannel::StdioFrameChannel(ReadOverride custom_reader,
                                     WriteOverride custom_writer,
                                     CloseOverride custom_closer)
    : StdioFrameChannel() {
  custom_reader_ = std::move(custom_reader);
  custom_writer_ = std::move(custom_writer);
  custom_closer_ = std::move(custom_closer);
}

StdioFrameChannel::~StdioFrameChannel() {
  close();
#ifdef _WIN32
  std::scoped_lock lk(reader_thread_mu_);
  if (reader_thread_handle_ != nullptr) {
    CloseHandle(static_cast<HANDLE>(reader_thread_handle_));
    reader_thread_handle_ = nullptr;
  }
#else
  if (stop_fd_write_ >= 0 && stop_fd_write_ != stop_fd_read_) {
    ::close(stop_fd_write_);
  }
  if (stop_fd_read_ >= 0) {
    ::close(stop_fd_read_);
  }
  stop_fd_read_ = -1;
  stop_fd_write_ = -1;
#endif
}

void StdioFrameChannel::hardenProcessStdioForRpc() noexcept {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
  if (HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
      hin != nullptr && hin != INVALID_HANDLE_VALUE) {
    SetHandleInformation(hin, HANDLE_FLAG_INHERIT, 0);
  }
  if (HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
      hout != nullptr && hout != INVALID_HANDLE_VALUE) {
    SetHandleInformation(hout, HANDLE_FLAG_INHERIT, 0);
  }
#endif
}

std::optional<std::string> StdioFrameChannel::tryExtractBufferedFrame() {
  while (!read_buf_.empty()) {
    // 跳过前导空行
    size_t first_non_ws = 0;
    while (first_non_ws < read_buf_.size() &&
           (read_buf_[first_non_ws] == '\r' || read_buf_[first_non_ws] == '\n' ||
            read_buf_[first_non_ws] == ' ' || read_buf_[first_non_ws] == '\t')) {
      ++first_non_ws;
    }
    if (first_non_ws > 0) {
      read_buf_.erase(0, first_non_ws);
      if (read_buf_.empty()) return std::nullopt;
    }

    // 兼容可选的 Content-Length 头帧格式
    if (startsWithIgnoreCase(read_buf_, "Content-Length:")) {
      size_t header_end = read_buf_.find("\r\n\r\n");
      size_t sep_len = 4;
      if (header_end == std::string::npos) {
        header_end = read_buf_.find("\n\n");
        sep_len = 2;
      }
      if (header_end == std::string::npos) {
        return std::nullopt;
      }

      const std::string_view header_block(read_buf_.data(), header_end);
      size_t content_len = 0;
      bool parsed_len = false;
      size_t pos = 0;
      while (pos <= header_block.size()) {
        const size_t nl = header_block.find('\n', pos);
        const std::string_view line = trimAsciiCrLf(
            header_block.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos));
        if (startsWithIgnoreCase(line, "Content-Length:")) {
          const std::string_view num_sv = trimAsciiCrLf(line.substr(15));
          auto [ptr, ec] = std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), content_len);
          if (ec == std::errc{} && ptr == num_sv.data() + num_sv.size()) {
            parsed_len = true;
          }
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
      }

      if (!parsed_len) {
        read_buf_.erase(0, header_end + sep_len);
        continue;
      }
      constexpr size_t kMaxRpcFrameBytes = 64u * 1024u * 1024u;
      if (content_len > kMaxRpcFrameBytes || header_end > kMaxRpcFrameBytes) {
        read_buf_.clear();
        closed_.store(true, std::memory_order_release);
        return std::nullopt;
      }

      const size_t total_needed = header_end + sep_len + content_len;
      if (read_buf_.size() < total_needed) {
        return std::nullopt;
      }
      use_content_length_out_.store(true, std::memory_order_release);
      std::string payload = read_buf_.substr(header_end + sep_len, content_len);
      read_buf_.erase(0, total_needed);
      return payload;
    }

    // 标准 NDJSON 按换行切帧
    const size_t nl = read_buf_.find('\n');
    if (nl == std::string::npos) {
      if (read_buf_.size() > 64u * 1024u * 1024u) {
        read_buf_.clear();
        closed_.store(true, std::memory_order_release);
      }
      return std::nullopt;
    }
    const std::string_view raw_line(read_buf_.data(), nl);
    const std::string_view trimmed = trimAsciiCrLf(raw_line);
    std::string payload(trimmed);
    read_buf_.erase(0, nl + 1);
    if (!payload.empty()) {
      return payload;
    }
  }
  return std::nullopt;
}

bool StdioFrameChannel::readMoreIntoBuffer() {
  if (closed_.load(std::memory_order_acquire)) return false;
  if (custom_reader_) {
    std::string chunk = custom_reader_();
    if (chunk.empty()) return false;
    read_buf_.append(chunk);
    return true;
  }

#ifdef _WIN32
  HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
  if (hin == nullptr || hin == INVALID_HANDLE_VALUE) return false;
  {
    std::scoped_lock lk(reader_thread_mu_);
    if (reader_thread_handle_ == nullptr) {
      HANDLE dup = nullptr;
      if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup,
                          0, FALSE, DUPLICATE_SAME_ACCESS)) {
        reader_thread_handle_ = dup;
      }
    }
    if (closed_.load(std::memory_order_acquire)) return false;
  }
  char chunk[8192];
  DWORD got = 0;
  const BOOL ok = ReadFile(hin, chunk, static_cast<DWORD>(sizeof(chunk)), &got, nullptr);
  if (!ok || got == 0) {
    return false;
  }
  read_buf_.append(chunk, static_cast<size_t>(got));
  return true;
#else
  for (;;) {
    if (closed_.load(std::memory_order_acquire)) return false;
    pollfd fds[2]{};
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;
    nfds_t nfds = 1;
    if (stop_fd_read_ >= 0) {
      fds[1].fd = stop_fd_read_;
      fds[1].events = POLLIN;
      nfds = 2;
    }
    const int rc = ::poll(fds, nfds, -1);
    if (rc < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (nfds == 2 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      return false;
    }
    if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      char chunk[8192];
      const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
      if (n < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (n == 0) return false;
      read_buf_.append(chunk, static_cast<size_t>(n));
      return true;
    }
  }
#endif
}

std::optional<std::string> StdioFrameChannel::readFrame() {
  for (;;) {
    if (auto frame = tryExtractBufferedFrame(); frame.has_value()) {
      return frame;
    }
    if (closed_.load(std::memory_order_acquire)) {
      return std::nullopt;
    }
    if (!readMoreIntoBuffer()) {
      // 处理流末尾未带换行符的尾帧
      const std::string_view tail = trimAsciiCrLf(read_buf_);
      if (!tail.empty() && !startsWithIgnoreCase(tail, "Content-Length:")) {
        std::string out(tail);
        read_buf_.clear();
        return out;
      }
      read_buf_.clear();
      return std::nullopt;
    }
  }
}

Result<void> StdioFrameChannel::writeFrame(std::string_view json_payload) {
  std::scoped_lock lk(write_io_mu_);
  if (closed_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Io, "RPC_CHANNEL_CLOSED", "Stdio frame channel is closed");
  }

  std::string framed;
  if (use_content_length_out_.load(std::memory_order_acquire)) {
    framed = "Content-Length: " + std::to_string(json_payload.size()) + "\r\n\r\n";
    framed.append(json_payload);
  } else {
    framed.reserve(json_payload.size() + 1);
    framed.append(json_payload);
    framed.push_back('\n');
  }

  if (custom_writer_) {
    if (!custom_writer_(framed)) {
      return Error::make(ErrorDomain::Io, "RPC_WRITE_FAILED", "Custom frame writer failed");
    }
    return {};
  }

#ifdef _WIN32
  HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
  if (hout == nullptr || hout == INVALID_HANDLE_VALUE) {
    return Error::make(ErrorDomain::Io, "RPC_STDOUT_INVALID", "Invalid STD_OUTPUT_HANDLE");
  }
  size_t offset = 0;
  while (offset < framed.size()) {
    const DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(framed.size() - offset, 64u * 1024u));
    DWORD written = 0;
    if (!WriteFile(hout, framed.data() + offset, chunk, &written, nullptr) || written == 0) {
      return Error::make(ErrorDomain::Io, "RPC_WRITE_FAILED", "WriteFile to stdout failed");
    }
    offset += static_cast<size_t>(written);
  }
  return {};
#else
  size_t offset = 0;
  while (offset < framed.size()) {
    const ssize_t n = ::write(STDOUT_FILENO, framed.data() + offset, framed.size() - offset);
    if (n < 0) {
      if (errno == EINTR) continue;
      return Error::make(ErrorDomain::Io, "RPC_WRITE_FAILED", "write to stdout failed");
    }
    if (n == 0) {
      return Error::make(ErrorDomain::Io, "RPC_WRITE_FAILED", "write to stdout returned 0");
    }
    offset += static_cast<size_t>(n);
  }
  return {};
#endif
}

void StdioFrameChannel::close() noexcept {
  if (closed_.exchange(true, std::memory_order_acq_rel)) return;
  if (custom_closer_) {
    try {
      custom_closer_();
    } catch (...) {
    }
  }
#ifdef _WIN32
  std::scoped_lock lk(reader_thread_mu_);
  if (reader_thread_handle_ != nullptr) {
    // 尝试打断同步阻塞的 ReadFile；匿名管道在 shutdown 回复后亦会主动跳出读循环
    CancelSynchronousIo(static_cast<HANDLE>(reader_thread_handle_));
  }
#else
  if (stop_fd_write_ >= 0) {
    const uint64_t one = 1;
    [[maybe_unused]] const ssize_t r = ::write(stop_fd_write_, &one, sizeof(one));
  }
#endif
}

}  // namespace dsh::proto::rpc
