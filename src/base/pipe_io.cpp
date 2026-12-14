#include "base/pipe_io.h"

#include <algorithm>
#include <chrono>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <poll.h>
#include <unistd.h>
#endif

namespace dsh::pipe_io {

#ifdef _WIN32

bool createWinOverlappedStdinPipe(void** out_child_read,
                                  void** out_parent_write,
                                  std::string_view tag) {
  static std::atomic<uint64_t> seq{0};
  std::wstring wtag;
  wtag.reserve(tag.size());
  for (unsigned char c : tag) {
    wtag.push_back(static_cast<wchar_t>(c));
  }
  const std::wstring pipe_name =
      L"\\\\.\\pipe\\dsh_" + wtag + L"_" + std::to_wstring(GetCurrentProcessId()) +
      L"_" + std::to_wstring(seq.fetch_add(1, std::memory_order_relaxed));

  HANDLE parent_w = CreateNamedPipeW(
      pipe_name.c_str(),
      PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_WAIT,
      1, 65536, 65536, 0, nullptr);
  if (parent_w == INVALID_HANDLE_VALUE) return false;

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE child_r = CreateFileW(
      pipe_name.c_str(),
      GENERIC_READ,
      0, &sa, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr);
  if (child_r == INVALID_HANDLE_VALUE) {
    CloseHandle(parent_w);
    return false;
  }
  *out_child_read = child_r;
  *out_parent_write = parent_w;
  return true;
}

PipeWriteStatus writeWinPipeBounded(void* handle,
                                    std::string_view data,
                                    int64_t timeout_ms,
                                    std::stop_token stop,
                                    const std::atomic<bool>* abort_flag) {
  auto isAborted = [&]() {
    return stop.stop_requested() ||
           (abort_flag != nullptr && abort_flag->load(std::memory_order_acquire));
  };
  if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return PipeWriteStatus::Error;
  if (isAborted()) return PipeWriteStatus::Cancelled;

  HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (ev == nullptr) return PipeWriteStatus::Error;
  struct EvGuard {
    HANDLE h;
    ~EvGuard() { if (h) CloseHandle(h); }
  } ev_guard{ev};

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::clamp<int64_t>(timeout_ms, 100, 30'000));
  size_t offset = 0;
  while (offset < data.size()) {
    if (isAborted()) return PipeWriteStatus::Cancelled;
    if (std::chrono::steady_clock::now() >= deadline) return PipeWriteStatus::Timeout;

    ResetEvent(ev);
    OVERLAPPED ov{};
    ov.hEvent = ev;
    DWORD written = 0;
    const DWORD to_write = static_cast<DWORD>(std::min<size_t>(data.size() - offset, 65536u));
    const BOOL ok = WriteFile(static_cast<HANDLE>(handle), data.data() + offset, to_write, &written, &ov);
    if (!ok) {
      if (GetLastError() != ERROR_IO_PENDING) return PipeWriteStatus::Error;
      // 25ms 分片等待异步写入，实时响应取消与超时并 CancelIoEx
      while (true) {
        const auto cur = std::chrono::steady_clock::now();
        if (isAborted()) {
          CancelIoEx(static_cast<HANDLE>(handle), &ov);
          GetOverlappedResult(static_cast<HANDLE>(handle), &ov, &written, TRUE);
          return PipeWriteStatus::Cancelled;
        }
        if (cur >= deadline) {
          CancelIoEx(static_cast<HANDLE>(handle), &ov);
          GetOverlappedResult(static_cast<HANDLE>(handle), &ov, &written, TRUE);
          return PipeWriteStatus::Timeout;
        }
        const int64_t rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - cur).count();
        const DWORD slice = static_cast<DWORD>(std::clamp<int64_t>(rem, 1, 25));
        if (WaitForSingleObject(ev, slice) == WAIT_OBJECT_0) {
          if (!GetOverlappedResult(static_cast<HANDLE>(handle), &ov, &written, FALSE)) {
            return PipeWriteStatus::Error;
          }
          break;
        }
      }
    }
    if (written == 0) return PipeWriteStatus::Error;
    offset += written;
  }
  return PipeWriteStatus::Ok;
}

#else

PipeWriteStatus writePosixPipeBounded(int fd,
                                      std::string_view data,
                                      int64_t timeout_ms,
                                      std::stop_token stop,
                                      const std::atomic<bool>* abort_flag) {
  auto isAborted = [&]() {
    return stop.stop_requested() ||
           (abort_flag != nullptr && abort_flag->load(std::memory_order_acquire));
  };
  if (fd < 0) return PipeWriteStatus::Error;

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::clamp<int64_t>(timeout_ms, 100, 30'000));
  size_t offset = 0;
  while (offset < data.size()) {
    if (isAborted()) return PipeWriteStatus::Cancelled;
    const auto cur = std::chrono::steady_clock::now();
    if (cur >= deadline) return PipeWriteStatus::Timeout;

    const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
    if (n > 0) {
      offset += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      struct pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      const int64_t rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - cur).count();
      (void)::poll(&pfd, 1, static_cast<int>(std::clamp<int64_t>(rem, 1, 25)));
      continue;
    }
    return PipeWriteStatus::Error;
  }
  return PipeWriteStatus::Ok;
}

#endif

}  // namespace dsh::pipe_io
