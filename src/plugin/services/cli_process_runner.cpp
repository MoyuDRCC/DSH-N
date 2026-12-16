#include "plugin/services/cli_process_runner.h"

#include "base/utf.h"
#include "base/win_args.h"
#include "compat/paths.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace dsh::plugin {

namespace {

constexpr std::string_view kUtf8Replacement = "\xEF\xBF\xBD";

bool equalsAsciiCaseInsensitive(std::string_view a, std::string_view upper_b) noexcept {
  if (a.size() != upper_b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(a[i]);
    if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');
    if (c != static_cast<unsigned char>(upper_b[i])) return false;
  }
  return true;
}

bool startsWithAsciiCaseInsensitive(std::string_view s, std::string_view upper_prefix) noexcept {
  if (s.size() < upper_prefix.size()) return false;
  return equalsAsciiCaseInsensitive(s.substr(0, upper_prefix.size()), upper_prefix);
}

bool containsAsciiCaseInsensitive(std::string_view hay, std::string_view upper_needle) noexcept {
  if (upper_needle.empty() || hay.size() < upper_needle.size()) return false;
  for (size_t i = 0; i + upper_needle.size() <= hay.size(); ++i) {
    if (equalsAsciiCaseInsensitive(hay.substr(i, upper_needle.size()), upper_needle)) {
      return true;
    }
  }
  return false;
}

// 流式严格 UTF-8 解码器：跨 chunk 保留不完整多字节前缀（最多 3 字节），非法字节替换为 U+FFFD
class Utf8StreamDecoder {
public:
  std::string push(const uint8_t* data, size_t len) {
    if (len == 0) return {};
    std::string input;
    input.reserve(pending_len_ + len);
    if (pending_len_ > 0) {
      input.append(reinterpret_cast<const char*>(pending_), pending_len_);
      pending_len_ = 0;
    }
    input.append(reinterpret_cast<const char*>(data), len);

    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    const size_t n = input.size();
    while (i < n) {
      const uint8_t b0 = static_cast<uint8_t>(input[i]);
      if (b0 < 0x80u) {
        out.push_back(static_cast<char>(b0));
        ++i;
        continue;
      }

      size_t need = 0;
      uint32_t min_cp = 0;
      uint32_t cp = 0;
      if ((b0 & 0xE0u) == 0xC0u) {
        need = 2;
        min_cp = 0x80u;
        cp = b0 & 0x1Fu;
      } else if ((b0 & 0xF0u) == 0xE0u) {
        need = 3;
        min_cp = 0x800u;
        cp = b0 & 0x0Fu;
      } else if ((b0 & 0xF8u) == 0xF0u && b0 <= 0xF4u) {
        need = 4;
        min_cp = 0x10000u;
        cp = b0 & 0x07u;
      } else {
        out.append(kUtf8Replacement);
        ++i;
        continue;
      }

      if (i + need > n) {
        // 先校验已到达的续字节是否合法，合法则暂存等待下一 chunk
        bool prefix_valid = true;
        for (size_t k = 1; i + k < n; ++k) {
          if ((static_cast<uint8_t>(input[i + k]) & 0xC0u) != 0x80u) {
            prefix_valid = false;
            break;
          }
        }
        if (prefix_valid) {
          pending_len_ = static_cast<uint8_t>(n - i);
          std::memcpy(pending_, input.data() + i, pending_len_);
          break;
        }
        out.append(kUtf8Replacement);
        ++i;
        continue;
      }

      bool ok = true;
      for (size_t k = 1; k < need; ++k) {
        const uint8_t bk = static_cast<uint8_t>(input[i + k]);
        if ((bk & 0xC0u) != 0x80u) {
          ok = false;
          break;
        }
        cp = (cp << 6) | (bk & 0x3Fu);
      }
      if (!ok || cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        out.append(kUtf8Replacement);
        ++i;
      } else {
        out.append(input.data() + i, need);
        i += need;
      }
    }
    return out;
  }

  std::string finish() {
    if (pending_len_ == 0) return {};
    pending_len_ = 0;
    return std::string(kUtf8Replacement);
  }

private:
  uint8_t pending_[4]{};
  uint8_t pending_len_ = 0;
};

// 跨 chunk 有界行切分器：支持 \r\n / \r / \n，超长单行整行丢弃不回调
class BoundedLineSplitter {
public:
  BoundedLineSplitter(size_t max_bytes, std::function<void(std::string_view)> on_line)
      : max_bytes_(max_bytes), on_line_(std::move(on_line)) {}

  void push(std::string_view text) {
    if (!on_line_ || text.empty()) return;
    size_t pos = 0;
    // 跨 chunk 拆开的 \r\n 不额外产生空行
    if (after_cr_ && text.front() == '\n') {
      pos = 1;
    }
    after_cr_ = false;

    while (pos < text.size()) {
      const size_t eol = text.find_first_of("\r\n", pos);
      if (eol == std::string_view::npos) {
        appendPiece(text.substr(pos));
        return;
      }
      appendPiece(text.substr(pos, eol - pos));
      emitCurrent();
      if (text[eol] == '\r') {
        if (eol + 1 < text.size()) {
          if (text[eol + 1] == '\n') {
            pos = eol + 2;
          } else {
            pos = eol + 1;
          }
        } else {
          after_cr_ = true;
          return;
        }
      } else {
        pos = eol + 1;
      }
    }
  }

  void finish() {
    if (!on_line_) return;
    if (!skipping_ && !line_.empty()) {
      on_line_(line_);
    }
    line_.clear();
    line_bytes_ = 0;
    skipping_ = false;
    after_cr_ = false;
  }

private:
  void appendPiece(std::string_view piece) {
    if (skipping_ || piece.empty()) return;
    if (line_bytes_ + piece.size() > max_bytes_) {
      skipping_ = true;
      line_.clear();
      return;
    }
    line_.append(piece);
    line_bytes_ += piece.size();
  }

  void emitCurrent() {
    if (!skipping_) {
      on_line_(line_);
    }
    line_.clear();
    line_bytes_ = 0;
    skipping_ = false;
  }

  size_t max_bytes_ = 0;
  std::function<void(std::string_view)> on_line_;
  std::string line_;
  size_t line_bytes_ = 0;
  bool skipping_ = false;
  bool after_cr_ = false;
};

// 按 UTF-8 首字节边界截断保留尾部最多 max_bytes 字节
void trimUtf8TailInPlace(std::string& text, size_t max_bytes) {
  if (text.size() <= max_bytes) return;
  size_t start = text.size() - max_bytes;
  while (start < text.size() &&
         (static_cast<unsigned char>(text[start]) & 0xC0u) == 0x80u) {
    ++start;
  }
  text.erase(0, start);
}

// 合并单流 UTF-8 解码、行回调与头/尾有界缓冲
class StreamAccumulator {
public:
  StreamAccumulator(size_t max_bytes,
                    bool keep_tail,
                    std::function<void(std::string_view)> on_line)
      : max_bytes_(max_bytes),
        keep_tail_(keep_tail),
        splitter_(max_bytes, std::move(on_line)) {}

  bool pushBytes(const uint8_t* data, size_t len, std::string& out_observer_err) {
    const std::string decoded = decoder_.push(data, len);
    return consumeDecoded(decoded, out_observer_err);
  }

  bool finish(std::string& out_observer_err) {
    const std::string tail = decoder_.finish();
    if (!tail.empty() && !consumeDecoded(tail, out_observer_err)) {
      return false;
    }
    try {
      splitter_.finish();
      return true;
    } catch (const std::exception& e) {
      out_observer_err = e.what();
      return false;
    } catch (...) {
      out_observer_err = "CLI line observer threw exception";
      return false;
    }
  }

  std::string& text() noexcept { return text_; }
  bool overflowed() const noexcept { return overflowed_; }

private:
  bool consumeDecoded(std::string_view chunk, std::string& out_observer_err) {
    if (chunk.empty()) return true;
    try {
      splitter_.push(chunk);
    } catch (const std::exception& e) {
      out_observer_err = e.what();
      return false;
    } catch (...) {
      out_observer_err = "CLI line observer threw exception";
      return false;
    }

    if (keep_tail_) {
      text_.append(chunk);
      trimUtf8TailInPlace(text_, max_bytes_);
    } else if (!overflowed_) {
      if (text_.size() + chunk.size() > max_bytes_) {
        overflowed_ = true;
        if (text_.size() < max_bytes_) {
          text_.append(utf::capUtf8Prefix(chunk, max_bytes_ - text_.size()));
        }
      } else {
        text_.append(chunk);
      }
    }
    return true;
  }

  size_t max_bytes_ = 0;
  bool keep_tail_ = false;
  Utf8StreamDecoder decoder_;
  BoundedLineSplitter splitter_;
  std::string text_;
  bool overflowed_ = false;
};

#if defined(_WIN32)

struct WinHandleGuard {
  HANDLE h = nullptr;
  WinHandleGuard() = default;
  explicit WinHandleGuard(HANDLE handle) noexcept : h(handle) {}
  ~WinHandleGuard() { reset(); }
  WinHandleGuard(const WinHandleGuard&) = delete;
  WinHandleGuard& operator=(const WinHandleGuard&) = delete;

  void reset(HANDLE next = nullptr) noexcept {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
      CloseHandle(h);
    }
    h = next;
  }
  bool valid() const noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
};

std::wstring toUpperWideAscii(std::wstring_view sv) {
  std::wstring out;
  out.reserve(sv.size());
  for (wchar_t ch : sv) {
    if (ch >= L'a' && ch <= L'z') {
      out.push_back(static_cast<wchar_t>(ch - L'a' + L'A'));
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

// 构造 UTF-16LE 字典序排序的环境块：先脱敏父进程环境，再叠加调用方显式传入的 env
std::wstring buildSanitizedWinEnvBlock(const std::unordered_map<std::string, std::string>& extra_env) {
  std::vector<std::pair<std::wstring, std::wstring>> entries;
  std::unordered_map<std::wstring, size_t> upper_index;
  if (LPWCH raw = GetEnvironmentStringsW(); raw != nullptr) {
    const wchar_t* p = raw;
    while (*p != L'\0') {
      const std::wstring_view kv(p);
      const size_t eq = kv.find(L'=');
      if (eq != std::wstring_view::npos && eq > 0) {
        const std::wstring_view key = kv.substr(0, eq);
        if (!isSensitiveEnvKey(utf::wideToUtf8(key))) {
          const std::wstring upper = toUpperWideAscii(key);
          upper_index[upper] = entries.size();
          entries.emplace_back(std::wstring(key), std::wstring(kv.substr(eq + 1)));
        }
      }
      p += kv.size() + 1;
    }
    FreeEnvironmentStringsW(raw);
  }

  for (const auto& [k, v] : extra_env) {
    if (k.empty()) continue;
    std::wstring wk = utf::utf8ToWide(k);
    std::wstring wv = utf::utf8ToWide(v);
    const std::wstring upper = toUpperWideAscii(wk);
    if (auto it = upper_index.find(upper); it != upper_index.end()) {
      entries[it->second].second = std::move(wv);
    } else {
      upper_index[upper] = entries.size();
      entries.emplace_back(std::move(wk), std::move(wv));
    }
  }

  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
    return toUpperWideAscii(a.first) < toUpperWideAscii(b.first);
  });

  std::wstring block;
  for (const auto& [k, v] : entries) {
    block.append(k);
    block.push_back(L'=');
    block.append(v);
    block.push_back(L'\0');
  }
  if (block.empty()) {
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}

int64_t remainingMsUntil(std::chrono::steady_clock::time_point deadline) noexcept {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) return 0;
  return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
}

Result<CliProcessResult> runWindows(const CliProcessOptions& opts, std::stop_token stop) {
  if (opts.executable.empty()) {
    return Error::make(ErrorDomain::Io, "CLI_EXECUTABLE_EMPTY", "CLI executable path is empty");
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(compat::toNativeLongPath(opts.executable), ec) || ec) {
    return Error::make(ErrorDomain::Io, "CLI_EXECUTABLE_NOT_FOUND",
                       "CLI executable not found: " + utf::wideToUtf8(opts.executable.wstring()));
  }
  if (stop.stop_requested()) {
    CliProcessResult cancelled;
    cancelled.cancelled = true;
    return cancelled;
  }

  SECURITY_ATTRIBUTES sa_inherit{};
  sa_inherit.nLength = sizeof(sa_inherit);
  sa_inherit.bInheritHandle = TRUE;

  WinHandleGuard nul_stdin(CreateFileW(L"NUL", GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       &sa_inherit, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!nul_stdin.valid()) {
    return Error::make(ErrorDomain::Io, "CLI_NUL_OPEN_FAILED", "Failed to open NUL for child stdin");
  }

  HANDLE out_r = nullptr, out_w = nullptr;
  HANDLE err_r = nullptr, err_w = nullptr;
  if (!CreatePipe(&out_r, &out_w, &sa_inherit, 0)) {
    return Error::make(ErrorDomain::Io, "CLI_PIPE_FAILED", "CreatePipe(stdout) failed");
  }
  WinHandleGuard stdout_read(out_r);
  WinHandleGuard stdout_write(out_w);
  if (!SetHandleInformation(stdout_read.h, HANDLE_FLAG_INHERIT, 0)) {
    return Error::make(ErrorDomain::Io, "CLI_PIPE_FAILED", "SetHandleInformation(stdout) failed");
  }

  if (!CreatePipe(&err_r, &err_w, &sa_inherit, 0)) {
    return Error::make(ErrorDomain::Io, "CLI_PIPE_FAILED", "CreatePipe(stderr) failed");
  }
  WinHandleGuard stderr_read(err_r);
  WinHandleGuard stderr_write(err_w);
  if (!SetHandleInformation(stderr_read.h, HANDLE_FLAG_INHERIT, 0)) {
    return Error::make(ErrorDomain::Io, "CLI_PIPE_FAILED", "SetHandleInformation(stderr) failed");
  }

  // 严格通过 PROC_THREAD_ATTRIBUTE_HANDLE_LIST 仅允许子进程继承 [nul_stdin, stdout_write, stderr_write]
  HANDLE inherit_list[3] = {nul_stdin.h, stdout_write.h, stderr_write.h};
  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<uint8_t> attr_buf(attr_size);
  STARTUPINFOEXW siex{};
  siex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
  siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  siex.StartupInfo.hStdInput = nul_stdin.h;
  siex.StartupInfo.hStdOutput = stdout_write.h;
  siex.StartupInfo.hStdError = stderr_write.h;
  siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());

  if (attr_buf.empty() ||
      !InitializeProcThreadAttributeList(siex.lpAttributeList, 1, 0, &attr_size)) {
    return Error::make(ErrorDomain::Io, "CLI_ATTR_LIST_FAILED",
                       "InitializeProcThreadAttributeList failed");
  }
  struct AttrListGuard {
    LPPROC_THREAD_ATTRIBUTE_LIST ptr = nullptr;
    ~AttrListGuard() {
      if (ptr) DeleteProcThreadAttributeList(ptr);
    }
  } attr_guard{siex.lpAttributeList};

  if (!UpdateProcThreadAttribute(siex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                 inherit_list, sizeof(inherit_list), nullptr, nullptr)) {
    return Error::make(ErrorDomain::Io, "CLI_HANDLE_LIST_FAILED",
                       "UpdateProcThreadAttribute(HANDLE_LIST) failed");
  }

  const std::wstring app_w = opts.executable.wstring();
  const std::wstring cmdline = buildWinCommandLine(utf::wideToUtf8(app_w), opts.args);
  std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
  cmd_buf.push_back(L'\0');

  std::wstring env_block = buildSanitizedWinEnvBlock(opts.env);
  const std::filesystem::path cwd_path = opts.cwd.empty() ? CliProcessRunner::userHomeDir() : opts.cwd;
  const std::wstring cwd_w = cwd_path.wstring();

  constexpr DWORD kCreateFlags =
      CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;

  PROCESS_INFORMATION pi{};
  const BOOL created = CreateProcessW(
      app_w.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE, kCreateFlags,
      env_block.data(), cwd_w.empty() ? nullptr : cwd_w.c_str(),
      &siex.StartupInfo, &pi);
  const DWORD create_err = created ? 0 : GetLastError();

  // 立即关闭子端句柄，避免父进程自身持有写端导致读端无法感知 EOF
  nul_stdin.reset();
  stdout_write.reset();
  stderr_write.reset();

  if (!created) {
    return Error::make(ErrorDomain::Io, "CLI_SPAWN_FAILED",
                       "CreateProcessW failed (Win32 error " + std::to_string(create_err) + ")");
  }

  WinHandleGuard proc_h(pi.hProcess);
  WinHandleGuard thread_h(pi.hThread);
  WinHandleGuard job_h(CreateJobObjectW(nullptr, nullptr));
  if (job_h.valid()) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    SetInformationJobObject(job_h.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    AssignProcessToJobObject(job_h.h, proc_h.h);
  }
  ResumeThread(thread_h.h);
  thread_h.reset();

  WinHandleGuard wake_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  WinHandleGuard readers_done_ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!wake_ev.valid() || !readers_done_ev.valid()) {
    if (job_h.valid()) TerminateJobObject(job_h.h, 1);
    else TerminateProcess(proc_h.h, 1);
    return Error::make(ErrorDomain::Internal, "CLI_EVENT_FAILED", "CreateEventW failed");
  }

  std::atomic<bool> cancelled{false};
  std::atomic<bool> observer_failed{false};
  std::atomic<bool> cut_readers{false};
  std::atomic<bool> stdout_done{false};
  std::atomic<bool> stderr_done{false};
  std::atomic<int> live_readers{2};

  std::string stdout_observer_err;
  std::string stderr_observer_err;
  StreamAccumulator stdout_acc(CliProcessRunner::kMaxStdoutBytes, false, opts.on_stdout_line);
  StreamAccumulator stderr_acc(CliProcessRunner::kMaxStderrTailBytes, true, opts.on_stderr_line);

  std::stop_callback stop_cb(stop, [&]() {
    cancelled.store(true, std::memory_order_release);
    SetEvent(wake_ev.h);
  });

  auto runReader = [&](HANDLE pipe_h,
                       StreamAccumulator& acc,
                       std::string& obs_err,
                       std::atomic<bool>& done_flag) {
    std::array<uint8_t, 8192> buf{};
    while (!cut_readers.load(std::memory_order_acquire)) {
      DWORD bytes_read = 0;
      const BOOL ok = ReadFile(pipe_h, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr);
      if (!ok || bytes_read == 0) {
        break;
      }
      if (!acc.pushBytes(buf.data(), static_cast<size_t>(bytes_read), obs_err)) {
        observer_failed.store(true, std::memory_order_release);
        SetEvent(wake_ev.h);
        break;
      }
    }
    if (!observer_failed.load(std::memory_order_acquire)) {
      if (!acc.finish(obs_err)) {
        observer_failed.store(true, std::memory_order_release);
        SetEvent(wake_ev.h);
      }
    }
    done_flag.store(true, std::memory_order_release);
    if (live_readers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      SetEvent(readers_done_ev.h);
    }
  };

  std::thread stdout_thread(runReader, stdout_read.h, std::ref(stdout_acc),
                            std::ref(stdout_observer_err), std::ref(stdout_done));
  std::thread stderr_thread(runReader, stderr_read.h, std::ref(stderr_acc),
                            std::ref(stderr_observer_err), std::ref(stderr_done));

  auto terminateSubtree = [&]() {
    if (job_h.valid()) {
      TerminateJobObject(job_h.h, 1);
    }
    TerminateProcess(proc_h.h, 1);
  };

  auto interruptAndJoinReaders = [&]() {
    cut_readers.store(true, std::memory_order_release);
    const HANDLE out_th = static_cast<HANDLE>(stdout_thread.native_handle());
    const HANDLE err_th = static_cast<HANDLE>(stderr_thread.native_handle());
    // 周期重试 CancelSynchronousIo 消除读线程刚跨过原子检查尚未进入 ReadFile 的窗口
    for (int i = 0; i < 200; ++i) {
      if (stdout_done.load(std::memory_order_acquire) &&
          stderr_done.load(std::memory_order_acquire)) {
        break;
      }
      if (!stdout_done.load(std::memory_order_acquire)) {
        CancelSynchronousIo(out_th);
      }
      if (!stderr_done.load(std::memory_order_acquire)) {
        CancelSynchronousIo(err_th);
      }
      Sleep(5);
    }
    if (stdout_thread.joinable()) stdout_thread.join();
    if (stderr_thread.joinable()) stderr_thread.join();
  };

  const int64_t effective_timeout_ms =
      opts.awaits_user
          ? CliProcessRunner::kAwaitsUserTimeoutMs
          : (opts.timeout_ms > 0 ? opts.timeout_ms : CliProcessRunner::kDefaultCommandTimeoutMs);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(effective_timeout_ms);

  bool timed_out = false;
  bool process_exited_normally = false;
  DWORD raw_exit_code = 0;

  HANDLE wait_handles[2] = {proc_h.h, wake_ev.h};
  const int64_t wait_ms = remainingMsUntil(deadline);
  const DWORD wait_rc = WaitForMultipleObjects(2, wait_handles, FALSE, static_cast<DWORD>(wait_ms));
  if (wait_rc == WAIT_OBJECT_0) {
    process_exited_normally = (GetExitCodeProcess(proc_h.h, &raw_exit_code) != FALSE);
    // 进程已退出，最多等待 2000ms 排空管道（防子孙进程继承管道拖死）
    const int64_t drain_budget =
        std::min<int64_t>(CliProcessRunner::kDrainAfterExitMs,
                          std::max<int64_t>(1, remainingMsUntil(deadline)));
    HANDLE drain_handles[2] = {readers_done_ev.h, wake_ev.h};
    const DWORD drain_rc =
        WaitForMultipleObjects(2, drain_handles, FALSE, static_cast<DWORD>(drain_budget));
    if (drain_rc != WAIT_OBJECT_0) {
      // 超时未排空或收到取消/观察者异常：强制中断 ReadFile 并回收作业子树
      terminateSubtree();
    }
    interruptAndJoinReaders();
  } else {
    if (wait_rc == WAIT_TIMEOUT && !cancelled.load(std::memory_order_acquire) &&
        !observer_failed.load(std::memory_order_acquire)) {
      timed_out = true;
    }
    terminateSubtree();
    WaitForSingleObject(proc_h.h, static_cast<DWORD>(CliProcessRunner::kTerminateGraceMs));
    interruptAndJoinReaders();
  }

  if (observer_failed.load(std::memory_order_acquire)) {
    const std::string& msg = !stdout_observer_err.empty() ? stdout_observer_err : stderr_observer_err;
    return Error::make(ErrorDomain::Internal, "CLI_OBSERVER_FAILED",
                       msg.empty() ? "CLI output observer failed" : msg);
  }

  CliProcessResult result;
  result.stdout_text = std::move(stdout_acc.text());
  result.stderr_text = std::move(stderr_acc.text());
  result.stdout_overflowed = stdout_acc.overflowed();
  result.cancelled = cancelled.load(std::memory_order_acquire) || stop.stop_requested();
  result.timed_out = timed_out;
  if (process_exited_normally && !result.cancelled && !result.timed_out && !result.stdout_overflowed) {
    result.exit_code = static_cast<int>(raw_exit_code);
  }
  return result;
}

#else

// 构造脱敏后的 POSIX 子进程环境数组，并叠加调用方显式传入的 env
std::vector<std::string> buildSanitizedPosixEnv(const std::unordered_map<std::string, std::string>& extra_env) {
  std::unordered_map<std::string, std::string> env_map;
  if (environ != nullptr) {
    for (char** p = environ; *p != nullptr; ++p) {
      const std::string_view kv(*p);
      const size_t eq = kv.find('=');
      if (eq == std::string_view::npos || eq == 0) continue;
      env_map.emplace(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1)));
    }
  }
  scrubSensitiveEnv(env_map);
  for (const auto& [k, v] : extra_env) {
    if (!k.empty()) env_map[k] = v;
  }
  std::vector<std::string> out;
  out.reserve(env_map.size());
  for (const auto& [k, v] : env_map) {
    out.push_back(k + "=" + v);
  }
  return out;
}

void setNonBlocking(int fd) noexcept {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

void closeFdIfOpen(int& fd) noexcept {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

Result<CliProcessResult> runPosix(const CliProcessOptions& opts, std::stop_token stop) {
  if (opts.executable.empty()) {
    return Error::make(ErrorDomain::Io, "CLI_EXECUTABLE_EMPTY", "CLI executable path is empty");
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(opts.executable, ec) || ec) {
    return Error::make(ErrorDomain::Io, "CLI_EXECUTABLE_NOT_FOUND",
                       "CLI executable not found: " + opts.executable.string());
  }
  if (stop.stop_requested()) {
    CliProcessResult cancelled;
    cancelled.cancelled = true;
    return cancelled;
  }

  int out_pipe[2]{-1, -1};
  int err_pipe[2]{-1, -1};
  int exec_pipe[2]{-1, -1};
  int wake_pipe[2]{-1, -1};
  if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0 || ::pipe(exec_pipe) != 0 || ::pipe(wake_pipe) != 0) {
    closeFdIfOpen(out_pipe[0]); closeFdIfOpen(out_pipe[1]);
    closeFdIfOpen(err_pipe[0]); closeFdIfOpen(err_pipe[1]);
    closeFdIfOpen(exec_pipe[0]); closeFdIfOpen(exec_pipe[1]);
    closeFdIfOpen(wake_pipe[0]); closeFdIfOpen(wake_pipe[1]);
    return Error::make(ErrorDomain::Io, "CLI_PIPE_FAILED", "pipe() failed");
  }
  (void)::fcntl(exec_pipe[1], F_SETFD, FD_CLOEXEC);
  setNonBlocking(wake_pipe[0]);
  setNonBlocking(wake_pipe[1]);

  const std::string exe_str = opts.executable.string();
  const std::filesystem::path cwd_path = opts.cwd.empty() ? CliProcessRunner::userHomeDir() : opts.cwd;
  const std::string cwd_str = cwd_path.string();
  std::vector<std::string> argv_storage;
  argv_storage.reserve(opts.args.size() + 1);
  argv_storage.push_back(exe_str);
  for (const auto& a : opts.args) argv_storage.push_back(a);
  std::vector<char*> argv_ptrs;
  argv_ptrs.reserve(argv_storage.size() + 1);
  for (auto& s : argv_storage) argv_ptrs.push_back(s.data());
  argv_ptrs.push_back(nullptr);

  std::vector<std::string> env_storage = buildSanitizedPosixEnv(opts.env);
  std::vector<char*> env_ptrs;
  env_ptrs.reserve(env_storage.size() + 1);
  for (auto& s : env_storage) env_ptrs.push_back(s.data());
  env_ptrs.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    const int err_no = errno;
    closeFdIfOpen(out_pipe[0]); closeFdIfOpen(out_pipe[1]);
    closeFdIfOpen(err_pipe[0]); closeFdIfOpen(err_pipe[1]);
    closeFdIfOpen(exec_pipe[0]); closeFdIfOpen(exec_pipe[1]);
    closeFdIfOpen(wake_pipe[0]); closeFdIfOpen(wake_pipe[1]);
    return Error::make(ErrorDomain::Io, "CLI_SPAWN_FAILED",
                       "fork() failed (errno " + std::to_string(err_no) + ")");
  }

  if (pid == 0) {
    (void)::setpgid(0, 0);
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    ::close(err_pipe[0]); ::close(err_pipe[1]);
    ::close(exec_pipe[0]);
    ::close(wake_pipe[0]); ::close(wake_pipe[1]);
    if (!cwd_str.empty()) {
      (void)::chdir(cwd_str.c_str());
    }
    ::execve(exe_str.c_str(), argv_ptrs.data(), env_ptrs.data());
    const int exec_err = errno;
    [[maybe_unused]] const ssize_t ignored = ::write(exec_pipe[1], &exec_err, sizeof(exec_err));
    ::_exit(127);
  }

  closeFdIfOpen(out_pipe[1]);
  closeFdIfOpen(err_pipe[1]);
  closeFdIfOpen(exec_pipe[1]);

  int exec_errno = 0;
  const ssize_t exec_n = ::read(exec_pipe[0], &exec_errno, sizeof(exec_errno));
  closeFdIfOpen(exec_pipe[0]);
  if (exec_n == static_cast<ssize_t>(sizeof(exec_errno))) {
    closeFdIfOpen(out_pipe[0]);
    closeFdIfOpen(err_pipe[0]);
    closeFdIfOpen(wake_pipe[0]);
    closeFdIfOpen(wake_pipe[1]);
    int st = 0;
    (void)::waitpid(pid, &st, 0);
    return Error::make(ErrorDomain::Io, "CLI_SPAWN_FAILED",
                       "execve() failed (errno " + std::to_string(exec_errno) + ")");
  }

  setNonBlocking(out_pipe[0]);
  setNonBlocking(err_pipe[0]);

  std::atomic<bool> cancelled{false};
  std::stop_callback stop_cb(stop, [&]() {
    cancelled.store(true, std::memory_order_release);
    const uint8_t b = 1;
    [[maybe_unused]] const ssize_t r = ::write(wake_pipe[1], &b, 1);
  });

  StreamAccumulator stdout_acc(CliProcessRunner::kMaxStdoutBytes, false, opts.on_stdout_line);
  StreamAccumulator stderr_acc(CliProcessRunner::kMaxStderrTailBytes, true, opts.on_stderr_line);
  std::string observer_err;
  bool observer_failed = false;

  const int64_t effective_timeout_ms =
      opts.awaits_user
          ? CliProcessRunner::kAwaitsUserTimeoutMs
          : (opts.timeout_ms > 0 ? opts.timeout_ms : CliProcessRunner::kDefaultCommandTimeoutMs);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(effective_timeout_ms);

  bool exited = false;
  int wait_status = 0;
  bool timed_out = false;
  std::optional<std::chrono::steady_clock::time_point> drain_deadline;

  auto terminateGroup = [&]() {
    if (exited) return;
    ::kill(-pid, SIGTERM);
    const auto grace_end =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(CliProcessRunner::kTerminateGraceMs);
    while (std::chrono::steady_clock::now() < grace_end) {
      const pid_t r = ::waitpid(pid, &wait_status, WNOHANG);
      if (r == pid) {
        exited = true;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(-pid, SIGKILL);
    (void)::waitpid(pid, &wait_status, 0);
    exited = true;
  };

  std::array<uint8_t, 8192> buf{};
  while (out_pipe[0] >= 0 || err_pipe[0] >= 0 || !exited) {
    const auto now = std::chrono::steady_clock::now();
    if (!exited) {
      const pid_t r = ::waitpid(pid, &wait_status, WNOHANG);
      if (r == pid) {
        exited = true;
        drain_deadline = now + std::chrono::milliseconds(CliProcessRunner::kDrainAfterExitMs);
      }
    }

    if (cancelled.load(std::memory_order_acquire) || observer_failed) {
      terminateGroup();
      break;
    }
    if (!exited && now >= deadline) {
      timed_out = true;
      terminateGroup();
      break;
    }
    if (exited && drain_deadline.has_value() && now >= *drain_deadline) {
      ::kill(-pid, SIGKILL);
      break;
    }
    if (exited && out_pipe[0] < 0 && err_pipe[0] < 0) {
      break;
    }

    struct pollfd pfds[3]{};
    nfds_t nfds = 0;
    const int idx_out = (out_pipe[0] >= 0) ? static_cast<int>(nfds++) : -1;
    if (idx_out >= 0) pfds[idx_out] = {out_pipe[0], POLLIN, 0};
    const int idx_err = (err_pipe[0] >= 0) ? static_cast<int>(nfds++) : -1;
    if (idx_err >= 0) pfds[idx_err] = {err_pipe[0], POLLIN, 0};
    const int idx_wake = static_cast<int>(nfds++);
    pfds[idx_wake] = {wake_pipe[0], POLLIN, 0};

    int poll_timeout = 50;
    if (exited && drain_deadline.has_value()) {
      const auto rem =
          std::chrono::duration_cast<std::chrono::milliseconds>(*drain_deadline - now).count();
      poll_timeout = static_cast<int>(std::clamp<int64_t>(rem, 1, 50));
    }

    const int pr = ::poll(pfds, nfds, poll_timeout);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) continue;

    auto drainFd = [&](int& fd, StreamAccumulator& acc) {
      while (fd >= 0) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n > 0) {
          if (!acc.pushBytes(buf.data(), static_cast<size_t>(n), observer_err)) {
            observer_failed = true;
            return;
          }
        } else if (n == 0) {
          closeFdIfOpen(fd);
          return;
        } else {
          if (errno == EINTR) continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK) return;
          closeFdIfOpen(fd);
          return;
        }
      }
    };

    if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
      drainFd(out_pipe[0], stdout_acc);
    }
    if (!observer_failed && idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
      drainFd(err_pipe[0], stderr_acc);
    }
  }

  closeFdIfOpen(out_pipe[0]);
  closeFdIfOpen(err_pipe[0]);
  closeFdIfOpen(wake_pipe[0]);
  closeFdIfOpen(wake_pipe[1]);

  if (!observer_failed) {
    if (!stdout_acc.finish(observer_err) || !stderr_acc.finish(observer_err)) {
      observer_failed = true;
    }
  }
  if (observer_failed) {
    return Error::make(ErrorDomain::Internal, "CLI_OBSERVER_FAILED",
                       observer_err.empty() ? "CLI output observer failed" : observer_err);
  }

  CliProcessResult result;
  result.stdout_text = std::move(stdout_acc.text());
  result.stderr_text = std::move(stderr_acc.text());
  result.stdout_overflowed = stdout_acc.overflowed();
  result.cancelled = cancelled.load(std::memory_order_acquire) || stop.stop_requested();
  result.timed_out = timed_out;
  if (exited && !result.cancelled && !result.timed_out) {
    if (WIFSIGNALED(wait_status)) {
      result.terminated_by_signal = true;
      result.signal_number = WTERMSIG(wait_status);
    } else if (WIFEXITED(wait_status) && !result.stdout_overflowed) {
      result.exit_code = WEXITSTATUS(wait_status);
    }
  }
  return result;
}

#endif

}  // namespace

bool isSensitiveEnvKey(std::string_view key) noexcept {
  if (key.empty()) return false;
  return startsWithAsciiCaseInsensitive(key, "DSH_") ||
         equalsAsciiCaseInsensitive(key, "NODE_OPTIONS") ||
         containsAsciiCaseInsensitive(key, "KEY") ||
         containsAsciiCaseInsensitive(key, "PASSWORD") ||
         containsAsciiCaseInsensitive(key, "SECRET") ||
         containsAsciiCaseInsensitive(key, "TOKEN");
}

void scrubSensitiveEnv(std::unordered_map<std::string, std::string>& env) {
  std::erase_if(env, [](const auto& kv) { return isSensitiveEnvKey(kv.first); });
}

std::filesystem::path CliProcessRunner::userHomeDir() {
#if defined(_WIN32)
  if (const wchar_t* up = _wgetenv(L"USERPROFILE"); up && *up) {
    return std::filesystem::path(up);
  }
  if (const wchar_t* h = _wgetenv(L"HOME"); h && *h) {
    return std::filesystem::path(h);
  }
#else
  if (const char* h = std::getenv("HOME"); h && *h) {
    return std::filesystem::path(h);
  }
#endif
  std::error_code ec;
  return std::filesystem::current_path(ec);
}

Result<CliProcessResult> CliProcessRunner::run(const CliProcessOptions& opts, std::stop_token stop) {
#if defined(_WIN32)
  return runWindows(opts, stop);
#else
  return runPosix(opts, stop);
#endif
}

}  // namespace dsh::plugin
