#include "plugin/builtins/cli_subagents_protocol.h"

#include "base/utf.h"
#include "base/win_args.h"
#include "plugin/services/cli_process_runner.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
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

using Clock = std::chrono::steady_clock;
constexpr size_t kMaxStderrTailBytes = 16u * 1024u;
constexpr size_t kMaxLineBufferBytes = 32u * 1024u * 1024u;
constexpr size_t kMaxEarlyNotifications = 1024u;
constexpr int64_t kPollMinMs = 15;
constexpr int64_t kPollMaxMs = 100;
constexpr int64_t kNormalExitDrainMs = 500;

std::string_view trimAscii(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) sv.remove_suffix(1);
  return sv;
}

void appendUtf8Tail(std::string& dst, std::string_view chunk, size_t max_bytes) {
  if (chunk.empty()) return;
  dst.append(chunk);
  if (dst.size() <= max_bytes) return;
  size_t start = dst.size() - max_bytes;
  while (start < dst.size() && (static_cast<unsigned char>(dst[start]) & 0xC0u) == 0x80u) ++start;
  dst.erase(0, start);
}

std::string toUpperAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) out.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : static_cast<char>(c));
  return out;
}

std::string jsonStr(const nlohmann::json& obj, const char* key) {
  return (obj.is_object() && obj.contains(key) && obj[key].is_string()) ? obj[key].get<std::string>() : std::string{};
}

std::string formatFailureHeader(std::string_view product, std::string_view stage, std::string_view category,
                                std::optional<int> http_status, std::optional<int> exit_code, std::optional<int> signal) {
  std::string out = "Product subagent failure (product: ";
  out.append(product).append("; stage: ").append(stage).append("; category: ").append(category);
  if (http_status) out += "; HTTP status: " + std::to_string(*http_status);
  if (exit_code) out += "; exit code: " + std::to_string(*exit_code);
  if (signal) out += "; signal: " + std::to_string(*signal);
  return out + ")";
}

// ---------------------------------------------------------------------------
// 跨平台独立双向管道子进程（零 Shell 拼接、剥离敏感环境、防管道死锁与僵尸进程）
// ---------------------------------------------------------------------------

enum class PipeReadStatus : uint8_t { Line, Eof, Timeout, Cancelled, Overflow };

class StdioPipeProcess {
public:
  StdioPipeProcess() = default;
  ~StdioPipeProcess() { closeAndTerminate(0); }
  StdioPipeProcess(const StdioPipeProcess&) = delete;
  StdioPipeProcess& operator=(const StdioPipeProcess&) = delete;

  bool spawn(const std::vector<std::string>& args, std::string_view cwd,
             const std::vector<std::pair<std::string, std::string>>& extra_env, std::string& out_error) {
    auto env_map = captureScrubbedEnv(extra_env);
#if defined(_WIN32)
    return spawnWindows(args, cwd, env_map, out_error);
#else
    return spawnPosix(args, cwd, env_map, out_error);
#endif
  }

  bool writeLine(std::string_view line) {
    std::string data;
    data.reserve(line.size() + 1);
    data.append(line).push_back('\n');
    size_t sent = 0;
#if defined(_WIN32)
    if (!stdin_w_) return false;
    while (sent < data.size()) {
      DWORD written = 0;
      if (!WriteFile(stdin_w_, data.data() + sent, static_cast<DWORD>(data.size() - sent), &written, nullptr) || written == 0) {
        return false;
      }
      sent += written;
    }
#else
    if (stdin_fd_ < 0) return false;
    while (sent < data.size()) {
      const ssize_t n = ::write(stdin_fd_, data.data() + sent, data.size() - sent);
      if (n > 0) sent += static_cast<size_t>(n);
      else if (n < 0 && errno == EINTR) continue;
      else return false;
    }
#endif
    return true;
  }

  void closeStdin() noexcept {
#if defined(_WIN32)
    if (stdin_w_) { CloseHandle(stdin_w_); stdin_w_ = nullptr; }
#else
    if (stdin_fd_ >= 0) { ::close(stdin_fd_); stdin_fd_ = -1; }
#endif
  }

  // 自适应退避非阻塞轮询读取 stdout 下一行，同时持续排空 stderr 避免管道写阻塞死锁
  PipeReadStatus readNextLine(Clock::time_point deadline, std::stop_token stop, std::string& out_line) {
    if (extractBufferedLine(out_line)) {
      if (out_line.size() > kMaxLineBufferBytes) return resetOverflow();
      return PipeReadStatus::Line;
    }
    if (line_buf_.size() > kMaxLineBufferBytes) return resetOverflow();
    if (stdout_eof_) return PipeReadStatus::Eof;
    std::array<char, 8192> buf{};
    int64_t poll_ms = kPollMinMs;
    while (true) {
      if (drainStderr(buf)) poll_ms = kPollMinMs;
      if (stop.stop_requested()) return PipeReadStatus::Cancelled;
      const auto now = Clock::now();
      if (now >= deadline) return PipeReadStatus::Timeout;
      const int64_t rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
#if defined(_WIN32)
      DWORD avail = 0;
      if (!stdout_r_ || !PeekNamedPipe(stdout_r_, nullptr, 0, nullptr, &avail, nullptr)) {
        return finishEof(out_line);
      }
      if (avail > 0) {
        DWORD n = 0;
        if (ReadFile(stdout_r_, buf.data(), static_cast<DWORD>(std::min<size_t>(buf.size(), avail)), &n, nullptr) && n > 0) {
          poll_ms = kPollMinMs;
          line_buf_.append(buf.data(), n);
          if (extractBufferedLine(out_line)) {
            if (out_line.size() > kMaxLineBufferBytes) return resetOverflow();
            return PipeReadStatus::Line;
          }
          if (line_buf_.size() > kMaxLineBufferBytes) return resetOverflow();
          continue;
        }
        return finishEof(out_line);
      }
      const DWORD slice = static_cast<DWORD>(std::clamp<int64_t>(rem, 1, poll_ms));
      if (proc_h_) {
        if (WaitForSingleObject(proc_h_, slice) == WAIT_OBJECT_0) {
          // 子进程已退出：复检管道残余字节，避免继承写端的孙子进程引发 0ms 忙等死循环
          DWORD post_avail = 0;
          if (!PeekNamedPipe(stdout_r_, nullptr, 0, nullptr, &post_avail, nullptr)) {
            return finishEof(out_line);
          }
          if (post_avail > 0) {
            poll_ms = kPollMinMs;
            continue;
          }
          Sleep(15);
          if (!PeekNamedPipe(stdout_r_, nullptr, 0, nullptr, &post_avail, nullptr) || post_avail == 0) {
            return finishEof(out_line);
          }
          poll_ms = kPollMinMs;
          continue;
        }
      } else {
        Sleep(slice);
      }
      poll_ms = std::min<int64_t>(poll_ms * 2, kPollMaxMs);
#else
      struct pollfd pfds[2]{};
      nfds_t nfds = 0;
      int out_idx = -1, err_idx = -1;
      if (stdout_fd_ >= 0) { out_idx = static_cast<int>(nfds); pfds[nfds++] = {stdout_fd_, POLLIN, 0}; }
      if (stderr_fd_ >= 0) { err_idx = static_cast<int>(nfds); pfds[nfds++] = {stderr_fd_, POLLIN, 0}; }
      if (nfds == 0) return finishEof(out_line);
      const int pr = ::poll(pfds, nfds, static_cast<int>(std::clamp<int64_t>(rem, 1, poll_ms)));
      if (pr < 0 && errno == EINTR) continue;
      if (pr == 0) {
        poll_ms = std::min<int64_t>(poll_ms * 2, kPollMaxMs);
        continue;
      }
      if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
        if (drainStderr(buf)) poll_ms = kPollMinMs;
      }
      if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
        const ssize_t n = ::read(stdout_fd_, buf.data(), buf.size());
        if (n > 0) {
          poll_ms = kPollMinMs;
          line_buf_.append(buf.data(), static_cast<size_t>(n));
          if (extractBufferedLine(out_line)) {
            if (out_line.size() > kMaxLineBufferBytes) return resetOverflow();
            return PipeReadStatus::Line;
          }
          if (line_buf_.size() > kMaxLineBufferBytes) return resetOverflow();
        } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
          return finishEof(out_line);
        }
      }
#endif
    }
  }

  // 先关闭 stdin 给予优雅退出窗口，超时后强制终止整个进程树并回收退出码
  void closeAndTerminate(int64_t grace_ms) noexcept {
    closeStdin();
    std::array<char, 4096> buf{};
#if defined(_WIN32)
    if (proc_h_) {
      if (grace_ms > 0) {
        const auto until = Clock::now() + std::chrono::milliseconds(grace_ms);
        while (Clock::now() < until) {
          drainStderr(buf);
          if (WaitForSingleObject(proc_h_, 10) == WAIT_OBJECT_0) break;
        }
      }
      DWORD code = STILL_ACTIVE;
      if (!GetExitCodeProcess(proc_h_, &code) || code == STILL_ACTIVE) {
        if (job_h_) TerminateJobObject(job_h_, 1);
        TerminateProcess(proc_h_, 1);
        WaitForSingleObject(proc_h_, 2000);
        GetExitCodeProcess(proc_h_, &code);
      }
      if (code != STILL_ACTIVE) exit_code_ = static_cast<int>(code);
    }
    drainStderr(buf);
    for (HANDLE* h : {&stdout_r_, &stderr_r_, &job_h_, &proc_h_}) {
      if (*h) { CloseHandle(*h); *h = nullptr; }
    }
#else
    if (pid_ > 0) {
      int st = 0;
      bool reaped = (::waitpid(pid_, &st, WNOHANG) == pid_);
      const auto waitReap = [&](int64_t ms) {
        const auto until = Clock::now() + std::chrono::milliseconds(ms);
        while (!reaped && Clock::now() < until) {
          drainStderr(buf);
          reaped = (::waitpid(pid_, &st, WNOHANG) == pid_);
          if (!reaped) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      };
      if (!reaped && grace_ms > 0) waitReap(grace_ms);
      if (!reaped) {
        (void)::kill(-pid_, SIGTERM);
        waitReap(300);
        if (!reaped) {
          (void)::kill(-pid_, SIGKILL);
          reaped = (::waitpid(pid_, &st, 0) == pid_);
        }
      }
      // 即使主子进程已正常退出并被回收，仍向其进程组补发 SIGKILL 清理孤儿孙进程
      (void)::kill(-pid_, SIGKILL);
      if (reaped) {
        if (WIFEXITED(st)) exit_code_ = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) signal_ = WTERMSIG(st);
      }
      pid_ = -1;
    }
    drainStderr(buf);
    if (stdout_fd_ >= 0) { ::close(stdout_fd_); stdout_fd_ = -1; }
    if (stderr_fd_ >= 0) { ::close(stderr_fd_); stderr_fd_ = -1; }
#endif
  }

  std::optional<int> exitCode() const noexcept { return exit_code_; }
  std::optional<int> signalNumber() const noexcept { return signal_; }
  const std::string& stderrTail() const noexcept { return stderr_tail_; }

private:
  static std::unordered_map<std::string, std::string> captureScrubbedEnv(
      const std::vector<std::pair<std::string, std::string>>& extra_env) {
    std::unordered_map<std::string, std::string> env_map;
#if defined(_WIN32)
    if (LPWCH raw = GetEnvironmentStringsW()) {
      for (const wchar_t* p = raw; *p != L'\0';) {
        const std::wstring_view kv(p);
        p += kv.size() + 1;
        const size_t eq = kv.find(L'=');
        if (eq != std::wstring_view::npos && eq > 0) {
          env_map.emplace(utf::wideToUtf8(kv.substr(0, eq)), utf::wideToUtf8(kv.substr(eq + 1)));
        }
      }
      FreeEnvironmentStringsW(raw);
    }
#else
    if (environ) {
      for (char** p = environ; *p; ++p) {
        const std::string_view kv(*p);
        const size_t eq = kv.find('=');
        if (eq != std::string_view::npos && eq > 0) env_map.emplace(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1)));
      }
    }
#endif
    scrubSensitiveEnv(env_map);
    env_map["NO_COLOR"] = "1";
    for (const auto& [k, v] : extra_env) {
      if (k.empty()) continue;
#if defined(_WIN32)
      const std::string uk = toUpperAscii(k);
      for (auto it = env_map.begin(); it != env_map.end();) {
        it = (toUpperAscii(it->first) == uk) ? env_map.erase(it) : std::next(it);
      }
#endif
      env_map[k] = v;
    }
    return env_map;
  }

  PipeReadStatus resetOverflow() noexcept {
    line_buf_.clear();
    scan_offset_ = 0;
    return PipeReadStatus::Overflow;
  }

  // 记录已扫描偏移，增量查找换行符，保证单行解析为 O(N) 线性时间
  bool extractBufferedLine(std::string& out_line) {
    const size_t nl = line_buf_.find('\n', scan_offset_);
    if (nl == std::string::npos) {
      scan_offset_ = line_buf_.size();
      return false;
    }
    out_line.assign(line_buf_, 0, nl);
    line_buf_.erase(0, nl + 1);
    scan_offset_ = 0;
    if (!out_line.empty() && out_line.back() == '\r') out_line.pop_back();
    return true;
  }

  PipeReadStatus finishEof(std::string& out_line) {
    stdout_eof_ = true;
    scan_offset_ = 0;
    if (line_buf_.empty()) return PipeReadStatus::Eof;
    if (line_buf_.size() > kMaxLineBufferBytes) return resetOverflow();
    out_line = std::move(line_buf_);
    line_buf_.clear();
    if (!out_line.empty() && out_line.back() == '\r') out_line.pop_back();
    return PipeReadStatus::Line;
  }

  template <size_t N>
  bool drainStderr(std::array<char, N>& buf) {
    bool read_any = false;
#if defined(_WIN32)
    DWORD avail = 0;
    while (stderr_r_ && PeekNamedPipe(stderr_r_, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      DWORD n = 0;
      if (!ReadFile(stderr_r_, buf.data(), static_cast<DWORD>(std::min<size_t>(buf.size(), avail)), &n, nullptr) || n == 0) break;
      read_any = true;
      appendUtf8Tail(stderr_tail_, std::string_view(buf.data(), n), kMaxStderrTailBytes);
    }
#else
    while (stderr_fd_ >= 0) {
      const ssize_t n = ::read(stderr_fd_, buf.data(), buf.size());
      if (n > 0) {
        read_any = true;
        appendUtf8Tail(stderr_tail_, std::string_view(buf.data(), static_cast<size_t>(n)), kMaxStderrTailBytes);
      } else {
        if (n == 0) { ::close(stderr_fd_); stderr_fd_ = -1; }
        break;
      }
    }
#endif
    return read_any;
  }

#if defined(_WIN32)
  bool spawnWindows(const std::vector<std::string>& args, std::string_view cwd,
                    const std::unordered_map<std::string, std::string>& env_map, std::string& out_error) {
    std::wstring path_override;
    for (const auto& [k, v] : env_map) {
      if (toUpperAscii(k) == "PATH") { path_override = utf::utf8ToWide(v); break; }
    }
    std::array<wchar_t, 4096> pbuf{};
    std::wstring codex_exe;
    for (const wchar_t* ext : {L".exe", L".cmd", L".bat", L".com"}) {
      const DWORD n = SearchPathW(path_override.empty() ? nullptr : path_override.c_str(),
                                  L"codex", ext, static_cast<DWORD>(pbuf.size()), pbuf.data(), nullptr);
      if (n > 0 && n < pbuf.size()) { codex_exe.assign(pbuf.data(), n); break; }
    }
    if (codex_exe.empty()) { out_error = "codex executable not found in PATH"; return false; }

    const std::string ext_up = codex_exe.size() >= 4 ? toUpperAscii(utf::wideToUtf8(codex_exe.substr(codex_exe.size() - 4))) : std::string{};
    std::wstring app_w = codex_exe;
    std::wstring cmdline;
    if (ext_up == ".CMD" || ext_up == ".BAT") {
      const DWORD cn = SearchPathW(nullptr, L"cmd.exe", nullptr, static_cast<DWORD>(pbuf.size()), pbuf.data(), nullptr);
      app_w = (cn > 0 && cn < pbuf.size()) ? std::wstring(pbuf.data(), cn) : L"cmd.exe";
      cmdline = L"\"" + app_w + L"\" /d /s /c \"\"" + codex_exe + L"\"";
      for (const auto& a : args) { cmdline.push_back(L' '); cmdline.append(quoteWinArg(utf::utf8ToWide(a))); }
      cmdline.push_back(L'"');
    } else {
      cmdline = buildWinCommandLine(utf::wideToUtf8(codex_exe), args);
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0) || !CreatePipe(&err_r, &err_w, &sa, 0)) {
      for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w}) if (h) CloseHandle(h);
      out_error = "CreatePipe failed for codex app-server";
      return false;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    // 仅允许子进程继承 stdin/stdout/stderr 三个管道端句柄
    HANDLE inherit_list[3] = {in_r, out_w, err_w};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    STARTUPINFOEXW siex{};
    siex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    siex.StartupInfo.hStdInput = in_r;
    siex.StartupInfo.hStdOutput = out_w;
    siex.StartupInfo.hStdError = err_w;
    siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    const bool attr_init = !attr_buf.empty() &&
                           InitializeProcThreadAttributeList(siex.lpAttributeList, 1, 0, &attr_size) != FALSE;
    const bool attr_ok = attr_init &&
                         UpdateProcThreadAttribute(siex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                   inherit_list, sizeof(inherit_list), nullptr, nullptr) != FALSE;

    std::vector<std::pair<std::wstring, std::wstring>> env_pairs;
    env_pairs.reserve(env_map.size());
    for (const auto& [k, v] : env_map) env_pairs.emplace_back(utf::utf8ToWide(k), utf::utf8ToWide(v));
    std::sort(env_pairs.begin(), env_pairs.end(), [](const auto& a, const auto& b) {
      return toUpperAscii(utf::wideToUtf8(a.first)) < toUpperAscii(utf::wideToUtf8(b.first));
    });
    std::wstring env_block;
    for (const auto& [wk, wv] : env_pairs) {
      env_block.append(wk).push_back(L'='); env_block.append(wv).push_back(L'\0');
    }
    if (env_block.empty()) env_block.push_back(L'\0');
    env_block.push_back(L'\0');

    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');
    const std::wstring cwd_w = cwd.empty() ? std::wstring{} : utf::utf8ToWide(cwd);
    DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | (attr_ok ? EXTENDED_STARTUPINFO_PRESENT : 0);
    if (!attr_ok) siex.StartupInfo.cb = sizeof(STARTUPINFOW);

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(app_w.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE, flags,
                                   env_block.data(), cwd_w.empty() ? nullptr : cwd_w.c_str(), &siex.StartupInfo, &pi);
    const DWORD err = ok ? 0 : GetLastError();
    if (attr_init) DeleteProcThreadAttributeList(siex.lpAttributeList);
    CloseHandle(in_r); CloseHandle(out_w); CloseHandle(err_w);
    if (!ok) {
      CloseHandle(in_w); CloseHandle(out_r); CloseHandle(err_r);
      out_error = "CreateProcessW(codex app-server) failed (Win32 error " + std::to_string(err) + ")";
      return false;
    }

    job_h_ = CreateJobObjectW(nullptr, nullptr);
    if (job_h_) {
      // 仅保留随句柄关闭终止整棵进程树，禁止子进程逃逸 JobObject
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
      jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      SetInformationJobObject(job_h_, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
      AssignProcessToJobObject(job_h_, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    proc_h_ = pi.hProcess; stdin_w_ = in_w; stdout_r_ = out_r; stderr_r_ = err_r;
    return true;
  }
#else
  bool spawnPosix(const std::vector<std::string>& args, std::string_view cwd,
                  const std::unordered_map<std::string, std::string>& env_map, std::string& out_error) {
    std::string path_val;
    if (auto it = env_map.find("PATH"); it != env_map.end()) path_val = it->second;
    else if (const char* p = std::getenv("PATH")) path_val = p;
    std::string exe;
    for (size_t pos = 0; pos <= path_val.size();) {
      const size_t sep = path_val.find(':', pos);
      std::string dir = (sep == std::string::npos) ? path_val.substr(pos) : path_val.substr(pos, sep - pos);
      if (!dir.empty()) {
        if (dir.back() != '/') dir.push_back('/');
        dir += "codex";
        std::error_code ec;
        if (::access(dir.c_str(), X_OK) == 0 && std::filesystem::is_regular_file(dir, ec)) { exe = std::move(dir); break; }
      }
      if (sep == std::string::npos) break;
      pos = sep + 1;
    }
    if (exe.empty()) { out_error = "codex executable not found in PATH"; return false; }

    int in_p[2]{-1, -1}, out_p[2]{-1, -1}, err_p[2]{-1, -1}, exec_p[2]{-1, -1};
    auto closeAll = [&]() {
      for (int* fds : {in_p, out_p, err_p, exec_p}) {
        if (fds[0] >= 0) ::close(fds[0]);
        if (fds[1] >= 0) ::close(fds[1]);
      }
    };
    if (::pipe(in_p) != 0 || ::pipe(out_p) != 0 || ::pipe(err_p) != 0 || ::pipe(exec_p) != 0) {
      closeAll(); out_error = "pipe() failed for codex app-server"; return false;
    }
    (void)::fcntl(exec_p[1], F_SETFD, FD_CLOEXEC);

    std::vector<std::string> argv_s = {exe};
    argv_s.insert(argv_s.end(), args.begin(), args.end());
    std::vector<char*> argv_p;
    for (auto& s : argv_s) argv_p.push_back(s.data());
    argv_p.push_back(nullptr);

    std::vector<std::string> env_s;
    for (const auto& [k, v] : env_map) env_s.push_back(k + "=" + v);
    std::vector<char*> env_p;
    for (auto& s : env_s) env_p.push_back(s.data());
    env_p.push_back(nullptr);
    const std::string cwd_s(cwd);

    const pid_t pid = ::fork();
    if (pid < 0) { closeAll(); out_error = "fork() failed for codex app-server"; return false; }
    if (pid == 0) {
      (void)::setpgid(0, 0);
      ::dup2(in_p[0], STDIN_FILENO); ::dup2(out_p[1], STDOUT_FILENO); ::dup2(err_p[1], STDERR_FILENO);
      ::close(in_p[0]); ::close(in_p[1]); ::close(out_p[0]); ::close(out_p[1]);
      ::close(err_p[0]); ::close(err_p[1]); ::close(exec_p[0]);
      if (!cwd_s.empty()) (void)::chdir(cwd_s.c_str());
      ::execve(exe.c_str(), argv_p.data(), env_p.data());
      const int e = errno;
      [[maybe_unused]] const ssize_t w = ::write(exec_p[1], &e, sizeof(e));
      ::_exit(127);
    }

    ::close(in_p[0]); ::close(out_p[1]); ::close(err_p[1]); ::close(exec_p[1]);
    int child_errno = 0;
    const ssize_t rn = ::read(exec_p[0], &child_errno, sizeof(child_errno));
    ::close(exec_p[0]);
    if (rn > 0) {
      ::close(in_p[1]); ::close(out_p[0]); ::close(err_p[0]);
      int st = 0; ::waitpid(pid, &st, 0);
      out_error = "execve(codex app-server) failed (errno " + std::to_string(child_errno) + ")";
      return false;
    }
    (void)::fcntl(out_p[0], F_SETFL, ::fcntl(out_p[0], F_GETFL, 0) | O_NONBLOCK);
    (void)::fcntl(err_p[0], F_SETFL, ::fcntl(err_p[0], F_GETFL, 0) | O_NONBLOCK);
    pid_ = pid; stdin_fd_ = in_p[1]; stdout_fd_ = out_p[0]; stderr_fd_ = err_p[0];
    return true;
  }
#endif

#if defined(_WIN32)
  HANDLE proc_h_ = nullptr, job_h_ = nullptr, stdin_w_ = nullptr, stdout_r_ = nullptr, stderr_r_ = nullptr;
#else
  pid_t pid_ = -1;
  int stdin_fd_ = -1, stdout_fd_ = -1, stderr_fd_ = -1;
#endif
  bool stdout_eof_ = false;
  size_t scan_offset_ = 0;
  std::string line_buf_, stderr_tail_;
  std::optional<int> exit_code_, signal_;
};

// ---------------------------------------------------------------------------
// Codex app-server --stdio 协议编解码与状态机
// ---------------------------------------------------------------------------

struct CodexFailureInfo {
  std::string category = "unknown";
  std::optional<int> http_status;
  bool max_tokens = false;
  bool sandbox_failure = false;
};

CodexFailureInfo classifyCodexTurnError(const nlohmann::json& turn) {
  CodexFailureInfo out;
  if (!turn.is_object() || !turn.contains("error") || !turn["error"].is_object()) return out;
  const auto& err = turn["error"];
  if (!err.contains("codexErrorInfo")) return out;
  const auto& info = err["codexErrorInfo"];
  if (info.is_string()) {
    const std::string& s = info.get_ref<const std::string&>();
    if (s == "contextWindowExceeded") { out.category = "limit"; out.max_tokens = true; }
    else if (s == "sessionBudgetExceeded" || s == "usageLimitExceeded") out.category = "limit";
    else if (s == "serverOverloaded" || s == "internalServerError") out.category = "service";
    else if (s == "cyberPolicy" || s == "misalignmentPolicyViolation" || s == "unauthorized") out.category = "access-policy";
    else if (s == "sandboxError") { out.category = "access-policy"; out.sandbox_failure = true; }
    else if (s == "badRequest" || s == "threadRollbackFailed" || s == "other") out.category = "product-error";
    return out;
  }
  if (info.is_object() && info.size() == 1) {
    const auto it = info.begin();
    if (!it.value().is_object()) return out;
    const std::string& key = it.key();
    const auto& detail = it.value();
    if (key == "httpConnectionFailed" || key == "responseStreamConnectionFailed" ||
        key == "responseStreamDisconnected" || key == "responseTooManyFailedAttempts") {
      out.category = "transport";
      if (detail.contains("httpStatusCode") && detail["httpStatusCode"].is_number_integer()) {
        const int64_t code = detail["httpStatusCode"].get<int64_t>();
        if (code >= 0 && code <= 65535) out.http_status = static_cast<int>(code);
      }
    } else if (key == "activeTurnNotSteerable") {
      out.category = "product-error";
    }
  }
  return out;
}

std::string buildUnattendedDiag(std::string_view mode, std::string_view req, std::string_view decision, std::string_view reason) {
  std::string out = "Codex unattended decision (mode: ";
  out.append(mode).append("; request: ").append(req).append("; decision: ").append(decision).append("): ").append(reason);
  return out;
}

class CodexWireDriver {
public:
  CodexWireDriver(StdioPipeProcess& proc, std::string_view mode) : proc_(proc), mode_(mode) {}

  int64_t sendRequest(std::string_view method, const nlohmann::json& params) {
    const int64_t id = next_id_++;
    const nlohmann::json msg = {{"jsonrpc", "2.0"}, {"id", id}, {"method", std::string(method)}, {"params", params}};
    return proc_.writeLine(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)) ? id : -1;
  }

  bool sendNotification(std::string_view method) {
    return proc_.writeLine(nlohmann::json({{"jsonrpc", "2.0"}, {"method", std::string(method)}}).dump());
  }

  void setThreadId(std::string id) { thread_id_ = std::move(id); }
  void commitTurnId(std::string id) {
    turn_id_ = std::move(id);
    auto queued = std::move(early_notifications_);
    early_notifications_.clear();
    for (const auto& [m, p] : queued) handleNotification(m, p);
  }

  const std::string& threadId() const noexcept { return thread_id_; }
  bool hasCommittedTurnId() const noexcept { return !turn_id_.empty(); }
  const std::string& pendingTurnId() const noexcept { return pending_turn_id_; }
  const std::string& activeTurnId() const noexcept { return !turn_id_.empty() ? turn_id_ : pending_turn_id_; }
  const nlohmann::json& terminalTurn() const noexcept { return *terminal_turn_; }
  const std::string& permissionDiagnostic() const noexcept { return permission_diag_; }
  const std::string& wireError() const noexcept { return wire_error_; }

  // 按优先级提取最终答复：final_answer > partial_answer > unphased（跳过 commentary）
  std::string selectAnswer() const {
    if (last_final_ && !trimAscii(*last_final_).empty()) return *last_final_;
    if (last_partial_ && !trimAscii(*last_partial_).empty()) return *last_partial_;
    if (last_unphased_ && !trimAscii(*last_unphased_).empty()) return *last_unphased_;
    return {};
  }

  PipeReadStatus waitResponse(int64_t target_id, Clock::time_point deadline, std::stop_token stop,
                              nlohmann::json& out_result, std::string& out_rpc_error) {
    std::string line;
    while (true) {
      const PipeReadStatus st = proc_.readNextLine(deadline, stop, line);
      if (st != PipeReadStatus::Line) return st;
      auto msg = nlohmann::json::parse(line, nullptr, false);
      if (msg.is_discarded() || !msg.is_object() || dispatchNonResponse(msg)) continue;
      if (msg.contains("id") && msg["id"].is_number_integer() && msg["id"].get<int64_t>() == target_id) {
        if (msg.contains("error") && msg["error"].is_object()) {
          out_rpc_error = jsonStr(msg["error"], "message");
          if (out_rpc_error.empty()) out_rpc_error = msg["error"].dump();
        } else {
          out_result = msg.contains("result") ? msg["result"] : nlohmann::json();
        }
        return PipeReadStatus::Line;
      }
    }
  }

  PipeReadStatus waitTurnTerminal(Clock::time_point deadline, std::stop_token stop) {
    std::string line;
    while (!terminal_turn_.has_value() && wire_error_.empty()) {
      const PipeReadStatus st = proc_.readNextLine(deadline, stop, line);
      if (st != PipeReadStatus::Line) return st;
      auto msg = nlohmann::json::parse(line, nullptr, false);
      if (!msg.is_discarded() && msg.is_object()) dispatchNonResponse(msg);
    }
    return PipeReadStatus::Line;
  }

private:
  bool dispatchNonResponse(const nlohmann::json& msg) {
    const bool has_id = msg.contains("id") && !msg["id"].is_null();
    const bool has_method = msg.contains("method") && msg["method"].is_string();
    if (!has_method) return false;
    const auto params = (msg.contains("params") && msg["params"].is_object()) ? msg["params"] : nlohmann::json::object();
    if (has_id) handleServerRequest(msg["id"], msg["method"].get<std::string>(), params);
    else handleNotification(msg["method"].get<std::string>(), params);
    return true;
  }

  void sendJson(const nlohmann::json& msg) {
    (void)proc_.writeLine(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
  }

  // 自动拒绝服务端交互审批与提问请求（无人值守，永不挂死）
  void handleServerRequest(const nlohmann::json& id, const std::string& method, const nlohmann::json& params) {
    if (method == "item/commandExecution/requestApproval" || method == "item/fileChange/requestApproval") {
      std::string decision = "decline";
      if (params.contains("availableDecisions") && !params["availableDecisions"].is_null()) {
        decision.clear();
        if (params["availableDecisions"].is_array()) {
          for (const auto& item : params["availableDecisions"]) {
            if (item.is_string() && item == "cancel") { decision = "cancel"; break; }
            if (item.is_string() && item == "decline") decision = "decline";
          }
        }
      }
      if (decision.empty()) {
        sendJson({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32603}, {"message", "no unattended decision"}}}});
        wire_error_ = "app-server offered no unattended approval decision";
        return;
      }
      permission_diag_ = buildUnattendedDiag(
          mode_, (method == "item/commandExecution/requestApproval") ? "command approval" : "file approval",
          (decision == "cancel") ? "cancelled" : "declined", "the provider does not grant interactive approval");
      sendJson({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"decision", decision}}}});
    } else if (method == "item/permissions/requestApproval") {
      permission_diag_ = buildUnattendedDiag(mode_, "permission grant", "denied", "the provider grants no additional turn permissions");
      sendJson({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"permissions", nlohmann::json::object()}, {"scope", "turn"}}}});
    } else if (method == "item/tool/requestUserInput") {
      permission_diag_ = buildUnattendedDiag(mode_, "user input", "empty response", "the provider does not collect interactive answers");
      sendJson({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"answers", nlohmann::json::object()}}}});
    } else if (method == "mcpServer/elicitation/request") {
      permission_diag_ = buildUnattendedDiag(mode_, "MCP elicitation", "declined", "the provider does not collect interactive MCP input");
      sendJson({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"action", "decline"}, {"content", nullptr}, {"_meta", nullptr}}}});
    } else {
      sendJson({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "unsupported request: " + method}}}});
    }
  }

  void handleNotification(const std::string& method, const nlohmann::json& params) {
    if (jsonStr(params, "threadId") != thread_id_) return;
    if (method == "turn/started") {
      if (turn_id_.empty() && params.contains("turn") && params["turn"].is_object()) {
        if (auto tid = jsonStr(params["turn"], "id"); !tid.empty()) pending_turn_id_ = std::move(tid);
      }
      return;
    }
    if (method == "item/completed") {
      const std::string tid = jsonStr(params, "turnId");
      if (turn_id_.empty()) {
        if (!tid.empty()) pending_turn_id_ = tid;
        pushEarlyNotification(method, params);
        return;
      }
      if (tid != turn_id_ || !params.contains("item") || !params["item"].is_object()) return;
      const auto& item = params["item"];
      const std::string itype = jsonStr(item, "type"), istatus = jsonStr(item, "status");
      if (itype == "commandExecution" && istatus == "declined") {
        permission_diag_ = buildUnattendedDiag(mode_, "command execution", "declined", "Codex declined the command");
      } else if (itype == "fileChange" && istatus == "declined") {
        permission_diag_ = buildUnattendedDiag(mode_, "file change", "declined", "Codex declined the file change");
      } else if (itype == "agentMessage" && item.contains("text") && item["text"].is_string()) {
        const std::string& text = item["text"].get_ref<const std::string&>();
        if (!item.contains("phase") || item["phase"].is_null()) last_unphased_ = text;
        else if (item["phase"] == "final_answer") last_final_ = text;
        else if (item["phase"] == "partial_answer") last_partial_ = text;
      }
      return;
    }
    if (method == "turn/completed" || method == "turn/failed") {
      nlohmann::json turn = (params.contains("turn") && params["turn"].is_object()) ? params["turn"] : params;
      if (method == "turn/failed" && jsonStr(turn, "status").empty()) turn["status"] = "failed";
      const std::string tid = jsonStr(turn, "id");
      if (turn_id_.empty()) { pushEarlyNotification(method, params); return; }
      if (!tid.empty() && tid != turn_id_) return;
      terminal_turn_ = std::move(turn);
    }
  }

  // 限制 turnId 确认前缓存的早到通知上限，防止异常事件流导致内存无限增长
  void pushEarlyNotification(const std::string& method, const nlohmann::json& params) {
    if (early_notifications_.size() >= kMaxEarlyNotifications) {
      early_notifications_.pop_front();
    }
    early_notifications_.emplace_back(method, params);
  }

  StdioPipeProcess& proc_;
  std::string mode_, thread_id_, turn_id_, pending_turn_id_, permission_diag_, wire_error_;
  int64_t next_id_ = 1;
  std::deque<std::pair<std::string, nlohmann::json>> early_notifications_;
  std::optional<std::string> last_final_, last_partial_, last_unphased_;
  std::optional<nlohmann::json> terminal_turn_;
};

nlohmann::json buildCodexThreadParams(const CliSubagentConfig& cfg, std::string_view cwd) {
  nlohmann::json params = {{"cwd", std::string(cwd)}, {"ephemeral", true}};
  if (!cfg.model.empty()) params["model"] = cfg.model;
  if (cfg.permission_mode == "approve-for-me") {
    params["approvalPolicy"] = "on-request";
    params["approvalsReviewer"] = "auto_review";
    params["sandbox"] = "workspace-write";
  } else if (cfg.permission_mode == "dangerously-bypass-approvals-and-sandbox") {
    params["approvalPolicy"] = "never";
    params["sandbox"] = "danger-full-access";
  } else {
    params["approvalPolicy"] = "never";
  }
  return params;
}

}  // namespace

ClaudeStreamParseResult parseClaudeStreamJsonOutput(std::string_view stdout_raw, std::string_view stderr_tail,
                                                    int exit_code, std::string_view permission_mode) {
  ClaudeStreamParseResult out;
  bool permission_denied = false, has_result = false, result_is_error = false;
  std::string result_subtype, result_text, errors_joined;

  // 逐行解析 stream-json NDJSON 流，捕获 type=="result" 与 permission_denied 事件
  for (size_t pos = 0; pos <= stdout_raw.size();) {
    const size_t nl = stdout_raw.find('\n', pos);
    const std::string_view trimmed = trimAscii((nl == std::string_view::npos) ? stdout_raw.substr(pos)
                                                                              : stdout_raw.substr(pos, nl - pos));
    if (!trimmed.empty() && trimmed.front() == '{') {
      auto parsed = nlohmann::json::parse(trimmed, nullptr, false);
      if (!parsed.is_discarded() && parsed.is_object()) {
        const std::string type = jsonStr(parsed, "type");
        if (type == "system" && jsonStr(parsed, "subtype") == "permission_denied") {
          permission_denied = true;
        } else if (type == "result") {
          has_result = true;
          result_subtype = jsonStr(parsed, "subtype");
          result_is_error = parsed.contains("is_error") && parsed["is_error"].is_boolean() && parsed["is_error"].get<bool>();
          result_text = jsonStr(parsed, "result");
          errors_joined.clear();
          if (parsed.contains("errors") && parsed["errors"].is_array()) {
            for (const auto& item : parsed["errors"]) {
              if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
                if (!errors_joined.empty()) errors_joined += "; ";
                errors_joined += item.get_ref<const std::string&>();
              }
            }
          }
          if (parsed.contains("permission_denials") && parsed["permission_denials"].is_array() && !parsed["permission_denials"].empty()) {
            permission_denied = true;
          }
        }
      }
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }

  if (has_result && result_subtype == "success" && !result_is_error && !trimAscii(result_text).empty() && exit_code == 0) {
    out.ok = true;
    out.answer = std::move(result_text);
    return out;
  }

  std::string detail;
  if (has_result) {
    if (result_subtype == "success" && !result_is_error && !trimAscii(result_text).empty()) {
      out.stage = "process";
      out.category = permission_denied ? "access-policy" : "product-error";
    } else if (result_subtype == "success") {
      out.stage = "query-run";
      out.category = permission_denied ? "access-policy" : "invalid-result";
      detail = !errors_joined.empty() ? errors_joined : result_text;
    } else {
      out.stage = "query-run";
      if (result_subtype == "error_max_turns" || result_subtype == "error_max_budget_usd" ||
          result_subtype == "error_max_structured_output_retries") {
        out.category = "limit";
      } else if (permission_denied) {
        out.category = "access-policy";
      } else if (result_subtype == "error_during_execution") {
        out.category = "product-error";
      } else {
        out.category = "unknown";
      }
      detail = !errors_joined.empty() ? errors_joined : result_text;
    }
  } else {
    out.stage = (exit_code != 0) ? "process" : "query-run";
    out.category = (exit_code != 0) ? (permission_denied ? "access-policy" : "product-error") : "invalid-result";
  }

  out.diagnostic = formatFailureHeader("Claude Code", out.stage, out.category, std::nullopt, exit_code, std::nullopt);
  if (permission_denied) {
    out.diagnostic += "\nClaude Code unattended decision (mode: " + std::string(permission_mode) +
                      "; request: tool permission; decision: denied): Claude Code denied the request before an interactive prompt";
  }
  if (!detail.empty()) out.diagnostic += "\n" + detail;
  if (!stderr_tail.empty()) out.diagnostic += "\n[stderr]\n" + std::string(stderr_tail);
  return out;
}

CodexAppServerResult runCodexAppServer(const CliSubagentConfig& cfg, std::string_view prompt,
                                       std::string_view cwd, int64_t timeout_ms, std::stop_token stop) {
  CodexAppServerResult res;
  if (stop.stop_requested()) {
    res.cancelled = true; res.stop_reason = "cancelled"; res.diagnostic = "codex subagent cancelled.";
    return res;
  }

  StdioPipeProcess proc;
  std::string spawn_err;
  if (!proc.spawn({"app-server", "--stdio"}, cwd, cfg.env, spawn_err)) {
    res.stage = "initialize"; res.category = "unknown"; res.stop_reason = "error";
    res.diagnostic = formatFailureHeader("Codex", res.stage, res.category, std::nullopt, std::nullopt, std::nullopt) + "\n" + spawn_err;
    return res;
  }

  const auto deadline = Clock::now() + std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 1000));
  CodexWireDriver wire(proc, cfg.permission_mode);

  // 取消或超时时先提交已观测到的 pending turnId 再发 turn/interrupt，等待至多 dispose_grace_ms 后终止进程树
  auto interruptAndShutdown = [&]() {
    if (!wire.hasCommittedTurnId() && !wire.pendingTurnId().empty()) {
      wire.commitTurnId(wire.pendingTurnId());
    }
    if (!wire.threadId().empty() && !wire.activeTurnId().empty()) {
      (void)wire.sendRequest("turn/interrupt", {{"threadId", wire.threadId()}, {"turnId", wire.activeTurnId()}});
      (void)wire.waitTurnTerminal(Clock::now() + std::chrono::milliseconds(cfg.dispose_grace_ms), {});
    }
    proc.closeAndTerminate(std::min<int64_t>(cfg.dispose_grace_ms, kNormalExitDrainMs));
  };

  auto fail = [&](std::string stage, std::string category, std::string detail,
                  std::optional<int> http_status = std::nullopt, std::string stop_reason = "error") {
    proc.closeAndTerminate(kNormalExitDrainMs);
    res.ok = false; res.stage = std::move(stage); res.category = std::move(category);
    res.stop_reason = std::move(stop_reason); res.http_status = http_status;
    res.exit_code = proc.exitCode(); res.signal = proc.signalNumber();
    res.diagnostic = formatFailureHeader("Codex", res.stage, res.category, res.http_status, res.exit_code, res.signal);
    if (!wire.permissionDiagnostic().empty()) res.diagnostic += "\n" + wire.permissionDiagnostic();
    if (!detail.empty()) res.diagnostic += "\n" + detail;
    if (!proc.stderrTail().empty()) res.diagnostic += "\n[stderr]\n" + proc.stderrTail();
    return res;
  };

  auto handleNonLine = [&](PipeReadStatus st, std::string stage) -> CodexAppServerResult {
    if (st == PipeReadStatus::Cancelled) {
      interruptAndShutdown();
      res.cancelled = true; res.stop_reason = "cancelled"; res.diagnostic = "codex subagent cancelled.";
      return res;
    }
    if (st == PipeReadStatus::Timeout) {
      interruptAndShutdown();
      res.timed_out = true; res.stage = std::move(stage); res.category = "transport"; res.stop_reason = "error";
      res.diagnostic = "codex subagent timed out after " + std::to_string(timeout_ms) + " ms.";
      return res;
    }
    if (st == PipeReadStatus::Overflow) {
      return fail(std::move(stage), "product-error", "codex app-server protocol line exceeded 32 MiB limit");
    }
    return fail("process", "process", "codex app-server protocol stream closed unexpectedly");
  };

  auto callRpc = [&](std::string_view method, const nlohmann::json& params, std::string_view stage,
                     nlohmann::json& out) -> std::optional<CodexAppServerResult> {
    const int64_t req_id = wire.sendRequest(method, params);
    if (req_id < 0) return fail(std::string(stage), "transport", "failed writing " + std::string(method) + " request");
    std::string rpc_err;
    const PipeReadStatus st = wire.waitResponse(req_id, deadline, stop, out, rpc_err);
    if (st != PipeReadStatus::Line) return handleNonLine(st, std::string(stage));
    if (!rpc_err.empty() || !out.is_object()) {
      return fail(std::string(stage), "product-error", rpc_err.empty() ? ("invalid " + std::string(method) + " response") : rpc_err);
    }
    return std::nullopt;
  };

  // 1. initialize 握手 + initialized 通知
  nlohmann::json init_res;
  if (auto err = callRpc("initialize",
                         {{"clientInfo", {{"name", "dsh"}, {"title", "DeepSeek Harness"}, {"version", DSH_APP_VERSION}}},
                          {"capabilities", {{"experimentalApi", false}, {"requestAttestation", false}}}},
                         "initialize", init_res)) {
    return *err;
  }
  if (!wire.sendNotification("initialized")) return fail("initialize", "transport", "failed writing initialized notification");

  // 2. thread/start 创建临时会话线程并强校验 ephemeral=true，防止污染用户 Codex 历史
  nlohmann::json thread_res;
  if (auto err = callRpc("thread/start", buildCodexThreadParams(cfg, cwd), "thread-start", thread_res)) return *err;
  if (!thread_res.contains("thread") || !thread_res["thread"].is_object()) {
    return fail("thread-start", "invalid-result", "thread/start response missing thread object");
  }
  const auto& thread_obj = thread_res["thread"];
  const std::string thread_id = jsonStr(thread_obj, "id");
  if (thread_id.empty()) return fail("thread-start", "invalid-result", "thread/start returned empty thread id");
  if (!thread_obj.contains("ephemeral") || !thread_obj["ephemeral"].is_boolean() ||
      !thread_obj["ephemeral"].get<bool>()) {
    return fail("thread-start", "invalid-result",
                "thread/start did not confirm ephemeral=true; refusing to run non-ephemeral thread");
  }
  wire.setThreadId(thread_id);

  // 3. turn/start 提交单次任务提示词
  nlohmann::json turn_res;
  if (auto err = callRpc("turn/start",
                         {{"threadId", thread_id},
                          {"input", nlohmann::json::array({{{"type", "text"}, {"text", std::string(prompt)}, {"text_elements", nlohmann::json::array()}}})}},
                         "turn-start", turn_res)) {
    return *err;
  }
  const std::string turn_id = (turn_res.contains("turn") && turn_res["turn"].is_object())
                                  ? jsonStr(turn_res["turn"], "id")
                                  : std::string{};
  if (turn_id.empty()) return fail("turn-start", "invalid-result", "turn/start returned empty turn id");
  wire.commitTurnId(turn_id);

  // 4. 持续读取事件流直到 turn/completed 或 turn/failed
  if (const PipeReadStatus st = wire.waitTurnTerminal(deadline, stop); st != PipeReadStatus::Line) {
    return handleNonLine(st, "turn");
  }
  if (!wire.wireError().empty()) return fail("turn", "product-error", wire.wireError());

  const nlohmann::json& terminal = wire.terminalTurn();
  res.answer = wire.selectAnswer();
  if (jsonStr(terminal, "status") != "completed") {
    const CodexFailureInfo info = classifyCodexTurnError(terminal);
    // 触发上下文窗口上限时若已采集有效答复，视为带 max-tokens 标记的成功截断返回
    if (info.max_tokens && !trimAscii(res.answer).empty()) {
      proc.closeAndTerminate(kNormalExitDrainMs);
      res.ok = true;
      res.stop_reason = "max-tokens";
      res.exit_code = proc.exitCode();
      res.signal = proc.signalNumber();
      return res;
    }
    std::string detail = (terminal.contains("error") && terminal["error"].is_object())
                             ? jsonStr(terminal["error"], "message")
                             : std::string{};
    if (info.sandbox_failure) {
      const std::string sb = buildUnattendedDiag(cfg.permission_mode, "sandbox execution", "failed", "Codex reported a sandbox failure");
      detail = detail.empty() ? sb : (sb + "\n" + detail);
    }
    return fail("turn", info.category, std::move(detail), info.http_status, info.max_tokens ? "max-tokens" : "error");
  }

  proc.closeAndTerminate(kNormalExitDrainMs);
  res.exit_code = proc.exitCode();
  res.signal = proc.signalNumber();
  if (res.answer.empty()) return fail("turn", "invalid-result", "Codex completed without an answer");
  res.ok = true;
  res.stop_reason = "completed";
  return res;
}

}  // namespace dsh::plugin
